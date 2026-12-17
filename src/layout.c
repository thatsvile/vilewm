#include "vile.h"
#include <fnmatch.h>
#include <string.h>

#include <math.h>
#include <stdlib.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#include <wlr/xwayland/server.h>
#include <wlr/xwayland/shell.h>

static int clamp(int value, int low, int high) {
	return value < low ? low : value > high ? high : value;
}

static struct wlr_box output_box(struct output *output) {
	struct wlr_box box;
	wlr_output_layout_get_box(output->server->layout, output->wlr, &box);
	return box;
}

static int horizontal_inset(const struct wlr_box *box, const struct config *cfg) {
	return fmin(cfg->strut + cfg->outer_gap + decoration_border(cfg), (box->width - 1) / 2);
}

int column_available_width(struct view *view) {
	struct wlr_box box = output_work_area(view->output);
	return box.width - 2 * horizontal_inset(&box, &view->server->config);
}

bool view_is_tiled(const struct view *view) {
	return !view->is_floating && !view->fullscreened && !view->maximized;
}

bool view_is_moving(const struct view *view) {
	const struct server *server = view->server;
	return server->grabbed == view && !server->grab_edges && !view->maximized &&
		(view->is_floating || server->tile_drag_moved);
}

static struct wlr_box view_bounds(struct view *view) {
	if (view_is_moving(view)) {
		struct wlr_box bounds;
		wlr_output_layout_get_box(view->server->layout, NULL, &bounds);
		return bounds;
	}
	return view->fullscreened ? output_box(view->output) : output_work_area(view->output);
}

struct wlr_surface *view_surface(const struct view *view) {
	return view->x11 ? view->x11->surface : view->xdg->base->surface;
}

const char *view_app_id(const struct view *view) {
	return view->x11 ? view->x11->class : view->xdg->app_id;
}

const char *view_title(const struct view *view) {
	return view->x11 ? view->x11->title : view->xdg->title;
}

struct view_size_hints view_size_hints(const struct view *view) {
	if (view->xdg) {
		const struct wlr_xdg_toplevel_state *state = &view->xdg->current;
		return (struct view_size_hints){state->min_width, state->min_height,
			state->max_width, state->max_height};
	}
	const xcb_size_hints_t *hints = view->x11->size_hints;
	if (!hints) return (struct view_size_hints){0};
	return (struct view_size_hints){
		.min_width = (hints->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) ? hints->min_width : 0,
		.min_height = (hints->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) ? hints->min_height : 0,
		.max_width = (hints->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) ? hints->max_width : 0,
		.max_height = (hints->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) ? hints->max_height : 0,
	};
}

void view_close(struct view *view) {
	if (view->x11) wlr_xwayland_surface_close(view->x11);
	else wlr_xdg_toplevel_send_close(view->xdg);
}

static bool fullscreen_owner(struct view *view, struct view *focus) {
	if (!view->fullscreened || !focus) return false;
	return view == focus || (view->xdg && focus->xdg && focus->xdg->parent == view->xdg) ||
		(view->x11 && focus->x11 && focus->x11->parent == view->x11);
}

static void configure_x11(struct view *view, int x, int y, int width, int height) {
	struct wlr_xwayland_surface *x11 = view->x11;
	/* Animate the scene only. Moving the X window can change the game's monitor. */
	if (view->fullscreened && view->output) {
		struct wlr_box full = output_box(view->output);
		x = full.x;
		y = full.y;
	}
	x = clamp(x, INT16_MIN, INT16_MAX);
	y = clamp(y, INT16_MIN, INT16_MAX);
	width = clamp(width, 1, UINT16_MAX);
	height = clamp(height, 1, UINT16_MAX);
	if (x != x11->x || y != x11->y || width != x11->width || height != x11->height) {
		wlr_xwayland_surface_configure(x11, x, y, width, height);
	}
}

static void configure(struct view *view, int width, int height) {
	if (view->requested_width == width && view->requested_height == height) {
		return;
	}
	view->requested_width = width;
	view->requested_height = height;
	if (view->x11) {
		configure_x11(view, view->tree->node.x, view->tree->node.y, width, height);
	} else {
		wlr_xdg_toplevel_set_size(view->xdg, width, height);
	}
}

void outline_color(const struct config *cfg, double focus, float color[static 4]) {
	for (int i = 0; i < 3; i++) color[i] = cfg->inactive[i] + (cfg->active[i] - cfg->inactive[i]) * focus;
	color[3] = .57f + (.88f - .57f) * focus;
}

float view_render_alpha(struct view *view) {
	return view->alpha * (view->output ? 1 - view->output->overview_alpha : 1);
}

static void set_scene_border_color(struct view *view) {
	float color[4];
	outline_color(&view->server->config, view->focus_highlight, color);
	color[3] = view_render_alpha(view);
	for (int i = 0; i < 3; i++) color[i] *= color[3];
	for (size_t i = 0; i < 4; i++)
		wlr_scene_rect_set_color(view->borders[i], color);
}

static void border_color(struct view *view) {
	set_scene_border_color(view);
	titlebar_invalidate(view);
	if (view_on_workspace(view, view->output) && view->tree->node.enabled) {
		struct wlr_box bounds = view_bounds(view);
		titlebar_update(view, &bounds);
	}
}

static void start_focus_fade(struct view *view, double now) {
	view->focus_from = view->focus_highlight;
	view->focus_started = now;
	if (!view->server->config.animations) {
		view->focus_started = 0;
		view->focus_highlight = view == view->server->focused;
		border_color(view);
		effects_damage_outline(view);
	} else if (view_on_workspace(view, view->output)) {
		wlr_output_schedule_frame(view->output->wlr);
	}
}

static bool animate_focus(struct view *view, double now) {
	if (!view->focus_started) return false;
	double target = view == view->server->focused ? 1 : 0;
	double progress = animation_progress(&view->server->config, now - view->focus_started, .2);
	double eased = progress * progress * (3 - 2 * progress);
	double focus = view->focus_from + (target - view->focus_from) * eased;
	if (progress == 1) {
		focus = target;
		view->focus_started = 0;
	}
	if (focus != view->focus_highlight) {
		view->focus_highlight = focus;
		border_color(view);
		effects_damage_outline(view);
	}
	return progress < 1 && focus != target;
}

/* Scene order is shared by both renderers and pointer hit testing. */
static int stack_priority(const struct view *view) {
	return view->fullscreened ? 3 : view->maximized ? 2 : view->is_floating ? 1 : 0;
}

static void stack_view(struct view *view) {
	struct wlr_scene_node *node = &view->tree->node, *sibling;
	int priority = stack_priority(view);
	if ((view->xdg && view->xdg->parent && view->xdg->parent->current.fullscreen) ||
			(view->x11 && view->x11->parent && view->x11->parent->fullscreen))
		priority = 3;
	wl_list_for_each(sibling, &view->server->windows->children, link) {
		struct view *other = sibling->data;
		if (stack_priority(other) > priority) {
			wlr_scene_node_place_below(node, sibling);
			return;
		}
	}
	wlr_scene_node_raise_to_top(node);
}

static bool needs_raise(struct view *view) {
	if (view->is_floating || view->fullscreened) {
		return true;
	}
	struct view *other;
	wl_list_for_each(other, &view->server->views, link) {
		if (view_on_workspace(other, view->output) &&
				(other->fullscreened || other->maximized)) {
			return true;
		}
	}
	return false;
}

