/*
 * contrapasso-tv: the bottom panel's TV, and the launcher for the game on
 * the top panel. Started by init at boot, it takes the display over from the
 * boot screen and is the channel guide: each version of Contra on the card
 * a channel showing its own title screen, and STATS. A channel chosen, it
 * leases the top panel to diatom, which runs the game: its connector, CRTC
 * and primary plane, as a descriptor diatom finds in DIATOM_DRM_FD. It talks
 * to diatom over diatom's launcher socket: RUN the game, set turbo and the
 * display, and WATCH the RAM for deaths, stages, bosses and the rest. Every
 * death, once the player has landed, pauses the game and plays a commercial
 * in the TV, flames along the bottom of the frozen game; a tap or Home is
 * the pause menu (saves, load, reset, quit); the power button saves the game
 * and burns both screens out.
 *
 * Commercials: H.264 and AAC in MP4, 640x480 (local/clips/make-tv.sh),
 * built into the image, decoded by libavcodec, the picture's YUV turned to
 * RGB on the GPU, the sound written to the card the headphone jack says. A
 * different one each time until every one has played, then a new shuffle.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <gbm.h>
#include <limits.h>
#include <linux/input.h>
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <sound/asound.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <zlib.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#define SOCKET_PATH "/tmp/contrapasso-diatom.sock"
#define DIATOM      "/usr/bin/diatom"
#define CORE        "/usr/lib/libretro/fceumm_libretro.so"
/* The data partition's (etc/init.d/data) */
#define SAVES       "/data/saves"
#define ART         "/usr/share/contrapasso/tv"

/* The tube's place on the set (res/geometry.json, from Contrarian) */
#define TUBE_X 191
#define TUBE_Y 93
#define TUBE_W 598
#define TUBE_H 448

/* How long after a death the game stops for the commercial: long enough to
 * see the player knocked back, fall and land (Eric, 2026-12-07: "a touch
 * later"). CONTRAPASSO_DEATH_DELAY, in seconds, tries others. */
#define DEATH_DELAY 1.2
#define RATE        48000

/* Contra's RAM (local/contra-ram/events.md): a player's state byte goes from
 * 1 (normal) to 2 (dead), counted only in play ($18 = 5) and not in the
 * title's demo ($1c = 0). Contra (USA) and Probotector share the addresses. */
#define IN_PLAY "0x18=5;0x1c=0"
static const char *const watches[] = {
	"death,0x90,1,2," IN_PLAY,
	"death,0x91,1,2," IN_PLAY,
	/* for the stats: these say their value as play starts, then each
	 * change (diatom/src/watch.c) */
	"stage,0x30,*,*," IN_PLAY,
	"lives,0x32,*,*," IN_PLAY,
	"continues,0x3a,*,*," IN_PLAY,
	"loop,0x31,*,*," IN_PLAY,
	"konami,0x24,*,*",
	/* and these when they happen */
	"boss,0x3b,0,*," IN_PLAY,
	"gameover,0x2c,*,10," IN_PLAY,
	"beaten,0x18,*,6",
};

static double now_seconds(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
	va_list ap;

	fputs("tv: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* The pad and the bottom panel's touch (found by find_inputs): declared with
 * the level keys, above */
static int touch_min[2], touch_max[2] = { 1023, 767 };
static void drain_inputs(void);
static bool power_pressed(void);

/* ---- The display: the bottom panel ours, the top one leased ---- */

static int card = -1;
static uint32_t bottom_conn, bottom_crtc, top_conn, top_crtc, top_plane;
static drmModeModeInfo bottom_mode;
static struct gbm_device *gbm;
static struct gbm_surface *gbm_surface;
static EGLDisplay egl_display;
static EGLSurface egl_window;
static struct gbm_bo *shown_bo;
static uint32_t shown_fb;
static bool flipping;
static GLuint last_frame_tex, last_frame_fbo;	/* the bottom panel's last frame */
static bool last_frame_held;			/* frozen: no more copies */

static void flip_done(int fd, unsigned int frame, unsigned int sec, unsigned int usec, void *data)
{
	(void)fd, (void)frame, (void)sec, (void)usec, (void)data;
	flipping = false;
}

static bool find_panels(void)
{
	drmModeRes *res = drmModeGetResources(card);
	drmModePlaneRes *planes = drmModeGetPlaneResources(card);
	int top_pipe = -1;

	if (!res || !planes) return false;
	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *c = drmModeGetConnector(card, res->connectors[i]);
		drmModeEncoder *e = c && c->encoder_id ? drmModeGetEncoder(card, c->encoder_id) : NULL;

		/* DSI-2 is the top panel, DSI-1 the bottom (burrow, 2026-11-18) */
		if (c && e && c->connector_type == DRM_MODE_CONNECTOR_DSI && c->connection == DRM_MODE_CONNECTED) {
			if (c->connector_type_id == 2) {
				top_conn = c->connector_id;
				top_crtc = e->crtc_id;
			} else {
				bottom_conn = c->connector_id;
				bottom_crtc = e->crtc_id;
				bottom_mode = c->modes[0];
				for (int m = 0; m < c->count_modes; m++)
					if (c->modes[m].type & DRM_MODE_TYPE_PREFERRED) bottom_mode = c->modes[m];
			}
		}
		drmModeFreeEncoder(e);
		drmModeFreeConnector(c);
	}
	for (int i = 0; i < res->count_crtcs; i++)
		if (res->crtcs[i] == top_crtc) top_pipe = i;
	/* The top CRTC's primary plane: each CRTC has its own (plane 41 for the
	 * top one, measured), the one scanning out on it */
	for (uint32_t i = 0; i < planes->count_planes && !top_plane; i++) {
		drmModePlane *p = drmModeGetPlane(card, planes->planes[i]);

		if (p && top_pipe >= 0 && p->crtc_id == top_crtc && (p->possible_crtcs & (1u << top_pipe)))
			top_plane = p->plane_id;
		drmModeFreePlane(p);
	}
	drmModeFreePlaneResources(planes);
	drmModeFreeResources(res);
	return top_conn && top_crtc && top_plane && bottom_conn && bottom_crtc;
}

/* An 8-bit RGBA PNG, not interlaced (the set's three are), as rows top
 * first: what glTexImage2D takes. zlib inflates it; the five row filters are
 * undone here. NULL for anything else. */
static unsigned char *load_png(const char *path, int *width, int *height)
{
	FILE *f = fopen(path, "rb");
	unsigned char head[8], *idat = NULL, *raw = NULL, *out = NULL;
	size_t idat_len = 0;
	uLongf raw_len;
	int w = 0, h = 0, ok = 0;

	if (!f || fread(head, 1, 8, f) != 8 || memcmp(head, "\x89PNG\r\n\x1a\n", 8)) goto done;
	for (;;) {
		unsigned char len_type[8], *data;
		uint32_t len;

		if (fread(len_type, 1, 8, f) != 8) goto done;
		len = (uint32_t)len_type[0] << 24 | len_type[1] << 16 | len_type[2] << 8 | len_type[3];
		if (len > (64u << 20) || !(data = malloc(len + 4))) goto done;
		if (fread(data, 1, len + 4, f) != len + 4) { free(data); goto done; }
		if (!memcmp(len_type + 4, "IHDR", 4)) {
			w = data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3];
			h = data[4] << 24 | data[5] << 16 | data[6] << 8 | data[7];
			if (data[8] != 8 || data[9] != 6 || data[12] != 0 || w <= 0 || h <= 0 || w > 4096 || h > 4096) {
				free(data);
				goto done;
			}
		} else if (!memcmp(len_type + 4, "IDAT", 4)) {
			unsigned char *grown = realloc(idat, idat_len + len);

			if (!grown) { free(data); goto done; }
			idat = grown;
			memcpy(idat + idat_len, data, len);
			idat_len += len;
		} else if (!memcmp(len_type + 4, "IEND", 4)) {
			free(data);
			break;
		}
		free(data);
	}
	raw_len = (uLongf)(w * 4 + 1) * (uLongf)h;
	if (!w || !(raw = malloc(raw_len)) || uncompress(raw, &raw_len, idat, (uLong)idat_len) != Z_OK ||
	    raw_len != (uLongf)(w * 4 + 1) * (uLongf)h || !(out = malloc((size_t)w * 4 * h)))
		goto done;
	for (int y = 0; y < h; y++) {
		const unsigned char *in = raw + (size_t)y * (w * 4 + 1) + 1;
		unsigned char *row = out + (size_t)y * w * 4, *up = y ? row - w * 4 : NULL;
		int filter = in[-1];

		for (int x = 0; x < w * 4; x++) {
			int a = x >= 4 ? row[x - 4] : 0, b = up ? up[x] : 0, c = x >= 4 && up ? up[x - 4] : 0;
			int v = in[x];

			switch (filter) {
			case 1: v += a; break;
			case 2: v += b; break;
			case 3: v += (a + b) / 2; break;
			case 4: {
				int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);

				v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
				break;
			}
			default: break;
			}
			row[x] = (unsigned char)v;
		}
	}
	ok = 1;
	*width = w;
	*height = h;
done:
	if (f) fclose(f);
	free(idat);
	free(raw);
	if (!ok) {
		free(out);
		say("can't read %s", path);
		return NULL;
	}
	return out;
}

/* The bottom panel's GL: a GBM surface and an ES 3 context on it */
static GLuint video_program, black_program, art_program;
static GLuint plane_tex[3];
static GLuint set_tex, glass_tex, bezel_tex;   /* 0 when its file wouldn't load */

static GLuint compile(GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];

		glGetShaderInfoLog(shader, sizeof log, NULL, log);
		say("shader: %s", log);
	}
	return shader;
}

static GLuint link_program(const char *fragment)
{
	static const char *vertex =
		"#version 300 es\n"
		"in vec2 a_pos;\n"
		"out vec2 v_uv;\n"
		"void main() { v_uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
		"              gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
	GLuint program = glCreateProgram();

	glAttachShader(program, compile(GL_VERTEX_SHADER, vertex));
	glAttachShader(program, compile(GL_FRAGMENT_SHADER, fragment));
	glBindAttribLocation(program, 0, "a_pos");
	glLinkProgram(program);
	return program;
}

static bool gl_start(void)
{
	static const EGLint wanted[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
					 EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
	static const EGLint context_attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
	/* BT.601, studio range: what H.264 at SD sizes is unless it says
	 * otherwise, and what make-tv.sh's x264 writes */
	static const char *video_fragment =
		"#version 300 es\n"
		"precision mediump float;\n"
		"uniform sampler2D u_y, u_u, u_v;\n"
		"in vec2 v_uv;\n"
		"out vec4 o_color;\n"
		"void main() {\n"
		"  float y = 1.1644 * (texture(u_y, v_uv).r - 0.0625);\n"
		"  float u = texture(u_u, v_uv).r - 0.5, v = texture(u_v, v_uv).r - 0.5;\n"
		"  o_color = vec4(y + 1.5960 * v, y - 0.3918 * u - 0.8130 * v, y + 2.0172 * u, 1.0);\n"
		"}\n";
	static const char *art_fragment =
		"#version 300 es\n"
		"precision mediump float;\n"
		"uniform sampler2D u_art;\n"
		"uniform float u_alpha;\n"
		"in vec2 v_uv;\n"
		"out vec4 o_color;\n"
		"void main() { o_color = texture(u_art, v_uv) * vec4(1.0, 1.0, 1.0, u_alpha); }\n";
	static const char *black_fragment =
		"#version 300 es\n"
		"precision mediump float;\n"
		"out vec4 o_color;\n"
		"void main() { o_color = vec4(0.0, 0.0, 0.0, 1.0); }\n";
	static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	EGLConfig configs[64], config = NULL;
	EGLint count = 0;
	EGLContext context;

	gbm = gbm_create_device(card);
	gbm_surface = gbm_surface_create(gbm, bottom_mode.hdisplay, bottom_mode.vdisplay, GBM_FORMAT_XRGB8888,
					 GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	egl_display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (!gbm_surface || egl_display == EGL_NO_DISPLAY || !eglInitialize(egl_display, NULL, NULL)) return false;
	eglBindAPI(EGL_OPENGL_ES_API);
	eglChooseConfig(egl_display, wanted, configs, 64, &count);
	for (int i = 0; i < count && !config; i++) {
		EGLint visual;

		eglGetConfigAttrib(egl_display, configs[i], EGL_NATIVE_VISUAL_ID, &visual);
		if (visual == GBM_FORMAT_XRGB8888) config = configs[i];
	}
	if (!config) return false;
	context = eglCreateContext(egl_display, config, EGL_NO_CONTEXT, context_attributes);
	egl_window = eglCreateWindowSurface(egl_display, config, (EGLNativeWindowType)gbm_surface, NULL);
	if (context == EGL_NO_CONTEXT || egl_window == EGL_NO_SURFACE) return false;
	eglMakeCurrent(egl_display, egl_window, egl_window, context);

	video_program = link_program(video_fragment);
	black_program = link_program(black_fragment);
	art_program = link_program(art_fragment);
	glUseProgram(art_program);
	glUniform1i(glGetUniformLocation(art_program, "u_art"), 3);
	glUseProgram(video_program);
	glUniform1i(glGetUniformLocation(video_program, "u_y"), 0);
	glUniform1i(glGetUniformLocation(video_program, "u_u"), 1);
	glUniform1i(glGetUniformLocation(video_program, "u_v"), 2);
	glGenTextures(3, plane_tex);
	for (int i = 0; i < 3; i++) {
		glActiveTexture(GL_TEXTURE0 + i);
		glBindTexture(GL_TEXTURE_2D, plane_tex[i]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	glGenTextures(1, &last_frame_tex);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, last_frame_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, bottom_mode.hdisplay, bottom_mode.vdisplay);
	glGenFramebuffers(1, &last_frame_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, last_frame_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, last_frame_tex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		glDeleteFramebuffers(1, &last_frame_fbo);
		last_frame_fbo = 0;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	/* The set's three pieces, from Contrarian (res/README.md) */
	{
		const char *names[3] = { ART "/set.png", ART "/glass.png", ART "/bezel.png" };
		GLuint *textures[3] = { &set_tex, &glass_tex, &bezel_tex };

		glActiveTexture(GL_TEXTURE3);
		for (int i = 0; i < 3; i++) {
			int w, h;
			unsigned char *rgba = load_png(names[i], &w, &h);

			if (!rgba) continue;
			glGenTextures(1, textures[i]);
			glBindTexture(GL_TEXTURE_2D, *textures[i]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
			free(rgba);
		}
	}
	return true;
}

/* The tube's rectangle as a GL viewport (GL counts rows from the bottom) */
static void tube_viewport(void)
{
	glViewport(TUBE_X, (int)bottom_mode.vdisplay - TUBE_Y - TUBE_H, TUBE_W, TUBE_H);
}

static float art_alpha = 1.0f;	/* how much of what draw_art draws shows */

static void draw_art(GLuint texture)
{
	if (!texture) return;
	glUseProgram(art_program);
	glUniform1f(glGetUniformLocation(art_program, "u_alpha"), art_alpha);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, texture);
	glEnable(GL_BLEND);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glDisable(GL_BLEND);
}

/* Over whatever's in the tube: the glass, the trim ring, then the cabinet,
 * whose hole is the only mask (Contrarian's order) */
static void draw_set_over(void)
{
	tube_viewport();
	draw_art(glass_tex);
	draw_art(bezel_tex);
	glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
	draw_art(set_tex);
}

/* What was drawn, onto the bottom panel: the first time by setting the mode
 * (taking it from the boot screen), then by page flips, each waited for */
static bool show_drawn(void)
{
	drmEventContext events = { .version = 2, .page_flip_handler = flip_done };
	struct gbm_bo *bo;
	uint32_t fb;

	/* a copy of every frame, kept on the GPU, for the power-off to freeze
	 * (reading the scanout buffer back crashes Panfrost, 2026-12-07);
	 * flipped as it's copied, so its rows run top first like the art's */
	if (last_frame_fbo && !last_frame_held) {
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, last_frame_fbo);
		glBlitFramebuffer(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay, 0, bottom_mode.vdisplay,
				  bottom_mode.hdisplay, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}
	eglSwapBuffers(egl_display, egl_window);
	bo = gbm_surface_lock_front_buffer(gbm_surface);
	if (!bo || drmModeAddFB(card, bottom_mode.hdisplay, bottom_mode.vdisplay, 24, 32, gbm_bo_get_stride(bo),
				gbm_bo_get_handle(bo).u32, &fb))
		return false;
	if (!shown_bo) {
		if (drmModeSetCrtc(card, bottom_crtc, fb, 0, 0, &bottom_conn, 1, &bottom_mode)) {
			say("can't set the bottom panel: %s", strerror(errno));
			return false;
		}
	} else {
		flipping = true;
		if (drmModePageFlip(card, bottom_crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, NULL)) {
			say("flip failed: %s", strerror(errno));
			return false;
		}
		while (flipping) {
			struct pollfd wait = { .fd = card, .events = POLLIN };

			if (poll(&wait, 1, 1000) <= 0) {
				say("no flip within 1 s");
				return false;
			}
			drmHandleEvent(card, &events);
		}
		drmModeRmFB(card, shown_fb);
		gbm_surface_release_buffer(gbm_surface, shown_bo);
	}
	shown_bo = bo;
	shown_fb = fb;
	return true;
}

/* The set, its tube dark: between commercials */
static void show_idle(void)
{
	glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
	glUseProgram(black_program);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	draw_set_over();
	show_drawn();
}

/* ---- Sound: the kernel's ALSA interface, as diatom's port plays it ---- */

static int jack_fd = -1;

static void find_jack(void)
{
	for (int i = 0; i < 32 && jack_fd < 0; i++) {
		char path[32];
		unsigned long sw[(SW_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };
		int fd;

		snprintf(path, sizeof path, "/dev/input/event%d", i);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) continue;
		ioctl(fd, EVIOCGBIT(EV_SW, sizeof sw), sw);
		if ((sw[SW_HEADPHONE_INSERT / (8 * sizeof(long))] >> (SW_HEADPHONE_INSERT % (8 * sizeof(long)))) & 1)
			jack_fd = fd;
		else
			close(fd);
	}
}

static bool headphones_in(void)
{
	unsigned long sw[(SW_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };

	if (jack_fd < 0 || ioctl(jack_fd, EVIOCGSW(sizeof sw), sw) < 0) return false;
	return (sw[SW_HEADPHONE_INSERT / (8 * sizeof(long))] >> (SW_HEADPHONE_INSERT % (8 * sizeof(long)))) & 1;
}

static int find_card(const char *wanted)
{
	for (int c = 0; c < 8; c++) {
		struct snd_ctl_card_info info;
		char path[32];
		int fd, found = -1;

		snprintf(path, sizeof path, "/dev/snd/controlC%d", c);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) continue;
		memset(&info, 0, sizeof info);
		if (ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info) == 0 &&
		    (strstr((char *)info.id, wanted) || strstr((char *)info.name, wanted)))
			found = c;
		close(fd);
		if (found >= 0) return found;
	}
	return -1;
}

/* One of a card's mixer controls, both channels, by name */
static bool mixer_set(int card_number, const char *name, long value)
{
	struct snd_ctl_elem_value v;
	char path[32];
	int fd;
	bool ok;

	if (card_number < 0)
		return false;
	snprintf(path, sizeof path, "/dev/snd/controlC%d", card_number);
	if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0)
		return false;
	memset(&v, 0, sizeof v);
	v.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	snprintf((char *)v.id.name, sizeof v.id.name, "%s", name);
	v.value.integer.value[0] = v.value.integer.value[1] = value;
	ok = ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v) >= 0;
	close(fd);
	return ok;
}

/* One of a card's mixer controls, read; -1 if it can't be */
static long mixer_get(int card_number, const char *name)
{
	struct snd_ctl_elem_value v;
	char path[32];
	int fd;
	long value = -1;

	if (card_number < 0)
		return -1;
	snprintf(path, sizeof path, "/dev/snd/controlC%d", card_number);
	if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0)
		return -1;
	memset(&v, 0, sizeof v);
	v.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	snprintf((char *)v.id.name, sizeof v.id.name, "%s", name);
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &v) >= 0)
		value = v.value.integer.value[0];
	close(fd);
	return value;
}

