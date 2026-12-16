#include "vile.h"
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <errno.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>

#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/gles2.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>

double monotime(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

void spawn(const char *command) {
	pid_t child = fork();
	if (child < 0) {
		perror("fork");
	} else if (child == 0) {
		/* Detach launchers without ignoring SIGCHLD in Xwayland's children. */
		pid_t detached = fork();
		if (detached < 0) {
			perror("fork");
			_exit(127);
		}
		if (detached > 0) _exit(0);
		sigset_t signals;
		sigemptyset(&signals);
		sigaddset(&signals, SIGINT);
		sigaddset(&signals, SIGTERM);
		sigprocmask(SIG_UNBLOCK, &signals, NULL);
		setsid();
		execl("/bin/sh", "sh", "-c", command, (char *)NULL);
		_exit(127);
	} else {
		while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
	}
}

extern char **environ;

static bool run_session_tool(char *const argv[]) {
	pid_t pid;
	int error = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
	if (error) {
		wlr_log(WLR_ERROR, "Cannot run %s: %s", argv[0], strerror(error));
		return false;
	}
	int status;
	pid_t result;
	do {
		result = waitpid(pid, &status, 0);
	} while (result < 0 && errno == EINTR);
	if (result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
	wlr_log(WLR_ERROR, "%s failed while configuring the desktop session", argv[0]);
	return false;
}

static bool start_desktop_portals(void) {
	char *const import[] = {"dbus-update-activation-environment", "--systemd",
		"WAYLAND_DISPLAY", "XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE", "DISPLAY", "XCURSOR_SIZE", NULL};
	char *const start[] = {"systemctl", "--user", "start", "vilewm-session.target", NULL};
	char *const refresh[] = {"systemctl", "--user", "--no-block", "try-restart", "xdg-desktop-portal.service", NULL};
	if (!run_session_tool(import) || !run_session_tool(start)) return false;
	run_session_tool(refresh);
	return true;
}

static pid_t start_session_command(const char *command) {
	posix_spawnattr_t attr;
	int error = posix_spawnattr_init(&attr);
	if (error) goto failed;

	sigset_t mask;
	sigprocmask(SIG_SETMASK, NULL, &mask);
	sigdelset(&mask, SIGINT);
	sigdelset(&mask, SIGTERM);
	pid_t pid = -1;
	char *argv[] = {"sh", "-c", (char *)command, NULL};
	error = posix_spawnattr_setsigmask(&attr, &mask);
	if (!error) error = posix_spawnattr_setpgroup(&attr, 0);
	if (!error) error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK);
	if (!error) error = posix_spawn(&pid, "/bin/sh", NULL, &attr, argv, environ);
	posix_spawnattr_destroy(&attr);
	if (!error) return pid;

failed:
	wlr_log(WLR_ERROR, "Cannot launch session startup command: %s", strerror(error));
	return -1;
}

static void stop_session_command(pid_t pid) {
	if (pid < 0) return;

	/* The shell can exit before its services. Signal the whole group before
	 * reaping the shell so its process group ID cannot be reused. */
	if (kill(-pid, SIGTERM) < 0 && errno != ESRCH) {
		wlr_log(WLR_ERROR, "Cannot stop session startup group: %s", strerror(errno));
	}
	const struct timespec interval = {.tv_nsec = 10000000};
	double deadline = monotime() + .5;
	do {
		pid_t result = waitpid(pid, NULL, WNOHANG);
		if (result == pid || (result < 0 && errno != EINTR)) return;
		nanosleep(&interval, NULL);
	} while (monotime() < deadline);

	kill(-pid, SIGKILL);
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

struct output *pointer_output(struct server *server) {
	struct wlr_output *wlr = wlr_output_layout_output_at(server->layout,
		server->cursor->x, server->cursor->y);
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output->wlr == wlr) {
			return output;
		}
	}
	return NULL;
}

