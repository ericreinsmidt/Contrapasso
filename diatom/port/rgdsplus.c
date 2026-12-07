/* Anbernic RG DS Plus port, for Contrapasso.
 *
 * Copied from diatom's GKD Pixel 2 port (port/pixel2.c, diatom f006ccc) on
 * 2026-12-07, and changed for this device:
 *
 *   The RG DS Plus is an RK3568 with a Mali-G52 and two 1024x768 panels, one
 *   above the other. Its system is Contrapasso's (copied from xylem): mainline
 *   Linux, Mesa's Panfrost, no SDL, no udev. The game goes on the top panel,
 *   DSI-2; the bottom one is the TV's and never touched here.
 *
 *   Presentation is the Pixel 2's: OpenGL ES 3 on a GBM surface, page-flipped
 *   through KMS by a thread of its own, with the panel the right way up.
 *
 *   Sound is the kernel's ALSA interface itself, no alsa-lib and no SDL, as
 *   burrow plays it (its src/platform_alsa.c): the two aw88166 speaker amps,
 *   or the RK817's headphone output while a plug is in. A thread writes a
 *   period at a time from a queue present() fills, the contract SDL's queue
 *   gave the Pixel 2. The volume is set before anything plays: the amps boot
 *   at their loudest.
 *
 *   The clock is CLOCK_MONOTONIC, and a capture is written as a BMP here.
 *
 * Buttons are read straight from the kernel's input devices, found by what
 * they report. The device tree names the face keys by position (SOUTH, EAST,
 * NORTH, WEST); A sends EAST and B SOUTH, measured (see keymap).
 *
 * This file does not include libretro.h and must never need to.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sound/asound.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "diatom_port.h"
#include "ladder.h"
#include "port_clock.h"
#include "port_cpufreq.h"

#define AUDIO_RATE 48000
/* Capacity in FRAMES, the Brick's figure: 4096 at 48 kHz is about 85 ms, with
 * rate control holding it near half. Measured here 2026-10-01 through the
 * desktop port and the system's dmix: 1,200 frames of Contra, nothing dropped,
 * the queue between 131 and 2912. */
#define AUDIO_BUFFER_FRAMES 4096
#define AUDIO_FRAME_BYTES   (2 * (int)sizeof(int16_t))

/* 2 dB down on the way out, kept from the Pixel 2, where the RK817 clipped
 * near full scale (its port says how that was found). Whether either output
 * here needs it is UNVERIFIED: until it's heard, keep the margin. */
#define OUTPUT_HEADROOM 0.7943f

/* ---------- the display ---------------------------------------------------- */

static int                 g_drm_fd = -1;
static struct gbm_device  *g_gbm;
static struct gbm_surface *g_gbm_surface;
static struct gbm_bo      *g_shown_bo;      /* on glass, released after the next flip */
static uint32_t            g_crtc_id, g_connector_id;
static int                 g_crtc_pipe;     /* index in the resources, for vblank waits */
static drmModeModeInfo     g_mode;
static bool                g_crtc_lit;      /* something already scans out on the CRTC */
static bool                g_have_master;
static bool                g_lessee;        /* handed a lease by the TV: always ours */

static EGLDisplay g_egl_display = EGL_NO_DISPLAY;
static EGLContext g_egl_context = EGL_NO_CONTEXT;
static EGLSurface g_egl_surface = EGL_NO_SURFACE;

/* The panel in its own terms, and the surface as the host sees it. On this
 * device the panel is 480x640 and the surface 640x480; g_turned says the two
 * differ. */
static int  g_panel_w, g_panel_h;
static int  g_surface_w, g_surface_h;
static bool g_turned;

/* Frames handed over by present(). Three, with the Brick's roles: front is
 * the last one drawn (kept for a capture), inflight is being drawn now,
 * pending is published and waiting. present() writes into whichever holds no
 * role and steals pending when all three are taken. Latest wins. */
#define MAILBOX_FRAMES 3
typedef struct {
	uint8_t      *pixels;
	size_t        cap;
	int           w, h;
	size_t        pitch;
	diatom_pixfmt fmt;
	diatom_rect   dst;
	diatom_filter filter;
} mailbox_frame;

static mailbox_frame    g_frames[MAILBOX_FRAMES];
static pthread_t        g_thread;
static pthread_mutex_t  g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_cv = PTHREAD_COND_INITIALIZER;     /* work for the thread */
static pthread_cond_t   g_idle = PTHREAD_COND_INITIALIZER;   /* the thread went idle */
static int              g_front = -1, g_inflight = -1, g_pending = -1;
static bool             g_thread_running, g_thread_stop;
static bool             g_want_blank;       /* present_stop(BLANK) asked for black */
static bool             g_blanking;
static const char      *g_capture_path;     /* a capture asked for, and its answer */
static bool             g_capture_ok;
static bool             g_presented;        /* anything presented since the last stop */

/* Startup handshake: the EGL context belongs to the thread, so the thread
 * builds it and init waits to hear whether that worked. */
static int              g_thread_ready;     /* 0 waiting, 1 ok, -1 failed */

static bool g_present_debug;

/* GL objects, all owned by the thread. */
static GLuint g_prog_plain, g_prog_sharp, g_prog_solid;
static GLuint g_frame_tex, g_overlay_tex, g_flame_tex;
static int    g_tex_w = -1, g_tex_h = -1;
static diatom_pixfmt g_tex_fmt;

/* ---------- the overlay and the level bar ----------------------------------- */

/* The overlay from diatom_port_overlay: a borrowed pointer, not a copy (see
 * diatom_port.h). The thread uploads it under g_mx, and the host's next call
 * takes g_mx first, so the buffer is never read after the host lets go of it. */
static const uint8_t *g_ov;
static int            g_ov_w, g_ov_h;
static uint64_t       g_ov_until;
static bool           g_ov_dirty;           /* a new image to upload */

static uint64_t g_osd_until;
static int      g_osd_level, g_osd_max, g_osd_kind;   /* kind 0 volume, 1 brightness */
static bool     g_lowbat, g_lowbat_blink;   /* the low-battery disc; under g_mx */

/* ---------- levels ---------------------------------------------------------- */

/* The volume, as the cards' own controls (see burrow's docs/bring-up.md,
 * "The speakers", for the measurements).
 *
 * Speakers: each aw88166 amp has a "PCM Playback Volume", 0 to 1023, 0.094 dB
 * a step, 0 the loudest and where it boots. Headphones: the RK817's "Master
 * Playback Volume", 0 to 255, 255 the loudest. Both are written, each from
 * its own table, every time the level moves, so the plug going in or out
 * needs nothing re-applied: the sound only moves to the other card.
 *
 * Silence, then 24 levels evenly spaced in dB from the quietest burrow could
 * still hear at a bedside to the loudest wanted, set by ear on the RG DS Plus
 * (Eric, 2026-11-18). Contra is louder than an ant farm, so whether the same
 * range suits a game is UNVERIFIED. Position 0 is silence: the writer sends
 * zeros (see audio_take). Its own setting too, the amps' quietest (-96 dB)
 * and the codec's lowest, not level 1's, so the hardware alone says the level
 * when diatom reads it back, 0 included: Contrapasso's TV plays commercials at
 * it and remembers it (2026-12-07). */
#define GAIN_LEVELS 24
static const uint16_t speaker_steps[GAIN_LEVELS + 1] = {
	1023, 720, 691, 662, 633, 604, 575, 546, 517, 488, 459, 430, 401,
	372, 343, 314, 285, 256, 227, 198, 169, 140, 111, 82, 53,
};
static const uint16_t headphone_steps[GAIN_LEVELS + 1] = {
	0, 4, 13, 23, 32, 41, 50, 60, 69, 78, 87, 97, 106,
	115, 124, 134, 143, 152, 161, 171, 180, 189, 198, 208, 217,
};
/* Before anything says otherwise: level 18. Burrow's level 12 (401) went
 * unheard at arm's length on 2026-12-07, and 150 was clearly there. */
#define GAIN_DEFAULT 18

static bool g_muted;                /* the launcher's */
static int  g_speaker_ctl = -1;     /* controlC<n> of the "aw88166" card */
static int  g_headphone_ctl = -1;   /* controlC<n> of the "rk817" card */
static int  g_speaker_card = -1, g_headphone_card = -1;
static int  g_level = -1;           /* the position last read or written; -1 none */

/* Backlights: one a panel, /sys/class/backlight/backlight0 and 1, 0 to 1666,
 * both written together. The rungs are the Pixel 2's ratios (equal steps of
 * perceived brightness, its floor at 17 of 255) scaled to 1666: where this
 * panel goes black, and whether the two panels match, is UNVERIFIED. */
static const char *const backlights[] = {
	"/sys/class/backlight/backlight0/brightness",
	"/sys/class/backlight/backlight1/brightness",
};
static const unsigned short bright_ladder[] = {
	111, 144, 183, 235, 301, 379, 483, 621, 797, 1019, 1300, 1666
};
#define BRIGHT_LEVELS ((int)(sizeof bright_ladder / sizeof bright_ladder[0]) - 1)

/* ---------- input ----------------------------------------------------------- */

#define BITS_PER_LONG   (8 * (int)sizeof(long))
#define NLONGS(max)     (((max) + BITS_PER_LONG) / BITS_PER_LONG)
#define BIT_IS_SET(a,b) (((a)[(b) / BITS_PER_LONG] >> ((b) % BITS_PER_LONG)) & 1UL)

static int      g_pad_fd = -1;      /* the gamepad: "gpio-keys-control" */
static int      g_keys_fd = -1;     /* the volume keys: "gpio-keys-volume" */
static int      g_jack_fd = -1;     /* the codec's jack switch */
static uint32_t g_buttons;
static bool     g_input_debug;

/* Kernel code -> Diatom button, by the printed labels. MEASURED on the unit
 * 2026-12-07, each key pressed in a known order with DIATOM_INPUT_DEBUG=1:
 * A sends EAST and B sends SOUTH (the other way round from the Pixel 2, where
 * the A cap sent SOUTH), X NORTH, Y WEST; the shoulders, SELECT, START and
 * the d-pad send what the device tree names them. The home key (MODE) is
 * MENU. The stick (adc-joystick) isn't read. */
static const struct { int code; int btn; } keymap[] = {
	{ BTN_DPAD_UP,    DIATOM_BTN_UP },    { BTN_DPAD_DOWN,  DIATOM_BTN_DOWN },
	{ BTN_DPAD_LEFT,  DIATOM_BTN_LEFT },  { BTN_DPAD_RIGHT, DIATOM_BTN_RIGHT },
	{ BTN_EAST,       DIATOM_BTN_A },     { BTN_SOUTH,      DIATOM_BTN_B },
	{ BTN_NORTH,      DIATOM_BTN_X },     { BTN_WEST,       DIATOM_BTN_Y },
	{ BTN_TL,         DIATOM_BTN_L1 },    { BTN_TR,         DIATOM_BTN_R1 },
	/* L2 and R2 aren't buttons here: they're brightness (level keys, below) */
	{ BTN_SELECT,     DIATOM_BTN_SELECT },{ BTN_START,      DIATOM_BTN_START },
	{ BTN_MODE,       DIATOM_BTN_MENU },
};

