#include "vile.h"
#include <libinput.h>
#include <wlr/util/log.h>
#include <strings.h>
#include <string.h>
#include <wlr/backend/libinput.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <xkbcommon/xkbcommon-names.h>

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/util/region.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/edges.h>
#include <xkbcommon/xkbcommon.h>

static struct view *hit(struct server *server, struct wlr_surface **surface,
		double *sx, double *sy, struct layer_surface **layer) {
	*surface = NULL;
	struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node,
		server->cursor->x, server->cursor->y, sx, sy);
	/* The outgoing picker is purely visual. Hit-test the roots below it. */
	struct output *output = pointer_output(server);
	if (output && output->fading_overview && node && node->parent == output->fading_overview) {
		struct wlr_scene_node *root;
		wl_list_for_each_reverse(root, &server->scene->tree.children, link) {
			if (root == &output->fading_overview->node) continue;
			node = wlr_scene_node_at(root, server->cursor->x, server->cursor->y, sx, sy);
			if (node) break;
		}
	}
	if (node && node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_surface *scene_surface =
			wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
		if (scene_surface) {
			*surface = scene_surface->surface;
		}
	}
	if (layer) *layer = layer_at_node(server, node);
	while (node && node->parent) {
		if (node->parent == server->windows) {
			struct view *view = node->data;
			/* A client-side resize margin can overlap our title bar. Keep
			 * popups above it interactive, but ignore the toplevel margin. */
			if (view && *surface && titlebar_contains(view, server->cursor->x, server->cursor->y) &&
					wlr_surface_get_root_surface(*surface) == view_surface(view))
				*surface = NULL;
			return view;
		}
		node = &node->parent->node;
	}
	return NULL;
}

static void clear_constraint(struct server *server, bool deactivate) {
	struct wlr_pointer_constraint_v1 *constraint = server->constraint;
	if (!constraint) return;
	server->constraint = NULL;
	wl_list_remove(&server->constraint_destroy.link);
	wl_list_remove(&server->constraint_region.link);
	if (deactivate) wlr_pointer_constraint_v1_send_deactivated(constraint);
}

static void destroy_constraint(struct wl_listener *listener, void *data) {
	(void)data;
	struct server *server = wl_container_of(listener, server, constraint_destroy);
	struct wlr_pointer_constraint_v1 *constraint = server->constraint;
	if (constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
			constraint->current.cursor_hint.enabled &&
			server->seat->pointer_state.focused_surface == constraint->surface) {
		struct wlr_surface *surface;
		double sx, sy;
		hit(server, &surface, &sx, &sy, NULL);
		if (surface == constraint->surface) {
			double x = constraint->current.cursor_hint.x, y = constraint->current.cursor_hint.y;
			if (wlr_cursor_warp(server->cursor, NULL, server->cursor->x + x - sx, server->cursor->y + y - sy))
				wlr_seat_pointer_warp(server->seat, x, y);
		}
	}
	clear_constraint(server, false);
}

static bool constraint_contains(struct wlr_pointer_constraint_v1 *constraint, double x, double y) {
	return pixman_region32_contains_point(&constraint->region, floor(x), floor(y), NULL);
}

static void constraint_region_changed(struct wl_listener *listener, void *data) {
	(void)data;
	struct server *server = wl_container_of(listener, server, constraint_region);
	struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
	if (!constraint_contains(server->constraint, pointer->sx, pointer->sy))
		clear_constraint(server, true);
}

static void update_constraint(struct server *server) {
	struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
	if (server->grabbed || wlr_seat_pointer_has_grab(server->seat)) {
		clear_constraint(server, true);
		return;
	}
	if (server->constraint && server->constraint->surface == pointer->focused_surface) return;
	clear_constraint(server, true);
	if (!pointer->focused_surface) return;

	struct wlr_pointer_constraint_v1 *constraint = wlr_pointer_constraints_v1_constraint_for_surface(
		server->pointer_constraints, pointer->focused_surface, server->seat);
	if (!constraint) return;
	struct wlr_surface *surface;
	double sx, sy;
	struct view *view = hit(server, &surface, &sx, &sy, NULL);
	if (surface != constraint->surface || (view && view != server->focused)) return;
	if (pixman_region32_not_empty(&constraint->current.region))
		pixman_region32_intersect(&constraint->region, &surface->input_region, &constraint->current.region);
	else
		pixman_region32_copy(&constraint->region, &surface->input_region);
	if (!constraint_contains(constraint, sx, sy)) return;
	server->constraint = constraint;
	LISTEN(&constraint->events.destroy, server->constraint_destroy, destroy_constraint);
	LISTEN(&constraint->events.set_region, server->constraint_region, constraint_region_changed);
	wlr_pointer_constraint_v1_send_activated(constraint);
}

static void new_constraint(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_constraint);
	struct wlr_pointer_constraint_v1 *constraint = data;
	if (constraint->seat == server->seat) update_constraint(server);
}

static void constraint_keyboard_focus(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, constraint_keyboard_focus);
	struct wlr_seat_keyboard_focus_change_event *event = data;
	if (server->constraint && event->old_surface && event->old_surface != event->new_surface &&
			wl_resource_get_client(event->old_surface->resource) ==
			wl_resource_get_client(server->constraint->surface->resource))
		clear_constraint(server, true);
}