struct output *active_output(struct server *server) {
	if (server->workspace_output) {
		return server->workspace_output;
	}
	struct output *output = pointer_output(server);
	if (output) {
		return output;
	}
	return wl_list_empty(&server->outputs) ? NULL :
		wl_container_of(server->outputs.next, output, link);
}

static void presented(struct wl_listener *listener, void *data) {
	struct output *output = wl_container_of(listener, output, present);
	const struct wlr_output_event_present *event = data;
	if (event->presented) {
		output->last_present = event->when.tv_sec + event->when.tv_nsec / 1e9;
		output->presented_seq = event->commit_seq;
	}
}

static void frame(struct wl_listener *listener, void *data) {
	(void)data;
	struct output *output = wl_container_of(listener, output, frame);
	if (!output->wlr->enabled || output->commit_retry) {
		return;
	}
	bool was_scrolling = output->scroll != output->scroll_goal;
	double now = monotime();
	bool moving = animate(output, now);
	struct server *server = output->server;
	bool centered = center_focus_cursor(output);
	bool refresh = output->refresh_pointer && !moving;
	if (refresh) output->refresh_pointer = false;
	if ((centered || refresh || (was_scrolling && output->scroll == output->scroll_goal)) &&
			!server->grabbed && !server->grab_button &&
			!server->seat->pointer_state.button_count && !wlr_seat_pointer_has_grab(server->seat) &&
			pointer_output(server) == output) {
		update_pointer(server, (uint32_t)(uint64_t)(now * 1000));
		wlr_seat_pointer_notify_frame(server->seat);
	}
	bool use_effects = output->server->effects &&
		output->wlr->transform == WL_OUTPUT_TRANSFORM_NORMAL &&
		effects_output_needs_pass(output);
	if (use_effects != output->used_effects) {
		wlr_damage_ring_add_whole(&output->scene->damage_ring);
		wlr_damage_ring_add_whole(&output->gpu.history);
		output->used_effects = use_effects;
		output->last_path_change = now;
		output->path_changes++;
		if (!use_effects) {
			pixman_region32_clear(&output->output_damage);
			output->needs_copy = false;
		}
		wlr_log(WLR_DEBUG, "%s: %s", output->wlr->name,
			use_effects ? "wlroots pass with VileWM effects" : "wlroots scene");
	}
	bool ok = use_effects ? effects_frame(output) : wlr_scene_output_commit(output->scene, NULL);
	if (ok) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		wlr_scene_output_send_frame_done(output->scene, &now);
	}
	if (moving) {
		wlr_output_schedule_frame(output->wlr);
	}
}

/* wlroots folds output-local damage (including the software cursor) into its
 * scene ring. Preserve the scene region across that listener: our output
 * copy and cursor pass repair output-local damage independently. */
static void before_output_damage(struct wl_listener *listener, void *data) {
	(void)data;
	struct output *output = wl_container_of(listener, output, before_output_damage);
	if (output->scene && output->used_effects &&
			(output->server->repaint_mode == DAMAGE_DIRECT ||
			 output->server->repaint_mode == DAMAGE_CACHE ||
			 output->server->repaint_mode == DAMAGE_CACHE_PARTIAL) && !output->gpu.failed &&
			output->wlr->transform == WL_OUTPUT_TRANSFORM_NORMAL) {
		pixman_region32_copy(&output->saved_scene_damage, &output->scene->damage_ring.current);
		output->separating_output_damage = true;
	}
}

static void after_output_damage(struct wl_listener *listener, void *data) {
	const struct wlr_output_event_damage *event = data;
	struct output *output = wl_container_of(listener, output, after_output_damage);
	if (output->separating_output_damage) {
		pixman_region32_copy(&output->scene->damage_ring.current, &output->saved_scene_damage);
		output->separating_output_damage = false;
		pixman_region32_union(&output->output_damage, &output->output_damage, event->damage);
		output->needs_copy = true;
	}
}

