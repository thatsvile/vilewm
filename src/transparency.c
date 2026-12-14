#include "vile.h"
#include <wlr/types/wlr_output.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/util/log.h>

struct transparent_app {
	struct wl_list link;
	char id[];
};

static struct transparent_app *find_app(struct server *server, const char *id) {
	if (!id || !*id) return NULL;
	struct transparent_app *app;
	wl_list_for_each(app, &server->transparent_apps, link) {
		if (!strcmp(id, app->id)) return app;
	}
	return NULL;
}

static bool add_app(struct server *server, const char *id) {
	if (!*id || strchr(id, '\n') || strchr(id, '\r')) return false;
	size_t length = strlen(id) + 1;
	struct transparent_app *app = malloc(sizeof(*app) + length);
	if (!app) return false;
	memcpy(app->id, id, length);
	wl_list_insert(server->transparent_apps.prev, &app->link);
	return true;
}

void transparency_init(struct server *server, const char *config_path) {
	wl_list_init(&server->transparent_apps);
	if (!config_path) return;
	const char *slash = strrchr(config_path, '/');
	size_t length = slash ? (size_t)(slash - config_path + 1) : 0;
	const char name[] = "transparent-apps";
	server->transparency_path = malloc(length + sizeof(name));
	if (!server->transparency_path) return;
	memcpy(server->transparency_path, config_path, length);
	memcpy(server->transparency_path + length, name, sizeof(name));
	FILE *file = fopen(server->transparency_path, "r");
	if (!file) {
		if (errno != ENOENT) perror(server->transparency_path);
		return;
	}
	char *line = NULL;
	size_t capacity = 0;
	while (getline(&line, &capacity, file) >= 0) {
		line[strcspn(line, "\n")] = 0;
		if (*line && !find_app(server, line)) add_app(server, line);
	}
	free(line);
	fclose(file);
}

void transparency_finish(struct server *server) {
	struct transparent_app *app, *next;
	wl_list_for_each_safe(app, next, &server->transparent_apps, link) {
		wl_list_remove(&app->link);
		free(app);
	}
	free(server->transparency_path);
}

static bool save_apps(struct server *server) {
	const char *path = server->transparency_path;
	if (!path) return false;
	const char suffix[] = ".XXXXXX";
	char *temp = malloc(strlen(path) + sizeof(suffix));
	if (!temp) return false;
	strcpy(temp, path);
	strcat(temp, suffix);
	int fd = mkstemp(temp);
	bool ok = false;
	if (fd >= 0) {
		FILE *file = fdopen(fd, "w");
		if (file) {
			struct transparent_app *app;
			wl_list_for_each(app, &server->transparent_apps, link) {
				fprintf(file, "%s\n", app->id);
			}
			ok = !ferror(file);
			ok = fclose(file) == 0 && ok;
			ok = ok && rename(temp, path) == 0;
		} else {
			close(fd);
		}
		if (!ok) unlink(temp);
	}
	free(temp);
	return ok;
}

float view_opacity(struct view *view) {
	if (find_app(view->server, view_app_id(view))) {
		return view->rule.has_opacity && view->rule.opacity < 1 ? 1 : view->server->config.opacity;
	}
	return view->rule.has_opacity ? view->rule.opacity : 1;
}

void toggle_app_transparency(struct view *view) {
	if (!view) return;
	const char *id = view_app_id(view);
	if (!id || !*id) {
		wlr_log(WLR_INFO, "%s", "Focused window has no app ID");
		return;
	}
	struct server *server = view->server;
	struct transparent_app *app = find_app(server, id);
	double now = monotime();
	struct view *other;
	wl_list_for_each(other, &server->views, link) {
		if (other->mapped && view_app_id(other) && !strcmp(view_app_id(other), id))
			other->opacity_from = animated_view_opacity(other, now);
	}
	if (app) {
		wl_list_remove(&app->link);
		free(app);
	} else if (!add_app(server, id)) {
		wlr_log(WLR_ERROR, "Could not enable transparency for %s", id);
		return;
	}
	if (!save_apps(server)) {
		wlr_log(WLR_INFO, "Transparency for %s changed for this session only", id);
	}
	wl_list_for_each(other, &server->views, link) {
		if (other->mapped && other->output && view_app_id(other) && !strcmp(view_app_id(other), id)) {
			other->opacity_started = server->config.animations ? now : 0;
			refresh_view_opacity(other);
			effects_damage_view(other);
			wlr_output_schedule_frame(other->output->wlr);
		}
	}
}
