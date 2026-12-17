#ifndef VILE_H
#define VILE_H

#include <stdbool.h>
#include "config.h"
#include <stdint.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/xwayland/xwayland.h>

#define LISTEN(signal, listener, handler) do { \
	(listener).notify = (handler); \
	wl_signal_add((signal), &(listener)); \
} while (0)

struct gpu_output {
	unsigned scene_texture, wallpaper_texture, fbo;
	int width, height;
	bool wallpaper_dirty;
	bool failed, direct_failed, logged_direct_mode;
	struct wlr_damage_ring history;
	struct wlr_drm_syncobj_timeline *render_timeline;
	uint64_t render_point;
	bool timeline_checked, client_sync_failed;
};

struct workspace {
	uint64_t id;
	struct wl_list link;
	struct view *focused;
	double scroll, scroll_goal;
};

struct output {
	struct server *server;
	struct wlr_output *wlr;
	struct wlr_scene_output *scene;
	struct wlr_scene_tree *fading_overview;
	double overview_started, overview_from;
	float overview_alpha;
	struct wlr_scene_rect *background;
	struct wlr_scene_buffer *backdrop;
	int backdrop_width;
	struct wl_list workspaces, scene_fades;
	struct workspace *workspace;
	struct wl_list link;
	struct wl_listener frame, present, destroy, request_state;
	struct wl_event_source *commit_retry;
	unsigned commit_failures, path_changes;
	double last_present, last_path_change, last_commit;
	uint32_t presented_seq;
	struct wl_listener before_output_damage, after_output_damage;
	pixman_region32_t saved_scene_damage, output_damage, cursor_region;
	bool refresh_pointer;
	bool separating_output_damage, needs_copy;
	struct gpu_output gpu;
	struct wlr_box usable;
	bool used_effects, closing;
	double scroll, scroll_goal, tick;
	double resize_started, resize_progress;
};

struct scene_shadow {
	struct wlr_scene_tree *tree;
	struct wlr_scene_buffer *tiles[8];
	struct shadow_config style;
	int width, height, top, bottom;
	float scale;
};

struct layer_surface {
	struct output *output;
	struct wlr_layer_surface_v1 *wlr;
	struct wlr_scene_tree *tree;
	struct wlr_scene_layer_surface_v1 *scene;
	struct wl_list link;
	struct wl_listener commit, map, unmap, destroy, popup;
	bool blur, mapped, shadows;
	struct shadow_config shadow;
	struct scene_shadow drop_shadow;
	int corner_radius;
};

struct view {
	uint64_t id;
	struct window_rule rule;
	struct server *server;
	struct output *output;
	struct workspace *workspace;
	struct wlr_xdg_toplevel *xdg;
	struct wlr_xdg_toplevel_decoration_v1 *decoration;
	bool negotiated_titlebar;
	struct wlr_xwayland_surface *x11;
	struct wl_listener associate, dissociate, map_request, minimize, size_hints, request_configure, request_activate, set_geometry, set_override_redirect;
	struct wlr_scene_tree *tree, *content;
	struct wlr_scene *capture_scene;
	struct wlr_ext_foreign_toplevel_handle_v1 *capture_handle;
	struct wlr_ext_image_capture_source_v1 *capture_source;
	struct scene_shadow drop_shadow;
	struct wlr_scene_buffer *titlebar;
	struct wlr_texture *title_texture;
	int title_width, title_height, title_pixel_width, title_pixel_height;
	bool title_dirty, title_mode_visible;
	double title_fade_started;
	struct wlr_scene_rect *borders[4];
	struct wl_list link;
	struct wl_listener map, unmap, commit, destroy, move, resize, maximize, fullscreen, app_id, title;
	bool mapped, fullscreened, maximized, positioned;
	bool inferred_fullscreen, force_windowed;
	struct wlr_box floating, target, geometry;
	bool is_floating;
	int requested_width, requested_height;
	uint64_t column;
	int column_width, stack_height, width_preset, grab_stack_height;
	double animated_width, animated_height;
	bool animating_size;
	double x, y, alpha, focus_highlight;
	double focus_started, focus_from;
	double opacity_started;
	float opacity_from, surface_opacity;
};

struct keyboard {
	struct server *server;
	struct wlr_keyboard *wlr;
	struct wl_list link;
	struct wl_listener key, modifiers, destroy;
	bool consumed[768];
};

