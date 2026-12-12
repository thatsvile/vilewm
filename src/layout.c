#include "vile.h"

#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>

static int clamp(int value, int low, int high) {
	return value < low ? low : value > high ? high : value;
}

static struct wlr_box output_box(struct output *output) {
	struct wlr_box box;
	wlr_output_layout_get_box(output->server->layout, output->wlr, &box);
	return box;
}

static int horizontal_inset(const struct wlr_box *box, const struct config *cfg) {
	return fmin(cfg->strut + cfg->outer_gap + cfg->border, (box->width - 1) / 2);
}

static bool scrolls(const struct view *view) {
	return !view->is_floating && !view->fullscreened && !view->maximized;
}

static void configure(struct view *view, int width, int height) {
	if (view->requested_width != width || view->requested_height != height) {
		view->requested_width = width;
		view->requested_height = height;
		wlr_xdg_toplevel_set_size(view->xdg, width, height);
	}
}

void outline_color(const struct config *cfg, double focus, float color[static 4]) {
	for (int i = 0; i < 3; i++) color[i] = cfg->inactive[i] + (cfg->active[i] - cfg->inactive[i]) * focus;
	color[3] = .57f + (.88f - .57f) * focus;
}

static void border_color(struct view *view) {
	float color[4];
	outline_color(&view->server->config, view == view->server->focused, color);
	color[3] = 1;
	wlr_scene_rect_set_color(view->border, color);
}

/* All scrolling nodes precede all floating nodes in scene order. */
static void stack_view(struct view *view) {
	struct wlr_scene_node *node = &view->tree->node;
	if (!view->is_floating) {
		struct wlr_scene_node *sibling;
		wl_list_for_each(sibling, &view->server->windows->children, link) {
			struct view *other = sibling->data;
			if (other->is_floating) {
				wlr_scene_node_place_below(node, sibling);
				return;
			}
		}
	}
	wlr_scene_node_raise_to_top(node);
}

static bool needs_raise(struct view *view) {
	if (view->is_floating) {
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
	wlr_scene_buffer_set_opacity(buffer, view->fullscreened ? 1 : view->alpha * view_opacity(view));
}

void refresh_view_opacity(struct view *view) {
	wlr_scene_node_for_each_buffer(&view->content->node, opacity, view);
}

static void app_id_changed(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, app_id);
	if (view->mapped && view->output) {
		refresh_view_opacity(view);
		effects_damage_view(view);
	}
}

static void place(struct view *view) {
	if (!view_on_workspace(view, view->output)) {
		return;
	}
	struct wlr_box bounds = output_box(view->output);
	bool scrolls = !view->is_floating && !view->fullscreened && !view->maximized;
	int x = lround(view->x - (scrolls ? view->output->scroll : 0));
	int y = lround(view->y);
	wlr_scene_node_set_position(&view->tree->node, x, y);
	struct wlr_box geo = view->xdg->base->geometry;
	int w = geo.width, h = geo.height;
	int border = view->server->config.border;
	struct wlr_box frame = {x - border, y - border, w + 2 * border, h + 2 * border}, visible;
	bool intersects = wlr_box_intersection(&visible, &frame, &bounds);
	wlr_scene_node_set_enabled(&view->tree->node, intersects);
	if (!intersects) {
		return;
	}
	wlr_scene_node_set_position(&view->border->node, visible.x - x, visible.y - y);
	wlr_scene_rect_set_size(view->border, visible.width, visible.height);
	wlr_scene_node_set_enabled(&view->border->node, !view->fullscreened && border > 0);

	/* Scene clipping is expressed in root surface coordinates. */
	struct wlr_box clip = {bounds.x - x + geo.x, bounds.y - y + geo.y,
		bounds.width, bounds.height};
	wlr_scene_subsurface_tree_set_clip(&view->content->node, &clip);
	wlr_scene_node_for_each_buffer(&view->content->node, opacity, view);
}