static void opacity(struct wlr_scene_buffer *buffer, int x, int y, void *data) {
	(void)x;
	(void)y;
	struct view *view = data;
	struct wlr_scene_surface *scene = wlr_scene_surface_try_from_buffer(buffer);
	if (buffer->opacity != view->surface_opacity && scene &&
			wlr_surface_get_root_surface(scene->surface) == view_surface(view))
		wlr_scene_buffer_set_opacity(buffer, view->surface_opacity);
}

void refresh_view_opacity(struct view *view) {
	float app_opacity = animated_view_opacity(view, monotime());
	double alpha = view_render_alpha(view) * (view->fullscreened ? 1 : app_opacity);
	view->surface_opacity = fmin(1, fmax(0, alpha));
	wlr_scene_node_for_each_buffer(&view->content->node, opacity, view);
}

static void resolve_window_rule(struct view *view) {
	struct window_rule result = {0};
	const char *app_id = view_app_id(view) ? view_app_id(view) : "";
	const char *title = view_title(view) ? view_title(view) : "";
	for (int i = 0; i < view->server->config.window_rule_count; i++) {
		const struct window_rule *rule = &view->server->config.window_rules[i];
		if (!*rule->app_id && !*rule->title) continue;
		if ((*rule->app_id && fnmatch(rule->app_id, app_id, 0)) ||
				(*rule->title && fnmatch(rule->title, title, 0))) continue;
		if (*rule->output) strcpy(result.output, rule->output);
		if (rule->floating) result.floating = rule->floating;
		if (rule->fullscreen) result.fullscreen = rule->fullscreen;
		if (rule->maximized) result.maximized = rule->maximized;
		if (rule->focus) result.focus = rule->focus;
		if (rule->blur) result.blur = rule->blur;
		if (rule->has_decorations) {
			result.has_decorations = true;
			result.decorations = rule->decorations;
		}
		if (rule->width) result.width = rule->width;
		if (rule->height) result.height = rule->height;
		if (rule->has_opacity) {
			result.has_opacity = true;
			result.opacity = rule->opacity;
		}
	}
	view->rule = result;
	refresh_view_decoration(view);
}

static void place(struct view *view);
static void update_x11_popups(struct server *server);

static struct wlr_box surface_geometry(struct view *view) {
	if (view->xdg) return view->xdg->base->geometry;
	struct wlr_surface *surface = view_surface(view);
	return (struct wlr_box){.width = surface->current.width, .height = surface->current.height};
}

void refresh_view_config(struct view *view) {
	resolve_window_rule(view);
	border_color(view);
	if (view->mapped) {
		refresh_view_opacity(view);
		place(view);
	}
}

static void reflow_titlebar(struct view *view) {
	if (view_on_workspace(view, view->output)) {
		layout_output(view->output);
		place(view);
		effects_damage_view(view);
	}
}

void set_negotiated_titlebar(struct view *view, bool enabled) {
	if (view->negotiated_titlebar == enabled) return;
	int old_height = titlebar_height(view);
	effects_damage_view(view);
	view->negotiated_titlebar = enabled;
	if (old_height != titlebar_height(view) && view->mapped && view->output)
		reflow_titlebar(view);
}

static void update_window_metadata(struct view *view) {
	capture_view_update(view);
	if (overview_active(view->output)) overview_changed(view->server);
	ipc_changed(view->server);
	int old_height = titlebar_height(view);
	effects_damage_view(view);
	resolve_window_rule(view);
	if (view->mapped && view->output) {
		if (old_height != titlebar_height(view)) reflow_titlebar(view);
		refresh_view_opacity(view);
		titlebar_invalidate(view);
		place(view);
		effects_damage_view(view);
	}
}

static void app_id_changed(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, app_id);
	update_window_metadata(view);
}

static void title_changed(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, title);
	update_window_metadata(view);
}

static void place(struct view *view) {
	if (!view_on_workspace(view, view->output)) {
		return;
	}
	struct wlr_box bounds = view_bounds(view);
	bool scrolls = !view->is_floating && !view->fullscreened && !view->maximized;
	int x = lround(view->x - (scrolls ? view->output->scroll : 0));
	int y = lround(view->y);
	wlr_scene_node_set_position(&view->tree->node, x, y);
	if (view->x11 && view->requested_width > 0 && view->requested_height > 0) {
		configure_x11(view, x, y, view->requested_width, view->requested_height);
	}
	struct wlr_box geo = surface_geometry(view);
	int w = geo.width, h = geo.height;
	int border = decoration_border(&view->server->config);
	struct wlr_box frame = {x - border, y - border, w + 2 * border, h + 2 * border}, visible;
	struct wlr_box extent = frame;
	int title = titlebar_height(view);
	extent.y -= title;
	extent.height += title;
	bool intersects = wlr_box_intersection(&visible, &extent, &bounds);
	if (view->fullscreened)
		intersects = x < bounds.x + bounds.width && x + bounds.width > bounds.x;
	if (overview_active(view->output) && view->output->overview_alpha == 1) intersects = false;
	bool visibility_changed = view->tree->node.enabled != intersects;
	wlr_scene_node_set_enabled(&view->tree->node, intersects);
	if (visibility_changed && view->x11) update_x11_popups(view->server);
	if (!intersects) {
		return;
	}
	/* Leave the client area open so translucent buffers blend with the scene. */
	struct wlr_box edges[] = {
		{frame.x, frame.y, frame.width, border},
		{frame.x, y + h, frame.width, border},
		{frame.x, y, border, h},
		{x + w, y, border, h},
	};
	for (size_t i = 0; i < 4; i++) {
		struct wlr_scene_rect *edge = view->borders[i];
		bool shown = !view->fullscreened && border > 0 &&
			wlr_box_intersection(&visible, &edges[i], &bounds);
		if (shown) {
			wlr_scene_node_set_position(&edge->node, visible.x - x, visible.y - y);
			wlr_scene_rect_set_size(edge, visible.width, visible.height);
		}
		wlr_scene_node_set_enabled(&edge->node, shown);
	}
	set_scene_border_color(view);
	titlebar_update(view, &bounds);

	const struct config *cfg = &view->server->config;
	int radius = cfg->corner_radius ? cfg->corner_radius + border : 0;
	struct wlr_box shadow_frame = {-border, -title - border, extent.width, extent.height};
	update_shadow(&view->drop_shadow, view->tree, view->output,
		cfg->shadows && !view->fullscreened ? &cfg->shadow : NULL, shadow_frame,
		title ? fmin(radius, title + border) : radius, radius, view_render_alpha(view), &bounds);

	/* Scene clipping is expressed in root surface coordinates. */
	struct wlr_box clip = {bounds.x - x + geo.x, bounds.y - y + geo.y,
		bounds.width, bounds.height};
	wlr_scene_subsurface_tree_set_clip(&view->content->node, &clip);
	refresh_view_opacity(view);
}

void move_view_to_output(struct view *view, struct output *destination) {
	struct output *source = view->output;
	if (!destination || destination == source) {
		return;
	}
	effects_damage_view(view);
	view->animating_size = false;
	clear_tile_drop(view->server);
	if (view->workspace && view->workspace->focused == view) {
		view->workspace->focused = NULL;
	}
	view->output = destination;
	view->workspace = destination->workspace;
	if (!view->is_floating) {
		view->column = 0;
		view->column_width = view->stack_height = view->width_preset = 0;
		view->floating = (struct wlr_box){0};
		wl_list_remove(&view->link);
		wl_list_insert(view->server->views.prev, &view->link);
	}
	if (view->server->focused == view) {
		destination->workspace->focused = view;
		view->server->workspace_output = destination;
	}
	fade_view_in(view);
	if (source) {
		workspace_prune(source);
		layout_output(source);
	}
	workspace_prune(destination);
	layout_output(destination);
}

