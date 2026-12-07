/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * contrapasso-splash: the RG DS Plus's boot screen, with how long the boot took.
 *
 * Started by the kernel as init, ahead of busybox's init, which it then
 * becomes in the same process (see done()): the picture waits neither for
 * busybox to start nor for any of inittab. The first picture goes straight
 * into /dev/fb0, writes only (plastron's splash, which drew into the
 * framebuffer pixel by pixel, took a quarter of a second); updates are drawn
 * into ordinary memory and copied in one go. fbdev mirrors fb0 onto both
 * panels, and what's drawn there stays after this exits.
 *
 * Then it forks, so init carries on at once, and the background half fills in
 * the readout as the boot gets there:
 *
 *   picture  both panels lit. The kernel powers them up in the background
 *            (patch 0002) and logs "xylem: panels on" when the last one is
 *            done; read from /dev/kmsg. If the panels were on before this
 *            drew, the picture is when it drew.
 *   ssh up   dropbear running (its pid file exists): reachable over the cable.
 *
 * Times are on the ARM generic counter, which starts just before U-Boot (its
 * bootstage stamps are on the same counter, U-Boot proper at 7 ms), so they
 * read from U-Boot's start; the boot ROM, DDR init and SPL come before it. The
 * split uses U-Boot's start_kernel stamp from /proc/device-tree/bootstage,
 * read by the background half once init has mounted /proc.
 * The result also goes to the kernel log, as "contrapasso-splash: ...".
 *
 * Contrapasso's picture (2026-12-07): with /usr/share/contrapasso/splash.bin
 * on the card (the boot logo, made on the Mac by local/boot-logo/
 * make-splash.py), each panel gets its own picture instead: the real-letter
 * word and ATONE FOR YOUR SINS on black on top, and fire below, burning
 * (fire.bin its starting state). fbdev mirrors one
 * framebuffer onto both panels, so this takes the display (DRM master) and
 * sets each panel to a buffer of its own. The background half keeps the
 * display once the readout's done, or fbdev would put its own picture back:
 * it holds it until the TV takes the display over (SIGUSR1, then SIGTERM).
 * Run by hand rather than as init, it draws the same and holds it the same
 * way. Without the file, or if anything about the display isn't as
 * expected, it's the text picture above, as before.
 */
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define BACKGROUND 0x000000	/* the framebuffer starts black: see show_first() */
#define LOGO       0x7fd18b
#define TEXT       0xb8c4bc
#define DIM        0x5f6b64

/* Seconds on the ARM generic counter */
static double counter_s(void)
{
	uint64_t count, freq;

	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(count));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	return (double)count / freq;
}

/* Seconds since the kernel's clock started, as the kernel log counts them */
static double kernel_s(void)
{
	struct timespec now;

	clock_gettime(CLOCK_BOOTTIME, &now);
	return now.tv_sec + now.tv_nsec / 1e9;
}

/*
 * U-Boot's start_kernel stamp, in seconds on the counter; -1 if missing. U-Boot
 * (u-boot/0018) leaves its bootstage records in the device tree as one string,
 * /bootstage/records: "name=us;" each.
 */
static double start_kernel_s(void)
{
	char records[8192], *p;
	FILE *f = fopen("/proc/device-tree/bootstage/records", "r");
	size_t n;

	if (!f)
		return -1;
	n = fread(records, 1, sizeof(records) - 1, f);
	fclose(f);
	records[n] = 0;
	for (p = records; (p = strstr(p, "start_kernel=")); p++)
		if (p == records || p[-1] == ';')
			return strtoul(p + strlen("start_kernel="), NULL, 10) / 1e6;
	return -1;
}

/*
 * A 5x7 font: each glyph is seven rows, five bits each, the leftmost column
 * in the top bit. Capitals, digits, a little punctuation, the logo's
 * lowercase, and s for seconds.
 */
