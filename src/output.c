#include "vile.h"

#include <stdlib.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>

/* A disabled connector stays available to clients without a desktop or scene. */
struct connector {
	struct server *server;
	struct wlr_output *wlr;
	struct wl_list link;
	struct wl_listener destroy;
};

static void publish(void *data) {
	struct server *server = data;
	server->publish_outputs = NULL;
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
	if (!config) return;
	struct connector *connector;
	wl_list_for_each(connector, &server->connectors, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(config, connector->wlr);
		if (!head) {
			wlr_output_configuration_v1_destroy(config);
			return;
		}
		struct wlr_output_layout_output *entry =
			wlr_output_layout_get(server->layout, connector->wlr);
		if (entry) {
			head->state.x = entry->x;
			head->state.y = entry->y;
		}
	}
	wlr_output_manager_v1_set_configuration(server->output_manager, config);
}

/* Coalesce intermediate layout changes during hotplug and multi-head commits. */
void outputs_changed(struct server *server) {
	if (!server->publish_outputs)
		server->publish_outputs = wl_event_loop_add_idle(
			wl_display_get_event_loop(server->display), publish, server);
}

static void unplug(struct wl_listener *listener, void *data) {
	(void)data;
	struct connector *connector = wl_container_of(listener, connector, destroy);
	wl_list_remove(&connector->link);
	wl_list_remove(&connector->destroy.link);
	outputs_changed(connector->server);
	free(connector);
}

void track_connector(struct server *server, struct wlr_output *wlr) {
	struct connector *connector = calloc(1, sizeof(*connector));
	if (!connector) return;
	connector->server = server;
	connector->wlr = wlr;
	wl_list_insert(server->connectors.prev, &connector->link);
	LISTEN(&wlr->events.destroy, connector->destroy, unplug);
	outputs_changed(server);
}

static bool update_layout(struct server *server, struct wlr_output_configuration_v1 *config, bool committed) {
	bool ok = true;
	struct wlr_output_configuration_head_v1 *head;
	wl_list_for_each(head, &config->heads, link) {
		struct wlr_output_head_v1_state *state = &head->state;
		if (!state->output->enabled) continue;
		if (wlr_output_layout_get(server->layout, state->output)) {
			if (committed && !wlr_output_layout_add(server->layout, state->output, state->x, state->y))
				ok = false;
		} else {
			struct monitor_config position = {.positioned = true, .x = state->x, .y = state->y};
			if (!attach_output(server, state->output, &position)) ok = false;
		}
	}

	/* Attach replacements before migrating windows from disabled monitors. */
	struct output *output, *tmp;
	wl_list_for_each_safe(output, tmp, &server->outputs, link) {
		if (output->wlr->enabled) continue;
		wlr_output_layout_remove(server->layout, output->wlr);
		wlr_scene_output_destroy(output->scene);
		detach_output(output);
	}
	wl_list_for_each(output, &server->outputs, link) {
		output->gpu.wallpaper_dirty = true;
		arrange_layers(output);
		layout_output(output);
		wlr_damage_ring_add_whole(&output->scene->damage_ring);
		wlr_output_schedule_frame(output->wlr);
	}
	ipc_changed(server);
	outputs_changed(server);
	return ok;
}

static void configure(struct server *server, struct wlr_output_configuration_v1 *config, bool apply) {
	size_t count = 0;
	struct wlr_backend_output_state *states =
		wlr_output_configuration_v1_build_state(config, &count);
	bool ok = states && wlr_backend_test(server->backend, states, count);
	if (ok && apply) {
		ok = wlr_backend_commit(server->backend, states, count);
		/* Some backends may commit only a subset on failure. */
		if (!update_layout(server, config, ok)) ok = false;
	}
	free(states);
	if (ok) wlr_output_configuration_v1_send_succeeded(config);
	else wlr_output_configuration_v1_send_failed(config);
	wlr_output_configuration_v1_destroy(config);
}

static void apply_outputs(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, apply_outputs);
	configure(server, data, true);
}

static void test_outputs(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, test_outputs);
	configure(server, data, false);
}

bool setup_output_manager(struct server *server) {
	wl_list_init(&server->connectors);
	server->output_manager = wlr_output_manager_v1_create(server->display);
	if (!server->output_manager) return false;
	LISTEN(&server->output_manager->events.apply, server->apply_outputs, apply_outputs);
	LISTEN(&server->output_manager->events.test, server->test_outputs, test_outputs);
	return true;
}