/*
 * Volume and brightness, one thing everywhere and remembered (Eric,
 * 2026-12-07: "consistent across games and commercials at all times",
 * "remember it", brightness on L2 and R2). Whoever has the keys sets the
 * hardware: diatom while it's alive, the game and the commercials and the
 * menu it's paused for (its bar over the game, at the top of the top
 * screen); the TV in the guide, with the same bar over the logo. The TV
 * writes each level down, from diatom's LEVEL lines or its own keys, and
 * sets both as it starts: the speaker amps boot at their loudest. diatom
 * starts each game at the levels the hardware is at.
 *
 * diatom's tables, copied: keep them in step with diatom/port/rgdsplus.c
 * (speaker_steps, headphone_steps, GAIN_DEFAULT, bright_ladder).
 */
#define VOLUME_FILE    "/data/saves/.volume"
#define BRIGHT_FILE    "/data/saves/.brightness"
#define VOLUME_LEVELS  24
#define VOLUME_DEFAULT 18
static const uint16_t speaker_steps[VOLUME_LEVELS + 1] = {	/* 0 the loudest */
	1023, 720, 691, 662, 633, 604, 575, 546, 517, 488, 459, 430, 401,
	372, 343, 314, 285, 256, 227, 198, 169, 140, 111, 82, 53,
};
static const uint16_t headphone_steps[VOLUME_LEVELS + 1] = {	/* 255 the loudest */
	0, 4, 13, 23, 32, 41, 50, 60, 69, 78, 87, 97, 106,
	115, 124, 134, 143, 152, 161, 171, 180, 189, 198, 208, 217,
};
static const unsigned short bright_ladder[] = {
	111, 144, 183, 235, 301, 379, 483, 621, 797, 1019, 1300, 1666
};
#define BRIGHT_LEVELS ((int)(sizeof bright_ladder / sizeof bright_ladder[0]) - 1)

enum { VOLUME, BRIGHTNESS };
static const char *const level_files[2] = { VOLUME_FILE, BRIGHT_FILE };
static const int level_max[2] = { VOLUME_LEVELS, BRIGHT_LEVELS };
static int level_now[2] = { -1, -1 };
static int speaker_card = -1, headphone_card = -1;
static bool diatom_alive;	/* diatom has the keys */

/* A level onto the hardware. Volume 0 is the amps' quietest (-96 dB), as in
 * diatom, which writes zeros at it besides. */
static void level_apply(int kind, int level)
{
	if (kind == VOLUME) {
		if (!mixer_set(speaker_card, "Left PCM Playback Volume", speaker_steps[level]) ||
		    !mixer_set(speaker_card, "Right PCM Playback Volume", speaker_steps[level]))
			mixer_set(speaker_card, "PCM Playback Volume", speaker_steps[level]);
		mixer_set(headphone_card, "Master Playback Volume", headphone_steps[level]);
	} else {
		for (int i = 0; i < 2; i++) {
			char path[64];
			FILE *f;

			snprintf(path, sizeof path, "/sys/class/backlight/backlight%d/brightness", i);
			if ((f = fopen(path, "w"))) {
				fprintf(f, "%d\n", bright_ladder[level]);
				fclose(f);
			}
		}
	}
}

static void level_save(int kind, int level)
{
	FILE *f;

	if (level == level_now[kind])
		return;
	if ((f = fopen(level_files[kind], "w"))) {
		fprintf(f, "%d\n", level);
		fclose(f);
	}
	level_now[kind] = level;
}

/* Both, from the card, onto the hardware: before the TV plays anything */
static void levels_start(void)
{
	speaker_card = find_card("aw88166");
	headphone_card = find_card("rk817");
	for (int kind = 0; kind < 2; kind++) {
		int level = kind == VOLUME ? VOLUME_DEFAULT : -1;
		FILE *f = fopen(level_files[kind], "r");

		if (f) {
			if (fscanf(f, "%d", &level) != 1 || level < 0 || level > level_max[kind])
				level = kind == VOLUME ? VOLUME_DEFAULT : -1;
			fclose(f);
		}
		/* brightness never set: the panels as they boot */
		if (level < 0)
			continue;
		level_now[kind] = level;
		level_apply(kind, level);
	}
	say("volume %d of %d, brightness %d of %d", level_now[VOLUME], VOLUME_LEVELS,
	    level_now[BRIGHTNESS], BRIGHT_LEVELS);
}

/* Both as the hardware has them, written down: after diatom's had the keys,
 * which says each change as a LEVEL line the TV may not get to read (the
 * power button in a commercial ends it with lines unread; Eric, 2026-12-07:
 * "volume started higher than it was"). The nearest of each table's levels. */
static void levels_from_hardware(void)
{
	long speakers = mixer_get(speaker_card, "Left PCM Playback Volume");
	FILE *f;
	int raw;

	if (speakers < 0)
		speakers = mixer_get(speaker_card, "PCM Playback Volume");
	if (speakers > 0) {	/* 0: nothing has set it since power-on */
		int best = 0;

		for (int level = 1; level <= VOLUME_LEVELS; level++)
			if (labs(speakers - speaker_steps[level]) < labs(speakers - speaker_steps[best]))
				best = level;
		level_save(VOLUME, best);
	}
	if ((f = fopen("/sys/class/backlight/backlight0/brightness", "r"))) {
		if (fscanf(f, "%d", &raw) == 1) {
			int best = 0;

			for (int level = 1; level <= BRIGHT_LEVELS; level++)
				if (abs(raw - bright_ladder[level]) < abs(raw - bright_ladder[best]))
					best = level;
			level_save(BRIGHTNESS, best);
		}
		fclose(f);
	}
}

/* diatom's LEVEL line: a level the player chose in the game, written down */
static void level_heard(const char *line)
{
	const char *at = strstr(line, "\tindex=");
	int kind = strstr(line, "\tkind=volume") ? VOLUME : strstr(line, "\tkind=brightness") ? BRIGHTNESS : -1;
	int level;

	if (kind < 0 || !at)
		return;
	level = atoi(at + 7);
	if (level >= 0 && level <= level_max[kind])
		level_save(kind, level);
}

/* The bar over the logo while a level moves, as diatom draws its own over
 * the game: the top 12 rows, 3 dimmed, 6 of bar (blue for volume, amber for
 * brightness, gray past the level), 3 dimmed. */
static uint8_t *logo_pixels;
static uint32_t logo_pitch;
static double bar_until;
static int bar_kind;
static bool bar_drawn;
static uint32_t bar_under[12][1024];

static void level_bar(void)
{
	uint32_t width = logo_pitch / 4 < 1024 ? logo_pitch / 4 : 1024;
	bool want = now_seconds() < bar_until;

	if (!logo_pixels)
		return;
	if (want) {
		int level = level_now[bar_kind] < 0 ? 0 : level_now[bar_kind];
		uint32_t fill = width * (uint32_t)level / (uint32_t)level_max[bar_kind];
		uint32_t color = bar_kind == BRIGHTNESS ? 0xffce80 : 0x3dd6ff;

		if (!bar_drawn)
			for (int y = 0; y < 12; y++)
				memcpy(bar_under[y], logo_pixels + (size_t)y * logo_pitch, width * 4);
		for (int y = 0; y < 12; y++) {
			uint32_t *row = (uint32_t *)(logo_pixels + (size_t)y * logo_pitch);

			for (uint32_t x = 0; x < width; x++) {
				if (y < 3 || y >= 9)
					row[x] = (bar_under[y][x] >> 1) & 0x7f7f7f;
				else
					row[x] = x < fill ? color : 0x3c3e48;
			}
		}
		bar_drawn = true;
	} else if (bar_drawn) {
		for (int y = 0; y < 12; y++)
			memcpy(logo_pixels + (size_t)y * logo_pitch, bar_under[y], width * 4);
		bar_drawn = false;
	}
}

/* A step of one, from the TV's own keys; never while diatom has them */
static bool level_step(int kind, int direction)
{
	int level = level_now[kind];

	if (diatom_alive)
		return false;
	if (level < 0)
		level = kind == VOLUME ? VOLUME_DEFAULT : BRIGHT_LEVELS;
	level += direction;
	if (level < 0 || level > level_max[kind])
		return false;
	level_apply(kind, level);
	level_save(kind, level);
	bar_kind = kind;
	bar_until = now_seconds() + 1.5;
	level_bar();
	return true;
}

/* The volume keys: the TV's when diatom isn't running (evdev gives every
 * reader each press, so while it is they're only read and dropped). With
 * `pad`, the pad too, for R2 and L2, where nothing else reads it (a
 * commercial); the guide and the menu read their own pad and step brightness
 * there. */
static int volume_fd = -1;
static int pad_fd = -1, touch_fd = -1, power_fd = -1;