static bool keep_cursor_in_region(struct server *server, double *dx, double *dy) {
	if (!server->constraint) return true;
	if (server->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) return false;
	double sx = server->seat->pointer_state.sx, sy = server->seat->pointer_state.sy, x, y;
	if (!wlr_region_confine(&server->constraint->region, sx, sy, sx + *dx, sy + *dy, &x, &y))
		return false;
	*dx = x - sx;
	*dy = y - sy;
	return *dx || *dy;
}

static void capabilities(struct server *server) {
	uint32_t caps = 0;
	if (server->pointers) {
		caps |= WL_SEAT_CAPABILITY_POINTER;
	}
	if (!wl_list_empty(&server->keyboards)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	wlr_seat_set_capabilities(server->seat, caps);
}

void start_grab(struct view *view, uint32_t edges, uint32_t button) {
	struct server *server = view->server;
	if (!view_on_workspace(view, view->output) || view->fullscreened ||
			(view->maximized && edges) || server->grabbed) {
		return;
	}
	focus_view(server, view);
	server->grabbed = view;
	clear_constraint(server, true);
	server->tile_drag_moved = false;
	server->last_grab_resize = 0;
	server->grab_resize_pending = false;
	if (server->grab_resize_timer) wl_event_source_timer_update(server->grab_resize_timer, 0);
	server->grab_box = (struct wlr_box){view->tree->node.x, view->tree->node.y,
		view->geometry.width, view->geometry.height};
	server->grab_x = server->cursor->x;
	server->grab_y = server->cursor->y;
	server->grab_centered = edges && column_is_centered(view);
	if (edges && view_is_tiled(view)) {
		server->grab_box.width = view->target.width;
		server->grab_box.height = view->target.height;
		edges = prepare_column_resize(view, edges);
	}
	server->grab_edges = edges;
	server->grab_button = button;
	if (edges && view->xdg) {
		wlr_xdg_toplevel_set_resizing(view->xdg, true);
	}
}

static void drag(struct server *server) {
	struct view *view = server->grabbed;
	struct wlr_box box = server->grab_box;
	int dx = lround(server->cursor->x - server->grab_x);
	int dy = lround(server->cursor->y - server->grab_y);
	uint32_t edges = server->grab_edges;
	if (view->maximized) {
		if (hypot(dx, dy) < 6) return;
		double anchor = (server->grab_x - box.x) / fmax(1, box.width);
		set_maximized(view, false);
		box.x = lround(server->grab_x - view->target.width * fmin(1, fmax(0, anchor)));
		box.width = view->target.width;
		box.height = view->target.height;
		server->grab_box = box;
	}
	if (!view->is_floating) {
		if (edges) {
			int width = 0, height = 0;
			if (edges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
				int delta = (edges & WLR_EDGE_LEFT) ? -dx : dx;
				if (server->grab_centered) {
					int to_full = column_available_width(view) - box.width;
					delta = fmin(2 * delta, delta + to_full / 2);
				}
				width = fmax(80, box.width + delta);
			}
			if (edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM))
				height = fmax(1, box.height + ((edges & WLR_EDGE_TOP) ? -dy : dy));
			resize_view(view, width, height);
		} else {
			if (!server->tile_drag_moved && hypot(dx, dy) < 6) return;
			server->tile_drag_moved = true;
			move_view_to_output(view, pointer_output(server));
			move_tile_preview(view, box.x + dx, box.y + dy);
			update_tile_drop(view, false);
		}
		return;
	}
	if (!edges) {
		box.x += dx;
		box.y += dy;
	} else {
		struct view_size_hints hints = view_size_hints(view);
		int min_width = hints.min_width ? hints.min_width : 80;
		int min_height = hints.min_height ? hints.min_height : 60;
		int width = box.width + ((edges & WLR_EDGE_LEFT) ? -dx : (edges & WLR_EDGE_RIGHT) ? dx : 0);
		int height = box.height + ((edges & WLR_EDGE_TOP) ? -dy : (edges & WLR_EDGE_BOTTOM) ? dy : 0);
		width = fmax(min_width, width);
		height = fmax(min_height, height);
		if (hints.max_width > 0) {
			width = fmin(width, hints.max_width);
		}
		if (hints.max_height > 0) {
			height = fmin(height, hints.max_height);
		}
		if (edges & WLR_EDGE_LEFT) {
			box.x += box.width - width;
		}
		if (edges & WLR_EDGE_TOP) {
			box.y += box.height - height;
		}
		box.width = width;
		box.height = height;
	}
	view->floating = box;
	struct output *destination = edges ? NULL : pointer_output(server);
	if (destination && destination != view->output) {
		move_view_to_output(view, destination);
	} else {
		layout_output(view->output);
	}
}

static int apply_grab_resize(void *data) {
	struct server *server = data;
	if (!server->grab_resize_pending) return 0;
	server->grab_resize_pending = false;
	if (server->grabbed && server->grab_edges) {
		server->last_grab_resize = monotime();
		drag(server);
	}
	return 0;
}

static void queue_grab_resize(struct server *server) {
	/* Coalesce pointer events while keeping the client content live. */
	double wait = server->last_grab_resize + 1.0 / 60 - monotime();
	if (server->grab_resize_pending) return;
	server->grab_resize_pending = true;
	if (!server->grab_resize_timer || wait <= 0 ||
			wl_event_source_timer_update(server->grab_resize_timer, ceil(wait * 1000)) < 0)
		apply_grab_resize(server);
}