/* ---------- audio ----------------------------------------------------------- */

/* The queue between the host and the writer thread: frames, as counters
 * that only grow (their difference is what's waiting). */
#define RING_FRAMES 8192
static int16_t         g_ring[RING_FRAMES * 2];
static uint64_t        g_ring_in, g_ring_out;
static pthread_mutex_t g_audio_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_audio_thread;
static bool            g_audio_running, g_audio_stop;
/* Presentation stopped (a pause, or the game's end): the writer lets go of
 * the card so the TV can play its own sound on it, there being one stream to
 * a card here (no dmix), and takes it back at the next present. */
static bool            g_audio_release;

static void port_logf(diatom_log_level lvl, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void port_logf(diatom_log_level lvl, const char *fmt, ...)
{
	char msg[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	diatom_port_log(lvl, msg);
}

/* ==================== levels ================================================ */

/* The gamepad, the volume keys and the headphone jack, found by what each
 * reports, not by number - there is no udev here, and enumeration order is not
 * a promise.
 *
 * In one pass, keeping the nodes it wants and closing only the rest (the power
 * key, which the launcher watches). Closing an evdev descriptor waits out an
 * RCU grace period in the kernel (evdev_detach_client), 10 to 50 ms each on
 * this device while the boot is busy; TortOS's scan of the same kind spent
 * about 190 ms of its startup in close(), measured 2026-10-02, and this port's
 * scan was the same shape - one per device, closing everything passed over. */
static void input_scan(void)
{
	unsigned long keys[NLONGS(KEY_MAX)], sw[NLONGS(SW_MAX)];
	char path[32];
	int i, fd;

	for (i = 0; i < 32; i++) {
		bool kept = true;

		snprintf(path, sizeof path, "/dev/input/event%d", i);
		if ((fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0) continue;
		memset(keys, 0, sizeof keys);
		memset(sw, 0, sizeof sw);
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
		ioctl(fd, EVIOCGBIT(EV_SW, sizeof sw), sw);
		if      (g_pad_fd < 0  && BIT_IS_SET(keys, BTN_SOUTH))          g_pad_fd = fd;
		else if (g_keys_fd < 0 && BIT_IS_SET(keys, KEY_VOLUMEUP))       g_keys_fd = fd;
		else if (g_jack_fd < 0 && BIT_IS_SET(sw, SW_HEADPHONE_INSERT))  g_jack_fd = fd;
		else kept = false;
		if (!kept) close(fd);
	}
}

/* Is there a plug in the headphone jack? SW_HEADPHONE_INSERT on the codec's
 * input device ("rk817_hp Headphones"), found by input_scan. */
static void jack_open(void)
{
	if (g_jack_fd < 0) input_scan();
	if (g_jack_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: no headphone jack input; "
		                "sound stays on the speakers");
}

static int jack_present(void)
{
	unsigned long bits[NLONGS(SW_MAX)];

	if (g_jack_fd < 0) return 0;
	memset(bits, 0, sizeof bits);
	if (ioctl(g_jack_fd, EVIOCGSW(sizeof bits), bits) < 0) return 0;
	return BIT_IS_SET(bits, SW_HEADPHONE_INSERT) ? 1 : 0;
}

/* A mixer control by name on a card's control device: write every channel
 * (a stereo control written in one leaves the other where it was), or read
 * the first. */
static int ctl_io(int fd, const char *name, long *val, int write)
{
	struct snd_ctl_elem_value v;

	if (fd < 0) return -1;
	memset(&v, 0, sizeof v);
	v.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	snprintf((char *)v.id.name, sizeof v.id.name, "%s", name);
	if (write) {
		v.value.integer.value[0] = *val;
		v.value.integer.value[1] = *val;
		if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v) < 0) return -1;
		return 0;
	}
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &v) < 0) return -1;
	*val = v.value.integer.value[0];
	return 0;
}

/* An enumerated control set to the item named, for the codec's mux */
static bool ctl_choose(int fd, const char *name, const char *item)
{
	struct snd_ctl_elem_info info;
	unsigned int i;

	if (fd < 0) return false;
	memset(&info, 0, sizeof info);
	info.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	snprintf((char *)info.id.name, sizeof info.id.name, "%s", name);
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0 ||
	    info.type != SNDRV_CTL_ELEM_TYPE_ENUMERATED)
		return false;
	for (i = 0; i < info.value.enumerated.items; i++) {
		struct snd_ctl_elem_info each = info;

		each.value.enumerated.item = i;
		if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &each) == 0 &&
		    !strcmp(each.value.enumerated.name, item)) {
			struct snd_ctl_elem_value set;

			memset(&set, 0, sizeof set);
			set.id = info.id;
			set.value.enumerated.item[0] = i;
			set.value.enumerated.item[1] = i;
			return ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &set) >= 0;
		}
	}
	return false;
}

static int clamp_level(int lv)
{
	return lv < 0 ? 0 : lv > GAIN_LEVELS ? GAIN_LEVELS : lv;
}

/* Both outputs, each from its own table. The amps each have their own
 * control, named for their side by the device tree. */
static void gain_apply(void)
{
	int lv = clamp_level(g_level < 0 ? GAIN_DEFAULT : g_level);
	long spk = speaker_steps[lv], hp = headphone_steps[lv];

	if (ctl_io(g_speaker_ctl, "Left PCM Playback Volume", &spk, 1) < 0 ||
	    ctl_io(g_speaker_ctl, "Right PCM Playback Volume", &spk, 1) < 0) {
		if (ctl_io(g_speaker_ctl, "PCM Playback Volume", &spk, 1) < 0)
			diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: couldn't set the speakers' volume");
	}
	if (ctl_io(g_headphone_ctl, "Master Playback Volume", &hp, 1) < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: couldn't set the headphones' volume");
}

/* The level nearest the speakers' register, which is the one always written
 * (the headphones' follows it) */
static int gain_read(void)
{
	long v;
	int lv, best = 0;

	if (ctl_io(g_speaker_ctl, "Left PCM Playback Volume", &v, 0) < 0 &&
	    ctl_io(g_speaker_ctl, "PCM Playback Volume", &v, 0) < 0)
		return -1;
	for (lv = 1; lv <= GAIN_LEVELS; lv++)
		if (labs(v - speaker_steps[lv]) < labs(v - speaker_steps[best])) best = lv;
	return best;
}

static void osd_show(int kind, int level, int max)
{
	pthread_mutex_lock(&g_mx);
	g_osd_kind  = kind;
	g_osd_level = level;
	g_osd_max   = max;
	g_osd_until = diatom_port_now_us() + 1500000ull;
	pthread_mutex_unlock(&g_mx);
}

static int backlight_read(void)
{
	char buf[16];
	ssize_t n;
	int fd = open(backlights[0], O_RDONLY | O_CLOEXEC);

	if (fd < 0) return -1;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0) return -1;
	buf[n] = '\0';
	return atoi(buf);
}

static void backlight_write(int raw)
{
	char buf[16];
	int n = snprintf(buf, sizeof buf, "%d\n", raw);
	size_t i;

	for (i = 0; i < sizeof backlights / sizeof backlights[0]; i++) {
		int fd = open(backlights[i], O_WRONLY | O_CLOEXEC);

		if (fd < 0) continue;
		if (write(fd, buf, (size_t)n) != n)
			diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: backlight write failed");
		close(fd);
	}
}

/* ==================== GL ==================================================== */

static const char *VERTEX_SHADER =
	"#version 300 es\n"
	"in vec2 a_pos;\n"
	"in vec2 a_src;\n"
	"out vec2 v_src;\n"
	"void main() { v_src = a_src; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";

/* The panel's color matrix, applied in linear light: decoded from the
 * screen's gamma, mixed, encoded again. See matrix_load. */
#define PANEL_COLOR \
	"uniform mat3 u_matrix;\n" \
	"uniform bool u_panel;\n" \
	"vec4 panel(vec4 c) {\n" \
	"	if (!u_panel) return c;\n" \
	"	vec3 lin = pow(c.rgb, vec3(2.2));\n" \
	"	return vec4(pow(clamp(u_matrix * lin, 0.0, 1.0), vec3(1.0 / 2.2)), c.a);\n" \
	"}\n"

/* Nearest: the sampler's own, which picks the source pixel under the
 * destination pixel's centre - floor((i + 0.5) / scale), the same pixel
 * brick.c's map picks. */
static const char *PLAIN_SHADER =
	"#version 300 es\n"
	"precision highp float;\n"
	"uniform sampler2D u_tex;\n"
	"uniform vec2 u_size;\n"
	PANEL_COLOR
	"in vec2 v_src;\n"
	"out vec4 o_color;\n"
	"void main() { o_color = panel(texture(u_tex, v_src / u_size)); }\n";

/* Sharp-bilinear, brick.c's build_map in a shader: the bilinear weight,
 * steepened by the scale so the blend spans one destination pixel. Interior
 * pixels sample a texel centre exactly; only the pixel straddling a source
 * boundary mixes. At an integer factor every weight is 0 or 1, so it equals
 * nearest. The edges need no clamp of their own: CLAMP_TO_EDGE blends the
 * border texel with itself, which is brick.c's clamp. UNVERIFIED against
 * brick.c's output until a capture comparison. */
static const char *SHARP_SHADER =
	"#version 300 es\n"
	"precision highp float;\n"
	"uniform sampler2D u_tex;\n"
	"uniform vec2 u_size;\n"
	"uniform vec2 u_scale;\n"
	PANEL_COLOR
	"in vec2 v_src;\n"
	"out vec4 o_color;\n"
	"void main() {\n"
	"	vec2 c = v_src - 0.5;\n"
	"	vec2 p = floor(c);\n"
	"	vec2 f = clamp((c - p - 0.5) * u_scale + 0.5, 0.0, 1.0);\n"
	"	o_color = panel(texture(u_tex, (p + 0.5 + f) / u_size));\n"
	"}\n";

static const char *SOLID_SHADER =
	"#version 300 es\n"
	"precision mediump float;\n"
	"uniform vec4 u_color;\n"
	"out vec4 o_color;\n"
	"void main() { o_color = u_color; }\n";