static struct output *spawn_output(struct server *server) {
	struct output *output = pointer_output(server);
	return output ? output : active_output(server);
}

void move_tile_preview(struct view *view, double x, double y) {
	effects_damage_view(view);
	view->x = lround(x) + view->output->scroll;
	view->y = lround(y);
	stack_view(view);
	place(view);
	effects_damage_view(view);
}

void finish_view_move(struct view *view) {
	layout_output(view->output);
	place(view);
	effects_damage_view(view);
}

void overview_visibility(struct output *output, bool snap) {
	/* Commit the destination before exposing any windows under the picker. */
	if (snap) output->scroll = output->scroll_goal;
	struct view *view;
	wl_list_for_each(view, &output->server->views, link) {
		if (!view_on_workspace(view, output)) continue;
		if (snap) {
			view->x = view->target.x;
			view->y = view->target.y;
			view->alpha = 1;
			if (view->animating_size) {
				view->animating_size = false;
				configure(view, view->target.width, view->target.height);
			}
		}
		place(view);
	}
}

void layout_output(struct output *output) {
	struct server *server = output->server;
	struct wlr_box box = output_box(output);
	if (wlr_box_empty(&box)) {
		return;
	}
	if (output->background) {
		float color[4];
		background_color(&server->config, color);
		wlr_scene_rect_set_color(output->background, color);
		wlr_scene_rect_set_size(output->background, box.width, box.height);
		wlr_scene_node_set_position(&output->background->node, box.x, box.y);
	}
	update_scene_backdrop(output, &box);
	struct wlr_box full = box;
	box = output_work_area(output);
	const struct config *cfg = &server->config;
	int inset = horizontal_inset(&box, cfg);
	int border = decoration_border(cfg);
	int vertical = fmin(cfg->outer_gap + border, (box.height - 1) / 2);
	int separation = cfg->inner_gap + 2 * border;
	int available = box.width - 2 * inset;
	int tile = fmax(1, (available - separation) * cfg->tile_width);
	int floating_count = 0, strip_width = 0;
	int column_count = 0;
	struct view *focus = output->workspace->focused;
	bool fullscreen = false, past_focus = false;
	struct view *previous = NULL, *candidate;
	wl_list_for_each(candidate, &server->views, link) {
		if (!view_on_workspace(candidate, output)) continue;
		fullscreen |= fullscreen_owner(candidate, focus);
		if (view_is_tiled(candidate)) {
			if (!previous || !same_column(previous, candidate)) column_count++;
			previous = candidate;
		}
	}
	struct view *column = NULL;
	int column_x = 0, column_width = 0, remaining_height = 0, remaining_rows = 0;
	int row_y = 0, remaining_weight = 0, minimum_height = 0;
	bool resize_changed = false;
	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!view_on_workspace(view, output)) {
			continue;
		}
		if (view == focus) past_focus = true;
		if (wlr_box_empty(&view->floating)) {
			int width = view->rule.width ? view->rule.width :
				view->x11 && view->is_floating ? fmax(1, view->geometry.width) : fmax(1, box.width * .61);
			int height = view->rule.height ? view->rule.height :
				view->x11 && view->is_floating ? fmax(1, view->geometry.height) : fmax(1, box.height * .72);
			int offset = 28 * (floating_count % 5);
			view->floating = (struct wlr_box){box.x + (box.width - width) / 2 + offset,
				box.y + (box.height - height) / 2 + offset, width, height};
		}
		struct wlr_box target;
		int title = titlebar_height(view);
		if (view->fullscreened) {
			target = full;
			if (!fullscreen_owner(view, focus))
				target.x += past_focus ? full.width : -full.width;
		} else if (view->maximized) {
			target = (struct wlr_box){box.x + inset, box.y + vertical + title,
				available, fmax(1, box.height - 2 * vertical - title)};
		} else if (view->is_floating) {
			target = view->floating;
			if (server->grabbed != view || server->grab_edges) {
				target.x = clamp(target.x, box.x - target.width + 40, box.x + box.width - 40);
				target.y = clamp(target.y, box.y + title, box.y + (int)fmax(title, box.height - 40));
			}
		} else {
			if (!column || !same_column(column, view)) {
				column = view;
				column_width = view->column_width ? view->column_width : tile;
				int occupied_width = column_width;
				remaining_rows = remaining_weight = minimum_height = 0;
				wl_list_for_each(candidate, &server->views, link) {
					if (!view_on_workspace(candidate, output) || !view_is_tiled(candidate) ||
							!same_column(column, candidate)) continue;
					column_width = fmax(column_width, view_size_hints(candidate).min_width);
					occupied_width = fmax(occupied_width, candidate->geometry.width);
					remaining_rows++;
					minimum_height += (int)fmax(1, view_size_hints(candidate).min_height) + titlebar_height(candidate);
					remaining_weight += candidate->stack_height > 0 ? candidate->stack_height : 100;
				}
				occupied_width = fmax(occupied_width, column_width);
				column_x = box.x + inset + strip_width;
				if (column_count == 1 && cfg->center_single && occupied_width < available)
					column_x = box.x + (box.width - occupied_width) / 2;
				strip_width += occupied_width + separation;
				remaining_height = fmax(minimum_height, box.height - 2 * vertical - (remaining_rows - 1) * separation);
				row_y = box.y + vertical;
			}
			int weight = view->stack_height > 0 ? view->stack_height : 100;
			int minimum = (int)fmax(1, view_size_hints(view).min_height) + title;
			minimum_height -= minimum;
			int height = clamp((int)((int64_t)remaining_height * weight / remaining_weight),
				minimum, remaining_height - minimum_height);
			target = (struct wlr_box){column_x, row_y + title, column_width, height - title};
			row_y += height + separation;
			remaining_height -= height;
			remaining_weight -= weight;
		}
		if (view->is_floating) {
			floating_count++;
		}
		bool direct_resize = server->grabbed && server->grab_edges &&
			(server->grabbed == view || (view_is_tiled(view) &&
			view_is_tiled(server->grabbed) && same_column(view, server->grabbed)));
		bool size_changed = target.width != view->target.width || target.height != view->target.height;
		resize_changed |= size_changed && server->animate_resize && cfg->animations;
		if (cfg->animations && server->animate_resize && view->requested_width > 0 && size_changed &&
				!view->animating_size) {
			view->animated_width = view->geometry.width > 0 ? view->geometry.width : view->requested_width;
			view->animated_height = view->geometry.height > 0 ? view->geometry.height : view->requested_height;
			view->animating_size = true;
		}
		/* A previously hidden game must not sweep across unrelated tiles. */
		bool snap_fullscreen = view->fullscreened && (size_changed || target.y != view->target.y ||
			(!view->tree->node.enabled && target.x != full.x));
		view->target = target;
		if (!cfg->animations || direct_resize || view->fullscreened) {
			view->animating_size = false;
		}
		if (!view->animating_size) {
			configure(view, target.width, target.height);
		}
		uint32_t edges = !view->is_floating && !view->fullscreened ?
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT : 0;
		if (view->xdg && view->xdg->scheduled.tiled != edges) {
			wlr_xdg_toplevel_set_tiled(view->xdg, edges);
		}
		if (!cfg->animations || !view->positioned || direct_resize || (server->grabbed == view && view->is_floating) || snap_fullscreen) {
			effects_damage_view(view);
			view->x = target.x;
			view->y = target.y;
			if (!view->positioned && view->alpha < .2 && !view->fullscreened) {
				view->y += 14;
			}
			view->positioned = true;
			place(view);
			effects_damage_view(view);
		}
	}
	if (resize_changed) {
		output->resize_started = monotime();
		output->resize_progress = 0;
	}
	double limit = fmax(0, strip_width - separation - available);
	output->scroll_goal = fmin(limit, fmax(0, output->scroll_goal));
	update_layer_visibility(output, fullscreen);
	update_x11_popups(server);
	wlr_output_schedule_frame(output->wlr);
}