void layout_output(struct output *output) {
	struct server *server = output->server;
	struct wlr_box box = output_box(output);
	if (wlr_box_empty(&box)) {
		return;
	}
	if (output->background) {
		wlr_scene_rect_set_size(output->background, box.width, box.height);
		wlr_scene_node_set_position(&output->background->node, box.x, box.y);
	}
	const struct config *cfg = &server->config;
	int inset = horizontal_inset(&box, cfg);
	int vertical = fmin(cfg->outer_gap + cfg->border, (box.height - 1) / 2);
	int separation = cfg->inner_gap + 2 * cfg->border;
	int available = box.width - 2 * inset;
	int tile = fmax(1, (available - separation) * cfg->tile_width);
	int floating_count = 0, strip_width = 0;
	int tiled_count = 0;
	struct view *candidate;
	wl_list_for_each(candidate, &server->views, link) {
		if (view_on_workspace(candidate, output) && scrolls(candidate)) tiled_count++;
	}
	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!view_on_workspace(view, output)) {
			continue;
		}
		if (wlr_box_empty(&view->floating)) {
			int width = fmax(1, box.width * .61);
			int height = fmax(1, box.height * .72);
			int offset = 28 * (floating_count % 5);
			view->floating = (struct wlr_box){box.x + (box.width - width) / 2 + offset,
				box.y + (box.height - height) / 2 + offset, width, height};
		}
		struct wlr_box target;
		if (view->fullscreened) {
			target = box;
		} else if (view->maximized) {
			target = (struct wlr_box){box.x + inset, box.y + vertical,
				available, box.height - 2 * vertical};
		} else if (view->is_floating) {
			target = view->floating;
			target.x = clamp(target.x, box.x - target.width + 40, box.x + box.width - 40);
			target.y = clamp(target.y, box.y, box.y + (int)fmax(0, box.height - 40));
		} else {
			int minimum = view->xdg->current.min_width;
			int width = fmax(tile, minimum);
			int occupied_width = fmax(width, view->geometry.width);
			target = (struct wlr_box){box.x + inset + strip_width, box.y + vertical,
				width, box.height - 2 * vertical};
			if (tiled_count == 1 && cfg->center_single && occupied_width < available)
				target.x = box.x + (box.width - occupied_width) / 2;
			strip_width += occupied_width + separation;
		}
		if (view->is_floating) {
			floating_count++;
		}
		view->target = target;
		configure(view, target.width, target.height);
		uint32_t edges = !view->is_floating && !view->fullscreened ?
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT : 0;
		if (view->xdg->scheduled.tiled != edges) {
			wlr_xdg_toplevel_set_tiled(view->xdg, edges);
		}
		if (!view->positioned || server->grabbed == view || view->fullscreened) {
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
	double limit = fmax(0, strip_width - separation - available);
	output->scroll_goal = fmin(limit, fmax(0, output->scroll_goal));
	wlr_output_schedule_frame(output->wlr);
}

static void reveal(struct view *view) {
	if (!view->output || view->is_floating || view->fullscreened || view->maximized) {
		return;
	}
	struct output *output = view->output;
	struct wlr_box box = output_box(output);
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
		if (view) {
			reveal(view);
		}
		return;
	}
	struct view *previous = server->focused;
	server->focused = view;
	if (view) {
		view->workspace->focused = view;
		server->workspace_output = view->output;
	}
	if (previous) {
		wlr_xdg_toplevel_set_activated(previous->xdg, false);
		border_color(previous);
		effects_damage_outline(previous);
	}
	if (!view) {
		wlr_seat_keyboard_notify_clear_focus(server->seat);
		return;
	}
	if (needs_raise(view)) {
		effects_damage_view(view);
		stack_view(view);
	} else {
		effects_damage_outline(view);
	}
	wlr_xdg_toplevel_set_activated(view->xdg, true);
	border_color(view);
	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
	struct wlr_keyboard_modifiers mods = {0};
	wlr_seat_keyboard_notify_enter(server->seat, view->xdg->base->surface,
		keyboard ? keyboard->keycodes : NULL, keyboard ? keyboard->num_keycodes : 0,
		keyboard ? &keyboard->modifiers : &mods);
	reveal(view);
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
		if (server->grab_edges) {
			wlr_xdg_toplevel_set_resizing(view->xdg, false);
		}
		server->grabbed = NULL;
	}
	effects_damage_view(view);
	if (!view->fullscreened && !view->maximized) {
		view->x += view->is_floating ? view->output->scroll : -view->output->scroll;
	}
	view->is_floating = !view->is_floating;
	stack_view(view);
	layout_output(view->output);
	reveal(view);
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
	double factor = 1 - exp(-16 * dt);
	double old_scroll = output->scroll;
	double remaining = output->scroll_goal - old_scroll;
	/* Keep the eased tail advancing on the physical pixel grid. Otherwise
	 * rounding can hold a frame, then move by one pixel several frames later. */
	double step = fmax(fabs(remaining) * factor, 1 / output->wlr->scale);
	output->scroll = fabs(remaining) <= step ? output->scroll_goal :
		old_scroll + copysign(step, remaining);
	bool moving = output->scroll != output->scroll_goal;
	struct view *view;
	wl_list_for_each(view, &output->server->views, link) {
		if (!view_on_workspace(view, output)) {
			continue;
		}
		double x = approach(view->x, view->target.x, factor);
		double y = approach(view->y, view->target.y, factor);
		double alpha = view->alpha + (1 - view->alpha) * factor;
		if (alpha > .994) {
			alpha = 1;
		}
		double focus_target = view == output->server->focused ? 1 : 0;
		double focus = focus_target;
		if (output->server->effects && !output->gpu.failed &&
				output->server->repaint_mode != SCENE_REFERENCE && view->tree->node.enabled &&
				!view->fullscreened) {
			focus = focus_target + (view->focus_highlight - focus_target) * exp(-34 * dt);
			if (fabs(focus - focus_target) < .012) {
				focus = focus_target;
			}
			if (focus != view->focus_highlight) {
				effects_damage_outline(view);
			}
		}
		view->focus_highlight = focus;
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
		moving |= x != view->target.x || y != view->target.y || alpha != 1 || focus != focus_target;
	}
	return moving;
}