static GLuint compile(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		port_logf(DIATOM_LOG_ERROR, "rgdsplus: shader: %s", log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static GLuint link_program(const char *fragment)
{
	GLuint vs = compile(GL_VERTEX_SHADER, VERTEX_SHADER);
	GLuint fs = compile(GL_FRAGMENT_SHADER, fragment);
	GLuint p;
	GLint ok = 0;

	if (!vs || !fs) return 0;
	p = glCreateProgram();
	glAttachShader(p, vs);
	glAttachShader(p, fs);
	glBindAttribLocation(p, 0, "a_pos");
	glBindAttribLocation(p, 1, "a_src");
	glLinkProgram(p);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: program did not link");
		glDeleteProgram(p);
		return 0;
	}
	return p;
}

/* A rect in SURFACE coordinates (landscape, y down) to clip space on the
 * target being drawn. On glass the panel is portrait and the picture turns
 * 90 degrees counter-clockwise, which on this panel ("Left Side Up") is the
 * right way up - checked by eye 2026-10-01 with a marker drawn top-left.
 * Landscape (x, y) lands on portrait (y, W - x). For a capture the target is
 * the surface itself and nothing turns. */
static void to_clip(float x, float y, bool turned, float *out)
{
	if (turned) {
		float px = y, py = (float)g_surface_w - x;
		out[0] = px / (float)g_panel_w * 2.0f - 1.0f;
		out[1] = 1.0f - py / (float)g_panel_h * 2.0f;
	} else {
		out[0] = x / (float)g_surface_w * 2.0f - 1.0f;
		out[1] = 1.0f - y / (float)g_surface_h * 2.0f;
	}
}

/* One textured or solid quad. `src` is in texels, matching the rect's corners:
 * top-left, top-right, bottom-left, bottom-right. */
static void draw_quad(float x, float y, float w, float h,
                      float sw, float sh, bool turned)
{
	float pos[8], src[8] = { 0, 0, sw, 0, 0, sh, sw, sh };

	to_clip(x,     y,     turned, &pos[0]);
	to_clip(x + w, y,     turned, &pos[2]);
	to_clip(x,     y + h, turned, &pos[4]);
	to_clip(x + w, y + h, turned, &pos[6]);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, src);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void solid(float x, float y, float w, float h,
                  float r, float g, float b, float a, bool turned)
{
	glUseProgram(g_prog_solid);
	glUniform4f(glGetUniformLocation(g_prog_solid, "u_color"), r, g, b, a);
	draw_quad(x, y, w, h, 0, 0, turned);
}

/* Upload a mailbox frame into the frame texture. RGB565 goes up as is;
 * XRGB8888 goes up as bytes and the texture's swizzle puts B and R back and
 * pins alpha, so no shader needs to know which format it is drawing. */
static void upload_frame(const mailbox_frame *f)
{
	size_t bpp = (f->fmt == DIATOM_PIX_RGB565) ? 2 : 4;
	bool realloc_tex = f->w != g_tex_w || f->h != g_tex_h || f->fmt != g_tex_fmt;

	glBindTexture(GL_TEXTURE_2D, g_frame_tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(f->pitch / bpp));
	if (f->fmt == DIATOM_PIX_RGB565) {
		if (realloc_tex)
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, f->w, f->h, 0,
			             GL_RGB, GL_UNSIGNED_SHORT_5_6_5, f->pixels);
		else
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->w, f->h,
			                GL_RGB, GL_UNSIGNED_SHORT_5_6_5, f->pixels);
	} else {
		if (realloc_tex) {
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, f->w, f->h, 0,
			             GL_RGBA, GL_UNSIGNED_BYTE, f->pixels);
		} else {
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->w, f->h,
			                GL_RGBA, GL_UNSIGNED_BYTE, f->pixels);
		}
	}
	if (realloc_tex) {
		bool xrgb = f->fmt == DIATOM_PIX_XRGB8888;
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, xrgb ? GL_BLUE : GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, xrgb ? GL_RED : GL_BLUE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
		g_tex_w = f->w;
		g_tex_h = f->h;
		g_tex_fmt = f->fmt;
	}
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

/* The level bar, the Brick's design so it reads the same on both devices and
 * on the shelf: a scrim across the top of the surface with a 6 px bar in it,
 * in the launcher's two colors. Blended, so "halve what is there" is black at
 * half alpha. */
static void draw_level_bar(int kind, int level, int max, bool turned)
{
	const float pad = 3, bar = 6, W = (float)g_surface_w;
	float fill = (level < 0 || max <= 0) ? 0 : W * (float)level / (float)max;

	solid(0, 0, W, pad, 0, 0, 0, 0.5f, turned);
	solid(0, pad + bar, W, pad, 0, 0, 0, 0.5f, turned);
	if (fill > 0) {
		if (kind) solid(0, pad, fill, bar, 255 / 255.f, 206 / 255.f, 128 / 255.f, 1, turned);
		else      solid(0, pad, fill, bar,  61 / 255.f, 214 / 255.f, 255 / 255.f, 1, turned);
	}
	if (fill < W)
		solid(fill, pad, W - fill, bar, 60 / 255.f, 62 / 255.f, 72 / 255.f, 1, turned);
}

/* The low-battery disc: the launcher's, in its place and color, as horizontal
 * spans so it matches TortOS's draw_low_battery_dot to the pixel: radius 9,
 * centered 34 px from the top and right edges of the surface. */
static void draw_low_battery(bool turned)
{
	const int r = 9, cx = g_surface_w - 34, cy = 34;
	int dy;

	for (dy = -r; dy <= r; dy++) {
		const int v = r * r - dy * dy;
		int dx = 0;

		/* sqrt(v) rounded, as the launcher's span is: the largest dx with
		 * (2dx - 1)^2 <= 4v. */
		while ((2 * (dx + 1) - 1) * (2 * (dx + 1) - 1) <= 4 * v) dx++;
		solid((float)(cx - dx), (float)(cy + dy), (float)(2 * dx + 1), 1,
		      224 / 255.f, 72 / 255.f, 72 / 255.f, 1, turned);
	}
}

/* The panel's color matrix, from plastron's /etc/panel-color: nine numbers,
 * row by row, lines starting with # skipped. Beside the Brick Hammer the
 * Pixel's panel shows greens yellow - its green has no blue in it where the
 * Brick's has some - and a curve per channel (the splash's gamma table) can't
 * add blue to a pixel that has none; a matrix can. Tuned by eye 2026-10-07:
 * blue gains a tenth of green, in linear light. Read once, at start; no file,
 * no matrix, and the shaders skip the math. Measured that day with the GPU's
 * work in the timing: 8.69 ms a frame with it, 8.86 without, the same within
 * the noise, as the turn to the panel is already a pass of its own. */
#define MATRIX_PATH "/etc/panel-color"
static float g_matrix[9];
static bool  g_matrix_on;

static void matrix_load(void)
{
	FILE *f = fopen(MATRIX_PATH, "r");
	char line[256];
	float m[9];
	int n = 0;

	if (!f) return;
	while (n < 9 && fgets(line, sizeof line, f)) {
		char *p = line, *end;

		if (line[0] == '#') continue;
		while (n < 9) {
			float v = strtof(p, &end);
			if (end == p) break;
			m[n++] = v;
			p = end;
		}
	}
	fclose(f);
	if (n != 9) {
		port_logf(DIATOM_LOG_WARN, "rgdsplus: %s has %d numbers, not 9; no matrix", MATRIX_PATH, n);
		return;
	}
	memcpy(g_matrix, m, sizeof g_matrix);
	g_matrix_on = true;
	port_logf(DIATOM_LOG_INFO, "rgdsplus: color matrix from %s", MATRIX_PATH);
}

/* Flames along the bottom while the TV plays a commercial (Contrapasso, Eric,
 * 2026-12-07: "a low strip", not a third: the player, who's nearly always in
 * the bottom third, stays in view). The boot fire's steps and colors
 * (contrapasso-splash), FLAME_W x FLAME_H cells of 2x2 pixels, cooled so the
 * tips reach about 12% of the panel; started cold on each SETFLAMES, so they
 * catch from the bottom up. Stepped once a present, on the present thread. */
#define FLAME_W       512
#define FLAME_H       112	/* room over the tips: at 64 they hit the top
				 * and were cut flat (Eric, 2026-12-07) */
#define FLAME_COOLING 1300	/* tips about 60000 / this cells up: 46, 92 px */
#if FLAME_H % 28
#error "FLAME_H must be a whole number of the noise's 28-row bands"
#endif
#define FLAME_FADE    40	/* the top rows cooled more and more, as the boot
				 * fire's are, so no tip reaches the edge */
#define FLAME_FADE_COOLING 3000
#define FLAME_LIT     22	/* the ramp's first color that isn't black */

static volatile bool g_flames_on;
static bool          g_flames_lit;	/* the present thread's: started */
static uint16_t      g_flame_heat[FLAME_H][FLAME_W + 2];
static uint16_t      g_flame_cool[FLAME_H * FLAME_W];
static uint32_t      g_flame_rgba[FLAME_W * FLAME_H];
static uint32_t      g_flame_color[256];
static unsigned      g_flame_tick;

void diatom_port_flames(bool on)
{
	g_flames_on = on;
}

static uint32_t flame_xorshift(uint32_t s)
{
	s ^= s << 13;
	s ^= s >> 17;
	s ^= s << 5;
	return s;
}

static void flames_start(void)
{
	static const struct { int heat; uint32_t rgb; } ramp[] = {
		{ 0, 0x000000 }, { 22, 0xa81000 }, { 60, 0xf83800 }, { 100, 0xfca044 },
		{ 140, 0xf8b800 }, { 185, 0xf8d878 }, { 220, 0xfce0a8 }, { 245, 0xfcfcfc },
	};
	/* The noise wraps top to bottom, as it scrolls up through the fire a row
	 * a step: its last band blends into its first, or the seam shows as a
	 * line rising through the flames (Eric, 2026-12-07). FLAME_H is a whole
	 * number of bands for it. */
	enum { GX = 6, GY = 28, COLS = FLAME_W / GX + 2, ROWS = FLAME_H / GY };
	int coarse[ROWS][COLS];
	uint32_t state = 0x2545F491;
	uint64_t total = 0;
	int x, y, v;
	size_t i;

	for (v = 0; v < 256; v++)
		for (i = 0; i < sizeof ramp / sizeof ramp[0]; i++)
			if (v >= ramp[i].heat) {
				uint32_t c = ramp[i].rgb;

				/* RGBA bytes; black is clear */
				g_flame_color[v] = v < FLAME_LIT ? 0 :
					0xff000000u | (c & 0xff) << 16 | (c & 0xff00) | c >> 16;
			}
	for (y = 0; y < ROWS; y++)
		for (x = 0; x < COLS; x++)
			coarse[y][x] = (int)((state = flame_xorshift(state)) & 255);
	for (y = 0; y < FLAME_H; y++)
		for (x = 0; x < FLAME_W; x++) {
			int cy = y / GY, fy = y % GY, cx = x / GX, fx = x % GX, ny = (cy + 1) % ROWS;
			int top = coarse[cy][cx] * (GX - fx) + coarse[cy][cx + 1] * fx;
			int bottom = coarse[ny][cx] * (GX - fx) + coarse[ny][cx + 1] * fx;

			v = (top * (GY - fy) + bottom * fy) / (GX * GY);
			v = v * v * v >> 16;
			g_flame_cool[y * FLAME_W + x] = (uint16_t)v;
			total += (uint64_t)v;
		}
	for (i = 0; i < FLAME_W * FLAME_H; i++) {
		uint64_t c = total ? (uint64_t)g_flame_cool[i] * FLAME_COOLING * FLAME_W * FLAME_H / total : 0;

		g_flame_cool[i] = (uint16_t)(c > 65535 ? 65535 : c);
	}
	memset(g_flame_heat, 0, sizeof g_flame_heat);
	for (x = 0; x < FLAME_W + 2; x++)
		g_flame_heat[FLAME_H - 1][x] = 0xffff;
	g_flame_tick = 0;
}