static void destroy_output(struct wl_listener *listener, void *data) {
	(void)data;
	struct output *output = wl_container_of(listener, output, destroy);
	detach_output(output);
}

void detach_output(struct output *output) {
	struct server *server = output->server;
	close_output_layers(output);
	finish_scene_fades(output);
	wl_list_remove(&output->link);
	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->present.link);
	if (output->commit_retry) wl_event_source_remove(output->commit_retry);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->before_output_damage.link);
	wl_list_remove(&output->after_output_damage.link);
	pixman_region32_fini(&output->saved_scene_damage);
	pixman_region32_fini(&output->output_damage);
	pixman_region32_fini(&output->cursor_region);
	struct output *next = wl_list_empty(&server->outputs) ? NULL :
		wl_container_of(server->outputs.next, next, link);
	if (server->workspace_output == output) server->workspace_output = next;
	if (server->grabbed && server->grabbed->output == output) {
		clear_tile_drop(server);
		server->grabbed = NULL;
	}
	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		if (view->output == output) {
			view->output = next;
			view->workspace = next && view->mapped ? next->workspace : NULL;
			view->positioned = false;
			if (!next) {
				wlr_scene_node_set_enabled(&view->tree->node, false);
			}
		}
	}
	effects_finish(output);
	if (output->backdrop)
		wlr_scene_node_destroy(&output->backdrop->node);
	if (output->background) {
		wlr_scene_node_destroy(&output->background->node);
	}
	if (next) {
		if (server->focused && server->focused->output == next) {
			next->workspace->focused = server->focused;
			server->workspace_output = next;
		}
		workspace_prune(next);
		layout_output(next);
	} else if (server->focused && !server->focused->output) {
		focus_view(server, NULL);
	}
	workspace_finish(output);
	free(output);
	ipc_changed(server);
}

static void layout_change(struct wl_listener *listener, void *data) {
	(void)data;
	struct server *server = wl_container_of(listener, server, layout_change);
	outputs_changed(server);
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (wlr_output_layout_get(server->layout, output->wlr)) {
			output->gpu.wallpaper_dirty = true;
			arrange_layers(output);
			layout_output(output);
		}
	}
}

static void request_state(struct wl_listener *listener, void *data) {
	struct output *output = wl_container_of(listener, output, request_state);
	struct wlr_output_event_request_state *event = data;
	if (wlr_output_commit_state(output->wlr, event->state)) {
		outputs_changed(output->server);
		output->gpu.wallpaper_dirty = true;
		arrange_layers(output);
		layout_output(output);
		wlr_damage_ring_add_whole(&output->scene->damage_ring);
		wlr_output_schedule_frame(output->wlr);
	}
}

void background_color(const struct config *cfg, float color[static 4]) {
	color[0] = cfg->has_background ? cfg->background[0] : .048f;
	color[1] = cfg->has_background ? cfg->background[1] : .063f;
	color[2] = cfg->has_background ? cfg->background[2] : .096f;
	color[3] = 1;
}

static void new_output(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr = data;
	if (wlr->non_desktop || !wlr_output_init_render(wlr, server->allocator, server->renderer)) {
		return;
	}
	track_connector(server, wlr);
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	const struct monitor_config *profile = NULL;
	for (int i = 0; i < server->config.monitor_count; i++) {
		if (!strcmp(wlr->name, server->config.monitors[i].name)) profile = &server->config.monitors[i];
	}
	struct wlr_output_mode *preferred = wlr_output_preferred_mode(wlr), *mode = preferred;
	if (profile && profile->width) {
		struct wlr_output_mode *candidate;
		int best = 501;
		wl_list_for_each(candidate, &wlr->modes, link) {
			int delta = abs(candidate->refresh - profile->refresh);
			if (candidate->width == profile->width && candidate->height == profile->height && delta < best) {
				mode = candidate;
				best = delta;
			}
		}
		if (best == 501) wlr_log(WLR_INFO, "%s: requested mode unavailable, using preferred mode", wlr->name);
	}
	if (mode) wlr_output_state_set_mode(&state, mode);
	if (profile && profile->scale > 0) wlr_output_state_set_scale(&state, profile->scale);
	bool enabled = wlr_output_commit_state(wlr, &state);
	if (!enabled && profile) {
		wlr_log(WLR_INFO, "%s: configured output state rejected, trying defaults", wlr->name);
		wlr_output_state_finish(&state);
		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, true);
		if (preferred) wlr_output_state_set_mode(&state, preferred);
		enabled = wlr_output_commit_state(wlr, &state);
	}
	wlr_output_state_finish(&state);
	if (!enabled) {
		wlr_log(WLR_ERROR, "Could not enable %s", wlr->name);
		return;
	}

	attach_output(server, wlr, profile);
}