struct server {
	struct overview *overview;
	struct wl_display *display;
	struct config config;
	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_scene *scene;
	struct wlr_ext_foreign_toplevel_list_v1 *capture_toplevels;
	struct wl_listener capture_request;
	struct wlr_scene_tree *drag_icons;
	struct wlr_scene_tree *backgrounds, *windows, *transitions, *x11_popups, *layers[4], *layer_transitions[4];
	struct wlr_xwayland *xwayland;
	struct wl_listener new_x11_surface;
	struct wl_list layer_surfaces;
	struct wl_listener new_decoration;
	struct wl_listener new_layer;
	struct layer_surface *layer_focus, *layer_on_demand;
	struct ipc *ipc;
	uint64_t next_object_id, dismiss_serial;
	struct wlr_scene_rect *drop_indicator;
	uint64_t next_column;
	struct wlr_output_layout *layout;
	struct wlr_output_manager_v1 *output_manager;
	struct wl_listener apply_outputs, test_outputs;
	struct wl_list connectors;
	struct wl_event_source *publish_outputs;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_cursor *cursor;
	struct wlr_relative_pointer_manager_v1 *relative_pointer;
	struct wlr_pointer_constraints_v1 *pointer_constraints;
	struct wlr_pointer_constraint_v1 *constraint;
	struct wl_listener new_constraint, constraint_destroy, constraint_region, constraint_keyboard_focus;
	struct wlr_xcursor_manager *cursor_theme;
	const char *cursor_shape;
	struct wlr_seat *seat;
	struct wl_list outputs, views, keyboards, terminal_launches;
	struct view *focused, *grabbed;
	bool center_on_focus;
	struct output *workspace_output;
	struct wlr_box grab_box;
	double grab_x, grab_y, last_grab_resize, drop_fade_started;
	struct wl_event_source *grab_resize_timer;
	bool grab_resize_pending;
	uint32_t grab_edges, grab_button, overview_button;
	bool tile_drag_moved, animate_resize, grab_centered;
	unsigned pointers;
	bool spawn_floating, effects, trace_damage, explicit_sync;
	const char *terminal;
	char *transparency_path;
	struct wl_list transparent_apps;
	struct wl_listener new_output, layout_change, new_toplevel, new_popup, new_input;
	struct wl_listener motion, absolute, button, axis, pointer_frame, swipe;
	struct wl_listener request_drag, start_drag;
	struct wl_listener cursor_request, cursor_shape_request, pointer_focus, selection, primary_selection;
};

struct wlr_scene_tree *overview_tree(struct output *output);
bool animate_overview(struct output *output, double now);
void finish_overview_fade(struct output *output);
float view_render_alpha(struct view *view);
bool overview_active(struct output *output);
void overview_open(struct server *server);
void overview_close_selected(struct server *server);
void overview_close(struct server *server, bool select);
void overview_changed(struct server *server);
void overview_key(struct server *server, xkb_keysym_t sym, bool reverse);
void overview_release(struct server *server);
void overview_motion(struct server *server);
void overview_click(struct server *server, bool left);
void overview_scroll(struct server *server, double delta, bool discrete);
void overview_visibility(struct output *output, bool snap);
enum overview_label_style { OVERVIEW_LABEL, OVERVIEW_HEADING, OVERVIEW_ACTIVE };
void overview_label(struct wlr_scene_tree *tree, struct output *output, const char *text,
	int x, int y, int width, int height, enum overview_label_style style);

double monotime(void);
pid_t spawn(const char *command);
void overview_spawn_terminal(struct server *server);
void place_overview_terminal(struct view *view);
void finish_terminal_launches(struct server *server);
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
void set_maximized(struct view *view, bool maximized);
void toggle_window_floating(struct view *view);
bool view_is_tiled(const struct view *view);
bool view_is_moving(const struct view *view);
bool same_column(const struct view *a, const struct view *b);
void move_tile(struct view *view, int dx, int dy, bool join_single);
void focus_column(struct server *server, int direction);
void focus_stack_row(struct view *view, int direction);
void resize_view(struct view *view, int width, int height);
void cycle_column_width(struct view *view);
int column_available_width(struct view *view);
bool column_is_centered(struct view *view);
bool has_row_below(struct view *view);
uint32_t prepare_column_resize(struct view *view, uint32_t edges);
void update_tile_drop(struct view *view, bool commit);
void move_view_to_output(struct view *view, struct output *destination);
void move_tile_preview(struct view *view, double x, double y);
void finish_view_move(struct view *view);
void clear_tile_drop(struct server *server);
void set_drop_indicator_color(struct server *server, float alpha);
bool animate_drop_indicator(struct output *output, double now);
void reveal_view(struct view *view);
void transparency_init(struct server *server, const char *config_path);
void transparency_finish(struct server *server);
void toggle_app_transparency(struct view *view);
float view_opacity(struct view *view);
void refresh_view_opacity(struct view *view);
void scroll_output(struct output *output, double delta);
bool animate(struct output *output, double now);
double animation_progress(const struct config *cfg, double elapsed, double duration);
void fade_scene_in(struct output *output, struct wlr_scene_node *node);
float scene_fade_alpha(struct output *output, struct wlr_scene_node *node, double now);
void fade_scene_out(struct output *output, struct wlr_scene_node *node, struct wlr_scene_node *unmapped);
void fade_view_out(struct view *view, struct wlr_scene_node *node, struct wlr_scene_node *unmapped);
struct surface_clip {
	struct wlr_box box;
	float top_radius, bottom_radius;
};
struct view_clips {
	struct surface_clip body, title;
	float motion[2];
};
struct retained_outline {
	struct wlr_box quad, mask;
	float top_radius, bottom_radius, width;
	float motion[2], color[4];
};
struct view_clips effects_view_clips(struct output *output, struct view *view, int title);
struct retained_outline effects_view_outline(struct output *output, struct view *view,
	int title, const struct view_clips *clips);