static void flames_step(void)
{
	unsigned tick = g_flame_tick++;
	int x, y;

	for (y = 0; y < FLAME_H - 1; y++) {
		const uint16_t *below = g_flame_heat[y + 1];
		const uint16_t *below2 = g_flame_heat[y + 2 < FLAME_H ? y + 2 : FLAME_H - 1];
		const uint16_t *cool = g_flame_cool + ((y + tick) % FLAME_H) * FLAME_W;
		uint16_t *row = g_flame_heat[y];

		int extra = y < FLAME_FADE ? (FLAME_FADE - y) * FLAME_FADE_COOLING / FLAME_FADE : 0;

		for (x = 1; x <= FLAME_W; x++) {
			int v = ((below[x - 1] + below[x] + below[x + 1] + below2[x]) >> 2) - cool[x - 1] - extra;

			row[x] = (uint16_t)(v > 0 ? v : 0);
		}
		row[0] = row[1];
		row[FLAME_W + 1] = row[FLAME_W];
	}
	for (y = 0; y < FLAME_H; y++)
		for (x = 0; x < FLAME_W; x++)
			g_flame_rgba[y * FLAME_W + x] = g_flame_color[g_flame_heat[y][x + 1] >> 8];
}

static void draw_flames(bool turned)
{
	const float h = (float)FLAME_H * 2;

	if (!g_flames_on) {
		g_flames_lit = false;
		return;
	}
	if (!g_flames_lit) {
		flames_start();
		g_flames_lit = true;
	}
	flames_step();
	glBindTexture(GL_TEXTURE_2D, g_flame_tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FLAME_W, FLAME_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_flame_rgba);
	glUseProgram(g_prog_plain);
	glUniform1i(glGetUniformLocation(g_prog_plain, "u_tex"), 0);
	glUniform2f(glGetUniformLocation(g_prog_plain, "u_size"), (float)FLAME_W, (float)FLAME_H);
	glUniformMatrix3fv(glGetUniformLocation(g_prog_plain, "u_matrix"), 1, GL_TRUE, g_matrix);
	glUniform1i(glGetUniformLocation(g_prog_plain, "u_panel"), g_matrix_on);
	draw_quad(0, (float)g_surface_h - h, (float)g_surface_w, h, (float)FLAME_W, (float)FLAME_H, turned);
}

/* Draw one frame and whatever is over it, onto the current target. */
static void draw_scene(const mailbox_frame *f, bool overlay_live, bool osd_live,
                       int osd_kind, int osd_level, int osd_max, bool lowbat,
                       bool turned)
{
	GLuint prog = f->filter == DIATOM_FILTER_SHARP ? g_prog_sharp : g_prog_plain;
	GLint  filter = f->filter == DIATOM_FILTER_SHARP ? GL_LINEAR : GL_NEAREST;

	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);

	glBindTexture(GL_TEXTURE_2D, g_frame_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
	glUseProgram(prog);
	glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
	glUniform2f(glGetUniformLocation(prog, "u_size"), (float)f->w, (float)f->h);
	glUniformMatrix3fv(glGetUniformLocation(prog, "u_matrix"), 1, GL_TRUE, g_matrix);
	glUniform1i(glGetUniformLocation(prog, "u_panel"), g_matrix_on);
	if (prog == g_prog_sharp)
		glUniform2f(glGetUniformLocation(prog, "u_scale"),
		            (float)f->dst.w / (float)f->w, (float)f->dst.h / (float)f->h);
	/* dst may reach past the surface (fill, overscale): GL clips it. */
	draw_quad((float)f->dst.x, (float)f->dst.y, (float)f->dst.w, (float)f->dst.h,
	          (float)f->w, (float)f->h, turned);

	/* Alpha in the target stays 1 whatever is blended over it: the scanout
	 * format carries alpha, and this display controller is not trusted to
	 * ignore it (the Brick's composited per pixel - see brick.c, g_opaque). */
	glEnable(GL_BLEND);
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
	if (overlay_live) {
		float x0 = (float)((g_surface_w - g_ov_w) / 2);
		float y0 = (float)(g_surface_h - g_ov_h - g_surface_h / 24);

		glBindTexture(GL_TEXTURE_2D, g_overlay_tex);
		glUseProgram(g_prog_plain);
		glUniform1i(glGetUniformLocation(g_prog_plain, "u_tex"), 0);
		glUniform2f(glGetUniformLocation(g_prog_plain, "u_size"),
		            (float)g_ov_w, (float)g_ov_h);
		glUniformMatrix3fv(glGetUniformLocation(g_prog_plain, "u_matrix"), 1, GL_TRUE,
		                   g_matrix);
		glUniform1i(glGetUniformLocation(g_prog_plain, "u_panel"), g_matrix_on);
		draw_quad(x0, y0, (float)g_ov_w, (float)g_ov_h,
		          (float)g_ov_w, (float)g_ov_h, turned);
	}
	draw_flames(turned);
	if (osd_live)
		draw_level_bar(osd_kind, osd_level, osd_max, turned);
	if (lowbat)
		draw_low_battery(turned);
	glDisable(GL_BLEND);
}

/* ==================== KMS =================================================== */

static void bo_destroyed(struct gbm_bo *bo, void *data)
{
	uint32_t fb = (uint32_t)(uintptr_t)data;

	if (fb) drmModeRmFB(gbm_device_get_fd(gbm_bo_get_device(bo)), fb);
}

/* The framebuffer for a GBM buffer, made once and kept with it. ARGB8888,
 * because a page flip cannot change format and the launcher's SDL scans out
 * ARGB8888 (measured as EINVAL otherwise). */
static uint32_t bo_fb(struct gbm_bo *bo)
{
	uint32_t fb = (uint32_t)(uintptr_t)gbm_bo_get_user_data(bo);
	uint32_t handles[4] = { gbm_bo_get_handle(bo).u32 };
	uint32_t pitches[4] = { gbm_bo_get_stride(bo) };
	uint32_t offsets[4] = { 0 };

	if (fb) return fb;
	if (drmModeAddFB2(g_drm_fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo),
	                  DRM_FORMAT_ARGB8888, handles, pitches, offsets, &fb, 0)) {
		port_logf(DIATOM_LOG_ERROR, "rgdsplus: AddFB2: %s", strerror(errno));
		return 0;
	}
	gbm_bo_set_user_data(bo, (void *)(uintptr_t)fb, bo_destroyed);
	return fb;
}

/* Take the display, if it is not ours already, and find out whether anything
 * is scanning out. With the launcher or the boot splash in front, the CRTC is
 * lit and a flip is all it takes; standalone, nothing is, and the first frame
 * sets the mode. */
static bool take_display(void)
{
	drmModeCrtc *crtc;

	if (g_have_master) return true;
	if (!g_lessee && drmSetMaster(g_drm_fd) != 0) {
		port_logf(DIATOM_LOG_ERROR, "rgdsplus: cannot take the display: %s",
		          strerror(errno));
		return false;
	}
	g_have_master = true;
	crtc = drmModeGetCrtc(g_drm_fd, g_crtc_id);
	g_crtc_lit = crtc && crtc->mode_valid && crtc->buffer_id;
	drmModeFreeCrtc(crtc);
	return true;
}

static void give_display(void)
{
	if (!g_have_master) return;
	if (g_lessee) return;   /* the lease is the panel, whoever presents */
	if (drmDropMaster(g_drm_fd) != 0)
		port_logf(DIATOM_LOG_WARN, "rgdsplus: drop master: %s", strerror(errno));
	g_have_master = false;
}

static void flip_done(int fd, unsigned seq, unsigned sec, unsigned usec, void *data)
{
	*(bool *)data = true;
}

static void wait_vblank(void)
{
	drmVBlank vbl;

	memset(&vbl, 0, sizeof vbl);
	vbl.request.type = DRM_VBLANK_RELATIVE;
	if (g_crtc_pipe == 1)
		vbl.request.type |= DRM_VBLANK_SECONDARY;
	else if (g_crtc_pipe > 1)
		vbl.request.type |= (g_crtc_pipe << DRM_VBLANK_HIGH_CRTC_SHIFT) &
		                    DRM_VBLANK_HIGH_CRTC_MASK;
	vbl.request.sequence = 1;
	drmWaitVBlank(g_drm_fd, &vbl);
}

/* Put what was just swapped on glass, and wait until it is. */
static void show_frame(void)
{
	struct gbm_bo *bo = gbm_surface_lock_front_buffer(g_gbm_surface);
	uint32_t fb;
	bool done = false;
	int tries = 0, ret, flip_err;

	if (!bo) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no front buffer after swap");
		return;
	}
	if (!(fb = bo_fb(bo)) || !take_display()) {
		gbm_surface_release_buffer(g_gbm_surface, bo);
		return;
	}

	if (!g_crtc_lit) {
		/* Standalone: nothing was lit, so this frame sets the mode. */
		if (drmModeSetCrtc(g_drm_fd, g_crtc_id, fb, 0, 0, &g_connector_id, 1,
		                   &g_mode) != 0) {
			port_logf(DIATOM_LOG_ERROR, "rgdsplus: set mode: %s", strerror(errno));
			gbm_surface_release_buffer(g_gbm_surface, bo);
			return;
		}
		g_crtc_lit = true;
		done = true;
	} else {
		/* The previous owner's last frame may still be queued, and the
		 * flip comes back busy until it lands: measured every time, one
		 * refresh. Wait a refresh and retry, a few times at most. */
		while ((ret = drmModePageFlip(g_drm_fd, g_crtc_id, fb,
		                              DRM_MODE_PAGE_FLIP_EVENT, &done)) != 0 &&
		       errno == EBUSY && tries++ < 5)
			wait_vblank();
		/* What is lit is in another format, and a flip cannot change it:
		 * the boot splash's frame is XRGB8888, and a game resumed at boot
		 * comes before the launcher has put up anything of its own. Every
		 * flip came back EINVAL until the launcher drew its resume menu,
		 * 8 to 11 frames, seen 2026-10-27 on the Pixel 2 and in a player's
		 * logs. A mode-set can change it, as the standalone path's does,
		 * and after it the frames flip as usual. */
		flip_err = errno;
		if (ret != 0 && flip_err == EINVAL &&
		    drmModeSetCrtc(g_drm_fd, g_crtc_id, fb, 0, 0, &g_connector_id, 1,
		                   &g_mode) == 0) {
			port_logf(DIATOM_LOG_INFO, "rgdsplus: what was lit would not take "
			          "a flip; set the mode with this frame instead");
			ret = 0;
			done = true;
		}
		if (ret != 0) {
			port_logf(DIATOM_LOG_WARN, "rgdsplus: page flip: %s", strerror(flip_err));
			gbm_surface_release_buffer(g_gbm_surface, bo);
			return;
		}
	}

	while (!done) {
		struct pollfd p = { .fd = g_drm_fd, .events = POLLIN };
		drmEventContext ev = { .version = 2, .page_flip_handler = flip_done };

		/* Bounded, so a flip that never completes costs a frame and a log
		 * line rather than the thread. */
		if (poll(&p, 1, 100) <= 0) {
			diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: flip did not complete");
			break;
		}
		drmHandleEvent(g_drm_fd, &ev);
	}

	if (g_shown_bo) gbm_surface_release_buffer(g_gbm_surface, g_shown_bo);
	g_shown_bo = bo;
}

