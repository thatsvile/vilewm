#include "vile.h"

#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>

static bool wants_keyboard(struct layer_surface *layer, int mode) {
	return layer && layer->tree->node.enabled && (int)layer->wlr->current.keyboard_interactive == mode;
}

void sync_keyboard_focus(struct server *server) {
	struct layer_surface *focus = NULL;
	for (int z = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; z >= ZWLR_LAYER_SHELL_V1_LAYER_TOP && !focus; z--) {
		struct wlr_scene_node *node;
		wl_list_for_each_reverse(node, &server->layers[z]->children, link) {
			struct layer_surface *layer = node->data;
			if (wants_keyboard(layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE)) {
				focus = layer;
				break;
			}
		}
	}
	if (!wants_keyboard(server->layer_on_demand, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND)) {
		server->layer_on_demand = NULL;
	}
	if (!focus) focus = server->layer_on_demand;
	if (server->layer_focus != focus) {
		server->layer_focus = focus;
		ipc_changed(server);
	}
	if (server->overview && focus) {
		overview_close(server, false);
		return;
	}
	struct wlr_surface *surface = focus ? focus->wlr->surface :
		!server->overview && server->focused ? view_surface(server->focused) : NULL;
	struct wlr_surface *previous = server->seat->keyboard_state.focused_surface;
	if (surface == previous) return;
	struct wlr_xwayland_surface *old_x11 = previous ?
		wlr_xwayland_surface_try_from_wlr_surface(previous) : NULL;
	struct wlr_xwayland_surface *new_x11 = surface ?
		wlr_xwayland_surface_try_from_wlr_surface(surface) : NULL;
	if (old_x11) wlr_xwayland_surface_activate(old_x11, false);
	if (new_x11) {
		if (new_x11->minimized) wlr_xwayland_surface_set_minimized(new_x11, false);
		if (wlr_xwayland_surface_icccm_input_model(new_x11) == WLR_ICCCM_INPUT_MODEL_GLOBAL)
			wlr_xwayland_surface_offer_focus(new_x11);
		else
			wlr_xwayland_surface_activate(new_x11, true);
		wlr_xwayland_surface_restack(new_x11, NULL, XCB_STACK_MODE_ABOVE);
	}
	if (!surface) {
		wlr_seat_keyboard_notify_clear_focus(server->seat);
		return;
	}
	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
	struct wlr_keyboard_modifiers mods = {0};
	/* Never introduce a held shortcut key whose release we will swallow. */
	uint32_t keys[WLR_KEYBOARD_KEYS_CAP];
	size_t count = 0;
	if (keyboard) {
		const struct keyboard *device = keyboard->data;
		for (size_t i = 0; i < keyboard->num_keycodes; i++) {
			uint32_t code = keyboard->keycodes[i];
			if (device && code < sizeof(device->consumed) / sizeof(device->consumed[0]) &&
					device->consumed[code]) continue;
			keys[count++] = code;
		}
	}
	wlr_seat_keyboard_notify_enter(server->seat, surface, keys, count,
		keyboard ? &keyboard->modifiers : &mods);
}

void focus_layer_on_click(struct server *server, struct layer_surface *layer) {
	server->layer_on_demand = wants_keyboard(layer,
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND) ? layer : NULL;
	sync_keyboard_focus(server);
}

struct layer_surface *layer_at_node(struct server *server, struct wlr_scene_node *node) {
	for (; node && node->parent; node = &node->parent->node) {
		for (size_t z = 0; z < sizeof(server->layers) / sizeof(server->layers[0]); z++) {
			if (node->parent == server->layers[z]) return node->data;
		}
	}
	return NULL;
}

static void wallpaper_changed(struct layer_surface *layer);

static void update_layer_shadow(struct layer_surface *layer) {
	struct wlr_scene_node *node = &layer->scene->tree->node;
	struct wlr_surface *surface = layer->wlr->surface;
	struct wlr_box frame = {node->x, node->y, surface->current.width, surface->current.height};
	struct output *output = layer->output;
	struct wlr_box bounds;
	wlr_output_layout_get_box(output->server->layout, output->wlr, &bounds);
	update_shadow(&layer->drop_shadow, layer->tree, output, layer->shadows ? &layer->shadow : NULL,
		frame, layer->corner_radius, layer->corner_radius,
		scene_fade_alpha(output, &layer->tree->node, monotime()), &bounds);
}