static bool hover_visible(struct view *view) {
	if (!view_is_tiled(view)) return true;
	if (view->geometry.width <= 0) return false;
	struct wlr_box bounds = output_work_area(view->output);
	double width = view->geometry.width;
	double left = view->tree->node.x;
	double right = left + width;
	double visible = fmax(0, fmin(right, (double)bounds.x + bounds.width) - fmax(left, bounds.x));
	double clipped = width - visible;
	return clipped <= 0 || (visible > 0 && 100 * clipped < width * view->server->config.hover_offscreen_limit);
}

static void position_drag_icons(struct server *server) {
	wlr_scene_node_set_position(&server->drag_icons->node,
		round(server->cursor->x), round(server->cursor->y));
}

static const char default_cursor_shape[] = "default";

static void set_cursor_shape(struct server *server, const char *shape) {
	wlr_cursor_set_xcursor(server->cursor, server->cursor_theme, shape);
	server->cursor_shape = shape;
}

/* Use the gap outside the window, with a narrow inside strip for flush edges.
 * Leave the title bar and upper corners entirely to their usual handlers. */
static uint32_t resize_edges(struct view *view, double x, double y) {
	const int outside = 6, inside = 2, corner = 12;
	x -= view->tree->node.x;
	y -= view->tree->node.y;
	int w = view->geometry.width, h = view->geometry.height;
	if (x < -outside || x >= w + outside || y < outside || y >= h + outside) return 0;
	bool side = x < inside || x >= w - inside;
	bool bottom = y >= h - inside;
	if (!side && !bottom) return 0;
	uint32_t edges = 0;
	if (x < corner) edges |= WLR_EDGE_LEFT;
	else if (x >= w - corner) edges |= WLR_EDGE_RIGHT;
	if (y >= h - corner && (view->is_floating || has_row_below(view)))
		edges |= WLR_EDGE_BOTTOM;
	return edges;
}

static const char *resize_cursor(uint32_t edges) {
	switch (edges) {
	case WLR_EDGE_LEFT: return "w-resize";
	case WLR_EDGE_RIGHT: return "e-resize";
	case WLR_EDGE_BOTTOM: return "s-resize";
	case WLR_EDGE_BOTTOM | WLR_EDGE_LEFT: return "sw-resize";
	case WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT: return "se-resize";
	default: return default_cursor_shape;
	}
}

static struct view *pointer_hit(struct server *server, struct wlr_surface **surface,
		double *sx, double *sy, struct layer_surface **layer, uint32_t *edges) {
	struct view *hit_view = hit(server, surface, sx, sy, layer);
	*edges = 0;
	if (server->constraint || server->seat->drag || server->seat->pointer_state.button_count ||
			wlr_seat_pointer_has_grab(server->seat)) return hit_view;
	/* Respect popups and layers above the windows. */
	if (*layer && (*layer)->wlr->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP) return hit_view;
	if (*surface && !*layer && (!hit_view ||
			wlr_surface_get_root_surface(*surface) != view_surface(hit_view))) return hit_view;

	/* Stop at the actual hit so a covered window cannot steal the click. */
	struct wlr_scene_node *node;
	wl_list_for_each_reverse(node, &server->windows->children, link) {
		struct view *view = node->data;
		if (node->enabled && !view->fullscreened && !view->maximized &&
				view_on_workspace(view, view->output)) {
			uint32_t zone = resize_edges(view, server->cursor->x, server->cursor->y);
			if (zone && view->output == pointer_output(server)) {
				*edges = zone;
				*surface = NULL;
				*layer = NULL;
				return view;
			}
		}
		if (view == hit_view) break;
	}
	return hit_view;
}

static void position_pointer(struct server *server, uint32_t time, bool allow_hover) {
	if (server->overview) {
		if (allow_hover) overview_motion(server);
		return;
	}
	if (server->seat->drag) position_drag_icons(server);
	if (server->grabbed) {
		if (!server->grab_edges) drag(server);
		else if (allow_hover) queue_grab_resize(server);
		return;
	}
	if (server->constraint && server->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) return;
	double sx = 0, sy = 0;
	struct wlr_surface *surface;
	struct layer_surface *layer;
	uint32_t edges;
	struct view *view = pointer_hit(server, &surface, &sx, &sy, &layer, &edges);
	if (allow_hover && server->config.focus_follows_mouse && view && view != server->focused &&
			view->output && !view->output->refresh_pointer &&
			view_on_workspace(view, view->output) && !server->layer_focus &&
			!server->grab_button && !server->seat->pointer_state.button_count &&
			!wlr_seat_pointer_has_grab(server->seat) && hover_visible(view)) {
		focus_view(server, view);
	}
	if (surface) {
		wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
	} else {
		wlr_seat_pointer_notify_clear_focus(server->seat);
		const char *shape = resize_cursor(edges);
		if (!server->seat->pointer_state.focused_surface && server->cursor_shape != shape)
			set_cursor_shape(server, shape);
	}
	update_constraint(server);
}

void update_pointer(struct server *server, uint32_t time) {
	/* Relayouts under a stationary pointer must not select another tile. */
	position_pointer(server, time, false);
}