/* ==================== the presenting thread ================================= */

static bool gl_start(void)
{
	static const EGLint config_attribs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
		EGL_NONE
	};
	static const EGLint context_attribs[] = {
		EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE
	};
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLConfig configs[64], config = NULL;
	EGLint n = 0, i;

	g_egl_display = get_platform_display
		? get_platform_display(EGL_PLATFORM_GBM_KHR, g_gbm, NULL)
		: eglGetDisplay((EGLNativeDisplayType)g_gbm);
	if (g_egl_display == EGL_NO_DISPLAY || !eglInitialize(g_egl_display, NULL, NULL)) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no EGL display");
		return false;
	}
	eglBindAPI(EGL_OPENGL_ES_API);

	/* The config whose native format is the scanout format exactly. */
	eglChooseConfig(g_egl_display, config_attribs, configs, 64, &n);
	for (i = 0; i < n; i++) {
		EGLint visual = 0;
		eglGetConfigAttrib(g_egl_display, configs[i], EGL_NATIVE_VISUAL_ID, &visual);
		if (visual == GBM_FORMAT_ARGB8888) { config = configs[i]; break; }
	}
	if (!config) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no ARGB8888 EGL config");
		return false;
	}

	g_gbm_surface = gbm_surface_create(g_gbm, (uint32_t)g_panel_w, (uint32_t)g_panel_h,
	                                   GBM_FORMAT_ARGB8888,
	                                   GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (!g_gbm_surface) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no GBM surface");
		return false;
	}
	g_egl_context = eglCreateContext(g_egl_display, config, EGL_NO_CONTEXT, context_attribs);
	g_egl_surface = eglCreateWindowSurface(g_egl_display, config,
	                                       (EGLNativeWindowType)g_gbm_surface, NULL);
	if (g_egl_context == EGL_NO_CONTEXT || g_egl_surface == EGL_NO_SURFACE ||
	    !eglMakeCurrent(g_egl_display, g_egl_surface, g_egl_surface, g_egl_context)) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no GLES 3 context");
		return false;
	}

	g_prog_plain = link_program(PLAIN_SHADER);
	g_prog_sharp = link_program(SHARP_SHADER);
	g_prog_solid = link_program(SOLID_SHADER);
	if (!g_prog_plain || !g_prog_sharp || !g_prog_solid) return false;
	matrix_load();

	glGenTextures(1, &g_frame_tex);
	glGenTextures(1, &g_overlay_tex);
	glGenTextures(1, &g_flame_tex);
	glBindTexture(GL_TEXTURE_2D, g_flame_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glBindTexture(GL_TEXTURE_2D, g_frame_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	/* The overlay is BGRA straight alpha, uploaded as bytes: swizzled back. */
	glBindTexture(GL_TEXTURE_2D, g_overlay_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
	glViewport(0, 0, g_panel_w, g_panel_h);
	return true;
}

static void gl_stop(void)
{
	if (g_egl_display == EGL_NO_DISPLAY) return;
	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (g_egl_surface != EGL_NO_SURFACE) eglDestroySurface(g_egl_display, g_egl_surface);
	if (g_egl_context != EGL_NO_CONTEXT) eglDestroyContext(g_egl_display, g_egl_context);
	eglTerminate(g_egl_display);
	g_egl_display = EGL_NO_DISPLAY;
}

/* A capture: the front frame drawn again, unturned, into an offscreen target
 * the size of the surface, and read back. What the host asked for is the
 * picture as the player sees it, which is landscape. */
static bool capture_front(int front, const char *path)
{
	GLuint fbo, rb;
	uint8_t *rgba, *flipped;
	size_t row = (size_t)g_surface_w * 4;
	bool ok = false;
	int y;

	if (front < 0) return false;
	rgba = malloc(row * (size_t)g_surface_h);
	flipped = malloc(row * (size_t)g_surface_h);
	if (!rgba || !flipped) { free(rgba); free(flipped); return false; }

	glGenFramebuffers(1, &fbo);
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, g_surface_w, g_surface_h);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	glViewport(0, 0, g_surface_w, g_surface_h);

	upload_frame(&g_frames[front]);
	draw_scene(&g_frames[front], false, false, 0, 0, 0, false, false);
	glReadPixels(0, 0, g_surface_w, g_surface_h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, g_panel_w, g_panel_h);
	glDeleteRenderbuffers(1, &rb);
	glDeleteFramebuffers(1, &fbo);

	/* GL reads bottom row first, which is the order a BMP keeps its rows
	 * in. Plain 24-bit, as on the Brick: readers refuse 32-bit headers. */
	(void)y;
	{
		size_t out_row = ((size_t)g_surface_w * 3 + 3) & ~(size_t)3;
		uint32_t size = (uint32_t)(54 + out_row * (size_t)g_surface_h);
		uint8_t head[54] = { 'B', 'M' };
		FILE *f = fopen(path, "wb");

		head[2] = size & 0xff; head[3] = size >> 8 & 0xff;
		head[4] = size >> 16 & 0xff; head[5] = size >> 24;
		head[10] = 54; head[14] = 40;
		head[18] = g_surface_w & 0xff; head[19] = g_surface_w >> 8 & 0xff;
		head[22] = g_surface_h & 0xff; head[23] = g_surface_h >> 8 & 0xff;
		head[26] = 1; head[28] = 24;
		if (f) {
			int x, r;

			ok = fwrite(head, 1, sizeof head, f) == sizeof head;
			for (r = 0; ok && r < g_surface_h; r++) {
				const uint8_t *in = rgba + (size_t)r * row;

				for (x = 0; x < g_surface_w; x++) {
					flipped[x * 3]     = in[x * 4 + 2];
					flipped[x * 3 + 1] = in[x * 4 + 1];
					flipped[x * 3 + 2] = in[x * 4];
				}
				memset(flipped + (size_t)g_surface_w * 3, 0, out_row - (size_t)g_surface_w * 3);
				ok = fwrite(flipped, 1, out_row, f) == out_row;
			}
			ok = fclose(f) == 0 && ok;
		}
	}
	free(rgba);
	free(flipped);
	return ok;
}

static void *present_thread(void *arg)
{
	bool ok = gl_start();

	pthread_mutex_lock(&g_mx);
	g_thread_ready = ok ? 1 : -1;
	pthread_cond_broadcast(&g_idle);
	if (!ok) { pthread_mutex_unlock(&g_mx); gl_stop(); return arg; }

	while (!g_thread_stop) {
		int frame;
		bool ov_live, osd_live, lowbat;
		int osd_kind, osd_level, osd_max;
		uint64_t now, t0 = 0;

		if (g_pending < 0 && !g_want_blank && !g_capture_path) {
			pthread_cond_wait(&g_cv, &g_mx);
			continue;
		}

		if (g_capture_path) {
			const char *path = g_capture_path;
			int front = g_front;

			pthread_mutex_unlock(&g_mx);
			ok = capture_front(front, path);
			pthread_mutex_lock(&g_mx);
			g_capture_ok = ok;
			g_capture_path = NULL;
			pthread_cond_broadcast(&g_idle);
			continue;
		}

		if (g_want_blank) {
			g_want_blank = false;
			g_blanking = true;
			pthread_mutex_unlock(&g_mx);
			glClearColor(0, 0, 0, 1);
			glClear(GL_COLOR_BUFFER_BIT);
			eglSwapBuffers(g_egl_display, g_egl_surface);
			show_frame();
			pthread_mutex_lock(&g_mx);
			g_blanking = false;
			pthread_cond_broadcast(&g_idle);
			continue;
		}

		frame = g_pending;
		g_pending  = -1;
		g_inflight = frame;

		/* The overlay is read here, under the lock the host's next
		 * diatom_port_overlay takes, so the borrowed pointer is never read
		 * after the host has moved on. */
		now = diatom_port_now_us();
		ov_live = g_ov && now < g_ov_until;
		if (ov_live && g_ov_dirty) {
			glBindTexture(GL_TEXTURE_2D, g_overlay_tex);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_ov_w, g_ov_h, 0,
			             GL_RGBA, GL_UNSIGNED_BYTE, g_ov);
			g_ov_dirty = false;
		}
		osd_live  = now < g_osd_until;
		osd_kind  = g_osd_kind;
		osd_level = g_osd_level;
		osd_max   = g_osd_max;
		/* Blinking: the even seconds, the launcher's rhythm. */
		lowbat    = g_lowbat && (!g_lowbat_blink || (now / 1000000u) % 2 == 0);
		pthread_mutex_unlock(&g_mx);

		if (g_present_debug) t0 = diatom_port_now_us();
		upload_frame(&g_frames[frame]);
		draw_scene(&g_frames[frame], ov_live, osd_live, osd_kind, osd_level,
		           osd_max, lowbat, g_turned);
		eglSwapBuffers(g_egl_display, g_egl_surface);
		if (g_present_debug) {
			static int n;
			uint64_t t1 = diatom_port_now_us();
			if (++n >= 60) {
				n = 0;
				port_logf(DIATOM_LOG_DEBUG, "present: upload+draw+swap %llu us",
				          (unsigned long long)(t1 - t0));
			}
		}
		show_frame();

		pthread_mutex_lock(&g_mx);
		g_front    = frame;
		g_inflight = -1;
		pthread_cond_broadcast(&g_idle);
	}
	pthread_mutex_unlock(&g_mx);
	gl_stop();
	return arg;
}

/* Until nothing is pending, nothing is being drawn and no request is open.
 * The thread keeps running: callers want quiescence, not teardown. */
static void drain(void)
{
	pthread_mutex_lock(&g_mx);
	while (g_thread_running &&
	       (g_pending >= 0 || g_inflight >= 0 || g_want_blank || g_blanking ||
	        g_capture_path))
		pthread_cond_wait(&g_idle, &g_mx);
	pthread_mutex_unlock(&g_mx);
}