static const struct {
	char c;
	uint8_t rows[7];
} font[] = {
	{' ', {0, 0, 0, 0, 0, 0, 0}},
	{'.', {0, 0, 0, 0, 0, 0x0c, 0x0c}},
	{':', {0, 0x0c, 0x0c, 0, 0x0c, 0x0c, 0}},
	{'-', {0, 0, 0, 0x1f, 0, 0, 0}},
	{'0', {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}},
	{'1', {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}},
	{'2', {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}},
	{'3', {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e}},
	{'4', {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}},
	{'5', {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e}},
	{'6', {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}},
	{'7', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
	{'8', {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}},
	{'9', {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c}},
	{'A', {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
	{'B', {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}},
	{'C', {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}},
	{'D', {0x1c, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1c}},
	{'E', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}},
	{'F', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}},
	{'G', {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f}},
	{'H', {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
	{'I', {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}},
	{'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0c}},
	{'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
	{'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}},
	{'M', {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11}},
	{'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}},
	{'O', {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
	{'P', {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}},
	{'Q', {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}},
	{'R', {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}},
	{'S', {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e}},
	{'T', {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
	{'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
	{'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}},
	{'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a}},
	{'X', {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}},
	{'Y', {0x11, 0x11, 0x11, 0x0a, 0x04, 0x04, 0x04}},
	{'Z', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}},
	{'e', {0, 0, 0x0e, 0x11, 0x1f, 0x10, 0x0e}},
	{'l', {0x0c, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}},
	{'m', {0, 0, 0x1a, 0x15, 0x15, 0x11, 0x11}},
	{'s', {0, 0, 0x0e, 0x10, 0x0e, 0x01, 0x1e}},
	{'x', {0, 0, 0x11, 0x0a, 0x04, 0x0a, 0x11}},
	{'y', {0, 0, 0x11, 0x11, 0x0f, 0x01, 0x0e}},
};

static uint32_t *image;
static int width, height;

/* Where fill() draws, and which rows and columns it has drawn on */
#define MAX_ROWS 4096
static uint32_t *canvas;
static int canvas_stride;	/* in pixels */
static unsigned char row_drawn[MAX_ROWS];
static int drawn_left = 1 << 30, drawn_right = -1;

static void fill(int x, int y, int w, int h, uint32_t color)
{
	for (int row = y; row < y + h && row < height; row++) {
		if (row < 0)
			continue;
		for (int col = x; col < x + w && col < width; col++)
			if (col >= 0)
				canvas[row * canvas_stride + col] = color;
		if (row < MAX_ROWS)
			row_drawn[row] = 1;
	}
	if (x < drawn_left)
		drawn_left = x < 0 ? 0 : x;
	if (x + w - 1 > drawn_right)
		drawn_right = x + w - 1 < width ? x + w - 1 : width - 1;
}

static int text_width(const char *s, int scale)
{
	int n = strlen(s);

	return n ? (n * 6 - 1) * scale : 0;
}

/* One line of text, centered across the screen, its top at y */
static void text(int y, int scale, uint32_t color, const char *s)
{
	int x = (width - text_width(s, scale)) / 2;

	for (; *s; s++, x += 6 * scale) {
		const uint8_t *rows = NULL;

		for (size_t i = 0; i < sizeof(font) / sizeof(font[0]); i++)
			if (font[i].c == *s)
				rows = font[i].rows;
		if (!rows)
			continue;
		for (int r = 0; r < 7; r++)
			for (int c = 0; c < 5; c++)
				if (rows[r] & (0x10 >> c))
					fill(x + c * scale, y + r * scale, scale, scale, color);
	}
}

struct times {
	double uboot;   /* U-Boot's start_kernel stamp */
	double init;    /* when this started, right after init did */
	double picture; /* both panels lit, or -1 */
	double ssh;     /* dropbear running, or -1 */
};

static void seconds(char *out, size_t size, const char *label, double t)
{
	if (t < 0)
		snprintf(out, size, "%s ...", label);
	else
		snprintf(out, size, "%s %.2f s", label, t);
}

static void render(const struct times *t, int clear)
{
	char line[128], a[48], b[48];

	if (clear)
		fill(0, 0, width, height, BACKGROUND);
	text(260, 14, LOGO, "CONTRAPASSO");

	seconds(a, sizeof(a), "PICTURE", t->picture);
	seconds(b, sizeof(b), "SSH UP", t->ssh);
	snprintf(line, sizeof(line), "%s     %s", a, b);
	text(520, 4, TEXT, line);

	if (t->uboot > 0)
		snprintf(line, sizeof(line), "U-BOOT %.2f s   KERNEL %.2f s   INIT %.2f s",
			 t->uboot, t->init - t->uboot,
			 t->picture > 0 ? t->picture - t->init : 0);
	else
		snprintf(line, sizeof(line), "KERNEL AND U-BOOT %.2f s", t->init);
	text(590, 3, TEXT, line);

	text(650, 2, DIM, "SECONDS FROM U-BOOT START");
}

/*
 * Updates: drawn into ordinary memory and copied to the framebuffer in one
 * go, so the readout doesn't flicker as it changes.
 */
static void show(const struct times *t, uint8_t *fb, int stride)
{
	if (!image && !(image = malloc((size_t)width * height * 4)))
		return;
	canvas = image;
	canvas_stride = width;
	render(t, 1);
	for (int row = 0; row < height; row++)
		memcpy(fb + (size_t)row * stride, image + (size_t)row * width, (size_t)width * 4);
}

/*
 * The first picture. The kernel hands over the framebuffer zeroed, black, and
 * the background is black, so only the rows with text change: drawn into
 * ordinary memory (zeroed by the kernel too, and only the pages touched get
 * faulted in), then copied into the framebuffer, just the rows with text and
 * just the columns it spans. The framebuffer is uncached, so 45,000
 * single-pixel writes into it took 5.5 ms, and copying whole rows from the
 * logo to the last line (1.7 MB) took as long. (Drawing the whole frame into
 * memory and copying all of it, as updates do, cost about 6 ms more.)
 */
static void show_first(const struct times *t, uint8_t *fb, int stride)
{
	if (BACKGROUND != 0 || !(image = calloc((size_t)width * height, 4))) {
		show(t, fb, stride);
		return;
	}
	canvas = image;
	canvas_stride = width;
	render(t, 0);
	for (int row = 0; row < height && row < MAX_ROWS; row++)
		if (row_drawn[row] && drawn_right >= drawn_left)
			memcpy(fb + (size_t)row * stride + (size_t)drawn_left * 4,
			       image + (size_t)row * width + drawn_left,
			       (size_t)(drawn_right - drawn_left + 1) * 4);
}

/* The kernel log time of "xylem: panels on", or -1 if it isn't there yet */
static double panels_on(int kmsg)
{
	char record[1024];
	ssize_t n;

	while ((n = read(kmsg, record, sizeof(record) - 1)) > 0) {
		unsigned long long usec;

		record[n] = 0;
		if (strstr(record, "xylem: panels on") &&
		    sscanf(record, "%*u,%*u,%llu", &usec) == 1)
			return usec / 1e6;
	}
	return -1;
}

/*
 * The boot logo (see the top of the file). The top panel's picture is a grid
 * of palette indexes, run-length coded, each cell `scale` pixels square
 * (local/boot-logo/make-splash.py says the format). Each row is built in
 * ordinary memory and copied into the panel's buffer `scale` times: the
 * buffers are write-combined, slow to write a pixel at a time. The bottom
 * panel is the fire, from the state it was saved in (fire.bin, below).
 */
#define SPLASH_DATA "/usr/share/contrapasso/splash.bin"
#define FIRE_DATA   "/usr/share/contrapasso/fire.bin"

/* What kms_show set up: per panel (0 the top, 1 the bottom), its CRTC and
 * buffers, the first the one shown; the bottom gets a second for the fire */
static struct {
	uint32_t crtc, connector;
	drmModeModeInfo mode;
	uint32_t fb[2], pitch;
	uint8_t *pixels[2];
} panel[2];

static int read_u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t read_u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* The picture into a buffer; 0 if the data runs short or overruns */
static int decode_panel(const uint8_t *runs, uint32_t length, const uint32_t *palette, int colors,
			int grid_w, int grid_h, int scale, uint8_t *pixels, uint32_t pitch)
{
	uint32_t row[4096];
	uint32_t at = 0;
	int run_left = 0, color = 0;

	if (grid_w * scale > 4096)
		return 0;
	for (int gy = 0; gy < grid_h; gy++) {
		for (int gx = 0; gx < grid_w; gx++) {
			if (!run_left) {
				if (at + 3 > length || runs[at] >= colors)
					return 0;
				color = runs[at];
				run_left = read_u16(runs + at + 1);
				at += 3;
				if (!run_left)
					return 0;
			}
			for (int k = 0; k < scale; k++)
				row[gx * scale + k] = palette[color];
			run_left--;
		}
		for (int k = 0; k < scale; k++)
			memcpy(pixels + (size_t)(gy * scale + k) * pitch, row, (size_t)grid_w * scale * 4);
	}
	return at == length && !run_left;
}

/*
 * The fire, on the bottom panel (tuned on the Mac with local/boot-logo/fire/
 * fire-tune.c, the same code, 2026-12-07; first tried across both panels in
 * real/fire.py): a 512x384 heat buffer, each cell 2x2 on the panel. The
 * bottom row is held at full heat. Each step, every cell becomes the average
 * of the three cells below it and the one two below, less the cooling read
 * from a map of soft, tall blobs that scrolls up with the flames, so the fire
 * breaks into tongues; more cooling over the top rows makes the tips die out
 * on their own, the tallest about 95% up and most nearer 85% (Eric: "tips of
 * flames reaching like 90% of screen"). Heat is 8.8 fixed point; its high byte
 * picks the color. Two steps a frame, 30 frames a second, each drawn into the
 * other buffer and page-flipped.
 *
 * It starts from fire.bin, a state saved after 900 steps, so it's burning from
 * the first frame (each cell's high byte; the low bytes start at 0). Without
 * the file it warms up first, after the boot's done, behind the black panel.
 */
#define FIRE_W   512
#define FIRE_H   384
#define FADE     120		/* the top rows, cooled more the higher they are */
#define FADE_COOLING 1400	/* that extra cooling at the very top, 1/256ths */
#define BASE_COOLING 165	/* the average loss a row, 1/256ths: the fire's height */
#define WARMUP   900		/* steps to a full fire, when there's no fire.bin */

static uint16_t heat[FIRE_H][FIRE_W + 2];
static uint16_t *cool_map;	/* FIRE_H x FIRE_W */
static int cool_extra[FIRE_H];
static uint32_t fire_color[256];
static unsigned fire_tick;
static int fire_loaded;

static uint32_t xorshift(uint32_t state)
{
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}

/* The colors, which the first frame needs; the cooling map (fire_cooling)
 * only the steps after it, so it's made in the background half, after the
 * picture's up (it cost the picture 28 ms, 2026-12-07) */
static int fire_cooling(void);

static void fire_colors(void)
{
	/* coolest to hottest, from the heat each color starts at: dark red tips,
	 * red, orange and yellow through the body, white only at the base */
	static const struct { int heat; uint32_t rgb; } ramp[] = {
		{ 0, 0x000000 }, { 22, 0xa81000 }, { 60, 0xf83800 }, { 100, 0xfca044 },
		{ 140, 0xf8b800 }, { 185, 0xf8d878 }, { 220, 0xfce0a8 }, { 245, 0xfcfcfc },
	};

	for (int v = 0; v < 256; v++)
		for (size_t i = 0; i < sizeof ramp / sizeof ramp[0]; i++)
			if (v >= ramp[i].heat)
				fire_color[v] = ramp[i].rgb;
	for (int x = 0; x < FIRE_W + 2; x++)
		heat[FIRE_H - 1][x] = 0xffff;
}

static int fire_cooling(void)
{
	enum { GX = 6, GY = 36, COLS = FIRE_W / GX + 2, ROWS = FIRE_H / GY + 2 };
	static int coarse[ROWS][COLS];
	uint32_t state = 0x2545F491;
	uint64_t total = 0;
	int mean2;

	for (int y = 0; y < FADE; y++)
		cool_extra[y] = (FADE - y) * FADE_COOLING / FADE;

	/* the cooling map: random values on a coarse grid, 6 cells across and
	 * 36 down, smoothly interpolated, cubed to sharpen it, then scaled to
	 * BASE_COOLING on average */
	if (!cool_map && !(cool_map = malloc(sizeof(*cool_map) * FIRE_W * FIRE_H)))
		return 0;
	for (int r = 0; r < ROWS; r++)
		for (int c = 0; c < COLS; c++)
			coarse[r][c] = (state = xorshift(state)) & 255;
	for (int y = 0; y < FIRE_H; y++) {
		int cy = y / GY, fy = y % GY;

		for (int x = 0; x < FIRE_W; x++) {
			int cx = x / GX, fx = x % GX;
			int top = coarse[cy][cx] * (GX - fx) + coarse[cy][cx + 1] * fx;
			int bottom = coarse[cy + 1][cx] * (GX - fx) + coarse[cy + 1][cx + 1] * fx;
			int v = (top * (GY - fy) + bottom * fy) / (GX * GY);

			v = v * v * v >> 16;
			cool_map[y * FIRE_W + x] = (uint16_t)v;
			total += (uint64_t)v;
		}
	}
	mean2 = (int)(2.0 * (double)total / (FIRE_W * FIRE_H));
	if (mean2 <= 0)
		return 0;
	for (int i = 0; i < FIRE_W * FIRE_H; i++)
		cool_map[i] = (uint16_t)(cool_map[i] * BASE_COOLING * 2 / mean2);
	return 1;
}

/* The saved state, if there is one: "CPFIRE01", width, height, the step
 * count, then a byte of heat a cell */
static void fire_load(void)
{
	static uint8_t data[16 + FIRE_W * FIRE_H];
	FILE *f = fopen(FIRE_DATA, "rb");
	size_t size;

	if (!f)
		return;
	size = fread(data, 1, sizeof(data), f);
	fclose(f);
	if (size != sizeof(data) || memcmp(data, "CPFIRE01", 8) || read_u16(data + 8) != FIRE_W ||
	    read_u16(data + 10) != FIRE_H)
		return;
	fire_tick = read_u32(data + 12);
	for (int y = 0; y < FIRE_H; y++) {
		for (int x = 0; x < FIRE_W; x++)
			heat[y][x + 1] = (uint16_t)(data[16 + y * FIRE_W + x] << 8);
		heat[y][0] = heat[y][1];
		heat[y][FIRE_W + 1] = heat[y][FIRE_W];
	}
	for (int x = 0; x < FIRE_W + 2; x++)
		heat[FIRE_H - 1][x] = 0xffff;
	fire_loaded = 1;
}

/* One step, top to bottom, so each row reads the rows below as they were */
static void fire_step(void)
{
	unsigned tick = fire_tick++;

	for (int y = 0; y < FIRE_H - 1; y++) {
		const uint16_t *below = heat[y + 1], *below2 = heat[y + 2 < FIRE_H ? y + 2 : FIRE_H - 1];
		const uint16_t *cool = cool_map + ((y + tick) % FIRE_H) * FIRE_W;
		uint16_t *row = heat[y];
		int extra = cool_extra[y];

		for (int x = 1; x <= FIRE_W; x++) {
			int v = ((below[x - 1] + below[x] + below[x + 1] + below2[x]) >> 2) - cool[x - 1] - extra;

			row[x] = (uint16_t)(v > 0 ? v : 0);
		}
		row[0] = row[1];
		row[FIRE_W + 1] = row[FIRE_W];
	}
}

/* The fire into the bottom panel's buffer `b`: a row of pixels built in
 * ordinary memory, copied in twice (each cell is two rows tall) */
static void fire_draw(int b)
{
	uint32_t line[FIRE_W * 2];

	for (int y = 0; y < FIRE_H; y++) {
		uint8_t *at = panel[1].pixels[b] + (size_t)y * 2 * panel[1].pitch;

		for (int x = 0; x < FIRE_W; x++)
			line[x * 2] = line[x * 2 + 1] = fire_color[heat[y][x + 1] >> 8];
		memcpy(at, line, sizeof line);
		memcpy(at + panel[1].pitch, line, sizeof line);
	}
}

static int flip_pending;

/*
 * The handover to the TV (contrapasso-tv), without black between: on SIGUSR1
 * the fire's state is saved where the TV carries it on from (/tmp), and the
 * display's given up without closing it (drmDropMaster): closing the last
 * handle has Linux put its own framebuffer back, black, until the TV draws;
 * dropping master leaves these frames on the panels for the TV to replace.
 * Then this waits for SIGTERM, once the TV's drawn.
 */
#define FIRE_NOW "/tmp/contrapasso-fire.bin"
static volatile sig_atomic_t handover;

static void on_handover(int signal_number)
{
	(void)signal_number;
	handover = 1;
}

static void fire_save(void)
{
	static uint8_t data[16 + FIRE_W * FIRE_H];
	FILE *f;

	memcpy(data, "CPFIRE01", 8);
	data[8] = FIRE_W & 255; data[9] = FIRE_W >> 8; data[10] = FIRE_H & 255; data[11] = FIRE_H >> 8;
	data[12] = fire_tick & 255; data[13] = fire_tick >> 8 & 255;
	data[14] = fire_tick >> 16 & 255; data[15] = fire_tick >> 24;
	for (int y = 0; y < FIRE_H; y++)
		for (int x = 0; x < FIRE_W; x++)
			data[16 + y * FIRE_W + x] = (uint8_t)(heat[y][x + 1] >> 8);
	if ((f = fopen(FIRE_NOW ".part", "wb"))) {
		fwrite(data, 1, sizeof data, f);
		fclose(f);
		rename(FIRE_NOW ".part", FIRE_NOW);
	}
}

static void flip_done(int fd, unsigned int frame, unsigned int sec, unsigned int usec, void *data)
{
	(void)fd, (void)frame, (void)sec, (void)usec, (void)data;
	flip_pending = 0;
}

/* A buffer for a panel: its framebuffer and its pixels; 0 on failure */
static int make_buffer(int card, int width, int height, uint32_t *fb, uint8_t **pixels, uint32_t *pitch)
{
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };

	create.width = width;
	create.height = height;
	create.bpp = 32;
	if (drmIoctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create) ||
	    drmModeAddFB(card, create.width, create.height, 24, 32, create.pitch, create.handle, fb))
		return 0;
	map.handle = create.handle;
	if (drmIoctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) ||
	    (*pixels = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset)) == MAP_FAILED)
		return 0;
	*pitch = create.pitch;
	return 1;
}

/* Both panels' pictures set; the display's descriptor (master), or -1 */
static int kms_show(void)
{
	static uint8_t data[1 << 20];
	uint32_t palette[256];
	size_t size;
	FILE *f = fopen(SPLASH_DATA, "rb");
	drmModeRes *res;
	int card, colors, top_w, top_h, top_scale, shown = 0;
	const uint8_t *top_runs;
	uint32_t top_length;

	if (!f)
		return -1;
	size = fread(data, 1, sizeof(data), f);
	fclose(f);
	if (size < 9 || memcmp(data, "CPSPLSH2", 8))
		return -1;
	colors = data[8];
	if (9 + (size_t)colors * 3 + 9 > size)
		return -1;
	for (int i = 0; i < colors; i++)
		palette[i] = (uint32_t)data[9 + i * 3] << 16 | data[10 + i * 3] << 8 | data[11 + i * 3];
	{
		const uint8_t *at = data + 9 + colors * 3;

		top_w = read_u16(at);
		top_h = read_u16(at + 2);
		top_scale = at[4];
		top_length = read_u32(at + 5);
		top_runs = at + 9;
		if (!top_scale || top_runs + top_length > data + size)
			return -1;
	}
	fire_colors();
	fire_load();

	card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (card < 0 || drmSetMaster(card) != 0 || !(res = drmModeGetResources(card))) {
		if (card >= 0)
			close(card);
		return -1;
	}
	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *c = drmModeGetConnector(card, res->connectors[i]);
		drmModeEncoder *e = c && c->encoder_id ? drmModeGetEncoder(card, c->encoder_id) : NULL;

		/* DSI-2 the top panel, DSI-1 the bottom (burrow, 2026-11-18) */
		if (c && e && e->crtc_id && c->connector_type == DRM_MODE_CONNECTOR_DSI &&
		    c->connection == DRM_MODE_CONNECTED && c->count_modes &&
		    (c->connector_type_id == 1 || c->connector_type_id == 2)) {
			int k = c->connector_type_id == 2 ? 0 : 1, ok;

			panel[k].crtc = e->crtc_id;
			panel[k].connector = c->connector_id;
			panel[k].mode = c->modes[0];
			ok = make_buffer(card, c->modes[0].hdisplay, c->modes[0].vdisplay, &panel[k].fb[0],
					 &panel[k].pixels[0], &panel[k].pitch);
			if (ok && k == 0)
				ok = c->modes[0].hdisplay == top_w * top_scale && c->modes[0].vdisplay == top_h * top_scale &&
				     decode_panel(top_runs, top_length, palette, colors, top_w, top_h, top_scale,
						  panel[0].pixels[0], panel[0].pitch);
			if (ok && k == 1) {
				ok = c->modes[0].hdisplay == FIRE_W * 2 && c->modes[0].vdisplay == FIRE_H * 2;
				/* burning from the saved state, or black until it warms up
				 * (a new buffer is zeroed) */
				if (ok && fire_loaded)
					fire_draw(0);
			}
			if (ok && drmModeSetCrtc(card, e->crtc_id, panel[k].fb[0], 0, 0, &c->connector_id, 1, &c->modes[0]) == 0)
				shown++;
		}
		drmModeFreeEncoder(e);
		drmModeFreeConnector(c);
	}
	drmModeFreeResources(res);
	if (shown != 2) {
		/* (letting go puts fbdev's picture back, for the text to go on) */
		close(card);
		return -1;
	}
	return card;
}

/*
 * Started by the kernel as init (init=/usr/bin/contrapasso-splash on the command
 * line), this is PID 1: once the picture is up it hands over to the real
 * init, busybox, in this same process, whatever happened to the picture. A
 * PID 1 that exits panics the kernel.
 */
static int pid1;
static char **init_argv;

/*
 * The top LED: U-Boot lit it amber (red and green) at power-on, and the
 * kernel kept it so. Red off now that the picture is up: green, running.
 * Through /sys, so once init has mounted it; 1 when done.
 */
static int led_running(void)
{
	int fd = open("/sys/class/leds/red:status/brightness", O_WRONLY);
	int ok;

	if (fd < 0)
		return 0;
	ok = write(fd, "0", 1) == 1;
	close(fd);
	return ok;
}

static int done(int status)
{
	if (pid1) {
		init_argv[0] = "/sbin/init";
		execv("/sbin/init", init_argv);
		execl("/bin/sh", "sh", (char *)NULL);
	}
	return status;
}

/*
 * The readout's numbers, as the boot gets to each; drawn on the text picture
 * as they change when there is one (fb). measure_poll looks once, and says
 * when they're all in (or 15 s have gone), having logged them.
 */
static int measure_kmsg = -1, led_done, measured;
static double measure_until;

static int measure_poll(struct times *t, double offset, double drawn, uint8_t *fb, int stride)
{
	int changed = 0;

	if (measured)
		return 1;
	if (!measure_until) {
		measure_until = counter_s() + 15;
		measure_kmsg = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	}
	if (!led_done)
		led_done = led_running();
	if (t->uboot < 0 && (t->uboot = start_kernel_s()) >= 0)
		changed = 1;
	if (t->picture < 0 && measure_kmsg >= 0) {
		double on = panels_on(measure_kmsg);

		if (on >= 0) {
			t->picture = on + offset > drawn ? on + offset : drawn;
			changed = 1;
		}
	}
	if (t->ssh < 0 && access("/var/run/dropbear.pid", F_OK) == 0) {
		t->ssh = counter_s();
		changed = 1;
	}
	if (changed && fb)
		show(t, fb, stride);
	if ((t->uboot >= 0 && t->picture >= 0 && t->ssh >= 0) || counter_s() > measure_until) {
		int log = open("/dev/kmsg", O_WRONLY);

		/* For the record: the same numbers in the kernel log */
		if (log >= 0) {
			dprintf(log, "contrapasso-splash: from U-Boot start: kernel %.3f s, init %.3f s, picture %.3f s, ssh %.3f s\n",
				t->uboot, t->init, t->picture, t->ssh);
			close(log);
		}
		if (measure_kmsg >= 0)
			close(measure_kmsg);
		measured = 1;
	}
	return measured;
}

static void measure(struct times *t, double offset, double drawn, uint8_t *fb, int stride)
{
	while (!measure_poll(t, offset, drawn, fb, stride))
		usleep(5000);
}

/*
 * The logo held with its fire burning, until SIGTERM ends the process; the
 * boot's numbers measured between frames (t NULL: none to measure). If the
 * fire can't start, the still picture is held instead.
 */
static void hold(void);

static void burn(int card, struct times *t, double offset, double drawn)
{
	drmEventContext events = { .version = 2, .page_flip_handler = flip_done };
	int back = 1;
	double next;

	signal(SIGUSR1, on_handover);

	/* Behind the boot: the lowest priority */
	if (nice(19) == -1)
		(void)0;
	if (!fire_cooling() ||
	    !make_buffer(card, panel[1].mode.hdisplay, panel[1].mode.vdisplay, &panel[1].fb[1], &panel[1].pixels[1],
			 &panel[1].pitch)) {
		if (t)
			measure(t, offset, drawn, NULL, 0);
		hold();
	}
	if (!fire_loaded) {
		/* No saved state: warmed up after the boot's numbers, which it
		 * would otherwise slow (0.15 s on SSH, 2026-12-07) */
		if (t)
			measure(t, offset, drawn, NULL, 0);
		for (int i = 0; i < WARMUP; i++)
			fire_step();
	}
	next = counter_s();
	for (;;) {
		if (handover) {
			fire_save();
			drmDropMaster(card);
			if (t)
				measure(t, offset, drawn, NULL, 0);
			hold();
		}
		fire_step();
		fire_step();
		fire_draw(back);
		if (drmModePageFlip(card, panel[1].crtc, panel[1].fb[back], DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0) {
			flip_pending = 1;
			while (flip_pending) {
				struct pollfd wait = { .fd = card, .events = POLLIN };

				if (poll(&wait, 1, 100) <= 0)
					break;
				drmHandleEvent(card, &events);
			}
			back ^= 1;
		}
		if (t)
			measure_poll(t, offset, drawn, NULL, 0);
		/* 30 frames a second */
		next += 1.0 / 30;
		if (next > counter_s())
			usleep((useconds_t)((next - counter_s()) * 1e6));
		else
			next = counter_s();
	}
}

/* Keep the display (and so the logo) until SIGTERM ends the process */
static int held_card = -1;	/* the display, for a handover from hold() */

static void hold(void)
{
	sigset_t none;

	sigemptyset(&none);
	for (;;) {
		sigsuspend(&none);
		/* the TV's taking over: step aside without closing (see
		 * on_handover); SIGTERM, when it's drawn, ends this */
		if (handover && held_card >= 0) {
			drmDropMaster(held_card);
			held_card = -1;
		}
	}
}

int main(int argc, char **argv)
{
	struct times t = { .uboot = -1, .init = counter_s(), .picture = -1, .ssh = -1 };
	double offset = counter_s() - kernel_s();   /* kernel log time -> counter */
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	double drawn;
	uint8_t *fb;
	int fd, card;

	pid1 = getpid() == 1;
	init_argv = argv;

	/* The logo, a picture per panel, held */
	card = kms_show();
	if (card >= 0) {
		held_card = card;
		signal(SIGUSR1, on_handover);
		drawn = counter_s();
		if (!pid1) {
			/* run by hand: the picture and its fire, kept */
			(void)argc;
			burn(card, NULL, 0, 0);
		}
		/* init carries on (the display closes with exec: CLOEXEC); this
		 * half keeps it, measures the boot, and holds the logo */
		if (fork() != 0) {
			close(card);
			return done(0);
		}
		setsid();
		burn(card, &t, offset, drawn);
	}

	fd = open("/dev/fb0", O_RDWR);
	if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &var) || ioctl(fd, FBIOGET_FSCREENINFO, &fix) ||
	    var.bits_per_pixel != 32)
		return done(1);
	width = var.xres;
	height = var.yres;
	fb = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (fb == MAP_FAILED)
		return done(1);

	show_first(&t, fb, fix.line_length);
	drawn = counter_s();

	/* init carries on; the rest waits for the boot in the background */
	if (fork() != 0)
		return done(0);
	setsid();
	measure(&t, offset, drawn, fb, fix.line_length);
	return 0;
}