static bool level_keys(bool pad)
{
	struct input_event ev[16];
	ssize_t n;
	bool moved = false;

	while (volume_fd >= 0 && (n = read(volume_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++)
			if (ev[i].type == EV_KEY && ev[i].value != 0 &&
			    (ev[i].code == KEY_VOLUMEUP || ev[i].code == KEY_VOLUMEDOWN))
				moved |= level_step(VOLUME, ev[i].code == KEY_VOLUMEUP ? 1 : -1);
	while (pad && pad_fd >= 0 && (n = read(pad_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++)
			if (ev[i].type == EV_KEY && ev[i].value != 0 &&
			    (ev[i].code == BTN_TR2 || ev[i].code == BTN_TL2))
				moved |= level_step(BRIGHTNESS, ev[i].code == BTN_TR2 ? 1 : -1);
	level_bar();
	return moved;
}

static bool volume_keys(void)
{
	return level_keys(false);
}

static struct snd_mask *hw_mask(struct snd_pcm_hw_params *p, int which)
{
	return &p->masks[which - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *hw_interval(struct snd_pcm_hw_params *p, int which)
{
	return &p->intervals[which - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void hw_set(struct snd_pcm_hw_params *p, int which, unsigned int bit)
{
	memset(hw_mask(p, which), 0, sizeof(struct snd_mask));
	hw_mask(p, which)->bits[bit >> 5] = 1u << (bit & 31);
}

static void hw_range(struct snd_pcm_hw_params *p, int which, unsigned int lo, unsigned int hi)
{
	struct snd_interval *in = hw_interval(p, which);

	in->min = lo;
	in->max = hi;
	in->openmin = in->openmax = 0;
	in->integer = 1;
}

/* The card the jack says, 48 kHz 16-bit stereo. diatom lets go of it while
 * paused, a few milliseconds after it says PAUSED: tried for up to a second. */
static int pcm_open(void)
{
	int c = headphones_in() ? find_card("rk817") : find_card("aw88166");
	char path[32];
	double until = now_seconds() + 1.0;
	int fd = -1;

	if (c < 0) return -1;
	snprintf(path, sizeof path, "/dev/snd/pcmC%dD0p", c);
	while ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0 && errno == EBUSY && now_seconds() < until)
		usleep(10000);
	if (fd < 0) {
		say("can't open %s: %s", path, strerror(errno));
		return -1;
	}
	{
		struct snd_pcm_hw_params p;
		struct snd_pcm_sw_params sw;
		snd_pcm_uframes_t buffer;

		memset(&p, 0, sizeof p);
		for (int i = SNDRV_PCM_HW_PARAM_FIRST_MASK; i <= SNDRV_PCM_HW_PARAM_LAST_MASK; i++)
			memset(hw_mask(&p, i), 0xff, sizeof(struct snd_mask));
		for (int i = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; i++) {
			hw_interval(&p, i)->min = 0;
			hw_interval(&p, i)->max = UINT_MAX;
		}
		p.rmask = ~0u;
		p.info = ~0u;
		hw_set(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
		hw_set(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
		hw_set(&p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
		hw_range(&p, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 16, 16);
		hw_range(&p, SNDRV_PCM_HW_PARAM_FRAME_BITS, 32, 32);
		hw_range(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2, 2);
		hw_range(&p, SNDRV_PCM_HW_PARAM_RATE, RATE, RATE);
		hw_range(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 256, 2048);
		hw_range(&p, SNDRV_PCM_HW_PARAM_PERIODS, 2, 8);
		if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) goto fail;
		buffer = hw_interval(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min;
		memset(&sw, 0, sizeof sw);
		sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
		sw.period_step = 1;
		sw.avail_min = hw_interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
		sw.start_threshold = buffer / 2;
		sw.stop_threshold = buffer;
		sw.boundary = buffer;
		while (sw.boundary * 2 <= LONG_MAX - buffer) sw.boundary *= 2;
		if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) goto fail;
	}
	return fd;
fail:
	say("can't set up %s: %s", path, strerror(errno));
	close(fd);
	return -1;
}

static void pcm_write(int fd, const int16_t *samples, snd_pcm_uframes_t frames)
{
	while (frames > 0) {
		struct snd_xferi x = { .buf = (void *)samples, .frames = frames };

		if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
			if (errno == EINTR || errno == EAGAIN) continue;
			if (errno == EPIPE && ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) == 0) continue;
			return;
		}
		samples += x.result * 2;
		frames -= x.result;
	}
}

/* ---- A clip: its frames on the bottom panel, its sound on the card ----
 *
 * The sound runs on its own thread, written as fast as the card takes it,
 * which paces it; the picture shows each frame when its time comes on the
 * clock the sound started on. */

#define SOUND_QUEUE (RATE * 4)          /* frames: four seconds ahead at most */
static int16_t sound_queue[SOUND_QUEUE * 2];
static size_t sound_in, sound_out;
static bool sound_done, sound_stop;
static pthread_mutex_t sound_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sound_cv = PTHREAD_COND_INITIALIZER;

static void *sound_thread(void *arg)
{
	int fd = *(int *)arg;
	int16_t chunk[1024 * 2];

	for (;;) {
		size_t n = 0;

		pthread_mutex_lock(&sound_mx);
		while (sound_in == sound_out && !sound_done && !sound_stop)
			pthread_cond_wait(&sound_cv, &sound_mx);
		if (sound_stop || (sound_in == sound_out && sound_done)) {
			pthread_mutex_unlock(&sound_mx);
			break;
		}
		while (n < 1024 && sound_out != sound_in) {
			size_t at = (sound_out % SOUND_QUEUE) * 2;

			chunk[n * 2] = sound_queue[at];
			chunk[n * 2 + 1] = sound_queue[at + 1];
			sound_out++;
			n++;
		}
		pthread_cond_broadcast(&sound_cv);
		pthread_mutex_unlock(&sound_mx);
		pcm_write(fd, chunk, n);
	}
	ioctl(fd, SNDRV_PCM_IOCTL_DRAIN);
	return NULL;
}

/* Decoded AAC (planar float, or whatever the decoder gives) into the queue as
 * 16-bit stereo, waiting while the queue's full. The clips are 48 kHz
 * (make-tv.sh); anything else plays at the wrong pitch, said once. */
static void queue_sound(const AVFrame *frame)
{
	int channels = frame->ch_layout.nb_channels;
	static bool said;

	if (frame->sample_rate != RATE && !said) {
		said = true;
		say("a clip's sound is %d Hz, not %d: it plays at the wrong pitch", frame->sample_rate, RATE);
	}
	for (int i = 0; i < frame->nb_samples; i++) {
		int16_t out[2];

		for (int ch = 0; ch < 2; ch++) {
			int from = channels > 1 ? ch : 0;
			float v = 0;

			switch (frame->format) {
			case AV_SAMPLE_FMT_FLTP: v = ((const float *)frame->extended_data[from])[i]; break;
			case AV_SAMPLE_FMT_FLT:  v = ((const float *)frame->extended_data[0])[i * channels + from]; break;
			case AV_SAMPLE_FMT_S16P: v = ((const int16_t *)frame->extended_data[from])[i] / 32768.0f; break;
			case AV_SAMPLE_FMT_S16:  v = ((const int16_t *)frame->extended_data[0])[i * channels + from] / 32768.0f; break;
			default: break;
			}
			if (v > 1) v = 1;
			if (v < -1) v = -1;
			out[ch] = (int16_t)(v * 32767);
		}
		pthread_mutex_lock(&sound_mx);
		while (sound_in - sound_out >= SOUND_QUEUE && !sound_stop)
			pthread_cond_wait(&sound_cv, &sound_mx);
		sound_queue[(sound_in % SOUND_QUEUE) * 2] = out[0];
		sound_queue[(sound_in % SOUND_QUEUE) * 2 + 1] = out[1];
		sound_in++;
		pthread_cond_signal(&sound_cv);
		pthread_mutex_unlock(&sound_mx);
	}
}

static void show_picture(const AVFrame *frame)
{
	int widths[3] = { frame->width, (frame->width + 1) / 2, (frame->width + 1) / 2 };
	int heights[3] = { frame->height, (frame->height + 1) / 2, (frame->height + 1) / 2 };
	if (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P) return;
	glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
	glUseProgram(black_program);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	/* The clip fills the tube, which is 4:3 like the clips */
	tube_viewport();
	glUseProgram(video_program);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	for (int i = 0; i < 3; i++) {
		glActiveTexture(GL_TEXTURE0 + i);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, frame->linesize[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, widths[i], heights[i], 0, GL_RED, GL_UNSIGNED_BYTE, frame->data[i]);
	}
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	draw_set_over();
	show_drawn();
}

static bool play_clip(const char *path)
{
	AVFormatContext *format = NULL;
	AVCodecContext *decoders[2] = { NULL, NULL };
	int video = -1, audio = -1, pcm = -1;
	pthread_t sound;
	bool sound_running = false;
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	double started = 0, video_base = 0;
	int shown = 0, late = 0;

	say("commercial: %s", path);
	if (avformat_open_input(&format, path, NULL, NULL) < 0 || avformat_find_stream_info(format, NULL) < 0) {
		say("can't read %s", path);
		goto done;
	}
	video = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	audio = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	for (int k = 0; k < 2; k++) {
		int s = k == 0 ? video : audio;
		const AVCodec *codec;

		if (s < 0) continue;
		codec = avcodec_find_decoder(format->streams[s]->codecpar->codec_id);
		if (!codec) continue;
		decoders[k] = avcodec_alloc_context3(codec);
		avcodec_parameters_to_context(decoders[k], format->streams[s]->codecpar);
		decoders[k]->thread_count = 2;
		if (avcodec_open2(decoders[k], codec, NULL) < 0) {
			avcodec_free_context(&decoders[k]);
		}
	}
	if (!decoders[0]) {
		say("no picture in %s", path);
		goto done;
	}
	if (decoders[1] && (pcm = pcm_open()) >= 0) {
		sound_in = sound_out = 0;
		sound_done = sound_stop = false;
		if (pthread_create(&sound, NULL, sound_thread, &pcm) == 0) sound_running = true;
	}
	if (video >= 0) video_base = av_q2d(format->streams[video]->time_base);

	started = now_seconds();
	while (av_read_frame(format, packet) >= 0 && !power_pressed()) {
		int k = packet->stream_index == video ? 0 : packet->stream_index == audio ? 1 : -1;

		level_keys(true);

		if (k >= 0 && decoders[k] && avcodec_send_packet(decoders[k], packet) >= 0) {
			while (avcodec_receive_frame(decoders[k], frame) >= 0) {
				if (k == 1) {
					if (sound_running) queue_sound(frame);
					continue;
				}
				{
					double due = started + (frame->best_effort_timestamp == AV_NOPTS_VALUE
								? shown / 30.0
								: frame->best_effort_timestamp * video_base);
					double wait = due - now_seconds();

					if (wait > 0) usleep((useconds_t)(wait * 1e6));
					else if (wait < -0.05) late++;
					show_picture(frame);
					shown++;
				}
			}
		}
		av_packet_unref(packet);
	}
	say("commercial: %d frames in %.2f s, %d late", shown, now_seconds() - started, late);
done:
	if (sound_running) {
		pthread_mutex_lock(&sound_mx);
		sound_done = true;
		pthread_cond_broadcast(&sound_cv);
		pthread_mutex_unlock(&sound_mx);
		pthread_join(sound, NULL);
	}
	if (pcm >= 0) close(pcm);
	av_frame_free(&frame);
	av_packet_free(&packet);
	avcodec_free_context(&decoders[0]);
	avcodec_free_context(&decoders[1]);
	avformat_close_input(&format);
	show_idle();
	return shown > 0;
}

/* ---- The clips, shuffled: each once before any twice ---- */

static char **clips;
static int clip_count, clip_next;

static void shuffle_clips(void)
{
	for (int i = clip_count - 1; i > 0; i--) {
		int j = rand() % (i + 1);
		char *t = clips[i];

		clips[i] = clips[j];
		clips[j] = t;
	}
	clip_next = 0;
}

/* The commercials: built into the image, and only there (Eric, 2026-12-07:
 * "drop clips/", the card's folder for them) */
#define BUILT_IN_CLIPS "/usr/share/contrapasso/clips"

static void load_clips(void)
{
	DIR *dir = opendir(BUILT_IN_CLIPS);
	struct dirent *e;

	while (dir && (e = readdir(dir))) {
		size_t n = strlen(e->d_name);
		char path[PATH_MAX];

		if (n < 5 || e->d_name[0] == '.' || strcasecmp(e->d_name + n - 4, ".mp4")) continue;
		snprintf(path, sizeof path, "%s/%s", BUILT_IN_CLIPS, e->d_name);
		clips = realloc(clips, (clip_count + 1) * sizeof *clips);
		clips[clip_count++] = strdup(path);
	}
	if (dir) closedir(dir);
	srand((unsigned)time(NULL) ^ (unsigned)getpid());
	shuffle_clips();
	say("%d commercials", clip_count);
}

static const char *next_clip(void)
{
	if (!clip_count) return NULL;
	if (clip_next >= clip_count) shuffle_clips();
	return clips[clip_next++];
}

/* ---- diatom, over its launcher socket ---- */

static int sock = -1;
static char in_buf[8192];
static size_t in_used;

static void send_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void send_line(const char *fmt, ...)
{
	char line[2048];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof line - 1, fmt, ap);
	va_end(ap);
	if (n < 0) return;
	line[n++] = '\n';
	if (send(sock, line, (size_t)n, MSG_NOSIGNAL) != n) say("send failed: %s", strerror(errno));
}

/* The next line from diatom, waiting up to timeout_ms (-1 forever); false on
 * a timeout or a hangup (*gone set) */
static bool read_line(char *out, size_t cap, int timeout_ms, bool *gone)
{
	for (;;) {
		char *nl = memchr(in_buf, '\n', in_used);
		struct pollfd p = { .fd = sock, .events = POLLIN };
		ssize_t n;

		if (nl) {
			size_t len = (size_t)(nl - in_buf);

			snprintf(out, cap, "%.*s", (int)len, in_buf);
			memmove(in_buf, nl + 1, in_used - len - 1);
			in_used -= len + 1;
			return true;
		}
		if (poll(&p, 1, timeout_ms) <= 0) return false;
		n = recv(sock, in_buf + in_used, sizeof in_buf - in_used, 0);
		if (n <= 0) {
			*gone = true;
			return false;
		}
		in_used += (size_t)n;
	}
}

/* Wait for a line starting with `verb`, handing everything else back to the
 * caller's loop is unneeded at the start, so it's dropped (logged) */
static bool wait_for(const char *verb, int timeout_ms)
{
	char line[2048];
	bool gone = false;
	double until = now_seconds() + timeout_ms / 1000.0;

	while (now_seconds() < until) {
		if (!read_line(line, sizeof line, (int)((until - now_seconds()) * 1000), &gone)) {
			if (gone) return false;
			continue;
		}
		if (!strncmp(line, verb, strlen(verb))) return true;
		if (!strncmp(line, "ERROR", 5)) {
			say("diatom: %s", line);
			return false;
		}
	}
	say("no %s from diatom", verb);
	return false;
}

static pid_t start_diatom(int lease)
{
	pid_t pid = fork();

	if (pid == 0) {
		char number[16];

		snprintf(number, sizeof number, "%d", lease);
		setenv("DIATOM_DRM_FD", number, 1);
		mkdir(SAVES, 0755);
		execl(DIATOM, DIATOM, "--socket", SOCKET_PATH, "--save", SAVES, (char *)NULL);
		_exit(127);
	}
	return pid;
}

static bool connect_diatom(void)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	double until = now_seconds() + 5.0;

	snprintf(address.sun_path, sizeof address.sun_path, "%s", SOCKET_PATH);
	while (now_seconds() < until) {
		sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (connect(sock, (struct sockaddr *)&address, sizeof address) == 0) return true;
		close(sock);
		sock = -1;
		usleep(20000);
	}
	return false;
}

/* ---- A version: its ROM and names ---- */

typedef struct {
	char rom[PATH_MAX];
	char name[64], region[32];	/* CONTRA, USA */
	int number;			/* its channel: where its console put it */
	GLuint title;			/* its title screen, 0 without one */
} channel;

/* "Contra (USA).nes": CONTRA and USA. The name before the first parenthesis,
 * the first parenthesis' contents as the region, both in capitals. Until
 * Contrarian's verifier says what a ROM really is. */
static void channel_names(channel *ch, const char *file)
{
	const char *open_paren = strchr(file, '('), *close_paren;
	size_t n = open_paren ? (size_t)(open_paren - file) : strlen(file);

	if (!open_paren && n > 4 && !strcasecmp(file + n - 4, ".nes"))
		n -= 4;
	while (n && file[n - 1] == ' ')
		n--;
	if (n >= sizeof ch->name)
		n = sizeof ch->name - 1;
	for (size_t i = 0; i < n; i++)
		ch->name[i] = (char)toupper((unsigned char)file[i]);
	ch->name[n] = '\0';
	ch->region[0] = '\0';
	if (open_paren && (close_paren = strchr(open_paren, ')'))) {
		size_t r = (size_t)(close_paren - open_paren - 1);

		if (r >= sizeof ch->region)
			r = sizeof ch->region - 1;
		for (size_t i = 0; i < r; i++)
			ch->region[i] = (char)toupper((unsigned char)open_paren[1 + i]);
		ch->region[r] = '\0';
	}
}

/* ---- Stats: this game's, and all time per version ---- */

/* (the credits' look, defined with the TV's lettering further on) */
static void credits_make(char lines[][96], int count);
static void draw_credits(double t);
static bool pause_menu(const char *rom);

#define STATS_DIR "/data/saves/stats"

static const char *const stage_names[8] = {
	/* (no apostrophe: the title's tiles have none, font.bin below) */
	"JUNGLE", "BASE 1", "WATERFALL", "BASE 2", "SNOW FIELD", "ENERGY ZONE", "HANGAR", "ALIENS LAIR",
};

/* This game, from the watches (local/contra-ram/events.md) */
static struct {
	bool started;		/* play has begun: the first stage event */
	bool from_state;	/* it's a save going on, not a new game: a
				 * power-off's resume or a state loaded at the
				 * title doesn't count as one (Eric, 2026-12-07) */
	int stage, lives, loop, continues, first_continues, deaths, bosses;
	int stage_deaths[8];
	bool konami;
	double playing_since, played;	/* seconds, counted only in play */
} game;

/* All time, for one version */
typedef struct {
	int games, deaths, furthest, clears, clears_without_code;
	int stage_deaths[8];
	double played;
} all_time;

static all_time totals;		/* the version being played */
static char totals_path[PATH_MAX];

static void stats_path(char *out, size_t cap, const char *rom)
{
	const char *file = strrchr(rom, '/') ? strrchr(rom, '/') + 1 : rom;
	size_t n = strlen(file);

	if (n > 4 && !strcasecmp(file + n - 4, ".nes"))
		n -= 4;
	snprintf(out, cap, "%s/%.*s.txt", STATS_DIR, (int)n, file);
}

static void stats_read(const char *path, all_time *t)
{
	FILE *f = fopen(path, "r");
	char key[64];
	double v;

	memset(t, 0, sizeof *t);
	while (f && fscanf(f, "%63s %lf", key, &v) == 2) {
		if (!strcmp(key, "games")) t->games = (int)v;
		else if (!strcmp(key, "deaths")) t->deaths = (int)v;
		else if (!strcmp(key, "furthest")) t->furthest = (int)v;
		else if (!strcmp(key, "clears")) t->clears = (int)v;
		else if (!strcmp(key, "clears_without_code")) t->clears_without_code = (int)v;
		else if (!strcmp(key, "played")) t->played = v;
		else if (!strncmp(key, "stage_deaths_", 13) && key[13] >= '1' && key[13] <= '8')
			t->stage_deaths[key[13] - '1'] = (int)v;
	}
	if (f)
		fclose(f);
}

/* Written whole to a new file, then put in place, so a power cut leaves the
 * old one or the new one, never half */
static void stats_write(void)
{
	char part[PATH_MAX + 8];
	FILE *f;

	if (!totals_path[0])
		return;
	mkdir(STATS_DIR, 0755);
	snprintf(part, sizeof part, "%s.part", totals_path);
	if (!(f = fopen(part, "w")))
		return;
	fprintf(f, "games %d\ndeaths %d\nfurthest %d\nclears %d\nclears_without_code %d\nplayed %.0f\n",
		totals.games, totals.deaths, totals.furthest, totals.clears, totals.clears_without_code, totals.played);
	for (int i = 0; i < 8; i++)
		fprintf(f, "stage_deaths_%d %d\n", i + 1, totals.stage_deaths[i]);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	rename(part, totals_path);
}

/* A save going on (play(), whose own `game` is diatom's process) */
static void stats_from_state(bool from_state)
{
	game.from_state = from_state;
}

static double game_time(void)
{
	return game.played + (game.playing_since ? now_seconds() - game.playing_since : 0);
}

/* The play clock: running while the game is in play and not stopped for a
 * commercial or the menu */
static void clock_run(bool on)
{
	if (on && !game.playing_since && game.started)
		game.playing_since = now_seconds();
	else if (!on && game.playing_since) {
		game.played += now_seconds() - game.playing_since;
		totals.played += now_seconds() - game.playing_since;
		game.playing_since = 0;
	}
}

/* An EVENT from diatom into the stats; true if they changed */
static bool stats_event(const char *name, int value)
{
	if (!strcmp(name, "stage")) {
		if (!game.started) {
			game.started = true;
			if (!game.from_state)
				totals.games++;
			game.playing_since = now_seconds();
		}
		game.stage = value & 7;
		if (game.stage + 1 + game.loop * 8 > totals.furthest)
			totals.furthest = game.stage + 1 + game.loop * 8;
	} else if (!strcmp(name, "lives")) {
		game.lives = value;
	} else if (!strcmp(name, "continues")) {
		if (!game.started || game.first_continues < value)
			game.first_continues = value;
		game.continues = value;
	} else if (!strcmp(name, "loop")) {
		game.loop = value;
	} else if (!strcmp(name, "konami")) {
		game.konami = value != 0;
	} else if (!strcmp(name, "death")) {
		game.deaths++;
		game.stage_deaths[game.stage]++;
		totals.deaths++;
		totals.stage_deaths[game.stage]++;
	} else if (!strcmp(name, "boss")) {
		game.bosses++;
	} else if (!strcmp(name, "beaten")) {
		totals.clears++;
		if (!game.konami)
			totals.clears_without_code++;
		stats_write();
	} else if (!strcmp(name, "gameover")) {
		stats_write();
	} else {
		return false;
	}
	return true;
}

static void stats_begin(const char *rom)
{
	memset(&game, 0, sizeof game);
	stats_path(totals_path, sizeof totals_path, rom);
	stats_read(totals_path, &totals);
}

static void stats_end(void)
{
	clock_run(false);
	stats_write();
}

static void format_time(char *out, size_t cap, double seconds)
{
	long s = (long)seconds;

	if (s >= 3600)
		snprintf(out, cap, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
	else
		snprintf(out, cap, "%ld:%02ld", s / 60, s % 60);
}

/* An all-time block's lines, appended to `lines` */
static int lines_for_totals(char lines[][96], int at, int cap, const all_time *t)
{
	char clock[32];
	int worst = -1;

	for (int i = 0; i < 8; i++)
		if (t->stage_deaths[i] && (worst < 0 || t->stage_deaths[i] > t->stage_deaths[worst]))
			worst = i;
	format_time(clock, sizeof clock, t->played);
#define LINE(...) do { if (at < cap) snprintf(lines[at++], 96, __VA_ARGS__); } while (0)
	LINE("GAMES %d", t->games);
	LINE("DEATHS %d", t->deaths);
	if (worst >= 0) {
		LINE("DEADLIEST");
		LINE("%s %d", stage_names[worst], t->stage_deaths[worst]);
	}
	if (t->furthest)
		LINE("FURTHEST STAGE %d%s", (t->furthest - 1) % 8 + 1, t->furthest > 8 ? " LOOP 2" : "");
	LINE("CLEARS %d", t->clears);
	LINE("WITHOUT THE CODE %d", t->clears_without_code);
	LINE("TIME %s", clock);
	return at;
}

/* This game's lines, then the version's all time, as the credits would put
 * them: a heading, a blank line, the rest */
static int lines_for_game(char lines[][96], int cap, const char *name, const char *region)
{
	char clock[32];
	int at = 0;

	format_time(clock, sizeof clock, game_time());
	LINE("NOW PLAYING");
	LINE("%s %s", name, region);
	LINE("%s", "");
	LINE("%s", "");
	if (game.started) {
		LINE("STAGE %d", game.stage + 1);
		LINE("%s", stage_names[game.stage]);
		LINE("%s", "");
		LINE("LIVES %d", game.lives + 1);
		LINE("DEATHS %d", game.deaths);
		LINE("DEATHS HERE %d", game.stage_deaths[game.stage]);
		LINE("CONTINUES USED %d", game.first_continues > game.continues ? game.first_continues - game.continues : 0);
		LINE("BOSSES BEATEN %d", game.bosses);
		LINE("TIME %s", clock);
		LINE("KONAMI CODE %s", game.konami ? "YES" : "NO");
		LINE("LOOP %d", game.loop + 1);
	} else {
		LINE("PRESS START");
	}
	LINE("%s", "");
	LINE("%s", "");
	LINE("A L L   T I M E");
	LINE("%s", "");
	return lines_for_totals(lines, at, cap, &totals);
}
#undef LINE

/* ---- The session ---- */

static volatile sig_atomic_t terminate;
static volatile sig_atomic_t powering_off;

/*
 * The power button (the PMIC's "rk805 pwrkey"): a press powers the device off
 * (Eric, 2026-12-07: "should power off on tap"). It ends whatever's going on
 * the way leaving it would (a game quits, its stats written), then init
 * shuts down. Holding it for about 6 s still forces it off, in hardware.
 */
static bool power_pressed(void)
{
	struct input_event ev[16];
	ssize_t n;

	while (power_fd >= 0 && (n = read(power_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++)
			if (ev[i].type == EV_KEY && ev[i].code == KEY_POWER && ev[i].value == 1 && !powering_off) {
				powering_off = 1;
				terminate = 1;
			}
	return powering_off;
}

static void on_signal(int signal_number)
{
	(void)signal_number;
	terminate = 1;
}

/*
 * One game, on the top panel: leased to diatom, which runs it, a commercial
 * on the bottom one at every death, until MENU (diatom pauses itself and
 * nobody asked) or the game ends. diatom quits with the session, and its
 * lease with it.
 */
/* A tap on the bottom panel during a game: down and up again within 0.6 s,
 * moved less than 40 px; a swipe or a resting palm isn't one. Only the
 * touch is read: the pad is the game's. */
static bool touch_tapped(void)
{
	static double down_at;
	static int x0, y0, x, y;
	static bool down, placed;
	struct input_event ev[64];
	ssize_t n;
	bool tapped = false;

	while (touch_fd >= 0 && (n = read(touch_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
			const struct input_event *e = &ev[i];

			if (e->type == EV_ABS && e->code == ABS_MT_POSITION_X)
				x = e->value;
			else if (e->type == EV_ABS && e->code == ABS_MT_POSITION_Y)
				y = e->value;
			else if (e->type == EV_KEY && e->code == BTN_TOUCH) {
				if (e->value) {
					down = true;
					placed = false;
					down_at = now_seconds();
				} else if (down) {
					down = false;
					if (placed && abs(x - x0) < 40 && abs(y - y0) < 40 && now_seconds() - down_at < 0.6)
						tapped = true;
				}
			} else if (e->type == EV_SYN && e->code == SYN_REPORT && down && !placed) {
				x0 = x;
				y0 = y;
				placed = true;
			}
		}
	return tapped;
}

/*
 * A game the power button ended, saved to go on from (Eric, 2026-12-07):
 * NAME.auto.state, with NAME.auto.txt saying where it is, as a slot's does.
 * The next time its channel's chosen, the game goes on from it, once
 * (NAME.auto.resume says it's still to do); after that it's on the load
 * screen with the slots, as AUTO, until the next power-off replaces it.
 * NAME.auto.owed when the press came between a death and the end of its
 * commercial: that commercial's still owed, and plays before the game comes
 * back.
 */
#define FRAME_SHOT "/tmp/contrapasso-frame.bmp"	/* diatom's frame, on each pause */

/* NAME.auto.KIND: "state", "txt", "resume" or "owed" */
static void auto_path(const char *rom, const char *kind, char *out, size_t cap)
{
	const char *file = strrchr(rom, '/') ? strrchr(rom, '/') + 1 : rom;
	size_t n = strlen(file);

	if (n > 4 && !strcasecmp(file + n - 4, ".nes"))
		n -= 4;
	snprintf(out, cap, "/data/saves/%.*s.auto.%s", (int)n, file, kind);
}

static void touch_file(const char *path)
{
	FILE *f = fopen(path, "w");

	if (f)
		fclose(f);
}

/* What a save's line on the load screen says: the stage and the time in */
static void write_about(const char *path)
{
	char clock[32];
	FILE *f = fopen(path, "w");

	if (!f)
		return;
	format_time(clock, sizeof clock, game_time());
	if (game.started)
		fprintf(f, "STAGE %d  %s\n", game.stage + 1, clock);
	else
		fprintf(f, "TITLE\n");
	fclose(f);
}

static bool freeze_top_from_bmp(const char *path);
static void freeze_top_show(void);

/* The power button in a game: diatom paused (its frame written as it
 * pauses), the game saved, and the top panel taken back with that frame on
 * it, before diatom quits, so the game stays on screen for the fire.
 * `pause`: 0 none asked for, 1 asked for, 2 paused already. */
static void save_for_power_off(const char *rom, int pause, bool owed, uint32_t lessee)
{
	char state[PATH_MAX], path[PATH_MAX];

	auto_path(rom, "state", state, sizeof state);
	if (pause == 0)
		send_line("PAUSE");
	if (pause < 2)
		wait_for("PAUSED", 2000);
	send_line("SAVE\tpath=%s", state);
	if (wait_for("SAVED", 5000)) {
		say("saved for the power-off%s", owed ? ", a commercial owed" : "");
		auto_path(rom, "txt", path, sizeof path);
		write_about(path);
		auto_path(rom, "resume", path, sizeof path);
		touch_file(path);
		auto_path(rom, "owed", path, sizeof path);
		if (owed)
			touch_file(path);
		else
			unlink(path);
	}
	if (freeze_top_from_bmp(FRAME_SHOT)) {
		drmModeRevokeLease(card, lessee);
		freeze_top_show();
	}
}

static channel playing;		/* the version being played, its names */
static bool stats_redraw;
static double stats_made, credits_since;

static void play(const char *rom)
{
	int lease;
	uint32_t lessee;
	pid_t game;
	enum { PLAYING, DYING, WAITING_FOR_PAUSE, WAITING_FOR_MENU } state = PLAYING;
	int deaths = 0;
	double pause_at = 0;
	double death_delay = getenv("CONTRAPASSO_DEATH_DELAY") ? atof(getenv("CONTRAPASSO_DEATH_DELAY")) : DEATH_DELAY;
	char auto_state[PATH_MAX], resume_flag[PATH_MAX], owed_path[PATH_MAX];
	bool resuming;
	int paused_for_power = 0;	/* save_for_power_off's `pause` */
	bool owed = false;

	/* A game the power button ended: back where it was, after any commercial
	 * it got out of */
	auto_path(rom, "state", auto_state, sizeof auto_state);
	auto_path(rom, "resume", resume_flag, sizeof resume_flag);
	auto_path(rom, "owed", owed_path, sizeof owed_path);
	resuming = access(auto_state, R_OK) == 0 && access(resume_flag, F_OK) == 0;
	if (resuming && access(owed_path, F_OK) == 0 && clip_count) {
		show_idle();
		play_clip(next_clip());
		if (powering_off)
			return;
	}
	unlink(owed_path);

	{
		uint32_t objects[3] = { top_conn, top_crtc, top_plane };

		/* not CLOEXEC: it's for diatom to inherit */
		lease = drmModeCreateLease(card, objects, 3, 0, &lessee);
		if (lease < 0) {
			say("no lease of the top panel: %s", strerror(errno));
			return;
		}
	}
	show_idle();
	stats_begin(rom);
	stats_from_state(resuming);
	credits_since = now_seconds();
	game = start_diatom(lease);
	close(lease);
	diatom_alive = game > 0;
	in_used = 0;
	if (game < 0 || !connect_diatom()) {
		say("diatom didn't come up");
		if (game > 0) {
			kill(game, SIGTERM);
			waitpid(game, NULL, 0);
		}
		drmModeRevokeLease(card, lessee);
		return;
	}
	/* diatom waits for the launcher to have drawn before it opens the sound
	 * card and maps cores; the bottom panel is up, so now */
	send_line("PREMAP");
	/* A PAL version (Probotector) at NTSC timing: 60 frames a second like
	 * the others, not 50, which played 17% slow and judders on the 60 Hz
	 * panel (Eric, 2026-12-07: "fix probotector"). Sent before RUN, so the
	 * game loads with it; diatom drops it when the game ends. */
	{
		channel names;
		const char *file = strrchr(rom, '/') ? strrchr(rom, '/') + 1 : rom;

		channel_names(&names, file);
		if (!strcmp(names.region, "EUROPE"))
			send_line("SETOPT\tkey=fceumm_region\tvalue=NTSC");
	}
	send_line("RUN\tcore=%s\trom=%s\tpreview=%s%s%s", CORE, rom, FRAME_SHOT,
		  resuming ? "\tresume=" : "", resuming ? auto_state : "");
	if (resuming)
		say("resuming %s", auto_state);
	if (!wait_for("RUNNING", 10000)) {
		send_line("QUIT");
		terminate = terminate;	/* (the wait below ends it) */
	} else {
		/* X and Y turbo, the game's own 4:3, sharp (design.md, Controls) */
		send_line("SETOPT\tkey=fceumm_turbo_enable\tvalue=Player 1");
		send_line("SETDISPLAY\tmode=aspect\tfilter=sharp");
		/* gone on from (diatom read it before RUNNING): once is the resume;
		 * the state stays, for the load screen */
		if (resuming)
			unlink(resume_flag);
		for (size_t i = 0; i < sizeof watches / sizeof watches[0]; i++)
			send_line("WATCH\tspec=%s", watches[i]);
		say("playing %s", rom);

		{
			const char *file = strrchr(rom, '/') ? strrchr(rom, '/') + 1 : rom;

			channel_names(&playing, file);
		}
		stats_redraw = true;
		while (!terminate) {
			char line[2048];
			bool gone = false;

			/* the stats in the tube, while the game's on */
			if (state == PLAYING) {
				double now = now_seconds();

				if (stats_redraw || now - stats_made >= 1.0) {
					char lines[48][96];

					credits_make(lines, lines_for_game(lines, 48, playing.name, playing.region));
					stats_made = now;
					stats_redraw = false;
				}
				glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
				glUseProgram(black_program);
				glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
				draw_credits(now - credits_since);
				draw_set_over();
				show_drawn();
			}

			volume_keys();	/* (diatom's: read and dropped) */
			if (power_pressed()) {
				/* a death not yet paused for, or its pause asked for:
				 * the commercial's owed */
				owed = state == DYING || state == WAITING_FOR_PAUSE;
				paused_for_power = state == WAITING_FOR_PAUSE || state == WAITING_FOR_MENU ? 1 : 0;
				break;
			}
			/* A tap on the TV: the pause menu, as Home opens it (Eric,
			 * 2026-12-07); diatom pauses, then it's up */
			if (state == PLAYING && touch_tapped()) {
				send_line("PAUSE");
				state = WAITING_FOR_MENU;
			}
			/* A death a moment ago: the player has fallen and landed by now */
			if (state == DYING && now_seconds() >= pause_at) {
				send_line("PAUSE");
				state = WAITING_FOR_PAUSE;
			}
			if (!read_line(line, sizeof line, state == WAITING_FOR_PAUSE || state == WAITING_FOR_MENU ? 500 : 1, &gone)) {
				if (gone) {
					say("diatom hung up");
					break;
				}
				continue;
			}
			if (!strncmp(line, "LEVEL\t", 6))
				level_heard(line);
			if (!strncmp(line, "EVENT\tname=", 11)) {
				char name[32] = "";
				const char *v = strstr(line, "\tvalue=");

				sscanf(line + 11, "%31[^\t]", name);
				if (stats_event(name, v ? atoi(v + 7) : 0))
					stats_redraw = true;
			}
			if (!strncmp(line, "EVENT\tname=death", 16)) {
				deaths++;
				say("death %d", deaths);
				if (state == PLAYING && clip_count) {
					pause_at = now_seconds() + death_delay;
					state = DYING;
				}
			} else if (!strncmp(line, "PAUSED", 6)) {
				if (state == WAITING_FOR_PAUSE) {
					/* the game's frame stays on top; the card is free now */
					clock_run(false);
					/* a low strip of fire along the bottom of the
					 * frozen game while it plays (diatom draws it) */
					send_line("SETFLAMES\ton=1");
					play_clip(next_clip());
					send_line("SETFLAMES\ton=0");
					if (powering_off) {
						/* cut short: still owed */
						owed = true;
						paused_for_power = 2;
						break;
					}
					clock_run(true);
					send_line("RESUME");
					state = PLAYING;
					stats_redraw = true;
				} else {
					/* Home in the game, or a tap on the TV: the TV's menu;
					 * quit or go on */
					state = PLAYING;
					clock_run(false);
					if (!pause_menu(rom)) {
						send_line("QUIT");
						break;
					}
					if (powering_off) {
						paused_for_power = 2;
						break;
					}
					clock_run(true);
					send_line("RESUME");
					stats_redraw = true;
				}
			} else if (!strncmp(line, "EXIT", 4) || !strncmp(line, "ERROR", 5)) {
				say("diatom: %s", line);
				break;
			}
		}
		if (powering_off)
			save_for_power_off(rom, paused_for_power, owed, lessee);
		if (terminate)
			send_line("QUIT");
	}
	{
		int status;
		double until = now_seconds() + 3.0;

		while (waitpid(game, &status, WNOHANG) == 0 && now_seconds() < until)
			usleep(20000);
		if (waitpid(game, &status, WNOHANG) == 0) {
			kill(game, SIGTERM);
			waitpid(game, &status, 0);
		}
	}
	diatom_alive = false;
	/* diatom had the keys: what they left, written down */
	levels_from_hardware();
	stats_end();
	close(sock);
	sock = -1;
	/* (diatom's gone, and its lease with it; this makes sure) */
	drmModeRevokeLease(card, lessee);
	say("%d deaths, game over", deaths);
}

/* ---- The top panel between games: the boot logo ---- */

#define SPLASH_DATA "/usr/share/contrapasso/splash.bin"

static uint32_t logo_fb;

/* The top picture from splash.bin (contrapasso-splash's, the same format:
 * local/boot-logo/make-splash.py) into a plain buffer, once; black without it */
static void logo_make(void)
{
	static uint8_t data[1 << 20];
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };
	uint8_t *pixels;
	size_t size = 0;
	FILE *f = fopen(SPLASH_DATA, "rb");
	drmModeModeInfo *mode = NULL;
	drmModeConnector *c = drmModeGetConnector(card, top_conn);

	if (f) {
		size = fread(data, 1, sizeof(data), f);
		fclose(f);
	}
	if (!c || !c->count_modes)
		return;
	mode = &c->modes[0];
	create.width = mode->hdisplay;
	create.height = mode->vdisplay;
	create.bpp = 32;
	if (drmIoctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create) ||
	    drmModeAddFB(card, create.width, create.height, 24, 32, create.pitch, create.handle, &logo_fb))
		return;
	map.handle = create.handle;
	if (drmIoctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) ||
	    (pixels = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset)) == MAP_FAILED)
		return;
	logo_pixels = pixels;
	logo_pitch = create.pitch;
	if (size > 9 && !memcmp(data, "CPSPLSH2", 8)) {
		int colors = data[8];
		uint32_t palette[256];
		const uint8_t *at = data + 9 + colors * 3, *runs;
		int w, h, scale;
		uint32_t length, used = 0, left = 0, color = 0;

		for (int i = 0; i < colors; i++)
			palette[i] = (uint32_t)data[9 + i * 3] << 16 | data[10 + i * 3] << 8 | data[11 + i * 3];
		w = at[0] | at[1] << 8;
		h = at[2] | at[3] << 8;
		scale = at[4];
		length = at[5] | at[6] << 8 | at[7] << 16 | (uint32_t)at[8] << 24;
		runs = at + 9;
		if (scale && w * scale == (int)create.width && h * scale == (int)create.height &&
		    runs + length <= data + size) {
			for (int y = 0; y < h; y++) {
				uint32_t *row = (uint32_t *)(pixels + (size_t)y * scale * create.pitch);

				for (int x = 0; x < w; x++) {
					if (!left && used + 3 <= length) {
						color = runs[used];
						left = runs[used + 1] | runs[used + 2] << 8;
						used += 3;
					}
					for (int k = 0; k < scale; k++)
						row[x * scale + k] = color < (uint32_t)colors ? palette[color] : 0;
					if (left)
						left--;
				}
				for (int k = 1; k < scale; k++)
					memcpy(pixels + (size_t)(y * scale + k) * create.pitch, row, create.width * 4);
			}
		}
	}
	drmModeFreeConnector(c);
}

static void logo_show(void)
{
	drmModeConnector *c = drmModeGetConnector(card, top_conn);

	if (c && c->count_modes && logo_fb)
		drmModeSetCrtc(card, top_crtc, logo_fb, 0, 0, &top_conn, 1, &c->modes[0]);
	drmModeFreeConnector(c);
}

/* ---- The guide: the versions on the card as channels ---- */

#define ROMS     "/data/roms"
#define TITLES   "/data/roms/.titles"
#define TITLE    "/usr/bin/contrapasso-title"
#define CHANNEL  "/data/saves/.tv-channel"
#define TAKE_OVER_AT 2.5	/* seconds after power-on: the boot fire's moment */


static channel *channels;
static int channel_count, current;

/*
 * Each version's channel number: the channel its console's RF output was on. The
 * NES in North America on 3 (or 4), the Famicom on 1 (or 2), the European
 * NES's UHF modulator on 36. STATS is on 4, the NES switch's other side.
 * Anything else (a hack) comes after, on the next free channel from 5.
 */
#define STATS_NUMBER 4
static int region_rank(const channel *ch)
{
	if (!strcmp(ch->region, "USA")) return 0;
	if (!strcmp(ch->region, "JAPAN")) return 1;
	if (!strcmp(ch->region, "EUROPE")) return 2;
	return 3;
}

static int compare_channels(const void *a, const void *b)
{
	const channel *x = a, *y = b;
	int rx = region_rank(x), ry = region_rank(y);

	return rx != ry ? rx - ry : strcmp(x->rom, y->rom);
}

static int compare_numbers(const void *a, const void *b)
{
	return ((const channel *)a)->number - ((const channel *)b)->number;
}

static void number_channels(channel *list, int count)
{
	static const int numbers[] = { 3, 1, 36 };
	int next = 5;

	for (int i = 0; i < count; i++) {
		int rank = region_rank(&list[i]);
		bool taken = false;

		list[i].number = 0;
		if (rank < 3) {
			for (int k = 0; k < i; k++)
				if (list[k].number == numbers[rank])
					taken = true;
			if (!taken)
				list[i].number = numbers[rank];
		}
		while (!list[i].number) {
			bool used = next == 1 || next == 3 || next == STATS_NUMBER || next == 36;

			for (int k = 0; k < i && !used; k++)
				used = list[k].number == next;
			if (!used)
				list[i].number = next;
			next++;
		}
	}
}

/* The ROMs on the card, each with its title screen, captured the first time
 * it's seen (contrapasso-title, 1 to 3 s a ROM on the unit) */
static void load_channels(void)
{
	DIR *dir = opendir(ROMS);
	struct dirent *e;

	mkdir(TITLES, 0755);
	while (dir && (e = readdir(dir))) {
		size_t n = strlen(e->d_name);
		channel ch = { 0 };
		char picture[PATH_MAX];

		if (n < 5 || e->d_name[0] == '.' || strcasecmp(e->d_name + n - 4, ".nes"))
			continue;
		snprintf(ch.rom, sizeof ch.rom, "%s/%s", ROMS, e->d_name);
		channel_names(&ch, e->d_name);
		snprintf(picture, sizeof picture, "%s/%.*s.png", TITLES, (int)(n - 4), e->d_name);
		if (access(picture, R_OK) != 0) {
			pid_t pid = fork();

			if (pid == 0) {
				execl(TITLE, TITLE, CORE, ch.rom, picture, (char *)NULL);
				_exit(127);
			}
			if (pid > 0)
				waitpid(pid, NULL, 0);
		}
		channels = realloc(channels, (channel_count + 1) * sizeof *channels);
		channels[channel_count++] = ch;
	}
	if (dir)
		closedir(dir);
	qsort(channels, channel_count, sizeof *channels, compare_channels);
	number_channels(channels, channel_count);
	/* and round the dial in number order (Eric, 2026-12-07: "by channel
	 * number order"), STATS in its place among them (dial_step) */
	qsort(channels, channel_count, sizeof *channels, compare_numbers);
	say("%d versions in %s", channel_count, ROMS);
}

/* The title screens as textures, the overscan's 8 rows off top and bottom
 * (the NES's 240 lines, of which a TV showed 224) */
static void load_titles(void)
{
	for (int i = 0; i < channel_count; i++) {
		char picture[PATH_MAX];
		const char *file = strrchr(channels[i].rom, '/') + 1;
		int w, h;
		unsigned char *rgba;

		snprintf(picture, sizeof picture, "%s/%.*s.png", TITLES, (int)(strlen(file) - 4), file);
		if (!(rgba = load_png(picture, &w, &h)))
			continue;
		glGenTextures(1, &channels[i].title);
		glActiveTexture(GL_TEXTURE3);
		glBindTexture(GL_TEXTURE_2D, channels[i].title);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		if (h == 240)
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, 224, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba + (size_t)8 * w * 4);
		else
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		free(rgba);
	}
}

/* The TV's own lettering: a 5x7 font (contrapasso-splash's), drawn into a
 * texture a line at a time, as an old set's on-screen display */
static const struct {
	char c;
	uint8_t rows[7];
} font[] = {
	{' ', {0, 0, 0, 0, 0, 0, 0}},		{'.', {0, 0, 0, 0, 0, 0x0c, 0x0c}},
	{'-', {0, 0, 0, 0x1f, 0, 0, 0}},	{'0', {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}},
	{'1', {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}}, {'2', {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}},
	{'3', {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e}}, {'4', {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}},
	{'5', {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e}}, {'6', {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}},
	{'7', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}}, {'8', {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}},
	{'9', {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c}}, {'A', {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
	{'B', {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}}, {'C', {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}},
	{'D', {0x1c, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1c}}, {'E', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}},
	{'F', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}}, {'G', {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f}},
	{'H', {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}}, {'I', {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}},
	{'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0c}}, {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
	{'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}}, {'M', {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11}},
	{'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}}, {'O', {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
	{'P', {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}}, {'Q', {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}},
	{'R', {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}}, {'S', {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e}},
	{'T', {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}}, {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
	{'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}}, {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a}},
	{'X', {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}}, {'Y', {0x11, 0x11, 0x11, 0x0a, 0x04, 0x04, 0x04}},
	{'Z', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}},
};

#define OSD_GREEN 0xff50ff3cu	/* RGBA in memory order: 0x3c 0xff 0x50 */
#define OSD_SHADOW 0xff000000u

/*
 * The credits look (Contra's ending: lines of its own lettering, centered,
 * rising up a black screen): the lines drawn once into a tall texture, in
 * the game's font from font.bin when it's there (local/boot-logo/font/
 * font.mjs takes it from Eric's ROM; Konami's, so local only), white, each
 * NES pixel 3x3 (2x at first; bigger, Eric, 2026-12-07), a line every 36 px;
 * the TV's own 5x7 font without it.
 */
#define FONT_DATA "/usr/share/contrapasso/font.bin"
#define CREDITS_SCALE 3
#define CREDITS_PITCH 36
#define CREDITS_SPEED 36.0	/* px a second */

static struct { char c; uint16_t rows[8]; } nes_font[64];
static int nes_glyphs = -1;	/* -1 not read yet */

static void read_nes_font(void)
{
	unsigned char data[16 + 64 * 17];
	FILE *f = fopen(FONT_DATA, "rb");
	size_t n = f ? fread(data, 1, sizeof data, f) : 0;

	nes_glyphs = 0;
	if (f)
		fclose(f);
	if (n < 9 || memcmp(data, "CPFONT01", 8) || data[8] > 64 || 9 + (size_t)data[8] * 17 > n)
		return;
	for (int i = 0; i < data[8]; i++) {
		const unsigned char *g = data + 9 + i * 17;

		nes_font[i].c = (char)g[0];
		for (int r = 0; r < 8; r++)
			nes_font[i].rows[r] = (uint16_t)(g[1 + r * 2] | g[2 + r * 2] << 8);
	}
	nes_glyphs = data[8];
}

/* One character into an RGBA buffer at (x, y), white; the game's glyph, or
 * the 5x7 one */
static uint32_t glyph_color = 0xffffffffu;	/* RGBA in memory order */
static int glyph_scale = CREDITS_SCALE;		/* screen pixels to a font pixel */

static void credits_char(uint32_t *pixels, int w, int x, int y, char c)
{
	const int s = glyph_scale;

	if (nes_glyphs < 0)
		read_nes_font();
	for (int i = 0; i < nes_glyphs; i++)
		if (nes_font[i].c == c) {
			for (int r = 0; r < 8; r++)
				for (int col = 0; col < 8; col++)
					if ((nes_font[i].rows[r] >> (14 - col * 2)) & 3)
						for (int yy = 0; yy < s; yy++)
							for (int xx = 0; xx < s; xx++)
								pixels[(y + r * s + yy) * w + x + col * s + xx] = glyph_color;
			return;
		}
	for (size_t k = 0; k < sizeof font / sizeof font[0]; k++)
		if (font[k].c == c) {
			for (int r = 0; r < 7; r++)
				for (int col = 0; col < 5; col++)
					if (font[k].rows[r] & (0x10 >> col))
						for (int yy = 0; yy < s; yy++)
							for (int xx = 0; xx < s; xx++)
								pixels[(y + r * s + yy) * w + x + col * s + xx] = glyph_color;
			return;
		}
}

static GLuint credits_tex;
static int credits_h;

/* The lines as the credits texture, the tube's width; a tube's height of
 * black first, so the first line rises in from the bottom */
static void credits_make(char lines[][96], int count)
{
	int w = TUBE_W, h = TUBE_H + count * CREDITS_PITCH;
	uint32_t *pixels = calloc((size_t)w * h, 4);

	if (!pixels)
		return;
	for (int i = 0; i < count; i++) {
		int n = (int)strlen(lines[i]), width = n * 8 * CREDITS_SCALE;
		int x = (w - width) / 2, y = TUBE_H + i * CREDITS_PITCH;

		if (x < 0)
			x = 0;
		for (int k = 0; k < n && x + (k + 1) * 8 * CREDITS_SCALE <= w; k++)
			credits_char(pixels, w, x + k * 8 * CREDITS_SCALE, y, lines[i][k]);
	}
	if (!credits_tex)
		glGenTextures(1, &credits_tex);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, credits_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	free(pixels);
	credits_h = h;
}

/* The credits in the tube, risen `t` seconds' worth, round again at the end */
static void draw_credits(double t)
{
	int offset, tube_bottom = (int)bottom_mode.vdisplay - TUBE_Y - TUBE_H;

	if (!credits_tex || credits_h <= 0)
		return;
	offset = (int)fmod(t * CREDITS_SPEED, (double)credits_h);
	glEnable(GL_SCISSOR_TEST);
	glScissor(TUBE_X, tube_bottom, TUBE_W, TUBE_H);
	for (int k = 0; k < 2; k++) {
		/* the texture's top at the tube's top, then risen by offset */
		int top = tube_bottom + TUBE_H + offset - k * credits_h;

		glViewport(TUBE_X, top - credits_h, TUBE_W, credits_h);
		draw_art(credits_tex);
	}
	glDisable(GL_SCISSOR_TEST);
}

/* ---- The pause menu: in the tube, in the game's lettering ---- */

#define MENU_YELLOW 0xff00d8f8u		/* RGBA in memory order: 0xf8 0xd8 0x00 */
#define MENU_WHITE  0xffffffffu
/* Bigger and further apart than the credits, for tapping (Eric, 2026-12-07):
 * 3x lettering, 24 px tall, the items 72 px apart */
#define MENU_SCALE  3
#define MENU_TOP    100			/* the first item's row in the tube */
#define MENU_PITCH  72
#define SLOTS       3		/* and the power-off's, and BACK: five lines */

enum { MENU_NONE, MENU_UP, MENU_DOWN, MENU_OK, MENU_BACK, MENU_TAP };

/* The pad and the touch, as the menu reads them; a tap's row in the tube in
 * *tap_y */
static int menu_input(int *tap_y)
{
	static int touch_x0, touch_y0, touch_x, touch_y;
	static bool touching, placed;
	struct input_event ev[64];
	ssize_t n;
	int what = MENU_NONE;

	while (pad_fd >= 0 && (n = read(pad_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
			if (ev[i].type != EV_KEY || ev[i].value != 1)
				continue;
			if (ev[i].code == BTN_DPAD_UP) what = MENU_UP;
			else if (ev[i].code == BTN_DPAD_DOWN) what = MENU_DOWN;
			else if (ev[i].code == BTN_EAST) what = MENU_OK;
			else if (ev[i].code == BTN_SOUTH || ev[i].code == BTN_MODE || ev[i].code == BTN_START) what = MENU_BACK;
		}
	while (touch_fd >= 0 && (n = read(touch_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
			const struct input_event *e = &ev[i];

			if (e->type == EV_ABS && e->code == ABS_MT_POSITION_X)
				touch_x = (e->value - touch_min[0]) * (int)bottom_mode.hdisplay / (touch_max[0] - touch_min[0] + 1);
			else if (e->type == EV_ABS && e->code == ABS_MT_POSITION_Y)
				touch_y = (e->value - touch_min[1]) * (int)bottom_mode.vdisplay / (touch_max[1] - touch_min[1] + 1);
			else if (e->type == EV_KEY && e->code == BTN_TOUCH) {
				if (e->value) {
					touching = true;
					placed = false;
				} else if (touching) {
					touching = false;
					if (placed && abs(touch_x - touch_x0) < 40 && abs(touch_y - touch_y0) < 40 &&
					    touch_x0 >= TUBE_X && touch_x0 < TUBE_X + TUBE_W) {
						*tap_y = touch_y0 - TUBE_Y;
						what = MENU_TAP;
					}
				}
			} else if (e->type == EV_SYN && e->code == SYN_REPORT && touching && !placed) {
				touch_x0 = touch_x;
				touch_y0 = touch_y;
				placed = true;
			}
		}
	return what;
}

/* A list in the tube, the chosen line yellow; the line a tap is on, or -1 */
static void menu_draw(const char *title, char items[][96], int count, int selected)
{
	int w = TUBE_W, h = TUBE_H;
	uint32_t *pixels = calloc((size_t)w * h, 4);
	GLuint texture;

	if (!pixels)
		return;
	for (int line = -1; line < count; line++) {
		const char *text = line < 0 ? title : items[line];
		int n = (int)strlen(text), x = (w - n * 8 * MENU_SCALE) / 2;
		int y = line < 0 ? 24 : MENU_TOP + line * MENU_PITCH;

		glyph_color = line == selected ? MENU_YELLOW : MENU_WHITE;
		glyph_scale = MENU_SCALE;
		for (int k = 0; k < n && x >= 0 && x + (k + 1) * 8 * MENU_SCALE <= w; k++)
			credits_char(pixels, w, x + k * 8 * MENU_SCALE, y, text[k]);
	}
	glyph_color = MENU_WHITE;
	glyph_scale = CREDITS_SCALE;
	glGenTextures(1, &texture);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	free(pixels);
	glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
	glUseProgram(black_program);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	tube_viewport();
	draw_art(texture);
	draw_set_over();
	show_drawn();
	glDeleteTextures(1, &texture);
}

/* A choice from a list: its number, or -1 for back */
static int menu_choose(const char *title, char items[][96], int count, int selected)
{
	bool dirty = true;

	drain_inputs();
	while (!terminate) {
		struct pollfd wait[2] = { { .fd = pad_fd, .events = POLLIN }, { .fd = touch_fd, .events = POLLIN } };
		int tap_y = 0, what;

		if (dirty) {
			menu_draw(title, items, count, selected);
			dirty = false;
		}
		poll(wait, 2, 250);
		if (power_pressed())
			return -1;
		volume_keys();
		what = menu_input(&tap_y);
		if (what == MENU_UP && selected > 0) selected--, dirty = true;
		else if (what == MENU_DOWN && selected < count - 1) selected++, dirty = true;
		else if (what == MENU_OK) return selected;
		else if (what == MENU_BACK) return -1;
		else if (what == MENU_TAP) {
			/* each item's band: its line's middle, half a pitch either side */
			int middle0 = MENU_TOP + 4 * MENU_SCALE;
			int line = (tap_y - middle0 + MENU_PITCH / 2) / MENU_PITCH;

			if (tap_y >= middle0 - MENU_PITCH / 2 && line >= 0 && line < count) {
				selected = line;
				menu_draw(title, items, count, selected);
				usleep(120000);
				return line;
			}
		}
	}
	return -1;
}

/* A slot's files: the state, and a line saying what's in it */
static void slot_paths(const char *rom, int slot, char *state, char *about, size_t cap)
{
	const char *file = strrchr(rom, '/') ? strrchr(rom, '/') + 1 : rom;
	size_t n = strlen(file);

	if (n > 4 && !strcasecmp(file + n - 4, ".nes"))
		n -= 4;
	snprintf(state, cap, "/data/saves/%.*s.slot%d.state", (int)n, file, slot + 1);
	snprintf(about, cap, "/data/saves/%.*s.slot%d.txt", (int)n, file, slot + 1);
}

/* A save's line: its number (or name), then what its .txt says, or EMPTY */
static void save_line(char *out, const char *label, const char *state, const char *about)
{
	char line[64] = "";
	FILE *f;

	if (access(state, R_OK) != 0) {
		snprintf(out, 96, "%s  EMPTY", label);
		return;
	}
	if ((f = fopen(about, "r"))) {
		if (fgets(line, sizeof line, f))
			line[strcspn(line, "\n")] = '\0';
		fclose(f);
	}
	snprintf(out, 96, "%s  %s", label, line[0] ? line : "SAVED");
}

/* The slots as lines, and when loading the power-off's save after them (Eric,
 * 2026-12-07: "it should show in load screen too"); how many */
static int slot_lines(const char *rom, char items[][96], bool loading)
{
	char state[PATH_MAX], about[PATH_MAX];

	for (int i = 0; i < SLOTS; i++) {
		char label[8];

		slot_paths(rom, i, state, about, sizeof state);
		snprintf(label, sizeof label, "%d", i + 1);
		save_line(items[i], label, state, about);
	}
	if (!loading)
		return SLOTS;
	auto_path(rom, "state", state, sizeof state);
	auto_path(rom, "txt", about, sizeof about);
	save_line(items[SLOTS], "AUTO", state, about);
	return SLOTS + 1;
}

/*
 * The game's paused (MENU): the menu in the tube, the game's frame kept on
 * top. RESUME, SAVE and LOAD (a slot each, four), RESET (a new game, as the
 * stats count it), QUIT. False to quit, true to go on.
 */
static bool pause_menu(const char *rom)
{
	static const char *const labels[] = { "RESUME", "SAVE STATE", "LOAD STATE", "RESET", "QUIT" };
	char items[8][96];
	int choice = 0;

	for (;;) {
		for (int i = 0; i < 5; i++)
			snprintf(items[i], 96, "%s", labels[i]);
		choice = menu_choose("P A U S E", items, 5, choice);
		if (powering_off)
			return true;	/* (play() saves the game, then off) */
		if (choice < 0 || choice == 0)
			return !terminate;
		if (choice == 4)
			return false;
		if (choice == 3) {
			send_line("RESET");
			wait_for("RESETDONE", 3000);
			/* a new game, as far as the stats go */
			stats_end();
			stats_begin(rom);
			return true;
		}
		{
			bool saving = choice == 1;
			int slot;

			/* the slots (and loading, the power-off's), and BACK under
			 * them (Eric, 2026-12-07) */
			int count = slot_lines(rom, items, !saving);

			snprintf(items[count], 96, "BACK");
			slot = menu_choose(saving ? "S A V E" : "L O A D", items, count + 1, 0);
			if (powering_off)
				return true;	/* (the game's saved for the power-off) */
			if (slot < 0 || slot == count)
				continue;
			{
				char state[PATH_MAX], about[PATH_MAX];

				if (slot == SLOTS)
					auto_path(rom, "state", state, sizeof state);
				else
					slot_paths(rom, slot, state, about, sizeof state);
				if (saving) {
					send_line("SAVE\tpath=%s", state);
					if (wait_for("SAVED", 5000))
						write_about(about);
					return true;
				}
				if (access(state, R_OK) != 0)
					continue;
				send_line("LOAD\tpath=%s", state);
				wait_for("LOADED", 5000);
				game.from_state = true;
				return true;
			}
		}
	}
}


/* `text` as a texture, its glyphs `scale` pixels to a dot, shadowed */
static GLuint osd_texture(const char *text, int scale, int *width, int *height)
{
	int n = (int)strlen(text), w = (n * 6 - 1) * scale + scale, h = 7 * scale + scale;
	uint32_t *pixels = calloc((size_t)w * h, 4);
	GLuint texture;

	if (!pixels || n == 0)
		return 0;
	for (int pass = 0; pass < 2; pass++) {
		uint32_t color = pass ? OSD_GREEN : OSD_SHADOW;
		int d = pass ? 0 : scale;

		for (int i = 0; i < n; i++) {
			const uint8_t *rows = NULL;

			for (size_t k = 0; k < sizeof font / sizeof font[0]; k++)
				if (font[k].c == toupper((unsigned char)text[i]))
					rows = font[k].rows;
			if (!rows)
				continue;
			for (int r = 0; r < 7; r++)
				for (int c = 0; c < 5; c++)
					if (rows[r] & (0x10 >> c))
						for (int yy = 0; yy < scale; yy++)
							for (int xx = 0; xx < scale; xx++)
								pixels[(r * scale + yy + d) * w + i * 6 * scale + c * scale + xx + d] = color;
		}
	}
	glGenTextures(1, &texture);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	free(pixels);
	*width = w;
	*height = h;
	return texture;
}

/* An OSD line at (x, y) from the tube's top left, in panel pixels */
static void draw_osd(const char *text, int x, int y, int scale, bool centered)
{
	int w, h;
	GLuint texture = osd_texture(text, scale, &w, &h);

	if (!texture)
		return;
	if (centered)
		x = (TUBE_W - w) / 2;
	glViewport(TUBE_X + x, (int)bottom_mode.vdisplay - (TUBE_Y + y) - h, w, h);
	draw_art(texture);
	glDeleteTextures(1, &texture);
}

/* Snow, while the set retunes: a fresh field of it every frame */
static GLuint static_program;

static void draw_static(double t)
{
	if (!static_program) {
		static const char *fragment =
			"#version 300 es\n"
			"precision highp float;\n"
			"uniform float u_t;\n"
			"in vec2 v_uv;\n"
			"out vec4 o_color;\n"
			"void main() {\n"
			"  vec2 cell = floor(v_uv * vec2(300.0, 224.0));\n"
			"  float n = fract(sin(dot(cell + u_t * 61.7, vec2(12.9898, 78.233))) * 43758.5453);\n"
			"  o_color = vec4(vec3(n * n), 1.0);\n"
			"}\n";
		static_program = link_program(fragment);
	}
	tube_viewport();
	glUseProgram(static_program);
	glUniform1f(glGetUniformLocation(static_program, "u_t"), (float)fmod(t, 100.0));
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* The STATS channel, the last one: every version's all time, as credits */
#define STATS_CHANNEL channel_count
static double stats_channel_since;

static void stats_channel_make(void)
{
	char lines[160][96];
	int at = 0;

#define LINE(...) do { if (at < 160) snprintf(lines[at++], 96, __VA_ARGS__); } while (0)
	LINE("S T A T S");
	LINE("%s", "");
	LINE("%s", "");
	/* USA first, then Japan, Europe, the rest (Eric, 2026-12-07), whatever
	 * order the dial has them in */
	for (int k = 0; k < channel_count * 4; k++) {
		int i = k % channel_count;
		char path[PATH_MAX];
		all_time t;

		if (region_rank(&channels[i]) != k / channel_count)
			continue;
		stats_path(path, sizeof path, channels[i].rom);
		stats_read(path, &t);
		LINE("%s %s", channels[i].name, channels[i].region);
		LINE("%s", "");
		at = lines_for_totals(lines, at, 160, &t);
		LINE("%s", "");
		LINE("%s", "");
	}
#undef LINE
	credits_make(lines, at);
	stats_channel_since = now_seconds();
}

/* The guide's frame: the channel (or snow), its OSD, the set over it; drawn,
 * not shown (draw_guide shows it) */
static void draw_guide_frame(bool snow, double t)
{
	glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
	glUseProgram(black_program);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	if (snow || !channel_count) {
		draw_static(t);
	} else if (current == STATS_CHANNEL) {
		draw_credits(t - stats_channel_since);
	} else if (channels[current].title) {
		tube_viewport();
		draw_art(channels[current].title);
	}
	if (channel_count) {
		char line[128];

		snprintf(line, sizeof line, "CH %d", current < channel_count ? channels[current].number : STATS_NUMBER);
		/* just the channel: the title screen says which version it is
		 * (the name under it dropped, Eric, 2026-12-07) */
		draw_osd(line, 26, 22, 4, false);
	} else {
		draw_osd("NO SIGNAL", 0, TUBE_H / 2 - 16, 4, true);
	}
	draw_set_over();
}

static void draw_guide(bool snow, double t)
{
	draw_guide_frame(snow, t);
	show_drawn();
}

/* ---- Input: the pad and the bottom panel's touch ---- */


#define BITS_PER_LONG   (8 * (int)sizeof(long))
#define NLONGS(max)     (((max) + BITS_PER_LONG) / BITS_PER_LONG)
#define BIT_IS_SET(a,b) (((a)[(b) / BITS_PER_LONG] >> ((b) % BITS_PER_LONG)) & 1UL)

static void find_inputs(void)
{
	for (int i = 0; i < 32; i++) {
		unsigned long keys[NLONGS(KEY_MAX)] = { 0 }, abs[NLONGS(ABS_MAX)] = { 0 };
		char path[32];
		int fd;
		bool kept = false;

		snprintf(path, sizeof path, "/dev/input/event%d", i);
		if ((fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
			continue;
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
		ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
		if (pad_fd < 0 && BIT_IS_SET(keys, BTN_SOUTH)) {
			pad_fd = fd;
			kept = true;
		} else if (power_fd < 0 && BIT_IS_SET(keys, KEY_POWER)) {
			power_fd = fd;
			kept = true;
		} else if (volume_fd < 0 && BIT_IS_SET(keys, KEY_VOLUMEUP)) {
			volume_fd = fd;	/* "gpio-keys-volume", as diatom finds it */
			kept = true;
		} else if (touch_fd < 0 && BIT_IS_SET(abs, ABS_MT_POSITION_X)) {
			struct input_absinfo info;

			touch_fd = fd;
			kept = true;
			for (int axis = 0; axis < 2; axis++)
				if (ioctl(fd, EVIOCGABS(axis ? ABS_MT_POSITION_Y : ABS_MT_POSITION_X), &info) == 0 &&
				    info.maximum > info.minimum) {
					touch_min[axis] = info.minimum;
					touch_max[axis] = info.maximum;
				}
		}
		if (!kept)
			close(fd);
	}
	say("pad %s, power key %s, volume keys %s, touch %s (%d..%d x %d..%d)", pad_fd >= 0 ? "yes" : "none",
	    power_fd >= 0 ? "yes" : "none", volume_fd >= 0 ? "yes" : "none", touch_fd >= 0 ? "yes" : "none",
	    touch_min[0], touch_max[0], touch_min[1], touch_max[1]);
}

static void drain_inputs(void)
{
	struct input_event ev[64];

	while (pad_fd >= 0 && read(pad_fd, ev, sizeof ev) > 0) { }
	while (touch_fd >= 0 && read(touch_fd, ev, sizeof ev) > 0) { }
}

enum { NOTHING, NEXT, PREVIOUS, CHOOSE };

/*
 * What the player did, if anything: the d-pad (left and right change channel)
 * and A (EAST, measured: diatom/port/rgdsplus.c) or START to play; on the
 * touch, a swipe across (80 px or more, mostly sideways) changes channel, to
 * the next one for a swipe to the left, as a page turns; a tap (moved less
 * than 30 px, under 0.6 s) on the right third is the next channel, on the
 * left third the one before, and in the middle plays.
 */
static int read_inputs(void)
{
	static double touch_t0;
	static int touch_x0, touch_y0, touch_x, touch_y;
	static bool touching;
	struct input_event ev[64];
	ssize_t n;
	int what = NOTHING;

	while (pad_fd >= 0 && (n = read(pad_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
			if (ev[i].type != EV_KEY || ev[i].value != 1)
				continue;
			if (ev[i].code == BTN_DPAD_RIGHT) what = NEXT;
			else if (ev[i].code == BTN_DPAD_LEFT) what = PREVIOUS;
			else if (ev[i].code == BTN_EAST || ev[i].code == BTN_START) what = CHOOSE;
			else if (ev[i].code == BTN_TR2 || ev[i].code == BTN_TL2)
				level_step(BRIGHTNESS, ev[i].code == BTN_TR2 ? 1 : -1);
		}
	while (touch_fd >= 0 && (n = read(touch_fd, ev, sizeof ev)) > 0)
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
			const struct input_event *e = &ev[i];

			if (e->type == EV_ABS && e->code == ABS_MT_POSITION_X)
				touch_x = (e->value - touch_min[0]) * (int)bottom_mode.hdisplay / (touch_max[0] - touch_min[0] + 1);
			else if (e->type == EV_ABS && e->code == ABS_MT_POSITION_Y)
				touch_y = (e->value - touch_min[1]) * (int)bottom_mode.vdisplay / (touch_max[1] - touch_min[1] + 1);
			else if (e->type == EV_KEY && e->code == BTN_TOUCH && e->value == 1) {
				touching = true;
				touch_t0 = now_seconds();
				touch_x0 = -1;
			} else if (e->type == EV_SYN && e->code == SYN_REPORT && touching && touch_x0 < 0) {
				touch_x0 = touch_x;
				touch_y0 = touch_y;
			} else if (e->type == EV_KEY && e->code == BTN_TOUCH && e->value == 0 && touching) {
				int dx = touch_x - touch_x0, dy = touch_y - touch_y0;

				touching = false;
				if (touch_x0 < 0)
					continue;
				if (abs(dx) >= 80 && abs(dx) > 2 * abs(dy))
					what = dx < 0 ? NEXT : PREVIOUS;
				else if (abs(dx) < 30 && abs(dy) < 30 && now_seconds() - touch_t0 < 0.6) {
					/* a tap: on the right third like a swipe to the left
					 * (the next channel), on the left third the other way,
					 * in the middle to play (Eric, 2026-12-07) */
					int third = (int)bottom_mode.hdisplay / 3;

					what = touch_x0 < third ? PREVIOUS : touch_x0 >= 2 * third ? NEXT : CHOOSE;
				}
			}
		}
	return what;
}

static void remember_channel(void)
{
	FILE *f = fopen(CHANNEL, "w");

	if (f) {
		fprintf(f, "%s\n", current < channel_count ? strrchr(channels[current].rom, '/') + 1 : "STATS");
		fclose(f);
	}
}

/* The next channel up (or down) the dial, round: the versions in number
 * order with STATS where its number puts it */
static int dial_step(int from, int direction)
{
	int order[66], n = 0, at = 0;
	bool stats_placed = false;

	for (int i = 0; i < channel_count && n < 64; i++) {
		if (!stats_placed && channels[i].number > STATS_NUMBER) {
			order[n++] = STATS_CHANNEL;
			stats_placed = true;
		}
		order[n++] = i;
	}
	if (!stats_placed)
		order[n++] = STATS_CHANNEL;
	for (int k = 0; k < n; k++)
		if (order[k] == from)
			at = k;
	return order[(at + direction + n) % n];
}

static void recall_channel(void)
{
	char line[PATH_MAX] = "";
	FILE *f;

	/* nothing remembered: CH 3, USA (Eric, 2026-12-07: USA first) */
	for (int i = 0; i < channel_count; i++)
		if (channels[i].number == 3)
			current = i;
	f = fopen(CHANNEL, "r");

	if (!f)
		return;
	if (fgets(line, sizeof line, f))
		line[strcspn(line, "\n")] = '\0';
	fclose(f);
	for (int i = 0; i < channel_count; i++)
		if (!strcmp(strrchr(channels[i].rom, '/') + 1, line))
			current = i;
	if (!strcmp(line, "STATS") && channel_count)
		current = STATS_CHANNEL;
}

/* A signal to the boot screen's holder (contrapasso-splash, keeping the logo
 * and its fire up): SIGUSR1 to step aside, SIGTERM to end. How many got it. */
static int signal_boot_screen(int signal_number)
{
	DIR *proc = opendir("/proc");
	struct dirent *e;
	int sent = 0;

	while (proc && (e = readdir(proc))) {
		char path[64], comm[64] = "";
		FILE *f;
		pid_t pid = (pid_t)atoi(e->d_name);

		if (pid <= 1 || pid == getpid())
			continue;
		snprintf(path, sizeof path, "/proc/%d/comm", pid);
		if (!(f = fopen(path, "r")))
			continue;
		if (fgets(comm, sizeof comm, f) && !strncmp(comm, "contrapasso-spl", 15) && kill(pid, signal_number) == 0)
			sent++;
		fclose(f);
	}
	if (proc)
		closedir(proc);
	return sent;
}

/*
 * The boot fire, carried on from where the boot screen left it and faded out
 * over the guide (Eric, 2026-12-07: "cross fade the TV and make sure no black
 * flash"). The same fire as contrapasso-splash's (its constants and steps,
 * kept in step with it), from the state it saved as it stepped aside.
 */
#define FIRE_NOW  "/tmp/contrapasso-fire.bin"
#define FIRE_W    512
#define FIRE_H    384
#define FADE_ROWS 120
#define FADE_COOLING 1400
#define BASE_COOLING 165
#define CROSSFADE 0.8		/* seconds */

static uint16_t fire_heat[FIRE_H][FIRE_W + 2];
static uint16_t *fire_cool;
static int fire_extra[FIRE_H];
static uint32_t fire_rgba[256];	/* RGBA in memory order */
static unsigned fire_tick;

static uint32_t fire_xorshift(uint32_t state)
{
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}

static bool fire_start(void)
{
	static const struct { int heat; uint32_t rgb; } ramp[] = {
		{ 0, 0x000000 }, { 22, 0xa81000 }, { 60, 0xf83800 }, { 100, 0xfca044 },
		{ 140, 0xf8b800 }, { 185, 0xf8d878 }, { 220, 0xfce0a8 }, { 245, 0xfcfcfc },
	};
	enum { GX = 6, GY = 36, COLS = FIRE_W / GX + 2, ROWS = FIRE_H / GY + 2 };
	static int coarse[ROWS][COLS];
	static uint8_t data[16 + FIRE_W * FIRE_H];
	uint32_t state = 0x2545F491;
	uint64_t total = 0;
	int mean2;
	FILE *f = fopen(FIRE_NOW, "rb");
	size_t size = f ? fread(data, 1, sizeof data, f) : 0;

	if (f)
		fclose(f);
	if (size != sizeof data || memcmp(data, "CPFIRE01", 8))
		return false;
	fire_tick = data[12] | data[13] << 8 | data[14] << 16 | (unsigned)data[15] << 24;
	for (int y = 0; y < FIRE_H; y++) {
		for (int x = 0; x < FIRE_W; x++)
			fire_heat[y][x + 1] = (uint16_t)(data[16 + y * FIRE_W + x] << 8);
		fire_heat[y][0] = fire_heat[y][1];
		fire_heat[y][FIRE_W + 1] = fire_heat[y][FIRE_W];
	}
	for (int x = 0; x < FIRE_W + 2; x++)
		fire_heat[FIRE_H - 1][x] = 0xffff;
	for (int v = 0; v < 256; v++)
		for (size_t i = 0; i < sizeof ramp / sizeof ramp[0]; i++)
			if (v >= ramp[i].heat) {
				uint32_t c = ramp[i].rgb;

				fire_rgba[v] = 0xff000000u | (c & 0xff) << 16 | (c & 0xff00) | c >> 16;
			}
	for (int y = 0; y < FADE_ROWS; y++)
		fire_extra[y] = (FADE_ROWS - y) * FADE_COOLING / FADE_ROWS;
	if (!fire_cool && !(fire_cool = malloc(sizeof(*fire_cool) * FIRE_W * FIRE_H)))
		return false;
	for (int r = 0; r < ROWS; r++)
		for (int c = 0; c < COLS; c++)
			coarse[r][c] = (state = fire_xorshift(state)) & 255;
	for (int y = 0; y < FIRE_H; y++)
		for (int x = 0; x < FIRE_W; x++) {
			int cy = y / GY, fy = y % GY, cx = x / GX, fx = x % GX;
			int top = coarse[cy][cx] * (GX - fx) + coarse[cy][cx + 1] * fx;
			int bottom = coarse[cy + 1][cx] * (GX - fx) + coarse[cy + 1][cx + 1] * fx;
			int v = (top * (GY - fy) + bottom * fy) / (GX * GY);

			v = v * v * v >> 16;
			fire_cool[y * FIRE_W + x] = (uint16_t)v;
			total += (uint64_t)v;
		}
	mean2 = (int)(2.0 * (double)total / (FIRE_W * FIRE_H));
	if (mean2 <= 0)
		return false;
	for (int i = 0; i < FIRE_W * FIRE_H; i++)
		fire_cool[i] = (uint16_t)(fire_cool[i] * BASE_COOLING * 2 / mean2);
	return true;
}

static void fire_step(void)
{
	unsigned tick = fire_tick++;

	for (int y = 0; y < FIRE_H - 1; y++) {
		const uint16_t *below = fire_heat[y + 1], *below2 = fire_heat[y + 2 < FIRE_H ? y + 2 : FIRE_H - 1];
		const uint16_t *cool = fire_cool + ((y + tick) % FIRE_H) * FIRE_W;
		uint16_t *row = fire_heat[y];

		for (int x = 1; x <= FIRE_W; x++) {
			int v = ((below[x - 1] + below[x] + below[x + 1] + below2[x]) >> 2) - cool[x - 1] - fire_extra[y];

			row[x] = (uint16_t)(v > 0 ? v : 0);
		}
		row[0] = row[1];
		row[FIRE_W + 1] = row[FIRE_W];
	}
}

/* The fire over the guide, fading out; then the boot screen's holder ends */
static void fade_from_fire(void)
{
	uint32_t *rgba = malloc(sizeof(*rgba) * FIRE_W * FIRE_H);
	GLuint texture;
	double start;

	if (!rgba || !fire_start()) {
		free(rgba);
		draw_guide(false, now_seconds());
		return;
	}
	glGenTextures(1, &texture);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	start = now_seconds();
	for (;;) {
		double p = (now_seconds() - start) / CROSSFADE;

		if (p > 1)
			p = 1;
		fire_step();
		fire_step();
		for (int y = 0; y < FIRE_H; y++)
			for (int x = 0; x < FIRE_W; x++)
				rgba[y * FIRE_W + x] = fire_rgba[fire_heat[y][x + 1] >> 8];
		glActiveTexture(GL_TEXTURE3);
		glBindTexture(GL_TEXTURE_2D, texture);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FIRE_W, FIRE_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		draw_guide_frame(false, now_seconds());
		glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
		/* eased: the fire lets go slowly, then quickly */
		art_alpha = (float)(1.0 - p * p * (3 - 2 * p));
		draw_art(texture);
		art_alpha = 1.0f;
		show_drawn();
		if (p >= 1)
			break;
	}
	glDeleteTextures(1, &texture);
	free(rgba);
	unlink(FIRE_NOW);
}

/*
 * Off (Eric, 2026-12-07): both screens freeze, fire starts at the bottom of
 * the bottom one and rises up over the top one, and when its tips are 90% of
 * the way up the top screen, both go off. One fire across the two panels,
 * the top one's cells first: the boot fire's steps and colors, cooled less so
 * it climbs twice as high, and started cold so it rises.
 */
#define BLAZE_W       FIRE_W
#define BLAZE_H       (FIRE_H * 2)
/* How tall the flames burn: a fire this cool settles about (60000 / cooling)
 * rows tall (the boot's 165 reaches 90% of one panel's 384). Not a cold fire
 * climbing, which is a wall (Eric, 2026-12-07: "more like a wall of fire
 * climbing than flames"): flames at the bottom, burning taller and taller. */
#define BLAZE_HEAT    60000
#define BLAZE_FROM    60	/* rows tall at first */
#define BLAZE_TO      780	/* rows tall at the end: past 90% of the top */
#define BLAZE_SECONDS 4.5	/* from one to the other */
#define BLAZE_STEPS   3		/* fire steps a frame */
#define BLAZE_REACH   0.9	/* of the top panel, then off */
#define BLAZE_LIT     22	/* the first color in the ramp that isn't black */

static uint32_t *top_frozen;	/* the top panel as it froze, XRGB */
static uint8_t *shut_pixels;	/* the top panel's buffer while it burns */
static uint32_t shut_fb, shut_pitch, shut_w, shut_h;
static bool top_frozen_shown;

static bool shut_ready(void)
{
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };
	drmModeConnector *c;
	uint8_t *pixels;

	if (shut_pixels)
		return true;
	if (!(c = drmModeGetConnector(card, top_conn)) || !c->count_modes) {
		drmModeFreeConnector(c);
		return false;
	}
	create.width = c->modes[0].hdisplay;
	create.height = c->modes[0].vdisplay;
	create.bpp = 32;
	drmModeFreeConnector(c);
	if (drmIoctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create) ||
	    drmModeAddFB(card, create.width, create.height, 24, 32, create.pitch, create.handle, &shut_fb))
		return false;
	map.handle = create.handle;
	if (drmIoctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) ||
	    (pixels = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset)) == MAP_FAILED)
		return false;
	if (!(top_frozen = calloc((size_t)create.width * create.height, 4)))
		return false;
	shut_w = create.width;
	shut_h = create.height;
	shut_pitch = create.pitch;
	shut_pixels = pixels;
	return true;
}

/* The boot logo, as the top panel shows it between games */
static void freeze_top_from_logo(void)
{
	if (!shut_ready() || !logo_pixels)
		return;
	for (uint32_t y = 0; y < shut_h; y++)
		memcpy(top_frozen + (size_t)y * shut_w, logo_pixels + (size_t)y * logo_pitch, shut_w * 4);
}

/* diatom's frame (a 24-bit BMP, its core's picture) as diatom shows it: the
 * game's 4:3 filling the panel */
static bool freeze_top_from_bmp(const char *path)
{
	uint8_t header[54], *data = NULL;
	FILE *f = fopen(path, "rb");
	int32_t w, h;
	uint32_t offset;
	size_t stride;
	bool bottom_up;

	if (!f)
		return false;
	if (fread(header, 1, sizeof header, f) != sizeof header || header[0] != 'B' || header[1] != 'M' ||
	    header[28] != 24 || !shut_ready())
		goto fail;
	offset = header[10] | header[11] << 8 | header[12] << 16 | (uint32_t)header[13] << 24;
	w = (int32_t)(header[18] | header[19] << 8 | header[20] << 16 | (uint32_t)header[21] << 24);
	h = (int32_t)(header[22] | header[23] << 8 | header[24] << 16 | (uint32_t)header[25] << 24);
	bottom_up = h > 0;
	if (h < 0)
		h = -h;
	if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
		goto fail;
	stride = ((size_t)w * 3 + 3) & ~(size_t)3;
	if (!(data = malloc(stride * h)) || fseek(f, offset, SEEK_SET) || fread(data, 1, stride * h, f) != stride * h)
		goto fail;
	/* where diatom puts it (SETDISPLAY aspect): the panel's height, the
	 * NES's 8:7 pixels, centered; measured 2026-12-07, 256x224 to 1003x768
	 * at 10,0 */
	{
		uint32_t dst_w = (uint32_t)((double)shut_h * w * 8 / (7.0 * h));
		uint32_t dst_x;

		if (dst_w > shut_w)
			dst_w = shut_w;
		dst_x = (shut_w - dst_w) / 2;
		memset(top_frozen, 0, (size_t)shut_w * shut_h * 4);
		for (uint32_t y = 0; y < shut_h; y++) {
			int sy = (int)((uint64_t)y * h / shut_h);
			const uint8_t *row = data + stride * (size_t)(bottom_up ? h - 1 - sy : sy);

			for (uint32_t x = 0; x < dst_w; x++) {
				const uint8_t *p = row + (size_t)((uint64_t)x * w / dst_w) * 3;

				top_frozen[(size_t)y * shut_w + dst_x + x] = (uint32_t)p[2] << 16 | p[1] << 8 | p[0];
			}
		}
	}
	free(data);
	fclose(f);
	return true;
fail:
	free(data);
	fclose(f);
	return false;
}

/* The frozen picture onto the top panel, in the buffer the fire draws in */
static void freeze_top_show(void)
{
	drmModeConnector *c = drmModeGetConnector(card, top_conn);

	if (!shut_pixels || !c || !c->count_modes) {
		drmModeFreeConnector(c);
		return;
	}
	for (uint32_t y = 0; y < shut_h; y++)
		memcpy(shut_pixels + (size_t)y * shut_pitch, top_frozen + (size_t)y * shut_w, shut_w * 4);
	if (drmModeSetCrtc(card, top_crtc, shut_fb, 0, 0, &top_conn, 1, &c->modes[0]) == 0)
		top_frozen_shown = true;
	else
		say("can't freeze the top panel: %s", strerror(errno));
	drmModeFreeConnector(c);
}

/* The bottom panel as it is now: the copy show_drawn keeps; 0 without one */
static GLuint freeze_bottom(void)
{
	last_frame_held = true;
	return last_frame_fbo && shown_bo ? last_frame_tex : 0;
}

static void shut_down_screens(void)
{
	static const struct { int heat; uint32_t rgb; } ramp[] = {
		{ 0, 0x000000 }, { 22, 0xa81000 }, { 60, 0xf83800 }, { 100, 0xfca044 },
		{ 140, 0xf8b800 }, { 185, 0xf8d878 }, { 220, 0xfce0a8 }, { 245, 0xfcfcfc },
	};
	enum { GX = 6, GY = 36, COLS = BLAZE_W / GX + 2, ROWS = BLAZE_H / GY + 2 };
	static uint16_t heat[BLAZE_H][BLAZE_W + 2];
	static int coarse[ROWS][COLS];
	uint32_t xrgb[256], rgba_of[256], state = 0x2545F491;
	uint16_t *cool = malloc(sizeof(*cool) * BLAZE_W * BLAZE_H);
	uint32_t *rgba = malloc(sizeof(*rgba) * BLAZE_W * FIRE_H);
	int steps = BLAZE_STEPS, from = BLAZE_FROM, to = BLAZE_TO;
	double seconds = BLAZE_SECONDS;
	int target = (int)((1.0 - BLAZE_REACH) * FIRE_H), highest_ever = BLAZE_H;
	uint64_t total = 0;
	unsigned tick = 0;
	GLuint frozen, texture;
	double start;

	/* CONTRAPASSO_BLAZE=FROM,TO,SECONDS,STEPS tries others */
	if (getenv("CONTRAPASSO_BLAZE"))
		sscanf(getenv("CONTRAPASSO_BLAZE"), "%d,%d,%lf,%d", &from, &to, &seconds, &steps);
	if (!cool || !rgba || !shut_ready()) {
		free(cool);
		free(rgba);
		return;
	}
	if (!top_frozen_shown) {
		freeze_top_from_logo();
		freeze_top_show();
	}
	frozen = freeze_bottom();

	for (int v = 0; v < 256; v++)
		for (size_t i = 0; i < sizeof ramp / sizeof ramp[0]; i++)
			if (v >= ramp[i].heat) {
				uint32_t c = ramp[i].rgb;

				xrgb[v] = c;
				rgba_of[v] = v < BLAZE_LIT ? 0 : 0xff000000u | (c & 0xff) << 16 | (c & 0xff00) | c >> 16;
			}
	/* the boot fire's cooling: a smooth noise */
	for (int r = 0; r < ROWS; r++)
		for (int c = 0; c < COLS; c++)
			coarse[r][c] = (state = fire_xorshift(state)) & 255;
	for (int y = 0; y < BLAZE_H; y++)
		for (int x = 0; x < BLAZE_W; x++) {
			int cy = y / GY, fy = y % GY, cx = x / GX, fx = x % GX;
			int top = coarse[cy][cx] * (GX - fx) + coarse[cy][cx + 1] * fx;
			int bottom = coarse[cy + 1][cx] * (GX - fx) + coarse[cy + 1][cx + 1] * fx;
			int v = (top * (GY - fy) + bottom * fy) / (GX * GY);

			v = v * v * v >> 16;
			cool[y * BLAZE_W + x] = (uint16_t)v;
			total += (uint64_t)v;
		}
	/* the noise, its mean 256: each step scales it to the cooling of the
	 * moment */
	if (total)
		for (int i = 0; i < BLAZE_W * BLAZE_H; i++) {
			uint64_t v = (uint64_t)cool[i] * 256 * BLAZE_W * BLAZE_H / total;

			cool[i] = (uint16_t)(v > 65535 ? 65535 : v);
		}
	memset(heat, 0, sizeof heat);
	for (int x = 0; x < BLAZE_W + 2; x++)
		heat[BLAZE_H - 1][x] = 0xffff;

	glGenTextures(1, &texture);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	/* the flames at the bottom before anything shows: settled, not a front */
	{
		int cooling256 = BLAZE_HEAT * 256 / from;

		for (int s = 0; s < from * 2; s++, tick++)
			for (int y = BLAZE_H - from * 2; y < BLAZE_H - 1; y++) {
				const uint16_t *below = heat[y + 1], *below2 = heat[y + 2 < BLAZE_H ? y + 2 : BLAZE_H - 1];
				const uint16_t *c = cool + ((y + tick) % BLAZE_H) * BLAZE_W;
				uint16_t *row = heat[y];

				for (int x = 1; x <= BLAZE_W; x++) {
					int v = ((below[x - 1] + below[x] + below[x + 1] + below2[x]) >> 2) -
						(int)((int64_t)c[x - 1] * cooling256 >> 16);

					row[x] = (uint16_t)(v > 0 ? v : 0);
				}
				row[0] = row[1];
				row[BLAZE_W + 1] = row[BLAZE_W];
			}
	}

	start = now_seconds();
	for (;;) {
		int highest = BLAZE_H;
		double p = (now_seconds() - start) / seconds;
		/* how tall now: eased in, so it starts as a fire, then rises */
		double tall = from + (to - from) * (p < 1 ? p * p * (3 - 2 * p) : 1);
		int cooling256 = (int)(BLAZE_HEAT * 256 / tall);

		for (int s = 0; s < steps; s++, tick++)
			for (int y = 0; y < BLAZE_H - 1; y++) {
				const uint16_t *below = heat[y + 1], *below2 = heat[y + 2 < BLAZE_H ? y + 2 : BLAZE_H - 1];
				const uint16_t *c = cool + ((y + tick) % BLAZE_H) * BLAZE_W;
				uint16_t *row = heat[y];

				for (int x = 1; x <= BLAZE_W; x++) {
					int v = ((below[x - 1] + below[x] + below[x + 1] + below2[x]) >> 2) -
						(int)((int64_t)c[x - 1] * cooling256 >> 16);

					row[x] = (uint16_t)(v > 0 ? v : 0);
				}
				row[0] = row[1];
				row[BLAZE_W + 1] = row[BLAZE_W];
			}
		for (int y = 0; y < BLAZE_H && highest == BLAZE_H; y++)
			for (int x = 1; x <= BLAZE_W; x++)
				if (heat[y][x] >> 8 >= BLAZE_LIT) {
					highest = y;
					break;
				}
		if (highest < highest_ever)
			highest_ever = highest;

		/* the top panel: fire where it's lit, the frozen picture where it
		 * isn't; only the rows the fire has ever reached */
		for (int y = highest_ever < FIRE_H ? highest_ever : FIRE_H; y < FIRE_H; y++)
			for (int k = 0; k < 2 && (uint32_t)(y * 2 + k) < shut_h; k++) {
				uint32_t *out = (uint32_t *)(shut_pixels + (size_t)(y * 2 + k) * shut_pitch);
				const uint32_t *under = top_frozen + (size_t)(y * 2 + k) * shut_w;

				for (int x = 0; x < BLAZE_W && (uint32_t)x * 2 + 1 < shut_w; x++) {
					int v = heat[y][x + 1] >> 8;

					out[x * 2] = v >= BLAZE_LIT ? xrgb[v] : under[x * 2];
					out[x * 2 + 1] = v >= BLAZE_LIT ? xrgb[v] : under[x * 2 + 1];
				}
			}

		/* the bottom panel: the frozen picture, the fire over it */
		for (int y = 0; y < FIRE_H; y++)
			for (int x = 0; x < BLAZE_W; x++)
				rgba[y * BLAZE_W + x] = rgba_of[heat[FIRE_H + y][x + 1] >> 8];
		glViewport(0, 0, bottom_mode.hdisplay, bottom_mode.vdisplay);
		glUseProgram(black_program);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		if (frozen)
			draw_art(frozen);
		else
			draw_set_over();
		glActiveTexture(GL_TEXTURE3);
		glBindTexture(GL_TEXTURE_2D, texture);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, BLAZE_W, FIRE_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		draw_art(texture);
		show_drawn();

		if (highest <= target || now_seconds() - start > seconds + 6.0) {
			say("off: the fire %.0f%% up the top panel after %.1f s",
			    100.0 * (FIRE_H - (highest < FIRE_H ? highest : FIRE_H)) / FIRE_H, now_seconds() - start);
			break;
		}
	}
	/* and off */
	drmModeSetCrtc(card, top_crtc, 0, 0, 0, NULL, 0, NULL);
	drmModeSetCrtc(card, bottom_crtc, 0, 0, 0, NULL, 0, NULL);
	free(cool);
	free(rgba);
}

/*
 * The CPU's governor (Eric, 2026-12-07: "we should not need to make this
 * thing run at top speed on NES"). The kernel boots with performance, the top
 * clock always, which the boot's speed wants; once the guide's up, schedutil,
 * which clocks the four cores (one policy) to the work and down to 408 MHz
 * between. CONTRAPASSO_GOVERNOR tries another.
 */
#define GOVERNOR "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor"

static void set_governor(const char *name)
{
	FILE *f = fopen(GOVERNOR, "w");

	if (!f || fputs(name, f) < 0)
		say("can't set the governor to %s", name);
	if (f)
		fclose(f);
}

static double uptime(void)
{
	double up = 0;
	FILE *f = fopen("/proc/uptime", "r");

	if (f) {
		if (fscanf(f, "%lf", &up) != 1)
			up = 0;
		fclose(f);
	}
	return up;
}

/* The display, without taking it yet: the panels, the bottom one's GL, the
 * top one's logo, everything drawn with. None of it needs to be master. */
static bool prepare_display(void)
{
	card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (card < 0) {
		say("no display: %s", strerror(errno));
		return false;
	}
	drmSetClientCap(card, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
	if (!find_panels()) {
		say("didn't find both panels");
		return false;
	}
	if (!gl_start()) {
		say("no GL on the bottom panel");
		return false;
	}
	logo_make();
	return true;
}

/*
 * The display taken. From the boot screen's holder (handover): it saves its
 * fire and steps aside without closing (SIGUSR1), so its frames stay on the
 * panels until these replace them, no black between; it's ended once the
 * fire's faded (fade_from_fire, then SIGTERM). Otherwise it's ended now.
 */
static bool acquire_display(bool handover)
{
	double until = now_seconds() + 3.0;

	if (!handover || !signal_boot_screen(SIGUSR1))
		signal_boot_screen(SIGTERM);
	while (drmSetMaster(card) != 0 && now_seconds() < until)
		usleep(5000);
	if (drmSetMaster(card) != 0) {
		say("can't hold the display: %s", strerror(errno));
		return false;
	}
	logo_show();
	return true;
}

static void wait_for_data(void)
{
	for (int i = 0; i < 100; i++) {
		char mounts[8192] = "";
		FILE *f = fopen("/proc/mounts", "r");
		size_t n = f ? fread(mounts, 1, sizeof mounts - 1, f) : 0;

		if (f)
			fclose(f);
		mounts[n] = '\0';
		if (strstr(mounts, " /data "))
			return;
		usleep(50000);
	}
}

int main(void)
{
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, SIG_IGN);
	find_jack();

	/* The guide: after boot, until shut down */
	wait_for_data();
	levels_start();
	load_channels();
	load_clips();
	while (uptime() < TAKE_OVER_AT && !terminate)
		usleep(50000);
	if (terminate || !prepare_display())
		return 1;
	load_titles();
	recall_channel();
	if (current == STATS_CHANNEL)
		stats_channel_make();
	find_inputs();
	if (!acquire_display(true))
		return 1;
	/* the boot fire fades into the guide; the holder's done after */
	fade_from_fire();
	signal_boot_screen(SIGTERM);
	/* booted: the clock to the work from here */
	set_governor(getenv("CONTRAPASSO_GOVERNOR") ? getenv("CONTRAPASSO_GOVERNOR") : "schedutil");
	drain_inputs();

	{
		double snow_until = 0;
		int snow_frames = 0;	/* static still owed, whatever the clock says */
		bool dirty = true;

		while (!terminate) {
			struct pollfd wait[4] = { { .fd = pad_fd, .events = POLLIN }, { .fd = touch_fd, .events = POLLIN },
						  { .fd = power_fd, .events = POLLIN }, { .fd = volume_fd, .events = POLLIN } };
			double now = now_seconds();
			bool snow = now < snow_until || snow_frames > 0;
			/* a level's bar up: looked at until it's off */
			bool volume_up = now < bar_until + 0.1;
			int what;

			/* no versions on the card: NO SIGNAL, over snow that moves, as a
			 * TV's does (Eric, 2026-12-07: it stood still) */
			bool no_signal = !channel_count;

			if (dirty || snow || no_signal || (current == STATS_CHANNEL && channel_count)) {
				draw_guide(snow, now);
				if (snow_frames > 0)
					snow_frames--;
				dirty = snow;
				if (!snow && now >= snow_until && snow_until)
					snow_until = 0;
			}
			poll(wait, 4, snow || no_signal || volume_up || current == STATS_CHANNEL ? 16 : 250);
			if (power_pressed())
				break;
			volume_keys();
			what = read_inputs();
			if (!channel_count || what == NOTHING) {
				if (snow_until && now_seconds() >= snow_until && !snow_frames) {
					snow_until = 0;
					dirty = true;
				}
				continue;
			}
			if (what == NEXT || what == PREVIOUS) {
				/* the versions, then STATS, round */
				current = dial_step(current, what == NEXT ? 1 : -1);
				if (current == STATS_CHANNEL)
					stats_channel_make();
				/* remembered first: a write to the card can stall
				 * longer than the static lasts, which then never
				 * showed (Eric, 2026-12-07: "sometimes there is no
				 * static between screen swipes"); and at least a few
				 * frames of it, whatever the clock */
				remember_channel();
				snow_until = now_seconds() + 0.35;
				snow_frames = 8;
				dirty = true;
			} else if (what == CHOOSE && current < channel_count) {
				remember_channel();
				play(channels[current].rom);
				if (powering_off)
					break;
				/* back to the guide: the top panel's logo again, and
				 * whatever was pressed in the game forgotten */
				logo_show();
				drain_inputs();
				dirty = true;
			}
		}
	}
	/* The power button: off, through init, which runs inittab's shutdown
	 * (/data unmounted cleanly) */
	if (powering_off) {
		say("powering off");
		sync();
		/* the fire across both panels is the heaviest thing here */
		set_governor("performance");
		shut_down_screens();
		sync();
		execl("/sbin/poweroff", "poweroff", (char *)NULL);
	}
	return 0;
}
