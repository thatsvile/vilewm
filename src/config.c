#include "config.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wlr/types/wlr_keyboard.h>

void config_defaults(struct config *cfg) {
	*cfg = (struct config){.passes = 3, .offset = 2, .inner_gap = 18, .outer_gap = 18, .border = 1, .corner_radius = 12,
		.cursor_size = 24, .repeat_rate = 30, .repeat_delay = 300,
		.opacity = .91, .tile_width = .58, .shadows = true,
		.active = {.36, .59, .78}, .inactive = {.13, .19, .27}, .terminal = "foot"};
}

static char *trim(char *s) {
	while (isspace((unsigned char)*s)) s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1])) *--end = 0;
	return s;
}

static bool number(const char *s, double min, double max, double *out) {
	char *end;
	double x = strtod(s, &end);
	if (end == s || *end || !isfinite(x) || x < min || x > max) return false;
	*out = x;
	return true;
}

static bool bind(struct config *cfg, char *key, const char *value) {
	struct key_config item = {0};
	char *save;
	char *part = strtok_r(key, "+", &save);
	while (part && *save) {
		if (!strcasecmp(part, "Super") || !strcasecmp(part, "Mod")) item.mods |= WLR_MODIFIER_LOGO;
		else if (!strcasecmp(part, "Alt")) item.mods |= WLR_MODIFIER_ALT;
		else if (!strcasecmp(part, "Shift")) item.mods |= WLR_MODIFIER_SHIFT;
		else if (!strcasecmp(part, "Ctrl")) item.mods |= WLR_MODIFIER_CTRL;
		else return false;
		part = strtok_r(NULL, "+", &save);
	}
	if (!part || !(item.sym = xkb_keysym_to_lower(xkb_keysym_from_name(part, XKB_KEYSYM_CASE_INSENSITIVE)))) return false;
	const char *actions[] = {"terminal", "toggle-layout", "toggle-spawn-mode", "toggle-window-floating", "focus-left", "focus-right",
		"cycle-column-width", "focus-row-up", "focus-row-down", "tile-left", "tile-right", "stack-left", "stack-right", "tile-up", "tile-down", "shrink-width", "grow-width", "shrink-height", "grow-height",
		"workspace-left", "workspace-right", "move-to-workspace-left", "move-to-workspace-right",
		"fullscreen", "toggle-transparency", "close", "quit", "diagnostics", "none"};
	bool valid = !strncmp(value, "spawn ", 6) && value[6];
	for (size_t i = 0; i < sizeof(actions) / sizeof(*actions); i++) valid |= !strcmp(value, actions[i]);
	if (!valid || strlen(value) >= sizeof(item.action)) return false;
	strcpy(item.action, value);
	for (int i = 0; i < cfg->key_count; i++) {
		if (cfg->keys[i].sym == item.sym && cfg->keys[i].mods == item.mods) return false;
	}
	if (cfg->key_count == 128) return false;
	cfg->keys[cfg->key_count++] = item;
	return true;
}