bool attach_output(struct server *server, struct wlr_output *wlr, const struct monitor_config *profile) {
	struct output *output = calloc(1, sizeof(*output));
	if (!output) {
		return false;
	}
	output->server = server;
	output->wlr = wlr;
	wl_list_init(&output->scene_fades);
	if (!workspace_init(output)) {
		free(output);
		return false;
	}
	pixman_region32_init(&output->saved_scene_damage);
	pixman_region32_init(&output->output_damage);
	pixman_region32_init(&output->cursor_region);
	LISTEN(&wlr->events.damage, output->before_output_damage, before_output_damage);
	output->scene = wlr_scene_output_create(server->scene, wlr);
	LISTEN(&wlr->events.damage, output->after_output_damage, after_output_damage);
	struct wlr_output_layout_output *entry = profile && profile->positioned ?
		wlr_output_layout_add(server->layout, wlr, profile->x, profile->y) :
		wlr_output_layout_add_auto(server->layout, wlr);
	if (!output->scene || !entry) {
		if (output->scene) {
			wlr_scene_output_destroy(output->scene);
		}
		if (entry) {
			wlr_output_layout_remove(server->layout, wlr);
		}
		wl_list_remove(&output->before_output_damage.link);
		wl_list_remove(&output->after_output_damage.link);
		pixman_region32_fini(&output->saved_scene_damage);
		pixman_region32_fini(&output->output_damage);
		pixman_region32_fini(&output->cursor_region);
		workspace_finish(output);
		free(output);
		return false;
	}
	wlr_scene_output_layout_add_output(server->scene_layout, entry, output->scene);
	float color[4];
	background_color(&server->config, color);
	output->background = wlr_scene_rect_create(server->backgrounds, 1, 1, color);
	if (!server->effects)
		output->backdrop = wlr_scene_buffer_create(server->backgrounds, NULL);
	wlr_damage_ring_init(&output->gpu.history);
	wl_list_insert(server->outputs.prev, &output->link);
	LISTEN(&wlr->events.frame, output->frame, frame);
	LISTEN(&wlr->events.present, output->present, presented);
	LISTEN(&wlr->events.destroy, output->destroy, destroy_output);
	LISTEN(&wlr->events.request_state, output->request_state, request_state);
	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!view->output) {
			view->output = output;
			view->workspace = view->mapped ? output->workspace : NULL;
			wlr_scene_node_set_enabled(&view->tree->node, view->mapped);
		}
	}
	workspace_prune(output);
	arrange_layers(output);
	layout_output(output);
	wlr_output_schedule_frame(wlr);
	wlr_log(WLR_INFO, "Enabled output %s", wlr->name);
	return true;
}

static int terminate(int signal, void *data) {
	(void)signal;
	wl_display_terminate(data);
	return 0;
}