const struct surface_clip *retained_buffer_clip(struct wlr_scene_buffer *buffer, const float **motion);
bool animate_scene_fades(struct output *output, double now);
void finish_scene_fades(struct output *output);
void for_each_retained_buffer(struct output *output, struct wlr_scene_tree *parent,
	wlr_scene_buffer_iterator_func_t iterator,
	void (*outline)(const struct retained_outline *, float alpha, void *data), void *data);
struct wlr_texture *retained_buffer_texture(struct wlr_scene_buffer *buffer);
void fade_view_in(struct view *view);
float animated_view_opacity(struct view *view, double now);
bool workspace_activate(struct output *output, struct workspace *target, struct view *moving);
bool setup_layers(struct server *server);
void arrange_layers(struct output *output);
void update_layer_visibility(struct output *output, bool fullscreen);
bool setup_output_manager(struct server *server);
void track_connector(struct server *server, struct wlr_output *wlr);
void outputs_changed(struct server *server);
bool attach_output(struct server *server, struct wlr_output *wlr, const struct monitor_config *profile);
void detach_output(struct output *output);
void close_output_layers(struct output *output);
struct wlr_box output_work_area(struct output *output);
struct layer_surface *layer_at_node(struct server *server, struct wlr_scene_node *node);
void focus_layer_on_click(struct server *server, struct layer_surface *layer);
void sync_keyboard_focus(struct server *server);
void create_popup(struct wlr_xdg_popup *xdg, struct wlr_scene_tree *parent,
	struct view *view, struct layer_surface *layer);
void ipc_init(struct server *server, const char *wayland_socket);
void ipc_finish(struct server *server);
void ipc_changed(struct server *server);
int decoration_border(const struct config *cfg);
int titlebar_height(const struct view *view);
enum title_button { TITLE_BUTTON_NONE, TITLE_BUTTON_MAXIMIZE, TITLE_BUTTON_CLOSE };
bool titlebar_contains(const struct view *view, double x, double y);
enum title_button titlebar_button_at(const struct view *view, double x, double y);
void titlebar_update(struct view *view, const struct wlr_box *bounds);
void titlebar_invalidate(struct view *view);
bool setup_decorations(struct server *server);
void refresh_view_decoration(struct view *view);
void sync_view_decoration(struct view *view);
void set_negotiated_titlebar(struct view *view, bool enabled);
void setup_shell(struct server *server);
bool setup_capture(struct server *server);
void capture_view_map(struct view *view);
void capture_view_update(struct view *view);
void capture_view_unmap(struct view *view);
void setup_xwayland(struct server *server, struct wlr_compositor *compositor);
struct wlr_surface *view_surface(const struct view *view);
const char *view_app_id(const struct view *view);
const char *view_title(const struct view *view);
struct view_size_hints {
	int min_width, min_height, max_width, max_height;
};
struct view_size_hints view_size_hints(const struct view *view);
void view_close(struct view *view);
void setup_input(struct server *server);
bool reload_input(struct server *server, const struct config *next);
void refresh_view_config(struct view *view);
void refresh_layer_rule(struct layer_surface *layer);
void update_shadow(struct scene_shadow *shadow, struct wlr_scene_tree *parent,
	struct output *output, const struct shadow_config *style, struct wlr_box frame,
	int top, int bottom, float alpha, const struct wlr_box *bounds);
struct wlr_texture *decoration_texture(struct wlr_buffer *buffer);
struct wlr_buffer *scene_color_buffer(const float color[static 4]);
void update_scene_backdrop(struct output *output, const struct wlr_box *box);
void background_color(const struct config *cfg, float color[static 4]);
bool center_focus_cursor(struct output *output);
void update_pointer(struct server *server, uint32_t time);
void start_grab(struct view *view, uint32_t edges, uint32_t button);
void effects_damage_view(struct view *view);
void effects_damage_outline(struct view *view);
void outline_color(const struct config *cfg, double focus, float color[static 4]);
bool effects_frame(struct output *output);
bool effects_output_needs_pass(struct output *output);
void effects_finish(struct output *output);
void effects_shutdown(struct server *server);

#endif
