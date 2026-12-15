#include "vile.h"

#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>

static struct wlr_ext_foreign_toplevel_handle_v1_state toplevel_state(struct view *view) {
	return (struct wlr_ext_foreign_toplevel_handle_v1_state){
		.title = view_title(view),
		.app_id = view_app_id(view),
	};
}

void capture_view_map(struct view *view) {
	struct wlr_ext_foreign_toplevel_handle_v1_state state = toplevel_state(view);
	view->capture_handle = wlr_ext_foreign_toplevel_handle_v1_create(view->server->capture_toplevels, &state);
	if (view->capture_handle) view->capture_handle->data = view;
}

void capture_view_update(struct view *view) {
	if (!view->capture_handle) return;
	struct wlr_ext_foreign_toplevel_handle_v1_state state = toplevel_state(view);
	wlr_ext_foreign_toplevel_handle_v1_update_state(view->capture_handle, &state);
}

void capture_view_unmap(struct view *view) {
	if (view->capture_handle) {
		wlr_ext_foreign_toplevel_handle_v1_destroy(view->capture_handle);
		view->capture_handle = NULL;
	}
	if (view->capture_scene) {
		wlr_scene_node_destroy(&view->capture_scene->tree.node);
		view->capture_scene = NULL;
		view->capture_source = NULL;
	}
}

static void request_window_source(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *request = data;
	struct view *view = request->toplevel_handle->data;
	if (!view || !view->mapped) return;
	struct server *server = view->server;
	if (!view->capture_source) {
		/* Use a separate scene containing only this client's surface hierarchy.
		 * Workspace visibility, overlap, and output clipping don't affect capture. */
		struct wlr_scene *scene = wlr_scene_create();
		if (!scene) return;
		if (wlr_scene_subsurface_tree_create(&scene->tree, view_surface(view))) {
			view->capture_source = wlr_ext_image_capture_source_v1_create_with_scene_node(
				&scene->tree.node, wl_display_get_event_loop(server->display), server->allocator, server->renderer);
		}
		if (!view->capture_source) {
			wlr_scene_node_destroy(&scene->tree.node);
			return;
		}
		view->capture_scene = scene;
	}
	wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(request, view->capture_source);
}

bool setup_capture(struct server *server) {
	if (!wlr_ext_image_copy_capture_manager_v1_create(server->display, 1) ||
			!wlr_ext_output_image_capture_source_manager_v1_create(server->display, 1))
		return false;
	server->capture_toplevels = wlr_ext_foreign_toplevel_list_v1_create(server->display, 1);
	struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1 *manager =
		wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(server->display, 1);
	if (!server->capture_toplevels || !manager) return false;
	LISTEN(&manager->events.new_request, server->capture_request, request_window_source);
	return true;
}
