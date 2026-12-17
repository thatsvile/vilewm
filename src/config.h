#ifndef VILE_CONFIG_H
#define VILE_CONFIG_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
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
	char name[128];
	char action[256];
};

enum decoration_mode { DECORATION_AUTO, DECORATION_APPLICATION, DECORATION_VILEWM, DECORATION_NONE };

/* Unset flags are zero. Otherwise they hold 1 (true) or -1 (false). */
struct window_rule {
	char name[64], app_id[128], title[128], output[64];
	int floating, fullscreen, maximized, focus, blur;
	enum decoration_mode decorations;
	int width, height;
	float opacity;
	bool has_opacity, has_decorations;
};

struct shadow_config {
	float color[3], opacity, softness, offset_x, offset_y;
};

struct layer_rule {
	int shadows;
	struct shadow_config shadow;
	bool has_shadow_color, has_shadow_opacity, has_shadow_softness;
	bool has_shadow_offset_x, has_shadow_offset_y;
	char namespace[128], output[64];
	int blur;
	int corner_radius;
};

struct config {
	struct shadow_config shadow;
	int passes, inner_gap, outer_gap, strut, border, corner_radius, cursor_size, repeat_rate, repeat_delay, monitor_count, key_count;
	float offset, opacity, tile_width, overview_opacity;
	float active[3], inactive[3], background[3], drop_indicator_color[3];
	bool has_background, shader_effects, overview_blur;
	enum decoration_mode decorations;
	int title_height, title_padding, title_font_size;
	char title_font[128];
	float title_focused_text[3], title_unfocused_text[3];
	bool animations;
	double animation_speed;
	bool shadows, center_single, touchpad, numlock, focus_follows_mouse;
	int hover_offscreen_limit;
	char keyboard[64], terminal[256];
	struct monitor_config monitors[16];
	struct key_config keys[128];
	char startup[512];
	bool desktop_portals;
	struct window_rule window_rules[32];
	struct layer_rule layer_rules[32];
	int window_rule_count, layer_rule_count;
};
struct config_file {
	char *path;
	struct stat stamp;
	bool exists;
};

struct config_files {
	struct config_file entries[64];
	size_t count;
};

void config_files_finish(struct config_files *files);
bool config_files_changed(const struct config_files *files);
void config_defaults(struct config *cfg);
bool config_load(struct config *cfg, const char *path, bool required, struct config_files *files);
#endif