/* ==================== the port interface ==================================== */

static void present_frame(const void *src, int w, int h, size_t pitch,
                          diatom_pixfmt fmt, diatom_rect dst, diatom_filter filter);

void diatom_port_present(const void *src, int w, int h, size_t pitch,
                         diatom_pixfmt fmt, diatom_rect dst, diatom_filter filter)
{
	/* Frames again: the sound card back to the game (see g_audio_release) */
	__atomic_store_n(&g_audio_release, false, __ATOMIC_RELEASE);
	present_frame(src, w, h, pitch, fmt, dst, filter);
}

/* Paused: the card stays the launcher's, which is playing on it */
void diatom_port_present_paused(const void *src, int w, int h, size_t pitch,
                                diatom_pixfmt fmt, diatom_rect dst, diatom_filter filter)
{
	present_frame(src, w, h, pitch, fmt, dst, filter);
}

static void present_frame(const void *src, int w, int h, size_t pitch,
                          diatom_pixfmt fmt, diatom_rect dst, diatom_filter filter)
{
	mailbox_frame *f;
	size_t need;
	int i;

	/* Dupe frame: the panel already shows it. */
	if (!src || w <= 0 || h <= 0 || !g_thread_running) return;

	pthread_mutex_lock(&g_mx);
	for (i = 0; i < MAILBOX_FRAMES; i++)
		if (i != g_front && i != g_inflight && i != g_pending) break;
	if (i == MAILBOX_FRAMES) {
		i = g_pending;
		g_pending = -1;
	}
	pthread_mutex_unlock(&g_mx);

	f = &g_frames[i];
	need = pitch * (size_t)h;
	if (need > f->cap) {
		/* Grows only, and only when a core's geometry outgrows every frame so
		 * far: a few times per game at most, never per frame. */
		uint8_t *p = realloc(f->pixels, need);
		if (!p) {
			diatom_port_log(DIATOM_LOG_WARN, "present: no memory for the frame; dropped");
			return;
		}
		f->pixels = p;
		f->cap = need;
	}
	/* What the port was handed, once per change, as brick.c logs it. Against
	 * the last frame logged, not the slot's old contents: the slots rotate. */
	{
		static int lw = -1, lh = -1;
		static size_t lpitch;
		static diatom_rect ldst;
		static diatom_filter lfilter;

		if (w != lw || h != lh || pitch != lpitch || filter != lfilter ||
		    memcmp(&dst, &ldst, sizeof dst) != 0) {
			lw = w; lh = h; lpitch = pitch; ldst = dst; lfilter = filter;
			port_logf(DIATOM_LOG_INFO,
			          "present: src %dx%d pitch %zu fmt %d -> dst %dx%d at %d,%d "
			          "(surface %dx%d) %s",
			          w, h, pitch, (int)fmt, dst.w, dst.h, dst.x, dst.y,
			          g_surface_w, g_surface_h,
			          filter == DIATOM_FILTER_SHARP ? "sharp" : "nearest");
		}
	}
	memcpy(f->pixels, src, need);
	f->w = w;
	f->h = h;
	f->pitch = pitch;
	f->fmt = fmt;
	f->dst = dst;
	f->filter = filter;

	pthread_mutex_lock(&g_mx);
	g_presented = true;
	g_pending = i;
	pthread_cond_signal(&g_cv);
	pthread_mutex_unlock(&g_mx);
}

void diatom_port_overlay(const uint8_t *bgra, int w, int h, unsigned ms)
{
	pthread_mutex_lock(&g_mx);
	if (!bgra || ms == 0 || w <= 0 || h <= 0) {
		g_ov = NULL;
		g_ov_until = 0;
	} else if (w > g_surface_w || h > g_surface_h) {
		/* Refused, not clipped: see diatom_port.h. */
		diatom_port_log(DIATOM_LOG_WARN, "overlay larger than the surface; ignored");
	} else {
		g_ov = bgra;
		g_ov_w = w;
		g_ov_h = h;
		g_ov_until = diatom_port_now_us() + (uint64_t)ms * 1000ull;
		g_ov_dirty = true;
	}
	pthread_mutex_unlock(&g_mx);
}

void diatom_port_present_stop(diatom_park park)
{
	bool was_presenting;

	/* Stopped: the sound card is the TV's until the next frame */
	__atomic_store_n(&g_audio_release, true, __ATOMIC_RELEASE);

	if (!g_thread_running) return;
	drain();

	pthread_mutex_lock(&g_mx);
	was_presenting = g_presented;
	g_presented = false;
	pthread_mutex_unlock(&g_mx);

	/* Nothing presented since the last stop: the launcher has the display,
	 * and parking would take it (the Brick learned this the hard way, see
	 * brick.c). */
	if (!was_presenting) return;

	if (park == DIATOM_PARK_BLANK) {
		pthread_mutex_lock(&g_mx);
		g_want_blank = true;
		pthread_cond_signal(&g_cv);
		pthread_mutex_unlock(&g_mx);
		drain();
	}
	/* KEEP leaves the last frame on glass, and the buffer behind it stays
	 * allocated: removing a framebuffer that is on glass blanks the panel.
	 * The launcher's first flip replaces it. */
	give_display();
}

/* ---------- audio: the kernel's ALSA interface, as burrow plays it ---------- */