static bool setting(struct config *cfg, struct monitor_config *m, const char *section, char *key, char *value) {
	double x;
	int end = 0;
#define MATCH(s, k) (!strcmp(section, s) && !strcmp(key, k))
#define NUM(s, k, field, lo, hi, integer) \
	if (MATCH(s, k)) { if (!number(value, lo, hi, &x) || (integer && x != floor(x))) return false; cfg->field = x; return true; }
#define FLAG(s, k, field) \
	if (MATCH(s, k)) { if (!strcmp(value, "true")) cfg->field = true; else if (!strcmp(value, "false")) cfg->field = false; else return false; return true; }
	NUM("blur", "passes", passes, 0, 6, true)
	NUM("blur", "offset", offset, .5, 8, false)
	if (MATCH("layout", "gap")) {
		if (!number(value, 0, 256, &x) || x != floor(x)) return false;
		cfg->inner_gap = cfg->outer_gap = x;
		return true;
	}
	NUM("layout", "inner-gap", inner_gap, 0, 256, true)
	NUM("layout", "outer-gap", outer_gap, 0, 256, true)
	NUM("layout", "strut", strut, 0, 512, true)
	NUM("layout", "tile-width", tile_width, .1, 1, false)
	NUM("appearance", "opacity", opacity, 0, 1, false)
	NUM("appearance", "border", border, 0, 16, true)
	NUM("appearance", "corner-radius", corner_radius, 0, 128, true)
	NUM("input", "cursor-size", cursor_size, 8, 128, true)
	NUM("input", "repeat-rate", repeat_rate, 0, 100, true)
	NUM("input", "repeat-delay", repeat_delay, 0, 3000, true)
	FLAG("appearance", "shadows", shadows)
	FLAG("layout", "center-single", center_single)
	FLAG("input", "touchpad", touchpad)
	FLAG("input", "numlock", numlock)
	if (MATCH("appearance", "active") || MATCH("appearance", "inactive")) {
		char *tail;
		if (strlen(value) != 7 || *value != '#') return false;
		unsigned long color = strtoul(value + 1, &tail, 16);
		if (*tail || color > 0xffffff) return false;
		float *rgb = !strcmp(key, "active") ? cfg->active : cfg->inactive;
		for (int i = 0; i < 3; i++) rgb[i] = ((color >> (16 - 8*i)) & 255) / 255.f;
		return true;
	}
	if (MATCH("input", "keyboard") && strlen(value) < sizeof(cfg->keyboard)) {
		strcpy(cfg->keyboard, value);
		return true;
	}
	if (MATCH("session", "terminal") && *value && strlen(value) < sizeof(cfg->terminal)) {
		strcpy(cfg->terminal, value);
		return true;
	}
	if (!strcmp(section, "bindings")) return bind(cfg, key, value);
	if (!m) return false;
	if (!strcmp(key, "position")) {
		int px, py;
		if (sscanf(value, "%d,%d%n", &px, &py, &end) != 2 || value[end] ||
				labs((long)px) > 100000 || labs((long)py) > 100000) return false;
		m->x = px; m->y = py; m->positioned = true;
		return true;
	}
	if (!strcmp(key, "mode")) {
		int w, h;
		double hz;
		if (sscanf(value, "%dx%d@%lf%n", &w, &h, &hz, &end) != 3 || value[end] ||
				w <= 0 || h <= 0 || w > 32000 || h > 32000 || !isfinite(hz) || hz < 1 || hz > 1000) return false;
		m->width = w; m->height = h; m->refresh = lround(hz * 1000);
		return true;
	}
	if (!strcmp(key, "scale") && number(value, .5, 4, &x)) { m->scale = x; return true; }
	return !strcmp(key, "transform") && !strcmp(value, "normal");
}

bool config_load(struct config *cfg, const char *path, bool required) {
	FILE *file = fopen(path, "r");
	if (!file) {
		if (!required && errno == ENOENT) return true;
		perror(path);
		return false;
	}
	char *line = NULL, section[80] = "";
	size_t cap = 0;
	struct monitor_config *monitor = NULL;
	bool ok = true;
	for (unsigned n = 1; getline(&line, &cap, file) >= 0; n++) {
		char *s = trim(line);
		if (!*s || *s == '#' || *s == ';') continue;
		size_t length = strlen(s);
		if (*s == '[' && s[length - 1] == ']' && length < sizeof(section)) {
			s[length - 1] = 0;
			strcpy(section, trim(s + 1));
			monitor = NULL;
			if (!strncmp(section, "output ", 7)) {
				const char *name = section + 7;
				for (int i = 0; i < cfg->monitor_count; i++)
					if (!strcmp(name, cfg->monitors[i].name)) monitor = &cfg->monitors[i];
				if (!monitor && *name && strlen(name) < sizeof(cfg->monitors[0].name) && cfg->monitor_count < 16) {
					monitor = &cfg->monitors[cfg->monitor_count++];
					strcpy(monitor->name, name);
				}
				if (!monitor) goto invalid;
			} else if (strcmp(section, "blur") && strcmp(section, "layout") &&
					strcmp(section, "appearance") && strcmp(section, "input") &&
					strcmp(section, "session") && strcmp(section, "bindings")) goto invalid;
			continue;
		}
		char *eq = strchr(s, '=');
		if (eq) {
			*eq = 0;
			if (setting(cfg, monitor, section, trim(s), trim(eq + 1))) continue;
		}
invalid:
		fprintf(stderr, "%s:%u: invalid setting or duplicate binding\n", path, n);
		ok = false;
	}
	if (ferror(file)) { perror(path); ok = false; }
	free(line);
	fclose(file);
	return ok;
}