/* Wait for the selected window to settle, not unrelated fades or redraws. */
bool center_focus_cursor(struct output *output) {
	struct server *server = output->server;
	struct view *view = server->focused;
	if (!server->center_on_focus || server->grab_button || !view || !view_on_workspace(view, output)) return false;
	if (view->x != view->target.x || view->y != view->target.y || view->animating_size ||
			(view_is_tiled(view) && output->scroll != output->scroll_goal)) return false;

	server->center_on_focus = false;
	if (!view->tree->node.enabled || server->grabbed ||
			server->seat->pointer_state.button_count || wlr_seat_pointer_has_grab(server->seat) ||
			server->constraint || server->layer_focus) return false;
	struct wlr_box box = {view->tree->node.x, view->tree->node.y,
		view->geometry.width, view->geometry.height};
	struct wlr_box bounds, visible;
	wlr_output_layout_get_box(server->layout, output->wlr, &bounds);
	if (!wlr_box_intersection(&visible, &box, &bounds)) return false;
	struct output *previous = pointer_output(server);
	if (!wlr_cursor_warp(server->cursor, NULL,
			visible.x + visible.width / 2.0, visible.y + visible.height / 2.0)) return false;
	if (previous != output) ipc_changed(server);
	return true;
}

static void motion(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, motion);
	server->center_on_focus = false;
	struct wlr_pointer_motion_event *event = data;
	wlr_relative_pointer_manager_v1_send_relative_motion(server->relative_pointer, server->seat,
		(uint64_t)event->time_msec * 1000, event->delta_x, event->delta_y,
		event->unaccel_dx, event->unaccel_dy);
	double dx = event->delta_x, dy = event->delta_y;
	if (!keep_cursor_in_region(server, &dx, &dy)) return;
	struct output *previous = pointer_output(server);
	wlr_cursor_move(server->cursor, &event->pointer->base, dx, dy);
	if (previous != pointer_output(server)) ipc_changed(server);
	position_pointer(server, event->time_msec, true);
}

static void absolute(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, absolute);
	server->center_on_focus = false;
	struct wlr_pointer_motion_absolute_event *event = data;
	struct output *previous = pointer_output(server);
	struct wlr_input_device *device = &event->pointer->base;
	if (server->constraint) {
		double x, y;
		wlr_cursor_absolute_to_layout_coords(server->cursor, device, event->x, event->y, &x, &y);
		double dx = x - server->cursor->x, dy = y - server->cursor->y;
		if (!keep_cursor_in_region(server, &dx, &dy)) return;
		wlr_cursor_move(server->cursor, device, dx, dy);
	} else {
		wlr_cursor_warp_absolute(server->cursor, device, event->x, event->y);
	}
	if (previous != pointer_output(server)) ipc_changed(server);
	position_pointer(server, event->time_msec, true);
}

static uint32_t mods(struct server *server) {
	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
	return keyboard ? wlr_keyboard_get_modifiers(keyboard) : 0;
}

static bool click_in_scroll_margin(struct view *view, double x) {
	if (!view_on_workspace(view, view->output) || !view_is_tiled(view)) {
		return false;
	}
	struct server *server = view->server;
	struct wlr_box box;
	box = output_work_area(view->output);
	int inset = fmin(server->config.strut + server->config.outer_gap, box.width / 2);
	return x < box.x + inset || x >= box.x + box.width - inset;
}

static void button(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, button);
	struct wlr_pointer_button_event *event = data;
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) server->center_on_focus = false;
	/* Consume the matching release without holding a pointer grab during selection. */
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED && server->overview_button == event->button) {
		server->overview_button = 0;
		if (server->overview) overview_release(server);
		return;
	}
	if (server->overview) {
		if (event->state == WL_POINTER_BUTTON_STATE_PRESSED && !server->overview_button) {
			server->overview_button = event->button;
			overview_click(server, event->button == BTN_LEFT);
		}
		return;
	}
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED && !server->grabbed &&
			server->grab_button == event->button) {
		server->grab_button = 0;
		update_pointer(server, event->time_msec);
		return;
	}
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED && server->grabbed &&
			(!server->grab_button || server->grab_button == event->button)) {
		struct view *view = server->grabbed;
		bool consumed = server->grab_button != 0;
		server->grab_button = 0;
		if (server->grab_edges) {
			if (server->grab_resize_timer) wl_event_source_timer_update(server->grab_resize_timer, 0);
			apply_grab_resize(server);
		}
		if (view_is_moving(view)) effects_damage_view(view);
		server->grabbed = NULL;
		if (server->grab_edges) {
			if (view->xdg) wlr_xdg_toplevel_set_resizing(view->xdg, false);
		} else {
			if (!view->is_floating && server->tile_drag_moved) update_tile_drop(view, true);
			clear_tile_drop(server);
			finish_view_move(view);
		}
		if (consumed) {
			update_pointer(server, event->time_msec);
			return;
		}
	}
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED && !server->grabbed && !server->constraint &&
			!wlr_seat_pointer_has_grab(server->seat)) {
		double sx = 0, sy = 0;
		struct wlr_surface *surface;
		struct layer_surface *layer;
		uint32_t resize;
		struct view *view = pointer_hit(server, &surface, &sx, &sy, &layer, &resize);
		if (server->layer_focus && server->layer_focus != layer) {
			server->dismiss_serial++;
			ipc_changed(server);
		}
		focus_layer_on_click(server, layer);
		if (view) {
			uint32_t modifiers = mods(server);
			enum title_button title_button = surface ? TITLE_BUTTON_NONE :
				titlebar_button_at(view, server->cursor->x, server->cursor->y);
			focus_view(server, view);
			if (resize && event->button == BTN_LEFT && !(modifiers & WLR_MODIFIER_LOGO)) {
				start_grab(view, resize, event->button);
				if (server->grabbed) return;
			}
			if (event->button == BTN_LEFT && !(modifiers & WLR_MODIFIER_LOGO) &&
					title_button != TITLE_BUTTON_NONE) {
				server->grab_button = event->button;
				if (title_button == TITLE_BUTTON_CLOSE) view_close(view);
				else set_maximized(view, !view->maximized);
				update_pointer(server, event->time_msec);
				return;
			}
			if (event->button == BTN_LEFT && !surface &&
					titlebar_contains(view, server->cursor->x, server->cursor->y)) {
				start_grab(view, 0, event->button);
				if (server->grabbed) return;
			}
			if (event->button == BTN_LEFT && !(modifiers & WLR_MODIFIER_LOGO) &&
					!server->seat->pointer_state.button_count &&
					click_in_scroll_margin(view, server->cursor->x)) {
				server->grab_button = event->button;
				return;
			}
			if ((modifiers & WLR_MODIFIER_LOGO) &&
					(event->button == BTN_LEFT || event->button == BTN_RIGHT)) {
				uint32_t edges = 0;
				if (event->button == BTN_RIGHT) {
					bool upper_tile = view_is_tiled(view) &&
						server->cursor->y < view->tree->node.y + view->geometry.height * .5;
					edges = WLR_EDGE_RIGHT | (upper_tile ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM);
				}
				start_grab(view, edges, event->button);
				if (server->grabbed) {
					return;
				}
			}
		}
	}
	wlr_seat_pointer_notify_button(server->seat, event->time_msec, event->button, event->state);
}

