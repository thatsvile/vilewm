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
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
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
	if (node && node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_surface *scene_surface =
			wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
		if (scene_surface) {
			*surface = scene_surface->surface;
		}
	}
	if (layer) *layer = layer_at_node(server, node);
	while (node && node->parent) {
		if (node->parent == server->windows) return node->data;
		node = &node->parent->node;
	}
	return NULL;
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
			view->maximized || server->grabbed) {
		return;
	}
	focus_view(server, view);
	server->grabbed = view;
	server->tile_drag_moved = false;
	server->grab_box = (struct wlr_box){view->tree->node.x, view->tree->node.y,
		view->geometry.width, view->geometry.height};
	server->grab_x = server->cursor->x;
	server->grab_y = server->cursor->y;
	server->grab_centered = edges && column_is_centered(view);
	if (!view->is_floating && (edges & WLR_EDGE_BOTTOM) && column_last_row(view)) {
		edges = (edges & ~WLR_EDGE_BOTTOM) | WLR_EDGE_TOP;
	}
	server->grab_edges = edges;
	server->grab_button = button;
	if (edges) {
		wlr_xdg_toplevel_set_resizing(view->xdg, true);
	}
}

static void drag(struct server *server) {
	struct view *view = server->grabbed;
	struct wlr_box box = server->grab_box;
	int dx = lround(server->cursor->x - server->grab_x);
	int dy = lround(server->cursor->y - server->grab_y);
	uint32_t edges = server->grab_edges;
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
				height = fmax(50, box.height + ((edges & WLR_EDGE_TOP) ? -dy : dy));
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
		struct wlr_xdg_toplevel_state *state = &view->xdg->current;
		int min_width = state->min_width ? state->min_width : 80;
		int min_height = state->min_height ? state->min_height : 60;
		int width = box.width + ((edges & WLR_EDGE_LEFT) ? -dx : (edges & WLR_EDGE_RIGHT) ? dx : 0);
		int height = box.height + ((edges & WLR_EDGE_TOP) ? -dy : (edges & WLR_EDGE_BOTTOM) ? dy : 0);
		width = fmax(min_width, width);
		height = fmax(min_height, height);
		if (state->max_width > 0) {
			width = fmin(width, state->max_width);
		}
		if (state->max_height > 0) {
			height = fmin(height, state->max_height);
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

static void position_pointer(struct server *server, uint32_t time, bool allow_hover) {
	if (server->grabbed) {
		drag(server);
		return;
	}
	double sx = 0, sy = 0;
	struct wlr_surface *surface;
	struct view *view = hit(server, &surface, &sx, &sy, NULL);
	if (allow_hover && server->config.focus_follows_mouse && view && view != server->focused &&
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
	}
}

void update_pointer(struct server *server, uint32_t time) {
	/* Relayouts under a stationary pointer must not select another tile. */
	position_pointer(server, time, false);
}

static void motion(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, motion);
	struct wlr_pointer_motion_event *event = data;
	struct output *previous = pointer_output(server);
	wlr_cursor_move(server->cursor, &event->pointer->base, event->delta_x, event->delta_y);
	if (previous != pointer_output(server)) ipc_changed(server);
	position_pointer(server, event->time_msec, true);
}

static void absolute(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, absolute);
	struct wlr_pointer_motion_absolute_event *event = data;
	struct output *previous = pointer_output(server);
	wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x, event->y);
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
		server->grabbed = NULL;
		if (server->grab_edges) {
			wlr_xdg_toplevel_set_resizing(view->xdg, false);
		} else if (!view->is_floating) {
			if (server->tile_drag_moved) update_tile_drop(view, true);
			clear_tile_drop(server);
			layout_output(view->output);
		}
		if (consumed) {
			update_pointer(server, event->time_msec);
			return;
		}
	}
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED && !server->grabbed &&
			!wlr_seat_pointer_has_grab(server->seat)) {
		double sx = 0, sy = 0;
		struct wlr_surface *surface;
		struct layer_surface *layer;
		struct view *view = hit(server, &surface, &sx, &sy, &layer);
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
			if (event->button == BTN_LEFT && !(modifiers & WLR_MODIFIER_LOGO) &&
					title_button != TITLE_BUTTON_NONE) {
				server->grab_button = event->button;
				if (title_button == TITLE_BUTTON_CLOSE) wlr_xdg_toplevel_send_close(view->xdg);
				else set_maximized(view, !view->maximized);
				update_pointer(server, event->time_msec);
				return;
			}
			if (event->button == BTN_LEFT && !(modifiers & WLR_MODIFIER_LOGO) &&
					!server->seat->pointer_state.button_count &&
					click_in_scroll_margin(view, server->cursor->x)) {
				server->grab_button = event->button;
				return;
			}
			if ((modifiers & WLR_MODIFIER_LOGO) &&
					(event->button == BTN_LEFT || event->button == BTN_RIGHT)) {
				start_grab(view, event->button == BTN_LEFT ? 0 :
					WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM, event->button);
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
	if (!action && modifiers == (WLR_MODIFIER_LOGO | WLR_MODIFIER_SHIFT)) {
		if (sym == XKB_KEY_q) action = "quit";
		if (sym == XKB_KEY_d) action = "diagnostics";
	}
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
	if (!action || !strcmp(action, "none")) return false;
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
	else if (!strcmp(action, "diagnostics")) cycle_repaint_mode(server);
	else if (!strcmp(action, "fullscreen") && server->focused)
		set_fullscreen(server->focused, !server->focused->fullscreened);
	else if (!strcmp(action, "close") && server->focused)
		wlr_xdg_toplevel_send_close(server->focused->xdg);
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
			if (binding(server, sym, modifiers)) {
				*consumed = true;
				return;
			}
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
		if (server->default_cursor)
			wlr_cursor_set_xcursor(server->cursor, theme, "default");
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
	if (server->default_cursor) return;
	if (event->old_surface && event->new_surface &&
			wl_resource_get_client(event->old_surface->resource) ==
				wl_resource_get_client(event->new_surface->resource)) return;
	wlr_cursor_set_xcursor(server->cursor, server->cursor_theme, "default");
	server->default_cursor = true;
}

static void cursor_request(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, cursor_request);
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	if (server->seat->pointer_state.focused_client == event->seat_client &&
			wlr_seat_client_validate_event_serial(event->seat_client, event->serial)) {
		wlr_cursor_set_surface(server->cursor, event->surface, event->hotspot_x, event->hotspot_y);
		server->default_cursor = false;
	}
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
	server->cursor = wlr_cursor_create();
	server->cursor_theme = wlr_xcursor_manager_create(NULL, server->config.cursor_size);
	server->seat = wlr_seat_create(server->display, "seat0");
	wlr_cursor_attach_output_layout(server->cursor, server->layout);
	wlr_cursor_set_xcursor(server->cursor, server->cursor_theme, "default");
	server->default_cursor = true;
	LISTEN(&server->backend->events.new_input, server->new_input, new_input);
	LISTEN(&server->cursor->events.motion, server->motion, motion);
	LISTEN(&server->cursor->events.motion_absolute, server->absolute, absolute);
	LISTEN(&server->cursor->events.button, server->button, button);
	LISTEN(&server->cursor->events.axis, server->axis, axis);
	LISTEN(&server->cursor->events.frame, server->pointer_frame, pointer_frame);
	LISTEN(&server->cursor->events.swipe_update, server->swipe, swipe);
	LISTEN(&server->seat->events.request_set_cursor, server->cursor_request, cursor_request);
	LISTEN(&server->seat->pointer_state.events.focus_change, server->pointer_focus, pointer_focus);
	LISTEN(&server->seat->events.request_set_selection, server->selection, selection);
	LISTEN(&server->seat->events.request_set_primary_selection,
		server->primary_selection, primary_selection);
}