void cycle_repaint_mode(struct server *server) {
	if (!server->effects) {
		return;
	}
	const char *mode = NULL;
	switch (server->repaint_mode) {
	case DAMAGE_DIRECT:
		server->repaint_mode = DAMAGE_CACHE;
		mode = "GLES cached scene with full output copy";
		break;
	case DAMAGE_CACHE_PARTIAL:
		server->repaint_mode = DAMAGE_DIRECT;
		mode = "GLES direct to output with tracked damage";
		break;
	case DAMAGE_CACHE:
		server->repaint_mode = DAMAGE_FULL;
		mode = "GLES full repaint";
		break;
	case DAMAGE_FULL:
		server->repaint_mode = SCENE_REFERENCE;
		mode = "wlroots scene renderer";
		break;
	case SCENE_REFERENCE:
		server->repaint_mode = DAMAGE_NORMAL;
		mode = "GLES tracked damage with swapchain reuse";
		break;
	case DAMAGE_NORMAL:
		server->repaint_mode = DAMAGE_CACHE_PARTIAL;
		mode = "GLES cached scene with damage-tracked output copy";
		break;
	}
	wlr_log(WLR_INFO, "Flicker diagnostic: %s", mode);
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		wlr_damage_ring_add_whole(&output->scene->damage_ring);
		wlr_damage_ring_add_whole(&output->gpu.history);
		wlr_output_schedule_frame(output->wlr);
	}
}

struct config_reload {
	struct server *server;
	struct config_files files;
	struct wl_event_source *timer;
	const char *path;
	bool pending;
};