static void axis(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, axis);
	struct wlr_pointer_axis_event *event = data;
	if (server->overview) {
		overview_scroll(server, event->delta, event->delta_discrete != 0);
		return;
	}
	if (mods(server) & WLR_MODIFIER_LOGO) {
		scroll_output(pointer_output(server), event->delta * 8);
		return;
	}
	wlr_seat_pointer_notify_axis(server->seat, event->time_msec, event->orientation,
		event->delta, event->delta_discrete, event->source, event->relative_direction);
}

static void swipe(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, swipe);
	struct wlr_pointer_swipe_update_event *event = data;
	if (server->overview) return;
	if (event->fingers == 3 && fabs(event->dx) > fabs(event->dy)) {
		scroll_output(pointer_output(server), -event->dx * 2.5);
	}
}

static void pointer_frame(struct wl_listener *listener, void *data) {
	(void)data;
	struct server *server = wl_container_of(listener, server, pointer_frame);
	wlr_seat_pointer_notify_frame(server->seat);
}

static bool binding(struct server *server, xkb_keysym_t sym, uint32_t modifiers) {
	modifiers &= WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL;
	sym = xkb_keysym_to_lower(sym);
	const char *action = NULL;
	for (int i = 0; i < server->config.key_count; i++) {
		const struct key_config *key = &server->config.keys[i];
		if (key->sym == sym && key->mods == modifiers) {
			action = key->action;
			break;
		}
	}
	/* A layer prompt owns regular typing, but configured desktop commands still work. */
	if (server->layer_focus && (!action || strncmp(action, "spawn ", 6))) return false;
	if (!action && modifiers == WLR_MODIFIER_LOGO) {
		switch (sym) {
		case XKB_KEY_Return: action = "terminal"; break;
		case XKB_KEY_space: action = "toggle-spawn-mode"; break;
		case XKB_KEY_a: action = "toggle-window-floating"; break;
		case XKB_KEY_Left: case XKB_KEY_h: action = "focus-left"; break;
		case XKB_KEY_Right: case XKB_KEY_l: action = "focus-right"; break;
		case XKB_KEY_Up: action = "focus-row-up"; break;
		case XKB_KEY_Down: action = "focus-row-down"; break;
		case XKB_KEY_f: action = "fullscreen"; break;
		case XKB_KEY_q: action = "close"; break;
		}
	}
	if (!action && modifiers == (WLR_MODIFIER_LOGO | WLR_MODIFIER_SHIFT) && sym == XKB_KEY_q)
		action = "quit";
	if (!action && modifiers == (WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT) && sym == XKB_KEY_z)
		action = "toggle-transparency";
	if (!action && (modifiers == WLR_MODIFIER_ALT || modifiers == WLR_MODIFIER_CTRL)) {
		if (sym == XKB_KEY_Left) action = "workspace-left";
		if (sym == XKB_KEY_Right) action = "workspace-right";
	}
	if (!action && modifiers == (WLR_MODIFIER_CTRL | WLR_MODIFIER_LOGO)) {
		if (sym == XKB_KEY_Left) action = "move-to-workspace-left";
		if (sym == XKB_KEY_Right) action = "move-to-workspace-right";
	}
	if (!action && (modifiers == (WLR_MODIFIER_LOGO | WLR_MODIFIER_SHIFT) ||
			modifiers == (WLR_MODIFIER_ALT | WLR_MODIFIER_SHIFT))) {
		if (sym == XKB_KEY_Left) action = modifiers & WLR_MODIFIER_ALT ? "tile-left" : "stack-left";
		if (sym == XKB_KEY_Right) action = modifiers & WLR_MODIFIER_ALT ? "tile-right" : "stack-right";
		if (modifiers & WLR_MODIFIER_LOGO) {
			if (sym == XKB_KEY_Up) action = "tile-up";
			if (sym == XKB_KEY_Down) action = "tile-down";
		}
	}
	if (!action && modifiers == WLR_MODIFIER_ALT) {
		if (sym == XKB_KEY_x) action = "cycle-column-width";
		if (sym == XKB_KEY_Up) action = "focus-row-up";
		if (sym == XKB_KEY_Down) action = "focus-row-down";
	}
	if (!action && modifiers == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) {
		if (sym == XKB_KEY_Left) action = "shrink-width";
		if (sym == XKB_KEY_Right) action = "grow-width";
		if (sym == XKB_KEY_Up) action = "shrink-height";
		if (sym == XKB_KEY_Down) action = "grow-height";
	}
	if (server->overview) {
		/* Only these desktop actions have a target in the picker. */
		if (action && !strcmp(action, "overview")) overview_close(server, false);
		else if (action && !strcmp(action, "close")) overview_close_selected(server);
		else if (action && !strcmp(action, "terminal")) overview_spawn_terminal(server);
		else if (!(modifiers & ~WLR_MODIFIER_SHIFT))
			overview_key(server, sym, modifiers & WLR_MODIFIER_SHIFT);
		return true;
	}
	if (!action || !strcmp(action, "none")) return false;
	if (!strcmp(action, "overview")) {
		overview_open(server);
		return true;
	}
	struct view *previous = server->focused;
	if (!strncmp(action, "spawn ", 6)) spawn(action + 6);
	else if (!strcmp(action, "terminal")) spawn(server->terminal);
	else if (!strcmp(action, "toggle-layout") || !strcmp(action, "toggle-spawn-mode")) {
		server->spawn_floating = !server->spawn_floating;
		wlr_log(WLR_INFO, "New windows open %s", server->spawn_floating ? "floating" : "in the scrolling strip");
	}
	else if (!strcmp(action, "toggle-window-floating")) toggle_window_floating(server->focused);
	else if (!strcmp(action, "workspace-left")) workspace_step(server, -1, false);
	else if (!strcmp(action, "workspace-right")) workspace_step(server, 1, false);
	else if (!strcmp(action, "move-to-workspace-left")) workspace_step(server, -1, true);
	else if (!strcmp(action, "move-to-workspace-right")) workspace_step(server, 1, true);
	else if (!strcmp(action, "cycle-column-width")) cycle_column_width(server->focused);
	else if (!strcmp(action, "focus-row-up")) focus_stack_row(server->focused, -1);
	else if (!strcmp(action, "focus-row-down")) focus_stack_row(server->focused, 1);
	else if (!strcmp(action, "tile-left")) move_tile(server->focused, -1, 0, false);
	else if (!strcmp(action, "tile-right")) move_tile(server->focused, 1, 0, false);
	else if (!strcmp(action, "stack-left")) move_tile(server->focused, -1, 0, true);
	else if (!strcmp(action, "stack-right")) move_tile(server->focused, 1, 0, true);
	else if (!strcmp(action, "tile-up")) move_tile(server->focused, 0, -1, false);
	else if (!strcmp(action, "tile-down")) move_tile(server->focused, 0, 1, false);
	else if (server->focused && (!strncmp(action, "shrink-", 7) || !strncmp(action, "grow-", 5))) {
		struct view *view = server->focused;
		bool width = strstr(action, "width") != NULL;
		int delta = *action == 's' ? -50 : 50;
		resize_view(view, width ? fmax(1, view->target.width + delta) : 0,
			width ? 0 : fmax(1, view->target.height + delta));
	}
	else if (!strcmp(action, "focus-left")) focus_column(server, -1);
	else if (!strcmp(action, "focus-right")) focus_column(server, 1);
	else if (!strcmp(action, "quit")) wl_display_terminate(server->display);
	else if (!strcmp(action, "toggle-transparency")) toggle_app_transparency(server->focused);
	else if (!strcmp(action, "fullscreen") && server->focused)
		set_fullscreen(server->focused, !server->focused->fullscreened);
	else if (!strcmp(action, "close") && server->focused)
		view_close(server->focused);
	if (server->focused && server->focused != previous) {
		server->center_on_focus = true;
		wlr_output_schedule_frame(server->focused->output->wlr);
	}
	return true;
}

