#include "config.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wlr/types/wlr_keyboard.h>

void config_defaults(struct config *cfg) {
	*cfg = (struct config){.passes = 3, .offset = 2, .inner_gap = 18, .outer_gap = 18, .border = 1, .corner_radius = 12,
		.cursor_size = 24, .repeat_rate = 30, .repeat_delay = 300, .hover_offscreen_limit = 50,
		.overview_blur = true, .overview_opacity = .5, .opacity = .91, .tile_width = .58, .shadows = true,
		.shadow = {.opacity = .57, .softness = 7, .offset_y = 4}, .animations = true, .animation_speed = 1,
		.active = {.36, .59, .78}, .inactive = {.13, .19, .27}, .terminal = "foot",
		.drop_indicator_color = {.26, .72, .95},
		.decorations = DECORATION_AUTO, .title_height = 24, .title_padding = 8, .title_font_size = 14, .title_font = "Monospace",
		.title_focused_text = {.048, .063, .096}, .title_unfocused_text = {.9, .9, .9}};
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

static bool copy_setting(char *dest, size_t size, const char *value) {
	if (!*value || strlen(value) >= size) return false;
	strcpy(dest, value);
	return true;
}

static bool bind(struct config *cfg, char *key, char *value) {
	struct key_config item = {0};
	if (!strncmp(value, "name=\"", 6)) {
		char *name = value + 6;
		char *end = strchr(name, '"');
		if (!end || !isspace((unsigned char)end[1])) return false;
		*end = 0;
		if (!copy_setting(item.name, sizeof(item.name), trim(name))) return false;
		value = trim(end + 1);
	}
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
	/* Keep configs with the retired renderer shortcut loadable. */
	if (!strcmp(value, "diagnostics")) value = "none";
	const char *actions[] = {"terminal", "toggle-layout", "toggle-spawn-mode", "toggle-window-floating", "focus-left", "focus-right",
		"cycle-column-width", "focus-row-up", "focus-row-down", "tile-left", "tile-right", "stack-left", "stack-right", "tile-up", "tile-down", "shrink-width", "grow-width", "shrink-height", "grow-height",
		"workspace-left", "workspace-right", "move-to-workspace-left", "move-to-workspace-right",
		"overview", "fullscreen", "toggle-transparency", "close", "quit", "none"};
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

static bool rule_flag(int *dest, const char *value) {
	if (!strcmp(value, "true")) *dest = 1;
	else if (!strcmp(value, "false")) *dest = -1;
	else return false;
	return true;
}

static bool window_setting(struct window_rule *rule, const char *key, const char *value) {
	if (!strcmp(key, "app-id")) return copy_setting(rule->app_id, sizeof(rule->app_id), value);
	if (!strcmp(key, "title")) return copy_setting(rule->title, sizeof(rule->title), value);
	if (!strcmp(key, "open-on-output")) return copy_setting(rule->output, sizeof(rule->output), value);
	if (!strcmp(key, "open-floating")) return rule_flag(&rule->floating, value);
	if (!strcmp(key, "open-fullscreen")) return rule_flag(&rule->fullscreen, value);
	if (!strcmp(key, "open-maximized")) return rule_flag(&rule->maximized, value);
	if (!strcmp(key, "open-focused")) return rule_flag(&rule->focus, value);
	if (!strcmp(key, "blur")) return rule_flag(&rule->blur, value);
	if (!strcmp(key, "decorations")) {
		if (!strcmp(value, "vilewm")) rule->decorations = DECORATION_VILEWM;
		else if (!strcmp(value, "application")) rule->decorations = DECORATION_APPLICATION;
		else if (!strcmp(value, "auto")) rule->decorations = DECORATION_AUTO;
		else return false;
		rule->has_decorations = true;
		return true;
	}
	double x;
	if (!strcmp(key, "opacity")) {
		if (!number(value, 0, 1, &x)) return false;
		rule->opacity = x;
		rule->has_opacity = true;
		return true;
	}
	if (!number(value, 1, 32000, &x) || x != floor(x)) return false;
	if (!strcmp(key, "width")) rule->width = x;
	else if (!strcmp(key, "height")) rule->height = x;
	else return false;
	return true;
}

static bool color_setting(float rgb[3], const char *value) {
	if (strlen(value) != 7 || *value != '#') return false;
	for (size_t i = 1; i < 7; i++) {
		if (!isxdigit((unsigned char)value[i])) return false;
	}
	unsigned long color = strtoul(value + 1, NULL, 16);
	for (int i = 0; i < 3; i++) rgb[i] = ((color >> (16 - 8*i)) & 255) / 255.f;
	return true;
}

static bool shadow_setting(struct shadow_config *shadow, struct layer_rule *rule,
		const char *key, const char *value) {
	if (!strcmp(key, "shadow-color")) {
		if (!color_setting(shadow->color, value)) return false;
		if (rule) rule->has_shadow_color = true;
		return true;
	}
	double x;
#define SHADOW_NUM(name, field, lo, hi) \
	if (!strcmp(key, name)) { \
		if (!number(value, lo, hi, &x)) return false; \
		shadow->field = x; \
		if (rule) rule->has_shadow_##field = true; \
		return true; \
	}
	SHADOW_NUM("shadow-opacity", opacity, 0, 1)
	SHADOW_NUM("shadow-softness", softness, 0, 128)
	SHADOW_NUM("shadow-offset-x", offset_x, -512, 512)
	SHADOW_NUM("shadow-offset-y", offset_y, -512, 512)
#undef SHADOW_NUM
	return false;
}

static bool layer_setting(struct layer_rule *rule, const char *key, const char *value) {
	if (!strcmp(key, "output")) return copy_setting(rule->output, sizeof(rule->output), value);
	if (!strcmp(key, "blur")) return rule_flag(&rule->blur, value);
	if (!strcmp(key, "shadows")) return rule_flag(&rule->shadows, value);
	if (!strncmp(key, "shadow-", 7)) return shadow_setting(&rule->shadow, rule, key, value);
	double x;
	if (!strcmp(key, "corner-radius") && number(value, 0, 128, &x) && x == floor(x)) {
		rule->corner_radius = x;
		return true;
	}
	return false;
}

static bool setting(struct config *cfg, struct monitor_config *m, const char *section, char *key, char *value) {
	double x;
	int end = 0;
#define MATCH(s, k) (!strcmp(section, s) && !strcmp(key, k))
#define NUM(s, k, field, lo, hi, integer) \
	if (MATCH(s, k)) { if (!number(value, lo, hi, &x) || (integer && x != floor(x))) return false; cfg->field = x; return true; }
#define FLAG(s, k, field) \
	if (MATCH(s, k)) { if (!strcmp(value, "true")) cfg->field = true; else if (!strcmp(value, "false")) cfg->field = false; else return false; return true; }
	FLAG("overview", "blur", overview_blur)
	NUM("overview", "overlay-opacity", overview_opacity, 0, 1, false)
	NUM("animations", "speed", animation_speed, .1, 10, false)
	FLAG("animations", "enabled", animations)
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
	NUM("decorations", "height", title_height, 8, 128, true)
	NUM("decorations", "padding", title_padding, 0, 128, true)
	NUM("decorations", "font-size", title_font_size, 6, 96, true)
	NUM("input", "cursor-size", cursor_size, 8, 128, true)
	NUM("input", "repeat-rate", repeat_rate, 0, 100, true)
	NUM("input", "repeat-delay", repeat_delay, 0, 3000, true)
	NUM("input", "hover-offscreen-limit", hover_offscreen_limit, 0, 100, true)
	FLAG("appearance", "shadows", shadows)
	if (!strcmp(section, "appearance") && !strncmp(key, "shadow-", 7))
		return shadow_setting(&cfg->shadow, NULL, key, value);
	FLAG("session", "shader-effects", shader_effects)
	FLAG("session", "desktop-portals", desktop_portals)
	FLAG("layout", "center-single", center_single)
	FLAG("input", "touchpad", touchpad)
	FLAG("input", "focus-follows-mouse", focus_follows_mouse)
	FLAG("input", "numlock", numlock)
	if (MATCH("appearance", "active")) return color_setting(cfg->active, value);
	if (MATCH("appearance", "inactive")) return color_setting(cfg->inactive, value);
	if (MATCH("appearance", "drop-indicator")) return color_setting(cfg->drop_indicator_color, value);
	if (MATCH("appearance", "background")) {
		cfg->has_background = color_setting(cfg->background, value);
		return cfg->has_background;
	}
	if (MATCH("decorations", "focused-text")) return color_setting(cfg->title_focused_text, value);
	if (MATCH("decorations", "unfocused-text")) return color_setting(cfg->title_unfocused_text, value);
	if (MATCH("decorations", "font"))
		return copy_setting(cfg->title_font, sizeof(cfg->title_font), value);
	if (MATCH("decorations", "mode")) {
		if (!strcmp(value, "auto")) cfg->decorations = DECORATION_AUTO;
		else if (!strcmp(value, "application")) cfg->decorations = DECORATION_APPLICATION;
		else if (!strcmp(value, "vilewm")) cfg->decorations = DECORATION_VILEWM;
		else if (!strcmp(value, "none")) cfg->decorations = DECORATION_NONE;
		else return false;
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
	if (MATCH("session", "startup"))
		return copy_setting(cfg->startup, sizeof(cfg->startup), value);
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

void config_files_finish(struct config_files *files) {
	for (size_t i = 0; i < files->count; i++) free(files->entries[i].path);
	files->count = 0;
}

bool config_files_changed(const struct config_files *files) {
	for (size_t i = 0; i < files->count; i++) {
		const struct config_file *file = &files->entries[i];
		struct stat stamp;
		bool exists = stat(file->path, &stamp) == 0;
		if (exists != file->exists) return true;
		if (exists && (stamp.st_dev != file->stamp.st_dev || stamp.st_ino != file->stamp.st_ino ||
				stamp.st_size != file->stamp.st_size ||
				stamp.st_mtim.tv_sec != file->stamp.st_mtim.tv_sec ||
				stamp.st_mtim.tv_nsec != file->stamp.st_mtim.tv_nsec ||
				stamp.st_ctim.tv_sec != file->stamp.st_ctim.tv_sec ||
				stamp.st_ctim.tv_nsec != file->stamp.st_ctim.tv_nsec)) return true;
	}
	return false;
}

static bool record_file(struct config_files *files, const char *path) {
	for (size_t i = 0; i < files->count; i++) {
		if (!strcmp(files->entries[i].path, path)) return true;
	}
	if (files->count == sizeof(files->entries) / sizeof(files->entries[0])) return false;
	struct config_file *file = &files->entries[files->count];
	file->path = strdup(path);
	if (!file->path) return false;
	file->exists = stat(path, &file->stamp) == 0;
	files->count++;
	return true;
}

static char *include_path(const char *parent, const char *value) {
	if (!*value) return NULL;
	if (*value == '/') return strdup(value);
	const char *base = parent;
	const char *slash = strrchr(parent, '/');
	size_t prefix = slash ? (size_t)(slash - parent) + 1 : 0;
	bool home = !strncmp(value, "~/", 2);
	if (home) {
		base = getenv("HOME");
		if (!base || *base != '/') return NULL;
		prefix = strlen(base);
		value++;
	}
	char *path = malloc(prefix + strlen(value) + 1);
	if (!path) return NULL;
	memcpy(path, base, prefix);
	strcpy(path + prefix, value);
	return path;
}

struct config_parent {
	const struct config_parent *prev;
	struct stat identity;
};

static bool load_file(struct config *cfg, const char *path, bool required,
		struct config_files *files, const struct config_parent *parent, unsigned depth) {
	if (depth >= 16 || !record_file(files, path)) {
		fprintf(stderr, "%s: too many configuration includes\n", path);
		return false;
	}
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (!required && errno == ENOENT) return true;
		perror(path);
		return false;
	}
	struct config_parent current = {.prev = parent};
	if (fstat(fd, &current.identity) < 0 || !S_ISREG(current.identity.st_mode)) {
		fprintf(stderr, "%s: expected a regular config file\n", path);
		close(fd);
		return false;
	}
	FILE *file = fdopen(fd, "r");
	if (!file) {
		perror(path);
		close(fd);
		return false;
	}
	for (; parent; parent = parent->prev) {
		if (parent->identity.st_dev == current.identity.st_dev &&
				parent->identity.st_ino == current.identity.st_ino) {
			fprintf(stderr, "%s: configuration include cycle\n", path);
			fclose(file);
			return false;
		}
	}
	char *line = NULL, section[160] = "";
	size_t cap = 0;
	struct monitor_config *monitor = NULL;
	struct window_rule *window = NULL;
	struct layer_rule *layer = NULL;
	bool ok = true;
	for (unsigned n = 1; getline(&line, &cap, file) >= 0; n++) {
		char *s = trim(line);
		if (!*s || *s == '#' || *s == ';') continue;
		size_t length = strlen(s);
		if (*s == '[' && s[length - 1] == ']' && length < sizeof(section)) {
			s[length - 1] = 0;
			strcpy(section, trim(s + 1));
			monitor = NULL;
			window = NULL;
			layer = NULL;
			if (!strncmp(section, "output ", 7)) {
				const char *name = section + 7;
				for (int i = 0; i < cfg->monitor_count; i++)
					if (!strcmp(name, cfg->monitors[i].name)) monitor = &cfg->monitors[i];
				if (!monitor && *name && strlen(name) < sizeof(cfg->monitors[0].name) && cfg->monitor_count < 16) {
					monitor = &cfg->monitors[cfg->monitor_count++];
					strcpy(monitor->name, name);
				}
				if (!monitor) goto invalid;
			} else if (!strncmp(section, "window-rule ", 12)) {
				if (cfg->window_rule_count == 32) goto invalid;
				struct window_rule *rule = &cfg->window_rules[cfg->window_rule_count];
				if (!copy_setting(rule->name, sizeof(rule->name), section + 12)) goto invalid;
				window = rule;
				cfg->window_rule_count++;
			} else if (!strncmp(section, "layer-rule ", 11)) {
				if (cfg->layer_rule_count == 32) goto invalid;
				struct layer_rule *rule = &cfg->layer_rules[cfg->layer_rule_count];
				if (!copy_setting(rule->namespace, sizeof(rule->namespace), section + 11)) goto invalid;
				rule->corner_radius = -1;
				layer = rule;
				cfg->layer_rule_count++;
			} else if (strcmp(section, "overview") && strcmp(section, "animations") && strcmp(section, "blur") && strcmp(section, "layout") &&
					strcmp(section, "appearance") && strcmp(section, "decorations") && strcmp(section, "input") &&
					strcmp(section, "session") && strcmp(section, "bindings")) goto invalid;
			continue;
		}
		char *eq = strchr(s, '=');
		if (eq) {
			*eq = 0;
			char *key = trim(s), *value = trim(eq + 1);
			if (!*section && (!strcmp(key, "include") || !strcmp(key, "include-optional"))) {
				char *include = include_path(path, value);
				if (!include) goto invalid;
				if (!load_file(cfg, include, !strcmp(key, "include"), files, &current, depth + 1)) {
					fprintf(stderr, "%s:%u: could not load include\n", path, n);
					ok = false;
				}
				free(include);
				continue;
			}
			if (window ? window_setting(window, key, value) :
					layer ? layer_setting(layer, key, value) :
					setting(cfg, monitor, section, key, value)) continue;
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


bool config_load(struct config *cfg, const char *path, bool required, struct config_files *files) {
	bool ok = load_file(cfg, path, required, files, NULL, 0);
	for (int i = 0; i < cfg->window_rule_count; i++) {
		struct window_rule *rule = &cfg->window_rules[i];
		if (!*rule->app_id && !*rule->title) {
			fprintf(stderr, "%s: window rule '%s' requires an app-id or title\n", path, rule->name);
			ok = false;
		}
	}
	return ok;
}
