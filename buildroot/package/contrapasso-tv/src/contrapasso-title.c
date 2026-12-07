/*
 * contrapasso-title: a version's title screen, for its channel in the TV's
 * guide. Runs the ROM in the core with no display, no sound and nothing
 * pressed, and writes the title screen as an RGBA PNG (what the TV reads).
 *
 *   contrapasso-title CORE ROM OUT.png [FRAMES]
 *
 * The title isn't at one frame in every version: Probotector's is up by
 * frame 200 and gone to its demo by 400, USA's still scrolling in at 200
 * (2026-12-07). So it's read from the game: Contra's GAME_ROUTINE_INDEX ($18,
 * the same in all three, local/contra-ram/events.md) is 1 while the title
 * and PLAY SELECT are up, and 2 once the demo starts. The picture is the
 * frame with $18 at 1 that has the most colors in it (then the most lit, then
 * the latest): the logo, PLAY SELECT and the two of them. Not simply the
 * last: Japan's title goes on, still in routine 1, to a page of text saying
 * what 魂斗羅 means, then fades to black. Not the most lit: the logo's landing
 * flashes the whole screen gray. Anything that never shows routine 1 (not Contra) gets
 * frame FRAMES (400) instead.
 *
 * The TV runs it once for each ROM it hasn't got a picture of, and keeps the
 * picture on the card (2026-12-07).
 */
#include <dlfcn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "libretro.h"

static unsigned pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
static uint32_t *frame;			/* the last frame, 0xRRGGBB */
static uint32_t *title;			/* the last frame of the title, or NULL */
static unsigned frame_w, frame_h;

static bool environment(unsigned cmd, void *data)
{
	switch (cmd) {
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		pixel_format = *(const unsigned *)data;
		return pixel_format == RETRO_PIXEL_FORMAT_XRGB8888 || pixel_format == RETRO_PIXEL_FORMAT_RGB565 ||
		       pixel_format == RETRO_PIXEL_FORMAT_0RGB1555;
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		*(const char **)data = "/tmp";
		return true;
	case RETRO_ENVIRONMENT_GET_CAN_DUPE:
		*(bool *)data = true;
		return true;
	default:
		return false;
	}
}

static void video(const void *data, unsigned width, unsigned height, size_t pitch)
{
	if (!data)
		return;		/* a dupe: the last frame stands */
	if (width != frame_w || height != frame_h) {
		free(frame);
		frame = malloc((size_t)width * height * 4);
		frame_w = width;
		frame_h = height;
	}
	if (!frame)
		return;
	for (unsigned y = 0; y < height; y++) {
		const uint8_t *row = (const uint8_t *)data + y * pitch;

		for (unsigned x = 0; x < width; x++) {
			uint32_t rgb;

			if (pixel_format == RETRO_PIXEL_FORMAT_XRGB8888) {
				rgb = ((const uint32_t *)row)[x] & 0xffffff;
			} else {
				unsigned v = ((const uint16_t *)row)[x], r, g, b;

				if (pixel_format == RETRO_PIXEL_FORMAT_RGB565) {
					r = v >> 11 & 31; g = v >> 5 & 63; b = v & 31;
					rgb = (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
				} else {
					r = v >> 10 & 31; g = v >> 5 & 31; b = v & 31;
					rgb = (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
				}
			}
			frame[y * width + x] = rgb;
		}
	}
}

/* How full the frame is: its distinct colors (an NES frame has at most a few
 * dozen), times a million, plus how many of its pixels are lit */
static size_t fullness(void)
{
	uint32_t seen[64];
	size_t colors = 0, on = 0, all = (size_t)frame_w * frame_h;

	for (size_t i = 0; i < all; i++) {
		uint32_t p = frame[i];
		size_t k = 0;

		if ((p >> 16) + (p >> 8 & 255) + (p & 255) > 120)
			on++;
		while (k < colors && seen[k] != p)
			k++;
		if (k == colors && colors < 64)
			seen[colors++] = p;
	}
	return colors * 1000000 + on;
}

static void audio_sample(int16_t left, int16_t right) { (void)left, (void)right; }
static size_t audio_batch(const int16_t *data, size_t frames) { (void)data; return frames; }
static void input_poll(void) { }
static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
	(void)port, (void)device, (void)index, (void)id;
	return 0;
}

static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t length)
{
	uint8_t head[8] = { length >> 24, length >> 16 & 255, length >> 8 & 255, length & 255 };
	uLong crc;

	memcpy(head + 4, type, 4);
	fwrite(head, 1, 8, f);
	if (length)
		fwrite(data, 1, length, f);
	crc = crc32(crc32(0, (const Bytef *)type, 4), data, length);
	head[0] = crc >> 24; head[1] = crc >> 16 & 255; head[2] = crc >> 8 & 255; head[3] = crc & 255;
	fwrite(head, 1, 4, f);
}