void reveal_view(struct view *view) {
	if (!view->output || view->is_floating || view->fullscreened || view->maximized) {
		return;
	}
	struct output *output = view->output;
	struct wlr_box box = output_work_area(output);
	int pad = horizontal_inset(&box, &view->server->config);
	double left = view->target.x - box.x - pad;
	double right = left + fmax(view->target.width, view->geometry.width) + 2 * pad - box.width;
	output->scroll_goal = fmax(0, fmax(right, fmin(left, output->scroll_goal)));
	wlr_output_schedule_frame(output->wlr);
}

void focus_view(struct server *server, struct view *view) {
	if (view && !view_on_workspace(view, view->output)) {
		return;
	}
	if (server->focused == view) {
		sync_keyboard_focus(server);
		if (view) {
			reveal_view(view);
		}
		return;
	}
	struct view *previous = server->focused;
	/* On return from another output, use this workspace's last focused view. */
	struct view *local_previous = view ? view->workspace->focused : NULL;
	if (view && previous && previous->workspace == view->workspace)
		local_previous = previous;
	double now = monotime();
	server->center_on_focus = false;
	server->focused = view;
	if (view) {
		view->workspace->focused = view;
		server->workspace_output = view->output;
	}
	if (local_previous && local_previous != view && local_previous->mapped &&
			local_previous->output == view->output && local_previous->maximized &&
			!local_previous->fullscreened)
		set_maximized(local_previous, false);
	if (previous) {
		if (previous->xdg) wlr_xdg_toplevel_set_activated(previous->xdg, false);
		start_focus_fade(previous, now);
	}
	ipc_changed(server);
	sync_keyboard_focus(server);
	if (!view) return;
	struct view *candidate;
	wl_list_for_each(candidate, &server->views, link) {
		if (candidate->fullscreened && view_on_workspace(candidate, view->output)) {
			layout_output(view->output);
			view->output->refresh_pointer = true;
			break;
		}
	}
	if (needs_raise(view)) {
		effects_damage_view(view);
		stack_view(view);
	}
	if (view->xdg) wlr_xdg_toplevel_set_activated(view->xdg, true);
	start_focus_fade(view, now);
	reveal_view(view);
}

void focus_step(struct server *server, int direction) {
	struct output *output = server->focused ? server->focused->output : active_output(server);
	struct wl_list *head = &server->views;
	struct wl_list *start = server->focused ? &server->focused->link : head;
	struct wl_list *link = start;
	do {
		link = direction > 0 ? link->next : link->prev;
		if (link != head) {
			struct view *view = wl_container_of(link, view, link);
			if (view_on_workspace(view, output)) {
				focus_view(server, view);
				return;
			}
		}
	} while (link != start);
}

void toggle_window_floating(struct view *view) {
	if (!view || !view->mapped || !view->output) {
		return;
	}
	struct server *server = view->server;
	if (server->grabbed == view) {
		clear_tile_drop(server);
		if (server->grab_edges) {
			if (view->xdg) wlr_xdg_toplevel_set_resizing(view->xdg, false);
		}
		server->grabbed = NULL;
	}
	effects_damage_view(view);
	if (!view->fullscreened && !view->maximized) {
		view->x += view->is_floating ? view->output->scroll : -view->output->scroll;
	}
	view->is_floating = !view->is_floating;
	view->column = 0;
	view->column_width = view->stack_height = view->width_preset = 0;
	wl_list_remove(&view->link);
	wl_list_insert(server->views.prev, &view->link);
	stack_view(view);
	layout_output(view->output);
	reveal_view(view);
}

void scroll_output(struct output *output, double delta) {
	if (!output) {
		return;
	}
	output->scroll_goal += delta;
	layout_output(output);
}

static double approach(double current, double target, double factor) {
	return fabs(current - target) < .45 ? target : current + (target - current) * factor;
}

bool animate(struct output *output, double now) {
	double frame_interval = output->wlr->refresh > 0 ? 1000.0 / output->wlr->refresh : 1.0 / 60;
	double dt = output->tick > 0 ? now - output->tick : frame_interval;
	if (dt > 2 * frame_interval) {
		dt = frame_interval;
	}
	output->tick = now;
	const struct config *cfg = &output->server->config;
	double factor = cfg->animations ? 1 - exp(-16 * dt * cfg->animation_speed) : 1;
	double layout_factor = factor;
	if (output->resize_started) {
		/* Synchronize client resize, surrounding tiles, and scroll. */
		double progress = fmax(output->resize_progress, animation_progress(cfg, now - output->resize_started, .13));
		double tail = (1 - progress) / (1 - output->resize_progress);
		layout_factor = 1 - tail * tail * tail;
		output->resize_progress = progress;
		if (progress >= 1) output->resize_started = 0;
	}
	double old_scroll = output->scroll;
	double remaining = output->scroll_goal - old_scroll;
	/* Keep the eased tail advancing on the physical pixel grid. Otherwise
	 * rounding can hold a frame, then move by one pixel several frames later. */
	double step = fmax(fabs(remaining) * layout_factor, 1 / output->wlr->scale);
	output->scroll = fabs(remaining) <= step ? output->scroll_goal :
		old_scroll + copysign(step, remaining);
	bool moving = animate_scene_fades(output, now);
	moving |= animate_drop_indicator(output, now);
	moving |= output->scroll != output->scroll_goal;
	struct view *view;
	wl_list_for_each(view, &output->server->views, link) {
		if (!view_on_workspace(view, output)) {
			continue;
		}
		moving |= animate_focus(view, now);
		if (view->title_fade_started && view->titlebar->node.enabled) {
			struct wlr_box bounds = view_bounds(view);
			titlebar_update(view, &bounds);
			effects_damage_outline(view);
			moving |= view->title_fade_started != 0 && view->titlebar->node.enabled;
		}
		if (view->opacity_started) {
			refresh_view_opacity(view);
			effects_damage_view(view);
			moving |= view->opacity_started != 0;
		} else if (view->surface_opacity < 1 && view->tree->node.enabled) {
			/* wlroots restores client opacity on each surface update. A
			 * desynchronized subsurface can update without a root commit. */
			wlr_scene_node_for_each_buffer(&view->content->node, opacity, view);
		}
		bool moving_tile = output->server->grabbed == view && !output->server->grab_edges && view_is_tiled(view);
		if (view->animating_size && !moving_tile) {
			view->animated_width = approach(view->animated_width, view->target.width, layout_factor);
			view->animated_height = approach(view->animated_height, view->target.height, layout_factor);
			configure(view, lround(view->animated_width), lround(view->animated_height));
			view->animating_size = view->animated_width != view->target.width ||
				view->animated_height != view->target.height;
			moving |= view->animating_size;
		}
		double x = moving_tile ? view->x : approach(view->x, view->target.x, layout_factor);
		double y = moving_tile ? view->y : approach(view->y, view->target.y, layout_factor);
		double alpha = view->alpha + (1 - view->alpha) * factor;
		if (alpha > .994) {
			alpha = 1;
		}
		bool uses_scroll = !view->is_floating && !view->fullscreened && !view->maximized;
		int old_x = lround(view->x - (uses_scroll ? old_scroll : 0));
		int new_x = lround(x - (uses_scroll ? output->scroll : 0));
		bool changed = new_x != old_x || lround(y) != lround(view->y) || alpha != view->alpha;
		double scale = output->wlr->scale;
		bool physical_motion = output->server->effects && !output->gpu.failed &&
			(lround((x - (uses_scroll ? output->scroll : 0) - output->scene->x) * scale) !=
				lround((view->x - (uses_scroll ? old_scroll : 0) - output->scene->x) * scale) ||
			lround((y - output->scene->y) * scale) != lround((view->y - output->scene->y) * scale));
		if (changed || physical_motion) {
			effects_damage_view(view);
		}
		view->x = x;
		view->y = y;
		view->alpha = alpha;
		if (changed) {
			place(view);
			effects_damage_view(view);
		}
		moving |= (!moving_tile && (x != view->target.x || y != view->target.y)) || alpha != 1;
	}
	return moving;
}