static struct snd_mask *hw_mask(struct snd_pcm_hw_params *p, int which)
{
	return &p->masks[which - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *hw_interval(struct snd_pcm_hw_params *p, int which)
{
	return &p->intervals[which - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void hw_choose(struct snd_pcm_hw_params *p, int which, unsigned int bit)
{
	struct snd_mask *m = hw_mask(p, which);

	memset(m, 0, sizeof *m);
	m->bits[bit >> 5] = 1u << (bit & 31);
}

static void hw_range(struct snd_pcm_hw_params *p, int which, unsigned int lo, unsigned int hi)
{
	struct snd_interval *in = hw_interval(p, which);

	in->min = lo;
	in->max = hi;
	in->openmin = in->openmax = 0;
	in->integer = 1;
}

/* 48 kHz, 16-bit stereo, periods of 256 to 1024 frames, 2 to 4 of them: at
 * most 85 ms in the card, so the queue's rate control sees most of the delay. */
static bool pcm_configure(int fd, snd_pcm_uframes_t *period)
{
	struct snd_pcm_hw_params p;
	struct snd_pcm_sw_params sw;
	snd_pcm_uframes_t buffer;
	int i;

	memset(&p, 0, sizeof p);
	for (i = SNDRV_PCM_HW_PARAM_FIRST_MASK; i <= SNDRV_PCM_HW_PARAM_LAST_MASK; i++)
		memset(hw_mask(&p, i), 0xff, sizeof(struct snd_mask));
	for (i = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; i++) {
		hw_interval(&p, i)->min = 0;
		hw_interval(&p, i)->max = UINT_MAX;
	}
	p.rmask = ~0u;
	p.info = ~0u;
	hw_choose(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	hw_choose(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	hw_choose(&p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	hw_range(&p, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 16, 16);
	hw_range(&p, SNDRV_PCM_HW_PARAM_FRAME_BITS, 32, 32);
	hw_range(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2, 2);
	hw_range(&p, SNDRV_PCM_HW_PARAM_RATE, AUDIO_RATE, AUDIO_RATE);
	hw_range(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 256, 1024);
	hw_range(&p, SNDRV_PCM_HW_PARAM_PERIODS, 2, 4);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) return false;
	*period = hw_interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
	buffer  = hw_interval(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min;

	memset(&sw, 0, sizeof sw);
	sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
	sw.period_step = 1;
	sw.avail_min = *period;
	sw.start_threshold = buffer;
	sw.stop_threshold = buffer;
	sw.boundary = buffer;
	while (sw.boundary * 2 <= LONG_MAX - buffer) sw.boundary *= 2;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) return false;
	port_logf(DIATOM_LOG_INFO, "audio: periods of %lu frames, %lu to the card's buffer",
	          (unsigned long)*period, (unsigned long)buffer);
	return ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) == 0;
}

/* The card whose id or name has this in it, or -1 */
static int find_card(const char *wanted)
{
	int card;

	for (card = 0; card < 8; card++) {
		struct snd_ctl_card_info info;
		char path[32];
		int fd, found = -1;

		snprintf(path, sizeof path, "/dev/snd/controlC%d", card);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) continue;
		memset(&info, 0, sizeof info);
		if (ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info) == 0 &&
		    (strstr((char *)info.id, wanted) || strstr((char *)info.name, wanted)))
			found = card;
		close(fd);
		if (found >= 0) return found;
	}
	return -1;
}

/* A period's frames from the queue, zeros where it runs short or while
 * silent (muted, or the level at 0) */
static void audio_take(int16_t *out, size_t frames)
{
	size_t have, n, i;
	bool silent = g_muted || g_level == 0;

	pthread_mutex_lock(&g_audio_mx);
	have = (size_t)(g_ring_in - g_ring_out);
	n = have < frames ? have : frames;
	for (i = 0; i < n; i++) {
		size_t at = (size_t)((g_ring_out + i) % RING_FRAMES) * 2;

		out[i * 2]     = silent ? 0 : g_ring[at];
		out[i * 2 + 1] = silent ? 0 : g_ring[at + 1];
	}
	g_ring_out += n;
	pthread_mutex_unlock(&g_audio_mx);
	memset(out + n * 2, 0, (frames - n) * 2 * sizeof *out);
}

/* The writer: opens whichever output the jack says, writes a period at a time
 * (the write blocks, which paces it), and moves to the other card when the
 * plug goes in or out. */
static void *audio_thread(void *arg)
{
	int16_t *buf = malloc(1024 * 2 * sizeof *buf);
	int pcm = -1, output = -1;
	snd_pcm_uframes_t period = 0;

	(void)arg;
	if (!buf) return NULL;
	while (!__atomic_load_n(&g_audio_stop, __ATOMIC_ACQUIRE)) {
		int want = jack_present() && g_headphone_card >= 0 ? 1 : 0;

		if (__atomic_load_n(&g_audio_release, __ATOMIC_ACQUIRE)) {
			if (pcm >= 0) {
				ioctl(pcm, SNDRV_PCM_IOCTL_DROP);
				close(pcm);
				pcm = -1;
				output = -1;
				diatom_port_log(DIATOM_LOG_INFO, "audio: let go of the card while stopped");
			}
			/* and what was queued for it is gone with the frame it went with */
			pthread_mutex_lock(&g_audio_mx);
			g_ring_out = g_ring_in;
			pthread_mutex_unlock(&g_audio_mx);
			usleep(10000);
			continue;
		}

		if (pcm < 0 || want != output) {
			int card = want ? g_headphone_card : g_speaker_card;
			char path[32];

			if (pcm >= 0) { ioctl(pcm, SNDRV_PCM_IOCTL_DROP); close(pcm); pcm = -1; }
			output = want;
			snprintf(path, sizeof path, "/dev/snd/pcmC%dD0p", card);
			pcm = card >= 0 ? open(path, O_RDWR | O_CLOEXEC) : -1;
			if (pcm < 0 || !pcm_configure(pcm, &period)) {
				port_logf(DIATOM_LOG_WARN, "audio: can't play to %s: %s", path, strerror(errno));
				if (pcm >= 0) { close(pcm); pcm = -1; }
				usleep(200000);
				continue;
			}
			port_logf(DIATOM_LOG_INFO, "audio: playing to the %s",
			          output ? "headphones" : "speakers");
		}
		audio_take(buf, period);
		{
			int16_t *at = buf;
			snd_pcm_uframes_t left = period;

			while (left > 0) {
				struct snd_xferi x = { .buf = at, .frames = left };

				if (ioctl(pcm, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
					if (errno == EINTR || errno == EAGAIN) continue;
					if (errno == EPIPE && ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE) == 0) continue;
					if (errno == ESTRPIPE) {
						while (ioctl(pcm, SNDRV_PCM_IOCTL_RESUME) < 0 && errno == EAGAIN)
							usleep(10000);
						if (ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE) == 0) continue;
					}
					port_logf(DIATOM_LOG_WARN, "audio: write failed: %s", strerror(errno));
					close(pcm);
					pcm = -1;
					break;
				}
				at += x.result * 2;
				left -= x.result;
			}
		}
	}
	if (pcm >= 0) { ioctl(pcm, SNDRV_PCM_IOCTL_DROP); close(pcm); }
	free(buf);
	return NULL;
}

/* The host may name a sink; this device has only its own two, and the jack
 * picks between them. */
bool diatom_port_audio_set(const char *name, char *actual, size_t cap)
{
	if (name && *name)
		port_logf(DIATOM_LOG_WARN, "audio: no sink '%s' here; the speakers or headphones it is", name);
	diatom_port_audio_get(actual, cap);
	return !(name && *name);
}

/* Not at init: see diatom_port_audio_start in diatom_port.h. The volume is
 * applied first, every time, since the amps boot at their loudest. NOT fatal
 * when there's no card: silence costs far less than no emulator. */
bool diatom_port_audio_start(void)
{
	if (g_audio_running) return true;
	if (g_speaker_card < 0 && g_headphone_card < 0) {
		diatom_port_log(DIATOM_LOG_WARN, "audio: no sound card; continuing without sound");
		return false;
	}
	/* The level the speakers are at, if anyone's set them since power-on:
	 * Contrapasso's TV sets the one the player last chose before a game
	 * starts, so it carries over between games and boots (Eric,
	 * 2026-12-07). The amps boot at 0, which no level is, so 0 says nobody
	 * has: then the default. */
	if (g_level < 0) {
		long raw = 0;

		if ((ctl_io(g_speaker_ctl, "Left PCM Playback Volume", &raw, 0) == 0 ||
		     ctl_io(g_speaker_ctl, "PCM Playback Volume", &raw, 0) == 0) && raw > 0)
			g_level = gain_read();
		if (g_level < 0)
			g_level = GAIN_DEFAULT;
	}
	gain_apply();
	g_audio_stop = false;
	if (pthread_create(&g_audio_thread, NULL, audio_thread, NULL) != 0) {
		diatom_port_log(DIATOM_LOG_WARN, "audio: no writer thread; continuing without sound");
		return false;
	}
	g_audio_running = true;
	return true;
}

void diatom_port_audio_get(char *out, size_t cap)
{
	if (out && cap) out[0] = '\0';
}

size_t diatom_port_audio_write(const int16_t *frames, size_t n)
{
	size_t queued, room, i;

	if (!g_audio_running || !frames || !n) return 0;
	pthread_mutex_lock(&g_audio_mx);
	queued = (size_t)(g_ring_in - g_ring_out);
	room   = queued >= (size_t)AUDIO_BUFFER_FRAMES ? 0 : (size_t)AUDIO_BUFFER_FRAMES - queued;
	if (n > room) n = room;
	for (i = 0; i < n; i++) {
		size_t at = (size_t)((g_ring_in + i) % RING_FRAMES) * 2;

		g_ring[at]     = (int16_t)(frames[i * 2] * OUTPUT_HEADROOM);
		g_ring[at + 1] = (int16_t)(frames[i * 2 + 1] * OUTPUT_HEADROOM);
	}
	g_ring_in += n;
	pthread_mutex_unlock(&g_audio_mx);
	return n;
}

size_t diatom_port_audio_queued(void)
{
	size_t queued;

	if (!g_audio_running) return 0;
	pthread_mutex_lock(&g_audio_mx);
	queued = (size_t)(g_ring_in - g_ring_out);
	pthread_mutex_unlock(&g_audio_mx);
	return queued;
}

/* ---------- input ----------------------------------------------------------- */

/* The pad's keys as they are right now, for a start or after the kernel
 * dropped events (SYN_DROPPED): the held-at-entry rule needs to know about a
 * key that was already down. */
static void pad_resync(void)
{
	unsigned long keys[NLONGS(KEY_MAX)];
	size_t i;

	if (g_pad_fd < 0) return;
	memset(keys, 0, sizeof keys);
	if (ioctl(g_pad_fd, EVIOCGKEY(sizeof keys), keys) < 0) return;
	g_buttons = 0;
	for (i = 0; i < sizeof keymap / sizeof keymap[0]; i++)
		if (BIT_IS_SET(keys, keymap[i].code))
			g_buttons |= DIATOM_BIT(keymap[i].btn);
}

/* Normally found already, by jack_open's scan, which runs first. */
static void input_open(void)
{
	if (g_pad_fd < 0 || g_keys_fd < 0) input_scan();
	if (g_pad_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: no gamepad found; no game input");
	if (g_keys_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: no volume keys found");
	pad_resync();
}

/* The two volume keys, as level keys. What a key is, volume or brightness under
 * MENU, is settled when it goes down and kept while it is held, as TortOS keeps
 * it, so letting go of MENU mid-hold does not turn brightness into volume. A
 * press is latched until the host has read it, so a tap between two frames
 * counts; a key the events say is held is checked against the kernel, so a
 * release this port never saw cannot leave the host repeating. The stepping
 * and the repeat are the host's. */
/* And R2 and L2, brightness up and down, always (Contrapasso, Eric,
 * 2026-12-07: "handle brightness with L2 R2"): on the pad, not the volume
 * keys' device. */
static const int level_codes[4] = { KEY_VOLUMEUP, KEY_VOLUMEDOWN, BTN_TR2, BTN_TL2 };
static struct {
	bool down;           /* held, by the events */
	bool pressed;        /* went down since the host last asked */
	bool bright;         /* went down with MENU held */
} g_level_key[4];

void diatom_port_input_poll(void)
{
	struct input_event ev[32];
	ssize_t n;
	size_t i, k;

	while (g_pad_fd >= 0 && (n = read(g_pad_fd, ev, sizeof ev)) > 0) {
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) {
				pad_resync();
				continue;
			}
			if (ev[i].type != EV_KEY || ev[i].value == 2) continue;
			if (g_input_debug)
				port_logf(DIATOM_LOG_DEBUG, "key %d -> %d", ev[i].code, ev[i].value);
			if (ev[i].code == BTN_TR2 || ev[i].code == BTN_TL2) {
				int key = ev[i].code == BTN_TR2 ? 2 : 3;

				g_level_key[key].down = ev[i].value != 0;
				if (ev[i].value) {
					g_level_key[key].pressed = true;
					g_level_key[key].bright = true;
				}
				continue;
			}
			for (k = 0; k < sizeof keymap / sizeof keymap[0]; k++) {
				if (keymap[k].code != ev[i].code) continue;
				if (ev[i].value) g_buttons |=  DIATOM_BIT(keymap[k].btn);
				else             g_buttons &= ~DIATOM_BIT(keymap[k].btn);
			}
		}
	}

	/* The volume keys are level keys, never reported as buttons and never
	 * sent to a core. With MENU held they are brightness instead, the
	 * Pixel 2's only way to it; the host sees the level move and treats
	 * MENU's release as the end of a chord. */
	while (g_keys_fd >= 0 && (n = read(g_keys_fd, ev, sizeof ev)) > 0) {
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			int key;

			if (ev[i].type != EV_KEY || ev[i].value == 2) continue;
			if      (ev[i].code == KEY_VOLUMEUP)   key = 0;
			else if (ev[i].code == KEY_VOLUMEDOWN) key = 1;
			else continue;
			if (!ev[i].value) {
				g_level_key[key].down = false;
				continue;
			}
			if (g_input_debug)
				port_logf(DIATOM_LOG_DEBUG, "level key %d", ev[i].code);
			g_level_key[key].down    = true;
			g_level_key[key].pressed = true;
			g_level_key[key].bright  = (g_buttons & DIATOM_BIT(DIATOM_BTN_MENU)) != 0;
		}
	}
}

uint32_t diatom_port_input_state(void) { return g_buttons; }

void diatom_port_input_reset(void)
{
	struct input_event ev[32];

	while (g_pad_fd >= 0 && read(g_pad_fd, ev, sizeof ev) > 0) { }
	while (g_keys_fd >= 0 && read(g_keys_fd, ev, sizeof ev) > 0) { }
	memset(g_level_key, 0, sizeof g_level_key);
	pad_resync();
}

/* ---------- levels: the hardware under them --------------------------------- */

void diatom_port_level_invalidate(void)
{
	g_level = -1;
}

int diatom_port_level_positions(diatom_level_kind kind)
{
	/* Asked every frame, so the backlight is looked for once, not read each
	 * time. */
	static int have_backlight = -1;

	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		return g_speaker_ctl >= 0 ? GAIN_LEVELS + 1 : 0;
	case DIATOM_LEVEL_BRIGHTNESS:
		if (have_backlight < 0) have_backlight = backlight_read() >= 0;
		return have_backlight ? BRIGHT_LEVELS + 1 : 0;
	default:
		return 0;
	}
}

int diatom_port_level_read(diatom_level_kind kind)
{
	int raw;

	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		/* Kept as well as returned: the mute and the jack re-apply act on
		 * the level the hardware is at, read here the first frame after a
		 * handover, before any press writes one. */
		if ((g_level = gain_read()) < 0) return -1;
		return g_level;
	case DIATOM_LEVEL_BRIGHTNESS:
		/* Nearest rung, so a level the launcher left between two reads as the
		 * closer one. */
		if ((raw = backlight_read()) < 0) return -1;
		{
			/* (ladder_nearest takes byte rungs; these go to 1666) */
			int best = 0, i;

			for (i = 1; i <= BRIGHT_LEVELS; i++)
				if (abs(bright_ladder[i] - raw) < abs(bright_ladder[best] - raw)) best = i;
			return best;
		}
	default:
		return -1;
	}
}