void arrange_layers(struct output *output) {
	struct server *server = output->server;
	struct wlr_box full, usable;
	wlr_output_layout_get_box(server->layout, output->wlr, &full);
	if (wlr_box_empty(&full)) return;
	usable = full;
	for (int exclusive = 1; exclusive >= 0; exclusive--) {
		for (int z = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; z >= ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND; z--) {
			struct wlr_scene_node *node;
			wl_list_for_each(node, &server->layers[z]->children, link) {
				struct layer_surface *layer = node->data;
				if (layer->output != output || !layer->wlr->initialized) continue;
				bool reserves = layer->mapped && layer->wlr->current.exclusive_zone > 0;
				if (reserves != (bool)exclusive) continue;
				struct wlr_box area = usable;
				int x = layer->scene->tree->node.x, y = layer->scene->tree->node.y;
				wlr_scene_layer_surface_v1_configure(layer->scene, &full, &area);
				if (x != layer->scene->tree->node.x || y != layer->scene->tree->node.y)
					wallpaper_changed(layer);
				if (layer->mapped) update_layer_shadow(layer);
				if (reserves) usable = area;
			}
		}
	}
	if (output->usable.x != usable.x || output->usable.y != usable.y ||
			output->usable.width != usable.width || output->usable.height != usable.height) {
		output->usable = usable;
		ipc_changed(server);
	}
}

void update_layer_visibility(struct output *output, bool fullscreen) {
	struct server *server = output->server;
	bool changed = false;
	struct layer_surface *layer;
	wl_list_for_each(layer, &server->layer_surfaces, link) {
		if (layer->output != output) continue;
		bool visible = layer->mapped &&
			(!fullscreen || layer->wlr->current.layer != ZWLR_LAYER_SHELL_V1_LAYER_TOP);
		if (visible == layer->tree->node.enabled) continue;
		if (!visible)
			fade_scene_out(output, &layer->tree->node, &layer->scene->tree->node);
		wlr_scene_node_set_enabled(&layer->tree->node, visible);
		if (visible) fade_scene_in(output, &layer->tree->node);
		changed = true;
	}
	if (!changed) return;
	sync_keyboard_focus(server);
	if (!server->grabbed) update_pointer(server, (uint32_t)(uint64_t)(monotime() * 1000));
}

struct wlr_box output_work_area(struct output *output) {
	struct wlr_box usable = output->usable;
	/* Keep layout arithmetic defined when a client reserves the whole output. */
	if (usable.width < 1) usable.width = 1;
	if (usable.height < 1) usable.height = 1;
	return usable;
}

static void layer_changed(struct layer_surface *layer) {
	struct output *output = layer->output;
	if (!output || output->closing) return;
	arrange_layers(output);
	layout_output(output);
	sync_keyboard_focus(output->server);
	if (!output->server->grabbed)
		update_pointer(output->server, (uint32_t)(uint64_t)(monotime() * 1000));
}

static void wallpaper_changed(struct layer_surface *layer) {
	struct output *output = layer->output;
	if (output->closing || !output->server->effects || !output->server->config.passes)
		return;
	if (layer->tree->node.parent == output->server->layers[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND] ||
			layer->wlr->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) {
		output->gpu.wallpaper_dirty = true;
		wlr_output_schedule_frame(output->wlr);
	}
}

static void layer_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct layer_surface *layer = wl_container_of(listener, layer, commit);
	struct output *output = layer->output;
	struct server *server = output->server;
	if (layer->wlr->initial_commit || layer->wlr->current.committed ||
			pixman_region32_not_empty(&layer->wlr->surface->buffer_damage))
		wallpaper_changed(layer);
	if (layer->wlr->initial_commit || layer->wlr->current.committed) {
		wlr_scene_node_reparent(&layer->tree->node, server->layers[layer->wlr->current.layer]);
		layer_changed(layer);
	} else if (layer->mapped && layer->shadows) {
		update_layer_shadow(layer);
	}
}

static void layer_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct layer_surface *layer = wl_container_of(listener, layer, map);
	layer->mapped = true;
	wallpaper_changed(layer);
	layer_changed(layer);
}

static void layer_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct layer_surface *layer = wl_container_of(listener, layer, unmap);
	layer->mapped = false;
	wallpaper_changed(layer);
	layer_changed(layer);
}