static void key(struct wl_listener *listener, void *data) {
	struct keyboard *keyboard = wl_container_of(listener, keyboard, key);
	struct wlr_keyboard_key_event *event = data;
	struct server *server = keyboard->server;
	wlr_seat_set_keyboard(server->seat, keyboard->wlr);
	if (event->keycode < sizeof(keyboard->consumed) / sizeof(keyboard->consumed[0])) {
		bool *consumed = &keyboard->consumed[event->keycode];
		if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED && *consumed) {
			*consumed = false;
			return;
		}
		if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
			xkb_keysym_t sym = xkb_state_key_get_one_sym(keyboard->wlr->xkb_state,
				event->keycode + 8);
			uint32_t modifiers = mods(server);
			if (modifiers & WLR_MODIFIER_SHIFT) {
				xkb_keycode_t code = event->keycode + 8;
				xkb_layout_index_t layout = xkb_state_key_get_layout(keyboard->wlr->xkb_state, code);
				const xkb_keysym_t *base;
				if (xkb_keymap_key_get_syms_by_level(keyboard->wlr->keymap, code, layout, 0, &base) == 1) {
					sym = base[0];
				}
			}
			/* A binding can transfer focus before it returns. */
			*consumed = true;
			if (binding(server, sym, modifiers)) return;
			*consumed = false;
		}
	}
	wlr_seat_keyboard_notify_key(server->seat, event->time_msec, event->keycode, event->state);
}