static struct output *rule_output(struct view *view) {
	if (!*view->rule.output) return NULL;
	struct output *output;
	wl_list_for_each(output, &view->server->outputs, link) {
		if (!strcmp(output->wlr->name, view->rule.output)) return output;
	}
	return NULL;
}

static void notify_fullscreen(struct view *view) {
	if (view->x11) wlr_xwayland_surface_set_fullscreen(view->x11, view->fullscreened);
	else wlr_xdg_toplevel_set_fullscreen(view->xdg, view->fullscreened);
}

static void notify_maximized(struct view *view) {
	if (view->x11) wlr_xwayland_surface_set_maximized(view->x11, view->maximized, view->maximized);
	else wlr_xdg_toplevel_set_maximized(view->xdg, view->maximized);
}

static void opening_rules(struct view *view) {
	resolve_window_rule(view);
	struct output *output = rule_output(view);
	if (output) view->output = output;
	if (view->rule.floating) view->is_floating = view->rule.floating > 0;
	if (view->rule.width && !view->is_floating) view->column_width = view->rule.width;
	if (view->rule.fullscreen && view->fullscreened != (view->rule.fullscreen > 0)) {
		view->fullscreened = view->rule.fullscreen > 0;
		notify_fullscreen(view);
	}
	if (view->rule.maximized && view->maximized != (view->rule.maximized > 0)) {
		view->maximized = view->rule.maximized > 0;
		notify_maximized(view);
	}
	stack_view(view);
}

static void map(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, map);
	opening_rules(view);
	sync_view_decoration(view);
	view->mapped = true;
	capture_view_map(view);
	overview_changed(view->server);
	ipc_changed(view->server);
	view->focus_highlight = 0;
	view->focus_started = 0;
	view->opacity_started = 0;
	view->title_fade_started = 0;
	border_color(view);
	view->geometry = surface_geometry(view);
	view->positioned = false;
	if (!view->output) {
		view->output = spawn_output(view->server);
	}
	view->alpha = view->server->config.animations && !view->fullscreened ? .12 : 1;
	if (view->output) {
		view->workspace = view->output->workspace;
		struct wlr_xdg_toplevel *parent = view->xdg ? view->xdg->parent : NULL;
		struct wlr_xwayland_surface *x11_parent = view->x11 ? view->x11->parent : NULL;
		if ((parent || x11_parent) && !rule_output(view)) {
			struct view *owner;
			wl_list_for_each(owner, &view->server->views, link) {
				if (((parent && owner->xdg == parent) || (x11_parent && owner->x11 == x11_parent)) &&
						owner->mapped && owner->output) {
					view->output = owner->output;
					view->workspace = owner->workspace;
					break;
				}
			}
		}
		if (!parent && !x11_parent) place_overview_terminal(view);
		workspace_prune(view->output);
		if (view_on_workspace(view, view->output)) {
			layout_output(view->output);
			if (view->rule.focus >= 0) {
				if (view->fullscreened) view->positioned = false;
				focus_view(view->server, view);
			}
		}
	}
}

static void unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, unmap);
	struct server *server = view->server;
	effects_damage_view(view);
	if (view_on_workspace(view, view->output) && view->tree->node.enabled)
		fade_view_out(view, &view->tree->node, &view->content->node);
	view->mapped = false;
	capture_view_unmap(view);
	overview_changed(view->server);
	ipc_changed(view->server);
	view->animating_size = false;
	if (view->workspace && view->workspace->focused == view) view->workspace->focused = NULL;
	view->workspace = NULL;
	view->requested_width = view->requested_height = -1;
	if (server->grabbed == view) {
		clear_tile_drop(server);
		server->grabbed = NULL;
	}
	wlr_scene_node_set_enabled(&view->tree->node, false);
	if (server->focused == view) {
		focus_step(server, -1);
		if (server->focused == view) {
			focus_view(server, NULL);
		}
	}
	if (view->output) {
		workspace_prune(view->output);
		layout_output(view->output);
		if (server->focused && server->focused->output == view->output) {
			reveal_view(server->focused);
		}
	}
}

static void commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, commit);
	if (view->xdg && view->xdg->base->initial_commit) {
		/* xdg-shell v7 clients can suppress their top resize handle. */
		wlr_xdg_toplevel_set_constrained(view->xdg, WLR_EDGE_TOP);
		view->output = spawn_output(view->server);
		view->fullscreened = view->xdg->requested.fullscreen;
		if (view->fullscreened && view->xdg->requested.fullscreen_output) {
			struct output *output;
			wl_list_for_each(output, &view->server->outputs, link) {
				if (output->wlr == view->xdg->requested.fullscreen_output) view->output = output;
			}
		}
		stack_view(view);
		view->maximized = view->xdg->requested.maximized;
		notify_fullscreen(view);
		notify_maximized(view);
		opening_rules(view);
		if (view->fullscreened && view->output) {
			struct wlr_box full = output_box(view->output);
			configure(view, full.width, full.height);
		}
		wlr_xdg_surface_schedule_configure(view->xdg->base);
	}
	sync_view_decoration(view);
	if (view->mapped && view->output) {
		struct wlr_box geometry = surface_geometry(view);
		if (geometry.width != view->geometry.width || geometry.height != view->geometry.height ||
				geometry.x != view->geometry.x || geometry.y != view->geometry.y) {
			effects_damage_view(view);
			bool width_changed = geometry.width != view->geometry.width;
			view->geometry = geometry;
			if (width_changed && view_is_tiled(view) && view_on_workspace(view, view->output)) {
				layout_output(view->output);
				if (view->server->focused == view) reveal_view(view);
			}
			place(view);
			effects_damage_view(view);
		} else {
			/* A commit can introduce new scene buffers without resizing the view. */
			refresh_view_opacity(view);
		}
	}
}

static void destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, destroy);
	capture_view_unmap(view);
	view->animating_size = false;
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->app_id.link);
	wl_list_remove(&view->title.link);
	wl_list_remove(&view->move.link);
	wl_list_remove(&view->resize.link);
	wl_list_remove(&view->maximize.link);
	wl_list_remove(&view->fullscreen.link);
	wl_list_remove(&view->link);
	wlr_scene_node_destroy(&view->tree->node);
	if (view->title_texture) wlr_texture_destroy(view->title_texture);
	free(view);
}

static void request_move(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, move);
	struct wlr_xdg_toplevel_move_event *event = data;
	if (event->seat->seat == view->server->seat &&
			wlr_seat_validate_pointer_grab_serial(view->server->seat,
				view->xdg->base->surface, event->serial)) {
		start_grab(view, 0, 0);
	}
}