static void layer_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct layer_surface *layer = wl_container_of(listener, layer, destroy);
	struct output *output = layer->output;
	wl_list_remove(&layer->link);
	wl_list_remove(&layer->commit.link);
	wl_list_remove(&layer->map.link);
	wl_list_remove(&layer->unmap.link);
	wl_list_remove(&layer->popup.link);
	wl_list_remove(&layer->destroy.link);
	wallpaper_changed(layer);
	wlr_scene_node_destroy(&layer->tree->node);
	if (output) {
		struct server *server = output->server;
		if (server->layer_on_demand == layer) server->layer_on_demand = NULL;
		sync_keyboard_focus(server);
	}
	free(layer);
}

static void layer_popup(struct wl_listener *listener, void *data) {
	struct layer_surface *layer = wl_container_of(listener, layer, popup);
	create_popup(data, layer->scene->tree, NULL, layer);
}

void close_output_layers(struct output *output) {
	output->closing = true;
	struct layer_surface *layer, *next;
	wl_list_for_each_safe(layer, next, &output->server->layer_surfaces, link) {
		if (layer->output == output) wlr_layer_surface_v1_destroy(layer->wlr);
	}
}

void refresh_layer_rule(struct layer_surface *layer) {
	struct server *server = layer->output->server;
	layer->blur = false;
	layer->corner_radius = 0;
	layer->shadows = false;
	layer->shadow = server->config.shadow;
	for (int i = 0; i < server->config.layer_rule_count; i++) {
		struct layer_rule *rule = &server->config.layer_rules[i];
		if (fnmatch(rule->namespace, layer->wlr->namespace, 0) != 0) continue;
		if (*rule->output && strcmp(rule->output, layer->output->wlr->name)) continue;
		if (rule->shadows) layer->shadows = rule->shadows > 0;
		if (rule->has_shadow_color)
			memcpy(layer->shadow.color, rule->shadow.color, sizeof(layer->shadow.color));
		if (rule->has_shadow_opacity) layer->shadow.opacity = rule->shadow.opacity;
		if (rule->has_shadow_softness) layer->shadow.softness = rule->shadow.softness;
		if (rule->has_shadow_offset_x) layer->shadow.offset_x = rule->shadow.offset_x;
		if (rule->has_shadow_offset_y) layer->shadow.offset_y = rule->shadow.offset_y;
		if (rule->blur) layer->blur = rule->blur > 0;
		if (rule->corner_radius >= 0) layer->corner_radius = rule->corner_radius;
	}
	if (layer->mapped) update_layer_shadow(layer);
}

static void new_layer(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_layer);
	struct wlr_layer_surface_v1 *wlr = data;
	struct output *output = NULL;
	if (wlr->output) {
		struct output *candidate;
		wl_list_for_each(candidate, &server->outputs, link) {
			if (candidate->wlr == wlr->output) output = candidate;
		}
	} else {
		output = active_output(server);
	}
	if (!output) {
		wlr_layer_surface_v1_destroy(wlr);
		return;
	}
	wlr->output = output->wlr;
	struct layer_surface *layer = calloc(1, sizeof(*layer));
	if (!layer) {
		wl_resource_post_no_memory(wlr->resource);
		return;
	}
	layer->output = output;
	layer->wlr = wlr;
	refresh_layer_rule(layer);
	layer->tree = wlr_scene_tree_create(server->layers[wlr->pending.layer]);
	if (layer->tree) {
		LISTEN(&wlr->surface->events.unmap, layer->unmap, layer_unmap);
		layer->scene = wlr_scene_layer_surface_v1_create(layer->tree, wlr);
		if (!layer->scene)
			wl_list_remove(&layer->unmap.link);
	}
	if (!layer->scene) {
		if (layer->tree) wlr_scene_node_destroy(&layer->tree->node);
		free(layer);
		wl_resource_post_no_memory(wlr->resource);
		return;
	}
	layer->tree->node.data = layer;
	wlr_scene_node_set_enabled(&layer->tree->node, false);
	wl_list_insert(server->layer_surfaces.prev, &layer->link);
	LISTEN(&wlr->surface->events.commit, layer->commit, layer_commit);
	LISTEN(&wlr->surface->events.map, layer->map, layer_map);
	LISTEN(&wlr->events.destroy, layer->destroy, layer_destroy);
	LISTEN(&wlr->events.new_popup, layer->popup, layer_popup);
}

bool setup_layers(struct server *server) {
	struct wlr_layer_shell_v1 *shell = wlr_layer_shell_v1_create(server->display, 5);
	if (!shell) return false;
	LISTEN(&shell->events.new_surface, server->new_layer, new_layer);
	return true;
}