/* 8-bit RGBA, opaque, not interlaced */
static int write_png(const char *path)
{
	size_t raw_len = (size_t)(frame_w * 4 + 1) * frame_h;
	uLongf packed_len = compressBound(raw_len);
	uint8_t *raw = malloc(raw_len), *packed = malloc(packed_len);
	uint8_t ihdr[13] = { frame_w >> 24, frame_w >> 16 & 255, frame_w >> 8 & 255, frame_w & 255,
			     frame_h >> 24, frame_h >> 16 & 255, frame_h >> 8 & 255, frame_h & 255, 8, 6, 0, 0, 0 };
	FILE *f;

	if (!raw || !packed)
		return 0;
	for (unsigned y = 0; y < frame_h; y++) {
		uint8_t *row = raw + (size_t)y * (frame_w * 4 + 1);

		row[0] = 0;
		for (unsigned x = 0; x < frame_w; x++) {
			uint32_t rgb = frame[y * frame_w + x];

			row[1 + x * 4] = rgb >> 16;
			row[2 + x * 4] = rgb >> 8 & 255;
			row[3 + x * 4] = rgb & 255;
			row[4 + x * 4] = 255;
		}
	}
	if (compress2(packed, &packed_len, raw, raw_len, 6) != Z_OK || !(f = fopen(path, "wb")))
		return 0;
	fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
	chunk(f, "IHDR", ihdr, 13);
	chunk(f, "IDAT", packed, (uint32_t)packed_len);
	chunk(f, "IEND", NULL, 0);
	free(raw);
	free(packed);
	return fclose(f) == 0;
}

int main(int argc, char **argv)
{
	void *core;
	struct retro_game_info game = { 0 };
	FILE *f;
	long frames = argc > 4 ? atol(argv[4]) : 400;
	void (*set_environment)(retro_environment_t);
	void (*set_video)(retro_video_refresh_t);
	void (*set_audio)(retro_audio_sample_t);
	void (*set_audio_batch)(retro_audio_sample_batch_t);
	void (*set_input_poll)(retro_input_poll_t);
	void (*set_input_state)(retro_input_state_t);
	void (*init)(void), (*run)(void), (*deinit)(void), (*unload)(void);
	bool (*load)(const struct retro_game_info *);

	if (argc < 4) {
		fprintf(stderr, "usage: contrapasso-title CORE ROM OUT.png [FRAMES]\n");
		return 2;
	}
	if (!(core = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL))) {
		fprintf(stderr, "title: %s\n", dlerror());
		return 1;
	}
#define BIND(var, name) if (!(*(void **)&var = dlsym(core, name))) { fprintf(stderr, "title: no %s\n", name); return 1; }
	BIND(set_environment, "retro_set_environment");
	BIND(set_video, "retro_set_video_refresh");
	BIND(set_audio, "retro_set_audio_sample");
	BIND(set_audio_batch, "retro_set_audio_sample_batch");
	BIND(set_input_poll, "retro_set_input_poll");
	BIND(set_input_state, "retro_set_input_state");
	BIND(init, "retro_init");
	BIND(deinit, "retro_deinit");
	BIND(run, "retro_run");
	BIND(load, "retro_load_game");
	BIND(unload, "retro_unload_game");
	void *(*memory)(unsigned);
	size_t (*memory_size)(unsigned);
	BIND(memory, "retro_get_memory_data");
	BIND(memory_size, "retro_get_memory_size");

	if (!(f = fopen(argv[2], "rb"))) {
		perror(argv[2]);
		return 1;
	}
	fseek(f, 0, SEEK_END);
	game.size = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	game.data = malloc(game.size);
	if (!game.data || fread((void *)game.data, 1, game.size, f) != game.size) {
		fclose(f);
		return 1;
	}
	fclose(f);
	game.path = argv[2];

	set_environment(environment);
	init();
	set_video(video);
	set_audio(audio_sample);
	set_audio_batch(audio_batch);
	set_input_poll(input_poll);
	set_input_state(input_state);
	if (!load(&game)) {
		fprintf(stderr, "title: the core wouldn't load %s\n", argv[2]);
		return 1;
	}
	{
		const uint8_t *ram = memory(RETRO_MEMORY_SYSTEM_RAM);
		int was_title = 0;
		size_t fullest = 0;

		if (ram && memory_size(RETRO_MEMORY_SYSTEM_RAM) < 0x19)
			ram = NULL;
		for (long i = 0; i < 3000; i++) {
			run();
			if (ram && ram[0x18] == 1 && frame) {
				size_t on = fullness();

				was_title = 1;
				if (on < fullest)
					continue;
				fullest = on;
				if (!title)
					title = malloc((size_t)frame_w * frame_h * 4);
				if (title)
					memcpy(title, frame, (size_t)frame_w * frame_h * 4);
			} else if (was_title) {
				break;		/* the demo: the title's done */
			}
			if (!was_title && i + 1 >= frames && !(ram && i < 1500))
				break;		/* not Contra, or no title: frame FRAMES */
		}
		if (title)
			memcpy(frame, title, (size_t)frame_w * frame_h * 4);
	}
	if (!frame || !write_png(argv[3])) {
		fprintf(stderr, "title: no picture for %s\n", argv[2]);
		return 1;
	}
	printf("title: %s: %ux%u, %s -> %s\n", argv[2], frame_w, frame_h,
	       title ? "the title screen" : "no title routine seen, a fixed frame", argv[3]);
	unload();
	deinit();
	return 0;
}