static void modifiers(struct wl_listener *listener, void *data) {
	(void)data;
	struct keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
	wlr_seat_set_keyboard(keyboard->server->seat, keyboard->wlr);
	wlr_seat_keyboard_notify_modifiers(keyboard->server->seat, &keyboard->wlr->modifiers);
}

static void keyboard_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
	struct server *server = keyboard->server;
	keyboard->wlr->data = NULL;
	wl_list_remove(&keyboard->link);
	wl_list_remove(&keyboard->destroy.link);
	wl_list_remove(&keyboard->modifiers.link);
	wl_list_remove(&keyboard->key.link);
	if (wlr_seat_get_keyboard(server->seat) == keyboard->wlr) {
		struct keyboard *next = wl_list_empty(&server->keyboards) ? NULL :
			wl_container_of(server->keyboards.next, next, link);
		wlr_seat_set_keyboard(server->seat, next ? next->wlr : NULL);
	}
	free(keyboard);
	capabilities(server);
}

struct pointer_device {
	struct server *server;
	struct wl_listener destroy;
};

static void pointer_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct pointer_device *pointer = wl_container_of(listener, pointer, destroy);
	pointer->server->pointers--;
	capabilities(pointer->server);
	wl_list_remove(&pointer->destroy.link);
	free(pointer);
}

static struct xkb_keymap *create_keymap(const struct config *cfg) {
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!context) return NULL;
	struct xkb_rule_names names = {.layout = *cfg->keyboard ? cfg->keyboard : NULL};
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	xkb_context_unref(context);
	return keymap;
}

static void set_numlock(struct wlr_keyboard *keyboard, bool enabled) {
	xkb_mod_index_t num = xkb_keymap_mod_get_index(keyboard->keymap, XKB_MOD_NAME_NUM);
	if (num >= 32) return;
	struct wlr_keyboard_modifiers mods = keyboard->modifiers;
	uint32_t mask = 1u << num;
	uint32_t locked = enabled ? mods.locked | mask : mods.locked & ~mask;
	wlr_keyboard_notify_modifiers(keyboard, mods.depressed, mods.latched, locked, mods.group);
}

bool reload_input(struct server *server, const struct config *next) {
	const struct config *previous = &server->config;
	bool layout_changed = strcmp(previous->keyboard, next->keyboard) != 0;
	struct xkb_keymap *keymap = layout_changed ? create_keymap(next) : NULL;
	if (layout_changed && !keymap) return false;
	if (previous->cursor_size != next->cursor_size) {
		struct wlr_xcursor_manager *theme = wlr_xcursor_manager_create(NULL, next->cursor_size);
		if (!theme) {
			xkb_keymap_unref(keymap);
			return false;
		}
		if (server->cursor_shape)
			wlr_cursor_set_xcursor(server->cursor, theme, server->cursor_shape);
		wlr_xcursor_manager_destroy(server->cursor_theme);
		server->cursor_theme = theme;
	}
	struct keyboard *keyboard;
	wl_list_for_each(keyboard, &server->keyboards, link) {
		if (keymap && !wlr_keyboard_set_keymap(keyboard->wlr, keymap))
			wlr_log(WLR_ERROR, "Cannot update keymap for %s", keyboard->wlr->base.name);
		if (layout_changed || previous->numlock != next->numlock)
			set_numlock(keyboard->wlr, next->numlock);
		if (previous->repeat_rate != next->repeat_rate || previous->repeat_delay != next->repeat_delay)
			wlr_keyboard_set_repeat_info(keyboard->wlr, next->repeat_rate, next->repeat_delay);
	}
	xkb_keymap_unref(keymap);
	return true;
}

static void new_input(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_input);
	struct wlr_input_device *device = data;
	if (device->type == WLR_INPUT_DEVICE_POINTER) {
		if (server->config.touchpad && wlr_input_device_is_libinput(device)) {
			struct libinput_device *touchpad = wlr_libinput_get_device_handle(device);
			if (libinput_device_config_tap_get_finger_count(touchpad) > 0) {
				libinput_device_config_tap_set_enabled(touchpad, LIBINPUT_CONFIG_TAP_ENABLED);
				libinput_device_config_tap_set_drag_enabled(touchpad, LIBINPUT_CONFIG_DRAG_ENABLED);
				libinput_device_config_tap_set_drag_lock_enabled(touchpad, LIBINPUT_CONFIG_DRAG_LOCK_ENABLED);
				libinput_device_config_dwt_set_enabled(touchpad, LIBINPUT_CONFIG_DWT_ENABLED);
				libinput_device_config_scroll_set_natural_scroll_enabled(touchpad, 1);
			}
		}
		struct pointer_device *pointer = calloc(1, sizeof(*pointer));
		if (!pointer) {
			return;
		}
		pointer->server = server;
		server->pointers++;
		LISTEN(&device->events.destroy, pointer->destroy, pointer_destroy);
		wlr_cursor_attach_input_device(server->cursor, device);
	} else if (device->type == WLR_INPUT_DEVICE_KEYBOARD) {
		struct keyboard *keyboard = calloc(1, sizeof(*keyboard));
		if (!keyboard) {
			return;
		}
		keyboard->wlr = wlr_keyboard_from_input_device(device);
		keyboard->server = server;
		struct xkb_keymap *keymap = create_keymap(&server->config);
		if (!keymap || !wlr_keyboard_set_keymap(keyboard->wlr, keymap)) {
			xkb_keymap_unref(keymap);
			free(keyboard);
			return;
		}
		if (server->config.numlock) set_numlock(keyboard->wlr, true);
		xkb_keymap_unref(keymap);
		wlr_keyboard_set_repeat_info(keyboard->wlr, server->config.repeat_rate, server->config.repeat_delay);
		keyboard->wlr->data = keyboard;
		wl_list_insert(&server->keyboards, &keyboard->link);
		LISTEN(&keyboard->wlr->events.key, keyboard->key, key);
		LISTEN(&keyboard->wlr->events.modifiers, keyboard->modifiers, modifiers);
		LISTEN(&device->events.destroy, keyboard->destroy, keyboard_destroy);
		wlr_seat_set_keyboard(server->seat, keyboard->wlr);
	}
	capabilities(server);
}