static void map(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, map);
	view->mapped = true;
	view->focus_highlight = 0;
	view->geometry = view->xdg->base->geometry;
	view->positioned = false;
	if (!view->output) {
		view->output = active_output(view->server);
	}
	view->alpha = view->server->effects && !view->fullscreened ? .12 : 1;
	if (view->output) {
		view->workspace = view->output->workspace;
		struct wlr_xdg_toplevel *parent = view->xdg->parent;
		struct view *owner;
		wl_list_for_each(owner, &view->server->views, link) {
			if (owner->xdg == parent && owner->mapped && owner->output) {
				view->output = owner->output;
				view->workspace = owner->workspace;
				break;
			}
		}
		workspace_prune(view->output);
		if (view_on_workspace(view, view->output)) {
			layout_output(view->output);
			focus_view(view->server, view);
		}
	}
}

static void unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, unmap);
	struct server *server = view->server;
	effects_damage_view(view);
	view->mapped = false;
	if (view->workspace && view->workspace->focused == view) view->workspace->focused = NULL;
	view->workspace = NULL;
	view->requested_width = view->requested_height = -1;
	if (server->grabbed == view) {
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
			reveal(server->focused);
		}
	}
}

static void commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, commit);
	if (view->xdg->base->initial_commit) {
		view->output = active_output(view->server);
		view->fullscreened = view->xdg->requested.fullscreen;
		view->maximized = view->xdg->requested.maximized;
		wlr_xdg_toplevel_set_fullscreen(view->xdg, view->fullscreened);
		wlr_xdg_toplevel_set_maximized(view->xdg, view->maximized);
		wlr_xdg_surface_schedule_configure(view->xdg->base);
	}
	if (view->mapped && view->output) {
		struct wlr_box geometry = view->xdg->base->geometry;
		if (geometry.width != view->geometry.width || geometry.height != view->geometry.height ||
				geometry.x != view->geometry.x || geometry.y != view->geometry.y) {
			effects_damage_view(view);
			bool width_changed = geometry.width != view->geometry.width;
			view->geometry = geometry;
			if (width_changed && scrolls(view) && view_on_workspace(view, view->output)) {
				layout_output(view->output);
				if (view->server->focused == view) reveal(view);
			}
			place(view);
			effects_damage_view(view);
		}
	}
}

static void destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, destroy);
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->app_id.link);
	wl_list_remove(&view->move.link);
	wl_list_remove(&view->resize.link);
	wl_list_remove(&view->maximize.link);
	wl_list_remove(&view->fullscreen.link);
	wl_list_remove(&view->link);
	wlr_scene_node_destroy(&view->tree->node);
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

static void request_resize(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, resize);
	struct wlr_xdg_toplevel_resize_event *event = data;
	if (event->seat->seat == view->server->seat &&
			wlr_seat_validate_pointer_grab_serial(view->server->seat,
				view->xdg->base->surface, event->serial)) {
		start_grab(view, event->edges, 0);
	}
}