static int reload_config(void *data) {
	struct config_reload *reload = data;
	wl_event_source_timer_update(reload->timer, 200);
	if (!config_files_changed(&reload->files)) {
		reload->pending = false;
		return 0;
	}
	/* Give editors and direct cache writes a turn to finish. */
	if (!reload->pending) {
		reload->pending = true;
		return 0;
	}

	struct config next;
	struct config_files files = {0};
	config_defaults(&next);
	bool valid = config_load(&next, reload->path, true, &files);
	if (config_files_changed(&files)) {
		config_files_finish(&files);
		return 0;
	}
	config_files_finish(&reload->files);
	reload->files = files;
	reload->pending = false;
	struct server *server = reload->server;
	if (!valid || !reload_input(server, &next)) {
		wlr_log(WLR_ERROR, "Keeping previous VileWM config after error in %s", reload->path);
		return 0;
	}

	if (next.desktop_portals != server->config.desktop_portals)
		wlr_log(WLR_INFO, "%s", "The desktop-portals setting applies at the next launch");
	if (next.shader_effects != server->config.shader_effects)
		wlr_log(WLR_INFO, "%s", "The shader-effects setting applies at the next launch");
	bool wallpaper_changed = next.passes != server->config.passes ||
		next.offset != server->config.offset || next.has_background != server->config.has_background ||
		memcmp(next.background, server->config.background, sizeof(next.background)) != 0;
	server->config = next;
	set_drop_indicator_color(server, server->drop_indicator->color[3]);
	struct view *view;
	wl_list_for_each(view, &server->views, link) refresh_view_config(view);
	struct layer_surface *layer;
	wl_list_for_each(layer, &server->layer_surfaces, link) refresh_layer_rule(layer);
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		output->gpu.wallpaper_dirty |= wallpaper_changed;
		layout_output(output);
		wlr_damage_ring_add_whole(&output->scene->damage_ring);
		wlr_output_schedule_frame(output->wlr);
	}
	if (server->focused) reveal_view(server->focused);
	wlr_log(WLR_INFO, "Reloaded VileWM config from %s", reload->path);
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 1 && !strcmp(argv[1], "update")) {
		argv[1] = "vilewm-update";
		execvp(argv[1], &argv[1]);
		perror(argv[1]);
		return EXIT_FAILURE;
	}
	const char *startup = NULL, *config_path = NULL;
	bool check_config = false;
	enum { EFFECTS_FROM_CONFIG, EFFECTS_OFF, EFFECTS_ON } effects_option = EFFECTS_FROM_CONFIG;
	bool debug = false;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--config") && i + 1 < argc) {
			config_path = argv[++i];
		} else if (!strcmp(argv[i], "--check-config")) {
			check_config = true;
		} else if (!strcmp(argv[i], "--no-effects")) {
			effects_option = EFFECTS_OFF;
		} else if (!strcmp(argv[i], "--shader-effects")) {
			effects_option = EFFECTS_ON;
		} else if (!strcmp(argv[i], "--debug")) {
			debug = true;
		} else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
			startup = argv[++i];
		} else {
			fprintf(stderr, "Usage: %s [-s command] [--config PATH] [--check-config] [--shader-effects | --no-effects] [--debug]\n       %s update [--binary PATH]\n", argv[0], argv[0]);
			return strcmp(argv[i], "--help") != 0;
		}
	}

	wlr_log_init(debug ? WLR_DEBUG : WLR_INFO, NULL);

	struct server server = {
		.repaint_mode = DAMAGE_DIRECT,
		.trace_damage = debug,
		.terminal = getenv("VILEWM_TERMINAL"),
	};
	config_defaults(&server.config);
	bool required = config_path != NULL;
	char *default_path = NULL;
	if (!config_path) {
		const char *base = getenv("XDG_CONFIG_HOME");
		bool xdg = base && base[0] == '/';
		if (!xdg) base = getenv("HOME");
		if (base && *base) {
			const char *suffix = xdg ? "/vile/wm/config.conf" : "/.config/vile/wm/config.conf";
			default_path = malloc(strlen(base) + strlen(suffix) + 1);
			if (!default_path) return EXIT_FAILURE;
			strcpy(default_path, base);
			strcat(default_path, suffix);
			config_path = default_path;
		}
	}
	struct config_reload reload = {.server = &server, .path = config_path};
	bool valid = !config_path ||
		config_load(&server.config, config_path, required || check_config, &reload.files);
	if (check_config || (required && !valid)) {
		config_files_finish(&reload.files);
		free(default_path);
		return valid ? EXIT_SUCCESS : EXIT_FAILURE;
	}
	if (!valid) config_defaults(&server.config);
	transparency_init(&server, config_path);
	if (!server.terminal || !*server.terminal) server.terminal = server.config.terminal;
	wl_list_init(&server.outputs);
	wl_list_init(&server.views);
	wl_list_init(&server.keyboards);
	wl_list_init(&server.layer_surfaces);
	server.display = wl_display_create();
	if (!server.display) {
		config_files_finish(&reload.files);
		free(default_path);
		transparency_finish(&server);
		return EXIT_FAILURE;
	}
	struct wl_event_loop *loop = wl_display_get_event_loop(server.display);
	int status = EXIT_FAILURE;
	pid_t startup_pid = -1;
	bool desktop_portals_started = false;
	struct wl_event_source *sigint = NULL, *sigterm = NULL;
	server.backend = wlr_backend_autocreate(loop, NULL);
	if (!server.backend) {
		goto cleanup;
	}
	server.renderer = wlr_renderer_autocreate(server.backend);
	if (!server.renderer || !wlr_renderer_init_wl_display(server.renderer, server.display)) {
		goto cleanup;
	}
	bool shader_effects = effects_option == EFFECTS_ON ||
		(effects_option == EFFECTS_FROM_CONFIG && server.config.shader_effects);
	server.effects = shader_effects && wlr_renderer_is_gles2(server.renderer);
	if (shader_effects && !server.effects)
		wlr_log(WLR_INFO, "%s", "Shader effects require GLES2. Using the wlroots scene renderer.");
	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		goto cleanup;
	}
	int render_fd = wlr_renderer_get_drm_fd(server.renderer);
	if (render_fd >= 0 && server.renderer->features.timeline && server.backend->features.timeline)
		server.explicit_sync = wlr_linux_drm_syncobj_manager_v1_create(server.display, 1, render_fd) != NULL;
	wlr_log(WLR_INFO, "Client explicit sync %s", server.explicit_sync ? "enabled" : "unavailable");
	struct wlr_compositor *compositor = wlr_compositor_create(server.display, 6, server.renderer);
	if (!compositor) goto cleanup;
	wlr_subcompositor_create(server.display);
	wlr_data_device_manager_create(server.display);
	wlr_primary_selection_v1_device_manager_create(server.display);
	/* VileShot uses these wlroots protocols for capture and clipboard ownership. */
	if (!wlr_screencopy_manager_v1_create(server.display) ||
			!wlr_data_control_manager_v1_create(server.display) || !setup_capture(&server)) goto cleanup;
	wlr_viewporter_create(server.display);
	server.relative_pointer = wlr_relative_pointer_manager_v1_create(server.display);
	server.pointer_constraints = wlr_pointer_constraints_v1_create(server.display);
	if (!server.relative_pointer || !server.pointer_constraints) goto cleanup;
	server.layout = wlr_output_layout_create(server.display);
	/* An opaque scene node can still contribute pixels through glass above it. */
	if (server.effects) {
		setenv("WLR_SCENE_DISABLE_VISIBILITY", "1", 1);
	}
	server.scene = wlr_scene_create();
	server.backgrounds = wlr_scene_tree_create(&server.scene->tree);
	server.layers[0] = wlr_scene_tree_create(&server.scene->tree);
	server.layer_transitions[0] = wlr_scene_tree_create(&server.scene->tree);
	server.layers[1] = wlr_scene_tree_create(&server.scene->tree);
	server.layer_transitions[1] = wlr_scene_tree_create(&server.scene->tree);
	server.windows = wlr_scene_tree_create(&server.scene->tree);
	server.transitions = wlr_scene_tree_create(&server.scene->tree);
	server.x11_popups = wlr_scene_tree_create(&server.scene->tree);
	const float drop_color[4] = {0};
	server.drop_indicator = wlr_scene_rect_create(&server.scene->tree, 1, 1, drop_color);
	wlr_scene_node_set_enabled(&server.drop_indicator->node, false);
	server.layers[2] = wlr_scene_tree_create(&server.scene->tree);
	server.layer_transitions[2] = wlr_scene_tree_create(&server.scene->tree);
	server.layers[3] = wlr_scene_tree_create(&server.scene->tree);
	server.layer_transitions[3] = wlr_scene_tree_create(&server.scene->tree);
	server.drag_icons = wlr_scene_tree_create(&server.scene->tree);
	if (!server.drag_icons) goto cleanup;
	if (!setup_layers(&server)) goto cleanup;
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.layout);
	wlr_xdg_output_manager_v1_create(server.display, server.layout);
	if (!setup_output_manager(&server)) goto cleanup;
	LISTEN(&server.backend->events.new_output, server.new_output, new_output);
	LISTEN(&server.layout->events.change, server.layout_change, layout_change);
	setup_shell(&server);
	char cursor_size[16];
	snprintf(cursor_size, sizeof(cursor_size), "%d", server.config.cursor_size);
	setenv("XCURSOR_SIZE", cursor_size, 1);
	setup_input(&server);
	if (!setup_decorations(&server)) goto cleanup;

	const char *socket = wl_display_add_socket_auto(server.display);
	if (!socket || !wlr_backend_start(server.backend)) {
		goto cleanup;
	}
	setenv("WAYLAND_DISPLAY", socket, 1);
	setenv("XDG_SESSION_TYPE", "wayland", 1);
	setenv("XDG_CURRENT_DESKTOP", "VileWM", 1);
	setup_xwayland(&server, compositor);
	ipc_init(&server, socket);
	sigint = wl_event_loop_add_signal(loop, SIGINT, terminate, server.display);
	sigterm = wl_event_loop_add_signal(loop, SIGTERM, terminate, server.display);
	wlr_log(WLR_INFO, "Wayland socket %s, shader effects %s", socket,
		server.effects ? "enabled" : "disabled (wlroots scene renderer)");
	if (server.config.desktop_portals) desktop_portals_started = start_desktop_portals();
	if (!startup && *server.config.startup) startup = server.config.startup;
	if (startup) startup_pid = start_session_command(startup);
	if (reload.path) {
		reload.timer = wl_event_loop_add_timer(loop, reload_config, &reload);
		if (reload.timer) wl_event_source_timer_update(reload.timer, 200);
		else wlr_log(WLR_ERROR, "Cannot watch configuration %s", reload.path);
	}
	wl_display_run(server.display);
	status = EXIT_SUCCESS;