static void client_resize(struct view *view, uint32_t edges) {
	/* Older clients may still request top resizing. Keep the horizontal
	 * part of corner drags. Zero would start a move instead. */
	edges &= ~WLR_EDGE_TOP;
	if (edges) start_grab(view, edges, 0);
}

static void request_resize(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, resize);
	struct wlr_xdg_toplevel_resize_event *event = data;
	if (event->seat->seat == view->server->seat &&
			wlr_seat_validate_pointer_grab_serial(view->server->seat,
				view->xdg->base->surface, event->serial)) {
		client_resize(view, event->edges);
	}
}

void set_maximized(struct view *view, bool maximized) {
	if (view->xdg && !view->xdg->base->initialized) return;
	struct server *server = view->server;
	bool changed = view->maximized != maximized;
	bool animate = changed && server->config.animations && view->positioned &&
		view_on_workspace(view, view->output) && view->tree->node.enabled &&
		!view->fullscreened && server->grabbed != view;
	effects_damage_view(view);
	if (animate && !view->is_floating) {
		/* Preserve the on-screen origin as the view enters or leaves the scroll strip. */
		view->x += maximized ? -view->output->scroll : view->output->scroll;
	}
	view->maximized = maximized;
	stack_view(view);
	titlebar_invalidate(view);
	notify_maximized(view);
	if (view->output && view->mapped) {
		if (changed && !animate) {
			view->animating_size = false;
			view->positioned = false;
		}
		bool animate_resize = server->animate_resize;
		server->animate_resize |= animate;
		layout_output(view->output);
		server->animate_resize = animate_resize;
		if (view == server->focused) reveal_view(view);
	}
}

static void request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, maximize);
	set_maximized(view, view->xdg->requested.maximized);
}

static void apply_fullscreen(struct view *view, bool fullscreen, bool notify) {
	if (view->xdg && !view->xdg->base->initialized) {
		return;
	}
	bool changed = view->fullscreened != fullscreen;
	effects_damage_view(view);
	if (changed && view_on_workspace(view, view->output) && view->tree->node.enabled)
		fade_view_out(view, &view->tree->node, NULL);
	view->animating_size = false;
	view->fullscreened = fullscreen;
	stack_view(view);
	if (notify) notify_fullscreen(view);
	if (view->output && view->mapped) {
		if (changed && !fullscreen) fade_view_in(view);
		view->positioned = false;
		layout_output(view->output);
		/* A game can drop fullscreen on focus loss. Don't give it focus back. */
		if (view == view->server->focused) reveal_view(view);
	}
}

void set_fullscreen(struct view *view, bool fullscreen) {
	view->force_windowed = !fullscreen;
	view->inferred_fullscreen = false;
	apply_fullscreen(view, fullscreen, true);
}

static void request_fullscreen(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, fullscreen);
	set_fullscreen(view, view->xdg->requested.fullscreen);
}

static struct view *create_view(struct server *server) {
	struct view *view = calloc(1, sizeof(*view));
	if (!view) return NULL;
	view->server = server;
	view->id = ++server->next_object_id;
	view->requested_width = view->requested_height = -1;
	view->tree = wlr_scene_tree_create(server->windows);
	if (!view->tree) {
		free(view);
		return NULL;
	}
	view->tree->node.data = view;
	view->is_floating = server->spawn_floating;
	stack_view(view);
	float color[4];
	outline_color(&server->config, 0, color);
	color[3] = 1;
	bool decorated = true;
	for (size_t i = 0; i < 4; i++) {
		view->borders[i] = wlr_scene_rect_create(view->tree, 1, 1, color);
		decorated &= view->borders[i] != NULL;
	}
	view->titlebar = wlr_scene_buffer_create(view->tree, NULL);
	if (!decorated || !view->titlebar) {
		wlr_scene_node_destroy(&view->tree->node);
		free(view);
		return NULL;
	}
	wlr_scene_node_set_enabled(&view->tree->node, false);
	wl_list_insert(server->views.prev, &view->link);
	return view;
}

static void new_toplevel(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_toplevel);
	struct wlr_xdg_toplevel *xdg = data;
	struct view *view = create_view(server);
	if (!view) {
		wl_resource_post_no_memory(xdg->resource);
		return;
	}
	view->xdg = xdg;
	struct wlr_surface *surface = xdg->base->surface;
	/* Retain the last visible buffers before the scene helper unmaps them. */
	LISTEN(&surface->events.unmap, view->unmap, unmap);
	view->content = wlr_scene_xdg_surface_create(view->tree, xdg->base);
	if (!view->content) {
		wl_list_remove(&view->unmap.link);
		wl_list_remove(&view->link);
		wlr_scene_node_destroy(&view->tree->node);
		free(view);
		wl_resource_post_no_memory(xdg->resource);
		return;
	}
	xdg->base->data = view->content;
	LISTEN(&surface->events.map, view->map, map);
	LISTEN(&surface->events.commit, view->commit, commit);
	LISTEN(&xdg->events.destroy, view->destroy, destroy);
	LISTEN(&xdg->events.set_app_id, view->app_id, app_id_changed);
	LISTEN(&xdg->events.set_title, view->title, title_changed);
	LISTEN(&xdg->events.request_move, view->move, request_move);
	LISTEN(&xdg->events.request_resize, view->resize, request_resize);
	LISTEN(&xdg->events.request_maximize, view->maximize, request_maximize);
	LISTEN(&xdg->events.request_fullscreen, view->fullscreen, request_fullscreen);
}

static void x11_popup_geometry(struct view *view) {
	struct wlr_xwayland_surface *x11 = view->x11;
	struct view *parent = x11->parent ? x11->parent->data : NULL;
	bool visible = view->mapped && (!parent || (parent->mapped && parent->tree->node.enabled));
	wlr_scene_node_set_position(&view->tree->node, x11->x, x11->y);
	wlr_scene_node_set_enabled(&view->tree->node, visible);
}

static void update_x11_popups(struct server *server) {
	struct wlr_scene_node *node;
	wl_list_for_each(node, &server->x11_popups->children, link) {
		x11_popup_geometry(node->data);
	}
}

static struct output *x11_popup_output(struct view *view) {
	struct view *parent = view->x11->parent ? view->x11->parent->data : NULL;
	if (parent && parent->output) return parent->output;
	struct wlr_output *wlr = wlr_output_layout_output_at(view->server->layout, view->x11->x, view->x11->y);
	struct output *output;
	wl_list_for_each(output, &view->server->outputs, link) {
		if (output->wlr == wlr) return output;
	}
	return NULL;
}

static void x11_update_management(struct view *view) {
	struct server *server = view->server;
	bool unmanaged = view->tree->node.parent == server->x11_popups;
	if (view->x11->override_redirect == unmanaged) return;

	if (unmanaged) {
		wlr_scene_node_reparent(&view->tree->node, server->windows);
		wl_list_insert(server->views.prev, &view->link);
		stack_view(view);
	} else {
		wl_list_remove(&view->link);
		wl_list_init(&view->link);
		view->output = NULL;
		for (size_t i = 0; i < 4; i++)
			wlr_scene_node_set_enabled(&view->borders[i]->node, false);
		wlr_scene_node_set_enabled(&view->titlebar->node, false);
		wlr_scene_node_reparent(&view->tree->node, server->x11_popups);
	}
}

/* Wine can clear EWMH fullscreen while keeping a monitor-sized fixed
 * window. Keep placement independent of the client's EWMH flag. */