static void pointer_focus(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, pointer_focus);
	struct wlr_seat_pointer_focus_change_event *event = data;
	if (server->constraint && server->constraint->surface != event->new_surface)
		clear_constraint(server, true);
	if (server->cursor_shape == default_cursor_shape) return;
	if (event->old_surface && event->new_surface &&
			wl_resource_get_client(event->old_surface->resource) ==
				wl_resource_get_client(event->new_surface->resource)) return;
	set_cursor_shape(server, default_cursor_shape);
}

static void cursor_request(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, cursor_request);
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	if (server->seat->pointer_state.focused_client == event->seat_client &&
			wlr_seat_client_validate_event_serial(event->seat_client, event->serial)) {
		wlr_cursor_set_surface(server->cursor, event->surface, event->hotspot_x, event->hotspot_y);
		server->cursor_shape = NULL;
	}
}

static void cursor_shape_request(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, cursor_shape_request);
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
	if (event->device_type != WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER ||
			server->seat->pointer_state.focused_client != event->seat_client ||
			!wlr_seat_client_validate_event_serial(event->seat_client, event->serial))
		return;
	const char *shape = wlr_cursor_shape_v1_name(event->shape);
	set_cursor_shape(server, !shape || !strcmp(shape, default_cursor_shape) ? default_cursor_shape : shape);
}

static void request_drag(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, request_drag);
	struct wlr_seat_request_start_drag_event *event = data;
	if (wlr_seat_validate_pointer_grab_serial(server->seat, event->origin, event->serial)) {
		wlr_seat_start_pointer_drag(server->seat, event->drag, event->serial);
	} else if (event->drag->source) {
		wlr_data_source_destroy(event->drag->source);
	}
}

static void start_drag(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, start_drag);
	struct wlr_drag *drag = data;
	if (!drag->icon) return;
	position_drag_icons(server);
	wlr_scene_drag_icon_create(server->drag_icons, drag->icon);
}

static void selection(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, selection);
	struct wlr_seat_request_set_selection_event *event = data;
	wlr_seat_set_selection(server->seat, event->source, event->serial);
}

static void primary_selection(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, primary_selection);
	struct wlr_seat_request_set_primary_selection_event *event = data;
	wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
}

void setup_input(struct server *server) {
	server->grab_resize_timer = wl_event_loop_add_timer(wl_display_get_event_loop(server->display),
		apply_grab_resize, server);
	server->cursor = wlr_cursor_create();
	server->cursor_theme = wlr_xcursor_manager_create(NULL, server->config.cursor_size);
	server->seat = wlr_seat_create(server->display, "seat0");
	wlr_cursor_attach_output_layout(server->cursor, server->layout);
	set_cursor_shape(server, default_cursor_shape);
	LISTEN(&server->backend->events.new_input, server->new_input, new_input);
	LISTEN(&server->cursor->events.motion, server->motion, motion);
	LISTEN(&server->cursor->events.motion_absolute, server->absolute, absolute);
	LISTEN(&server->cursor->events.button, server->button, button);
	LISTEN(&server->cursor->events.axis, server->axis, axis);
	LISTEN(&server->cursor->events.frame, server->pointer_frame, pointer_frame);
	LISTEN(&server->cursor->events.swipe_update, server->swipe, swipe);
	LISTEN(&server->seat->events.request_set_cursor, server->cursor_request, cursor_request);
	struct wlr_cursor_shape_manager_v1 *shapes = wlr_cursor_shape_manager_v1_create(server->display, 1);
	if (shapes)
		LISTEN(&shapes->events.request_set_shape, server->cursor_shape_request, cursor_shape_request);
	LISTEN(&server->seat->pointer_state.events.focus_change, server->pointer_focus, pointer_focus);
	LISTEN(&server->seat->keyboard_state.events.focus_change, server->constraint_keyboard_focus, constraint_keyboard_focus);
	LISTEN(&server->pointer_constraints->events.new_constraint, server->new_constraint, new_constraint);
	LISTEN(&server->seat->events.request_start_drag, server->request_drag, request_drag);
	LISTEN(&server->seat->events.start_drag, server->start_drag, start_drag);
	LISTEN(&server->seat->events.request_set_selection, server->selection, selection);
	LISTEN(&server->seat->events.request_set_primary_selection,
		server->primary_selection, primary_selection);
}