cleanup:
	stop_session_command(startup_pid);
	if (desktop_portals_started) {
		char *const stop[] = {"systemctl", "--user", "stop", "vilewm-session.target", NULL};
		run_session_tool(stop);
	}
	if (reload.timer) wl_event_source_remove(reload.timer);
	config_files_finish(&reload.files);
	free(default_path);
	ipc_finish(&server);
	if (sigint) {
		wl_event_source_remove(sigint);
	}
	if (sigterm) {
		wl_event_source_remove(sigterm);
	}
	if (server.xwayland) {
		wl_display_set_global_filter(server.display, NULL, NULL);
		wl_list_remove(&server.new_x11_surface.link);
		wlr_xwayland_destroy(server.xwayland);
	}
	if (server.grab_resize_timer) wl_event_source_remove(server.grab_resize_timer);
	wl_display_destroy_clients(server.display);
	if (server.output_manager) {
		wl_list_remove(&server.apply_outputs.link);
		wl_list_remove(&server.test_outputs.link);
	}
	if (server.capture_request.notify) wl_list_remove(&server.capture_request.link);
	if (server.new_decoration.notify) wl_list_remove(&server.new_decoration.link);
	if (server.new_layer.notify) wl_list_remove(&server.new_layer.link);
	if (server.new_output.notify) {
		wl_list_remove(&server.new_output.link);
		wl_list_remove(&server.new_input.link);
		wl_list_remove(&server.layout_change.link);
		wl_list_remove(&server.new_toplevel.link);
		wl_list_remove(&server.new_popup.link);
		wl_list_remove(&server.motion.link);
		wl_list_remove(&server.absolute.link);
		wl_list_remove(&server.button.link);
		wl_list_remove(&server.axis.link);
		wl_list_remove(&server.pointer_frame.link);
		wl_list_remove(&server.swipe.link);
		wl_list_remove(&server.cursor_request.link);
		if (server.cursor_shape_request.notify) wl_list_remove(&server.cursor_shape_request.link);
		wl_list_remove(&server.pointer_focus.link);
		wl_list_remove(&server.new_constraint.link);
		wl_list_remove(&server.constraint_keyboard_focus.link);
		wl_list_remove(&server.selection.link);
		wl_list_remove(&server.request_drag.link);
		wl_list_remove(&server.start_drag.link);
		wl_list_remove(&server.primary_selection.link);
	}
	if (server.backend) {
		wlr_backend_destroy(server.backend);
	}
	if (server.publish_outputs) wl_event_source_remove(server.publish_outputs);
	effects_shutdown(&server);
	if (server.cursor) {
		wlr_cursor_destroy(server.cursor);
		wlr_xcursor_manager_destroy(server.cursor_theme);
	}
	if (server.layout) {
		wlr_output_layout_destroy(server.layout);
	}
	if (server.scene) {
		wlr_scene_node_destroy(&server.scene->tree.node);
	}
	if (server.allocator) {
		wlr_allocator_destroy(server.allocator);
	}
	if (server.renderer) {
		wlr_renderer_destroy(server.renderer);
	}
	wl_display_destroy(server.display);
	transparency_finish(&server);
	return status;
}