static bool fixed_fullscreen(struct view *view) {
	if (!view->output || view->force_windowed || view->rule.fullscreen < 0 ||
			view->x11->parent || view->x11->override_redirect) return false;
	struct view_size_hints hints = view_size_hints(view);
	struct wlr_box box = output_box(view->output);
	return box.width > 0 && box.height > 0 &&
		hints.min_width == box.width && hints.max_width == box.width &&
		hints.min_height == box.height && hints.max_height == box.height;
}

static void x11_size_hints(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, size_hints);
	if (!view->mapped || !view->output || view->x11->fullscreen ||
			(view->fullscreened && !view->inferred_fullscreen)) return;
	bool infer = fixed_fullscreen(view);
	if (infer == view->inferred_fullscreen) return;
	view->inferred_fullscreen = infer;
	apply_fullscreen(view, infer, false);
}

static void x11_minimize(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, minimize);
	struct wlr_xwayland_minimize_event *event = data;
	if (!view->mapped || view->x11->override_redirect) return;
	/* Wine withdraws its rendering child on focus loss and waits for
	 * IconicState -> NormalState before restoring it. Keep the tile selectable. */
	if (!event->minimize || view->server->focused != view)
		wlr_xwayland_surface_set_minimized(view->x11, event->minimize);
	else {
		wlr_xwayland_surface_set_minimized(view->x11, true);
		wlr_xwayland_surface_set_minimized(view->x11, false);
	}
}

static void x11_map_request(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, map_request);
	if (view->x11->override_redirect) return;
	resolve_window_rule(view);
	if (view->rule.fullscreen < 0 || (!view->rule.fullscreen && !view->x11->fullscreen)) return;
	view->output = rule_output(view);
	if (!view->output) view->output = spawn_output(view->server);
	if (!view->output) return;
	struct wlr_box full = output_box(view->output);
	configure_x11(view, full.x, full.y, full.width, full.height);
}

static void x11_map(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, map);
	struct wlr_xwayland_surface *x11 = view->x11;
	x11_update_management(view);
	if (view->tree->node.parent == view->server->x11_popups) {
		view->mapped = true;
		x11_popup_geometry(view);
		fade_scene_in(x11_popup_output(view), &view->tree->node);
		return;
	}
	view->force_windowed = false;
	if (!view->output) view->output = spawn_output(view->server);
	resolve_window_rule(view);
	if (rule_output(view)) view->output = rule_output(view);
	view->inferred_fullscreen = !x11->fullscreen && fixed_fullscreen(view);
	view->fullscreened = x11->fullscreen || view->inferred_fullscreen;
	view->maximized = x11->maximized_horz && x11->maximized_vert;
	struct view_size_hints hints = view_size_hints(view);
	view->is_floating = view->server->spawn_floating || x11->parent || x11->modal ||
		(hints.min_width > 0 && hints.min_width == hints.max_width &&
		 hints.min_height > 0 && hints.min_height == hints.max_height) ||
		wlr_xwayland_surface_has_window_type(x11, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG) ||
		wlr_xwayland_surface_has_window_type(x11, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY) ||
		wlr_xwayland_surface_has_window_type(x11, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH);
	map(listener, data);
}

static void x11_unmap(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, unmap);
	if (view->tree->node.parent == view->server->x11_popups) {
		if (view->tree->node.enabled)
			fade_scene_out(x11_popup_output(view), &view->tree->node, &view->content->node);
		view->mapped = false;
		x11_popup_geometry(view);
		return;
	}
	unmap(listener, data);
	update_x11_popups(view->server);
}

static void x11_set_override_redirect(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, set_override_redirect);
	bool unmanaged = view->tree->node.parent == view->server->x11_popups;
	if (view->x11->override_redirect == unmanaged) return;

	/* X11 clients can change this attribute after creating the window.
	 * Leave the old layout before remapping the same surface in its new role. */
	bool mapped = view->mapped;
	if (mapped) x11_unmap(&view->unmap, NULL);
	x11_update_management(view);
	if (mapped) x11_map(&view->map, NULL);
}

static void x11_associate(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, associate);
	struct wlr_surface *surface = view_surface(view);
	LISTEN(&surface->events.unmap, view->unmap, x11_unmap);
	view->content = wlr_scene_tree_create(view->tree);
	if (!view->content || !wlr_scene_subsurface_tree_create(view->content, surface)) {
		wl_list_remove(&view->unmap.link);
		if (view->content) wlr_scene_node_destroy(&view->content->node);
		view->content = NULL;
		wl_resource_post_no_memory(surface->resource);
		return;
	}
	LISTEN(&surface->events.map, view->map, x11_map);
	LISTEN(&surface->events.commit, view->commit, commit);
	if (surface->mapped) x11_map(&view->map, NULL);
}

static void x11_detach(struct view *view) {
	if (!view->content) return;
	if (view->mapped) x11_unmap(&view->unmap, NULL);
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wlr_scene_node_destroy(&view->content->node);
	view->content = NULL;
}

static void x11_dissociate(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, dissociate);
	x11_detach(view);
}

static void x11_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, destroy);
	x11_detach(view);
	view->x11->data = NULL;
	wl_list_remove(&view->associate.link);
	wl_list_remove(&view->dissociate.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->minimize.link);
	wl_list_remove(&view->size_hints.link);
	wl_list_remove(&view->map_request.link);
	wl_list_remove(&view->request_configure.link);
	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->set_geometry.link);
	wl_list_remove(&view->set_override_redirect.link);
	wl_list_remove(&view->move.link);
	wl_list_remove(&view->resize.link);
	wl_list_remove(&view->fullscreen.link);
	wl_list_remove(&view->maximize.link);
	wl_list_remove(&view->app_id.link);
	wl_list_remove(&view->title.link);
	wl_list_remove(&view->link);
	wlr_scene_node_destroy(&view->tree->node);
	if (view->title_texture) wlr_texture_destroy(view->title_texture);
	free(view);
}

static void x11_request_configure(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, request_configure);
	struct wlr_xwayland_surface_configure_event *event = data;
	bool fullscreen = view->mapped ? view->fullscreened :
		view->rule.fullscreen > 0 || (view->rule.fullscreen == 0 && view->x11->fullscreen);
	if (fullscreen && view->output && !view->x11->override_redirect) {
		struct wlr_box full = output_box(view->output);
		wlr_xwayland_surface_configure(view->x11, full.x, full.y, full.width, full.height);
	} else if (!view->mapped || view->tree->node.parent == view->server->x11_popups) {
		wlr_xwayland_surface_configure(view->x11, event->x, event->y, event->width, event->height);
	} else if (view->is_floating && !view->maximized && view->output) {
		resize_view(view, event->mask & XCB_CONFIG_WINDOW_WIDTH ? event->width : 0,
			event->mask & XCB_CONFIG_WINDOW_HEIGHT ? event->height : 0);
		configure_x11(view, view->tree->node.x, view->tree->node.y,
			view->floating.width, view->floating.height);
	} else {
		/* A denied ConfigureRequest still needs an authoritative ConfigureNotify. */
		struct wlr_xwayland_surface *x11 = view->x11;
		wlr_xwayland_surface_configure(x11, x11->x, x11->y, x11->width, x11->height);
	}
}

static void x11_set_geometry(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, set_geometry);
	if (view->tree->node.parent == view->server->x11_popups) x11_popup_geometry(view);
}

static void x11_request_activate(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, request_activate);
	if (view_on_workspace(view, view->output)) focus_view(view->server, view);
}