void diatom_port_level_write(diatom_level_kind kind, int pos)
{
	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		g_level = clamp_level(pos);
		gain_apply();
		break;
	case DIATOM_LEVEL_BRIGHTNESS:
		if (pos < 0)             pos = 0;
		if (pos > BRIGHT_LEVELS) pos = BRIGHT_LEVELS;
		backlight_write(bright_ladder[pos]);
		break;
	default:
		break;
	}
}

uint32_t diatom_port_level_keys(void)
{
	static const uint32_t as_volume[2] = { DIATOM_LEVEL_KEY_VOLUME_UP, DIATOM_LEVEL_KEY_VOLUME_DOWN };
	static const uint32_t as_bright[2] = { DIATOM_LEVEL_KEY_BRIGHTNESS_UP, DIATOM_LEVEL_KEY_BRIGHTNESS_DOWN };
	unsigned long keys[2][NLONGS(KEY_MAX)];
	uint32_t out = 0;
	bool asked[2] = { false, false };
	int k;

	for (k = 0; k < 4; k++) {
		int dev = k < 2 ? 0 : 1, fd = k < 2 ? g_keys_fd : g_pad_fd;

		if (g_level_key[k].down) {
			if (!asked[dev]) {
				memset(keys[dev], 0, sizeof keys[dev]);
				if (fd < 0 || ioctl(fd, EVIOCGKEY(sizeof keys[dev]), keys[dev]) < 0)
					memset(keys[dev], 0, sizeof keys[dev]);
				asked[dev] = true;
			}
			if (!BIT_IS_SET(keys[dev], level_codes[k])) g_level_key[k].down = false;
		}
		if (g_level_key[k].down || g_level_key[k].pressed)
			out |= g_level_key[k].bright ? as_bright[k % 2] : as_volume[k % 2];
		g_level_key[k].pressed = false;
	}
	return out;
}

void diatom_port_level_shown(diatom_level_kind kind, int pos, int positions)
{
	osd_show(kind == DIATOM_LEVEL_BRIGHTNESS ? 1 : 0, pos, positions - 1);
}

void diatom_port_low_battery(bool on, bool blink)
{
	pthread_mutex_lock(&g_mx);
	g_lowbat = on;
	g_lowbat_blink = blink;
	pthread_mutex_unlock(&g_mx);
}

/* No hardware mute on this device, but the launcher may still hold one:
 * while it does, the writer sends zeros (audio_take). */
void diatom_port_mute_set(bool on)
{
	g_muted = on;
}

bool diatom_port_mute_get(void) { return g_muted; }

void diatom_port_fast_clock(bool on)
{
	static bool said;

	if (!diatom_cpufreq_hold_top(on, true) && !said) {
		said = true;
		diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: could not set the CPU's clock");
	}
}

/* ---------- lifecycle ------------------------------------------------------- */

/* The top panel's connector, the CRTC driving it and its mode. Two panels are
 * connected, DSI-1 the bottom and DSI-2 the top (found on the unit by burrow,
 * 2026-11-18); DIATOM_CONNECTOR, a connector id, puts the game elsewhere. */
static bool kms_find(void)
{
	drmModeRes *res = drmModeGetResources(g_drm_fd);
	drmModeConnector *conn = NULL;
	drmModeEncoder *enc = NULL;
	const char *named = getenv("DIATOM_CONNECTOR");
	uint32_t want = named ? (uint32_t)strtoul(named, NULL, 10) : 0;
	int i;

	if (!res) return false;
	for (i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *c = drmModeGetConnector(g_drm_fd, res->connectors[i]);
		bool top = want ? c && c->connector_id == want
		                : c && c->connector_type == DRM_MODE_CONNECTOR_DSI && c->connector_type_id == 2;

		if (c && top && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) conn = c;
		else drmModeFreeConnector(c);
	}
	if (!conn) { drmModeFreeResources(res); return false; }

	g_connector_id = conn->connector_id;
	g_mode = conn->modes[0];
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) { g_mode = conn->modes[i]; break; }

	enc = drmModeGetEncoder(g_drm_fd, conn->encoder_id ? conn->encoder_id : conn->encoders[0]);
	if (enc) {
		if (enc->crtc_id) {
			g_crtc_id = enc->crtc_id;
		} else {
			for (i = 0; i < res->count_crtcs; i++)
				if (enc->possible_crtcs & (1u << i)) { g_crtc_id = res->crtcs[i]; break; }
		}
	}
	for (i = 0; i < res->count_crtcs; i++)
		if (res->crtcs[i] == g_crtc_id) g_crtc_pipe = i;

	drmModeFreeEncoder(enc);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return g_crtc_id != 0;
}

bool diatom_port_init(diatom_port_caps *out)
{
	g_input_debug   = getenv("DIATOM_INPUT_DEBUG") != NULL;
	g_present_debug = getenv("DIATOM_PRESENT_DEBUG") != NULL;

	/* The TV hands the top panel over as a DRM lease (its connector, CRTC
	 * and primary plane), as a descriptor number in DIATOM_DRM_FD. A lessee
	 * is master of what it was leased from the start and sees nothing else,
	 * so there's no master to take or give back. Without one, the device as
	 * the Pixel 2 opens it. */
	if (getenv("DIATOM_DRM_FD")) {
		g_drm_fd = atoi(getenv("DIATOM_DRM_FD"));
		g_lessee = g_drm_fd > 2 && fcntl(g_drm_fd, F_GETFD) >= 0;
		if (!g_lessee) {
			diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: DIATOM_DRM_FD isn't an open descriptor");
			return false;
		}
		fcntl(g_drm_fd, F_SETFD, FD_CLOEXEC);
		diatom_port_log(DIATOM_LOG_INFO, "rgdsplus: on a lease of the top panel");
	} else {
		g_drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (g_drm_fd < 0) { perror("open /dev/dri/card0"); return false; }
		/* Opening the device while nobody holds master makes us master, and a
		 * resident Diatom must not hold the display while the launcher draws.
		 * Taken back at the first present. */
		drmDropMaster(g_drm_fd);
	}

	if (!kms_find()) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no connected panel");
		return false;
	}
	g_panel_w = g_mode.hdisplay;
	g_panel_h = g_mode.vdisplay;
	/* Portrait panel, landscape surface. */
	g_turned    = g_panel_h > g_panel_w;
	g_surface_w = g_turned ? g_panel_h : g_panel_w;
	g_surface_h = g_turned ? g_panel_w : g_panel_h;

	g_gbm = gbm_create_device(g_drm_fd);
	if (!g_gbm) { diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no GBM device"); return false; }

	if (pthread_create(&g_thread, NULL, present_thread, NULL) != 0) {
		diatom_port_log(DIATOM_LOG_ERROR, "rgdsplus: no presenting thread");
		return false;
	}
	pthread_mutex_lock(&g_mx);
	while (g_thread_ready == 0) pthread_cond_wait(&g_idle, &g_mx);
	pthread_mutex_unlock(&g_mx);
	if (g_thread_ready < 0) {
		pthread_join(g_thread, NULL);
		return false;
	}
	g_thread_running = true;

	{
		char path[32];

		g_speaker_card   = find_card("aw88166");
		g_headphone_card = find_card("rk817");
		snprintf(path, sizeof path, "/dev/snd/controlC%d", g_speaker_card);
		if (g_speaker_card >= 0) g_speaker_ctl = open(path, O_RDWR | O_CLOEXEC);
		snprintf(path, sizeof path, "/dev/snd/controlC%d", g_headphone_card);
		if (g_headphone_card >= 0) g_headphone_ctl = open(path, O_RDWR | O_CLOEXEC);
		/* The codec's output to its headphone pins; its SPK output isn't
		 * wired to anything here (burrow's bring-up) */
		if (g_headphone_ctl >= 0 && !ctl_choose(g_headphone_ctl, "Playback Mux", "HP"))
			diatom_port_log(DIATOM_LOG_WARN, "rgdsplus: couldn't set the codec's Playback Mux to HP");
	}
	jack_open();
	input_open();

	/* No audio here: it opens once the launcher has drawn, or at the first
	 * game; see diatom_port_audio_start. */

	port_logf(DIATOM_LOG_INFO,
	          "rgdsplus: panel %dx%d%s, surface %dx%d, crtc %u, audio %d Hz, pad %s, "
	          "speakers card %d, headphones card %d",
	          g_panel_w, g_panel_h, g_turned ? " (turned)" : "",
	          g_surface_w, g_surface_h, g_crtc_id, AUDIO_RATE,
	          g_pad_fd >= 0 ? "yes" : "none", g_speaker_card, g_headphone_card);

	out->surface_w           = g_surface_w;
	out->surface_h           = g_surface_h;
	out->audio_rate          = AUDIO_RATE;
	out->audio_buffer_frames = AUDIO_BUFFER_FRAMES;   /* open or not yet */
	out->present_blocks      = false;
	return true;
}

void diatom_port_shutdown(void)
{
	int i;

	if (g_thread_running) {
		drain();
		pthread_mutex_lock(&g_mx);
		g_thread_stop = true;
		pthread_cond_signal(&g_cv);
		pthread_mutex_unlock(&g_mx);
		pthread_join(g_thread, NULL);
		g_thread_running = false;
	}
	give_display();
	for (i = 0; i < MAILBOX_FRAMES; i++) free(g_frames[i].pixels);
	/* The level and the brightness are user settings and stay where they are,
	 * as on the Brick. */
	if (g_audio_running) {
		__atomic_store_n(&g_audio_stop, true, __ATOMIC_RELEASE);
		pthread_join(g_audio_thread, NULL);
		g_audio_running = false;
	}
	if (g_speaker_ctl >= 0)   { close(g_speaker_ctl); g_speaker_ctl = -1; }
	if (g_headphone_ctl >= 0) { close(g_headphone_ctl); g_headphone_ctl = -1; }
	if (g_pad_fd >= 0)   close(g_pad_fd);
	if (g_keys_fd >= 0)  close(g_keys_fd);
	if (g_jack_fd >= 0)  close(g_jack_fd);
	/* The GBM surface and device go with the process: the buffer on glass
	 * stays allocated until then. */
	if (g_drm_fd >= 0)   close(g_drm_fd);
}

bool diatom_port_should_quit(void) { return false; }

bool diatom_port_capture(const char *path)
{
	bool ok;

	if (!g_thread_running || !path) return false;
	drain();
	pthread_mutex_lock(&g_mx);
	g_capture_path = path;
	pthread_cond_signal(&g_cv);
	while (g_capture_path) pthread_cond_wait(&g_idle, &g_mx);
	ok = g_capture_ok;
	pthread_mutex_unlock(&g_mx);
	return ok;
}

uint64_t diatom_port_now_us(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000000ull + (uint64_t)now.tv_nsec / 1000u;
}

void diatom_port_log(diatom_log_level lvl, const char *msg)
{
	static const char *tag[] = { "debug", "info", "warn", "error" };
	fprintf(stderr, "[%s] %s\n", tag[lvl], msg);
}
