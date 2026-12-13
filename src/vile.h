#ifndef VILE_H
#define VILE_H

#include <stdbool.h>
#include "config.h"
#include <stdint.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_shell.h>

#define SHADOW 18
#define LISTEN(signal, listener, handler) do { \
	(listener).notify = (handler); \
	wl_signal_add((signal), &(listener)); \
} while (0)

struct gpu_output {
	unsigned scene_texture, sample_texture, blur_texture, blur_fbo, fbo, cache_texture, cache_fbo;
	int width, height;
	bool failed, cache_failed, logged_cached_mode;
	struct wlr_damage_ring history;
	struct wlr_drm_syncobj_timeline *render_timeline;
	uint64_t render_point;
	bool timeline_checked;
};

struct workspace {
	struct wl_list link;
	struct view *focused;
	double scroll, scroll_goal;
};

struct output {
	struct server *server;
	struct wlr_output *wlr;
	struct wlr_scene_output *scene;
	struct wlr_scene_rect *background;
	struct wl_list workspaces;
	struct workspace *workspace;
	struct wl_list link;
	struct wl_listener frame, destroy, request_state;
	struct wl_listener before_output_damage, after_output_damage;
	pixman_region32_t saved_scene_damage;
	bool separating_output_damage, needs_copy;
	struct gpu_output gpu;
	bool used_effects;
	double scroll, scroll_goal, tick;
	double resize_started, resize_progress;
};

struct view {
	struct server *server;
	struct output *output;
	struct workspace *workspace;
	struct wlr_xdg_toplevel *xdg;
	struct wlr_scene_tree *tree, *content;
	struct wlr_scene_rect *border;
	struct wl_list link;
	struct wl_listener map, unmap, commit, destroy, move, resize, maximize, fullscreen, app_id;
	bool mapped, fullscreened, maximized, positioned;
	struct wlr_box floating, target, geometry;
	bool is_floating;
	int requested_width, requested_height;
	uint64_t column;
	int column_width, stack_height, width_preset;
	double animated_width, animated_height;
	bool animating_size;
	double x, y, alpha, focus_highlight;
};

struct keyboard {
	struct server *server;
	struct wlr_keyboard *wlr;
	struct wl_list link;
	struct wl_listener key, modifiers, destroy;
	bool consumed[768];
};

struct server {
	struct wl_display *display;
	struct config config;
	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_scene *scene;
	struct wlr_scene_tree *backgrounds, *windows;
	struct wlr_scene_rect *drop_indicator;
	uint64_t next_column;
	struct wlr_output_layout *layout;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_theme;
	struct wlr_seat *seat;
	struct wl_list outputs, views, keyboards;
	struct view *focused, *grabbed;
	struct output *workspace_output;
	struct wlr_box grab_box;
	double grab_x, grab_y;
	uint32_t grab_edges, grab_button;
	bool tile_drag_moved, animate_resize, grab_centered;
	unsigned pointers;
	bool spawn_floating, effects, trace_damage, default_cursor;
	enum { DAMAGE_CACHE, DAMAGE_FULL, SCENE_REFERENCE, DAMAGE_NORMAL } repaint_mode;
	const char *terminal;
	char *transparency_path;
	struct wl_list transparent_apps;
	struct wl_listener new_output, layout_change, new_toplevel, new_popup, new_input;
	struct wl_listener motion, absolute, button, axis, pointer_frame, swipe;
	struct wl_listener cursor_request, selection, primary_selection;
};

double monotime(void);
void cycle_repaint_mode(struct server *server);
void spawn(const char *command);
struct output *active_output(struct server *server);
struct output *pointer_output(struct server *server);
void layout_output(struct output *output);
bool workspace_init(struct output *output);
void workspace_finish(struct output *output);
void workspace_prune(struct output *output);
void workspace_step(struct server *server, int direction, bool move);
bool view_on_workspace(const struct view *view, const struct output *output);
void focus_view(struct server *server, struct view *view);
void focus_step(struct server *server, int direction);
void set_fullscreen(struct view *view, bool fullscreen);
void toggle_window_floating(struct view *view);
bool view_is_tiled(const struct view *view);
bool same_column(const struct view *a, const struct view *b);
void move_tile(struct view *view, int dx, int dy, bool join_single);
void focus_column(struct server *server, int direction);
void focus_stack_row(struct view *view, int direction);
void resize_view(struct view *view, int width, int height);
void cycle_column_width(struct view *view);
int column_available_width(struct view *view);
bool column_is_centered(struct view *view);
bool column_last_row(struct view *view);
void update_tile_drop(struct view *view, bool commit);
void move_view_to_output(struct view *view, struct output *destination);
void move_tile_preview(struct view *view, double x, double y);
void clear_tile_drop(struct server *server);
void reveal_view(struct view *view);
void transparency_init(struct server *server, const char *config_path);
void transparency_finish(struct server *server);
void toggle_app_transparency(struct view *view);
float view_opacity(struct view *view);
void refresh_view_opacity(struct view *view);
void scroll_output(struct output *output, double delta);
bool animate(struct output *output, double now);
void setup_shell(struct server *server);
void setup_input(struct server *server);
void update_pointer(struct server *server, uint32_t time);
void start_grab(struct view *view, uint32_t edges, uint32_t button);
void effects_damage_view(struct view *view);
void effects_damage_outline(struct view *view);
void outline_color(const struct config *cfg, double focus, float color[static 4]);
bool effects_frame(struct output *output);
void effects_finish(struct output *output);
void effects_shutdown(struct server *server);

#endif