static bool x11_can_grab(struct view *view) {
	struct wlr_seat_pointer_state *pointer = &view->server->seat->pointer_state;
	return view->x11->surface && pointer->button_count && pointer->focused_surface &&
		wlr_surface_get_root_surface(pointer->focused_surface) == view->x11->surface;
}

static void x11_request_move(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, move);
	if (x11_can_grab(view)) start_grab(view, 0, 0);
}

static void x11_request_resize(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, resize);
	struct wlr_xwayland_resize_event *event = data;
	if (x11_can_grab(view)) client_resize(view, event->edges);
}

static void x11_request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, maximize);
	if (view->mapped && view->output) {
		set_maximized(view, view->x11->maximized_horz && view->x11->maximized_vert);
	}
}

static void x11_request_fullscreen(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, fullscreen);
	if (!view->mapped || !view->output) return;
	if (view->x11->fullscreen) view->force_windowed = false;
	view->inferred_fullscreen = !view->x11->fullscreen && fixed_fullscreen(view);
	bool fullscreen = view->x11->fullscreen || view->inferred_fullscreen;
	if (fullscreen != view->fullscreened) apply_fullscreen(view, fullscreen, false);
}

static void new_x11_surface(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_x11_surface);
	struct wlr_xwayland_surface *x11 = data;
	struct view *view = create_view(server);
	if (!view) return;
	view->x11 = x11;
	x11_update_management(view);
	x11->data = view;
	LISTEN(&x11->events.associate, view->associate, x11_associate);
	LISTEN(&x11->events.dissociate, view->dissociate, x11_dissociate);
	LISTEN(&x11->events.destroy, view->destroy, x11_destroy);
	LISTEN(&x11->events.request_minimize, view->minimize, x11_minimize);
	LISTEN(&x11->events.set_size_hints, view->size_hints, x11_size_hints);
	LISTEN(&x11->events.map_request, view->map_request, x11_map_request);
	LISTEN(&x11->events.request_configure, view->request_configure, x11_request_configure);
	LISTEN(&x11->events.request_activate, view->request_activate, x11_request_activate);
	LISTEN(&x11->events.set_geometry, view->set_geometry, x11_set_geometry);
	LISTEN(&x11->events.set_override_redirect, view->set_override_redirect, x11_set_override_redirect);
	LISTEN(&x11->events.request_move, view->move, x11_request_move);
	LISTEN(&x11->events.request_resize, view->resize, x11_request_resize);
	LISTEN(&x11->events.request_maximize, view->maximize, x11_request_maximize);
	LISTEN(&x11->events.request_fullscreen, view->fullscreen, x11_request_fullscreen);
	LISTEN(&x11->events.set_class, view->app_id, app_id_changed);
	LISTEN(&x11->events.set_title, view->title, title_changed);
}

static bool x11_global_filter(const struct wl_client *client, const struct wl_global *global,
		void *data) {
	struct server *server = data;
	return !server->xwayland || global != server->xwayland->shell_v1->global ||
		client == server->xwayland->server->client;
}

void setup_xwayland(struct server *server, struct wlr_compositor *compositor) {
	server->xwayland = wlr_xwayland_create(server->display, compositor, true);
	if (!server->xwayland) {
		wlr_log(WLR_ERROR, "%s", "Could not initialize Xwayland");
		return;
	}
	wl_display_set_global_filter(server->display, x11_global_filter, server);
	wlr_xwayland_set_seat(server->xwayland, server->seat);
	LISTEN(&server->xwayland->events.new_surface, server->new_x11_surface, new_x11_surface);
	setenv("DISPLAY", server->xwayland->display_name, 1);
	wlr_log(WLR_INFO, "Xwayland display %s (on demand)", server->xwayland->display_name);
}

struct popup {
	struct wlr_xdg_popup *xdg;
	struct view *view;
	struct layer_surface *layer;
	struct wlr_scene_tree *tree;
	struct wl_listener commit, destroy, map, unmap, tree_destroy;
};

static struct output *popup_output(struct popup *popup) {
	return popup->view ? popup->view->output : popup->layer->output;
}

static void popup_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, map);
	if (popup->tree) fade_scene_in(popup_output(popup), &popup->tree->node);
}

static void popup_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, unmap);
	if (popup->tree) fade_scene_out(popup_output(popup), &popup->tree->node, &popup->tree->node);
}

static void popup_tree_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, tree_destroy);
	wl_list_remove(&popup->tree_destroy.link);
	popup->tree = NULL;
}

static void popup_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, commit);
	if (!popup->xdg->base->initial_commit) return;
	struct output *output = popup_output(popup);
	if (output) {
		struct wlr_scene_tree *origin = popup->view ? popup->view->tree : popup->layer->scene->tree;
		struct wlr_box box = output_box(output);
		int x, y;
		wlr_scene_node_coords(&origin->node, &x, &y);
		box.x -= x;
		box.y -= y;
		wlr_xdg_popup_unconstrain_from_box(popup->xdg, &box);
	}
	wlr_xdg_surface_schedule_configure(popup->xdg->base);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, destroy);
	popup->xdg->base->data = NULL;
	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->destroy.link);
	wl_list_remove(&popup->map.link);
	wl_list_remove(&popup->unmap.link);
	if (popup->tree) wl_list_remove(&popup->tree_destroy.link);
	free(popup);
}

void create_popup(struct wlr_xdg_popup *xdg, struct wlr_scene_tree *parent,
		struct view *view, struct layer_surface *layer) {
	struct popup *popup = calloc(1, sizeof(*popup));
	if (!popup) {
		wl_resource_post_no_memory(xdg->resource);
		return;
	}
	popup->xdg = xdg;
	popup->view = view;
	popup->layer = layer;
	LISTEN(&xdg->base->surface->events.unmap, popup->unmap, popup_unmap);
	popup->tree = wlr_scene_xdg_surface_create(parent, xdg->base);
	xdg->base->data = popup->tree;
	if (!popup->tree) {
		wl_list_remove(&popup->unmap.link);
		free(popup);
		wl_resource_post_no_memory(xdg->resource);
		return;
	}
	LISTEN(&xdg->base->surface->events.map, popup->map, popup_map);
	LISTEN(&popup->tree->node.events.destroy, popup->tree_destroy, popup_tree_destroy);
	LISTEN(&xdg->base->surface->events.commit, popup->commit, popup_commit);
	LISTEN(&xdg->events.destroy, popup->destroy, popup_destroy);
}

static void new_popup(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_popup);
	struct wlr_xdg_popup *xdg = data;
	/* Layer shell supplies the parent after creating the XDG popup. */
	if (!xdg->parent) return;
	struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(xdg->parent);
	if (!parent || !parent->data) {
		wlr_xdg_popup_destroy(xdg);
		return;
	}
	struct wlr_scene_tree *tree = parent->data;
	struct layer_surface *layer = layer_at_node(server, &tree->node);
	struct view *view = NULL;
	for (struct wlr_scene_node *node = &tree->node; node->parent; node = &node->parent->node) {
		if (node->parent == server->windows) {
			view = node->data;
			break;
		}
	}
	if (view || layer) create_popup(xdg, tree, view, layer);
	else wlr_xdg_popup_destroy(xdg);
}

void setup_shell(struct server *server) {
	struct wlr_xdg_shell *shell = wlr_xdg_shell_create(server->display, 7);
	LISTEN(&shell->events.new_toplevel, server->new_toplevel, new_toplevel);
	LISTEN(&shell->events.new_popup, server->new_popup, new_popup);
}
