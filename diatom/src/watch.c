/* Watches: a byte of the console's RAM, checked after every frame, and an
 * EVENT to the launcher when it changes the way the launcher asked about.
 * Contrapasso's TV uses them for Contra's deaths, bosses and stage clears
 * (2026-12-07); nothing in here knows about Contra.
 *
 * Added by the launcher, one at a time, kept until UNWATCH:
 *
 *   WATCH   spec=NAME,ADDR,FROM,TO[,GATE;GATE...]
 *   UNWATCH
 *
 * ADDR is an offset into RETRO_MEMORY_SYSTEM_RAM (the NES's 2 KB at $0000).
 * FROM and TO are the byte before and after the change, either "*" for any.
 * Each GATE is ADDR=VALUE, and all of them must hold after the frame, so an
 * event fires only in the part of the game it means something in (Contra's
 * demo plays the same stages, with the same RAM, on its title screen).
 *
 * Fires as  EVENT  name=NAME  value=TO  frame=N, from the frame loop, right
 * after the frame that made the change, as the achievements are checked: a
 * condition about a change has to be seen at the frame it happened, not over
 * a socket at some rate. The first frame after a game starts or a watch is
 * added only learns the byte; nothing fires on it.
 *
 * A watch on any change (FROM and TO both "*") also fires with the byte as it
 * is whenever its gates come to hold, so the launcher knows a value from the
 * moment it means something, not only from its first change: Contra sets the
 * lives as a game starts, with $18 at 4, a frame before the gate on $18 = 5
 * holds (2026-12-07). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diatom.h"
#include "libretro.h"

#define WATCH_MAX 16
#define GATE_MAX  4

typedef struct {
	char     name[32];
	unsigned addr;
	int      from, to;              /* -1: any */
	int      gates;
	unsigned gate_addr[GATE_MAX];
	int      gate_value[GATE_MAX];
	int      before;                /* the byte after the last frame; -1 unknown */
	bool     gated;                 /* the gates held after the last frame */
} watch;

static watch    g_watch[WATCH_MAX];
static int      g_count;
static unsigned long g_frame;

static int parse_byte(const char *s, int *out)
{
	char *end;
	long v;

	if (!strcmp(s, "*")) { *out = -1; return 1; }
	v = strtol(s, &end, 0);
	if (end == s || *end || v < 0 || v > 255) return 0;
	*out = (int)v;
	return 1;
}

bool diatom_watch_add(const char *spec)
{
	char buf[256], *save = NULL, *field, *gates;
	watch w;
	long addr;

	if (g_count >= WATCH_MAX || !spec || strlen(spec) >= sizeof buf) return false;
	memset(&w, 0, sizeof w);
	snprintf(buf, sizeof buf, "%s", spec);

	if (!(field = strtok_r(buf, ",", &save)) || !*field || strlen(field) >= sizeof w.name)
		return false;
	snprintf(w.name, sizeof w.name, "%s", field);
	if (!(field = strtok_r(NULL, ",", &save))) return false;
	addr = strtol(field, NULL, 0);
	if (addr < 0 || addr > 0xffff) return false;
	w.addr = (unsigned)addr;
	if (!(field = strtok_r(NULL, ",", &save)) || !parse_byte(field, &w.from)) return false;
	if (!(field = strtok_r(NULL, ",", &save)) || !parse_byte(field, &w.to)) return false;

	gates = strtok_r(NULL, ",", &save);
	while (gates && *gates) {
		char *semi = strchr(gates, ';'), *eq;
		long a;
		int v;

		if (semi) *semi = '\0';
		if (w.gates >= GATE_MAX || !(eq = strchr(gates, '='))) return false;
		*eq = '\0';
		a = strtol(gates, NULL, 0);
		if (a < 0 || a > 0xffff || !parse_byte(eq + 1, &v) || v < 0) return false;
		w.gate_addr[w.gates] = (unsigned)a;
		w.gate_value[w.gates] = v;
		w.gates++;
		gates = semi ? semi + 1 : NULL;
	}
	w.before = -1;
	g_watch[g_count++] = w;
	return true;
}

void diatom_watch_clear(void)
{
	g_count = 0;
}

/* A new game: every byte is learned again before anything fires */
void diatom_watch_reset(void)
{
	int i;

	for (i = 0; i < g_count; i++) {
		g_watch[i].before = -1;
		g_watch[i].gated = false;
	}
	g_frame = 0;
}

void diatom_watch_frame(diatom_core *c)
{
	const unsigned char *ram;
	size_t size;
	int i, g;

	g_frame++;
	if (!g_count || !c || !c->game_loaded || !c->get_memory_data || !c->get_memory_size) return;
	ram = c->get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
	size = ram ? c->get_memory_size(RETRO_MEMORY_SYSTEM_RAM) : 0;
	if (!ram) return;

	for (i = 0; i < g_count; i++) {
		watch *w = &g_watch[i];
		int now, was = w->before;
		bool gated = true;

		bool was_gated = w->gated;

		if (w->addr >= size) continue;
		now = ram[w->addr];
		w->before = now;
		for (g = 0; g < w->gates; g++)
			if (w->gate_addr[g] >= size || ram[w->gate_addr[g]] != w->gate_value[g]) gated = false;
		w->gated = gated;
		if (!gated) continue;
		/* any change: the value as it is, as the gates come to hold */
		if (w->from < 0 && w->to < 0 && !was_gated) {
			diatom_proto_send("EVENT\tname=%s\tvalue=%d\tframe=%lu", w->name, now, g_frame);
			continue;
		}
		if (was < 0 || now == was) continue;
		if (w->from >= 0 && was != w->from) continue;
		if (w->to >= 0 && now != w->to) continue;
		diatom_proto_send("EVENT\tname=%s\tvalue=%d\tframe=%lu", w->name, now, g_frame);
	}
}