static void request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, maximize);
	if (!view->xdg->base->initialized) {
		return;
	}
	effects_damage_view(view);
	view->maximized = view->xdg->requested.maximized;
	wlr_xdg_toplevel_set_maximized(view->xdg, view->maximized);
	if (view->output && view->mapped) {
		view->positioned = false;
		layout_output(view->output);
	}
}

void set_fullscreen(struct view *view, bool fullscreen) {
	if (!view->xdg->base->initialized) {
		return;
	}
	effects_damage_view(view);
	view->fullscreened = fullscreen;
	wlr_xdg_toplevel_set_fullscreen(view->xdg, view->fullscreened);
	if (view->output && view->mapped) {
		view->positioned = false;
		layout_output(view->output);
		focus_view(view->server, view);
		reveal(view);
	}
}

static void request_fullscreen(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, fullscreen);
	set_fullscreen(view, view->xdg->requested.fullscreen);
}

static void new_toplevel(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_toplevel);
	struct wlr_xdg_toplevel *xdg = data;
	struct view *view = calloc(1, sizeof(*view));
	if (!view) {
		wl_resource_post_no_memory(xdg->resource);
		return;
	}
	view->server = server;
	view->xdg = xdg;
	view->requested_width = view->requested_height = -1;
	view->tree = wlr_scene_tree_create(server->windows);
	view->tree->node.data = view;
	view->is_floating = server->spawn_floating;
	stack_view(view);
	const float color[4] = {.13f, .19f, .27f, 1};
	view->border = wlr_scene_rect_create(view->tree, 1, 1, color);
	view->content = wlr_scene_xdg_surface_create(view->tree, xdg->base);
	xdg->base->data = view->content;
	wlr_scene_node_set_enabled(&view->tree->node, false);
	wl_list_insert(server->views.prev, &view->link);
	struct wlr_surface *surface = xdg->base->surface;
	LISTEN(&surface->events.map, view->map, map);
	LISTEN(&surface->events.unmap, view->unmap, unmap);
	LISTEN(&surface->events.commit, view->commit, commit);
	LISTEN(&xdg->events.destroy, view->destroy, destroy);
	LISTEN(&xdg->events.set_app_id, view->app_id, app_id_changed);
	LISTEN(&xdg->events.request_move, view->move, request_move);
	LISTEN(&xdg->events.request_resize, view->resize, request_resize);
	LISTEN(&xdg->events.request_maximize, view->maximize, request_maximize);
	LISTEN(&xdg->events.request_fullscreen, view->fullscreen, request_fullscreen);
}

struct popup {
	struct wlr_xdg_popup *xdg;
	struct view *view;
	struct wl_listener commit, destroy;
};

static void popup_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, commit);
	if (!popup->xdg->base->initial_commit) {
		return;
	}
	if (popup->view->output) {
		struct wlr_box box = output_box(popup->view->output);
		box.x -= popup->view->tree->node.x;
		box.y -= popup->view->tree->node.y;
		wlr_xdg_popup_unconstrain_from_box(popup->xdg, &box);
	}
	wlr_xdg_surface_schedule_configure(popup->xdg->base);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, destroy);
	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->destroy.link);
	free(popup);
}

static void new_popup(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_xdg_popup *xdg = data;
	struct wlr_xdg_surface *parent = xdg->parent ?
		wlr_xdg_surface_try_from_wlr_surface(xdg->parent) : NULL;
	if (!parent || !parent->data) {
		wlr_xdg_popup_destroy(xdg);
		return;
	}
	struct wlr_scene_tree *tree = parent->data;
	struct wlr_scene_node *node = &tree->node;
	while (node && !node->data) {
		node = node->parent ? &node->parent->node : NULL;
	}
	if (!node) {
		wlr_xdg_popup_destroy(xdg);
		return;
	}
	struct popup *popup = calloc(1, sizeof(*popup));
	if (!popup) {
		wl_resource_post_no_memory(xdg->resource);
		return;
	}
	popup->xdg = xdg;
	popup->view = node->data;
	xdg->base->data = wlr_scene_xdg_surface_create(tree, xdg->base);
	LISTEN(&xdg->base->surface->events.commit, popup->commit, popup_commit);
	LISTEN(&xdg->events.destroy, popup->destroy, popup_destroy);
}

void setup_shell(struct server *server) {
	struct wlr_xdg_shell *shell = wlr_xdg_shell_create(server->display, 6);
	LISTEN(&shell->events.new_toplevel, server->new_toplevel, new_toplevel);
	LISTEN(&shell->events.new_popup, server->new_popup, new_popup);
}
