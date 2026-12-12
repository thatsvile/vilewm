#ifndef VILE_CONFIG_H
#define VILE_CONFIG_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <xkbcommon/xkbcommon.h>

struct monitor_config {
	char name[64];
	int width, height, refresh, x, y;
	float scale;
	bool positioned;
};

struct key_config {
	xkb_keysym_t sym;
	uint32_t mods;
	char action[256];
};

struct config {
	int passes, inner_gap, outer_gap, strut, border, corner_radius, cursor_size, repeat_rate, repeat_delay, monitor_count, key_count;
	float offset, opacity, tile_width;
	float active[3], inactive[3];
	bool shadows, center_single, touchpad, numlock;
	char keyboard[64], terminal[256];
	struct monitor_config monitors[16];
	struct key_config keys[128];
};
void config_defaults(struct config *cfg);
bool config_load(struct config *cfg, const char *path, bool required);
#endif
