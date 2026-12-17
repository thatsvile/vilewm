#include "vile.h"

#include <stdlib.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>

bool view_on_workspace(const struct view *view, const struct output *output) {
	return output && view->mapped && view->output == output && view->workspace == output->workspace;
}

static struct workspace *append_workspace(struct output *output) {
	struct workspace *workspace = calloc(1, sizeof(*workspace));
	if (workspace) {
		workspace->id = ++output->server->next_object_id;
		wl_list_insert(output->workspaces.prev, &workspace->link);
	}
	return workspace;
}

bool workspace_init(struct output *output) {
	wl_list_init(&output->workspaces);
	output->workspace = append_workspace(output);
	return output->workspace != NULL;
}

static void remove_workspace(struct workspace *workspace) {
	wl_list_remove(&workspace->link);
	free(workspace);
}

void workspace_finish(struct output *output) {
	struct workspace *workspace, *next;
	wl_list_for_each_safe(workspace, next, &output->workspaces, link) {
		remove_workspace(workspace);
	}
}

static bool occupied(struct output *output, struct workspace *workspace) {
	struct view *view;
	wl_list_for_each(view, &output->server->views, link) {
		if (view->mapped && view->output == output && view->workspace == workspace) {
			return true;
		}
	}
	return false;
}

void workspace_prune(struct output *output) {
	overview_changed(output->server);
	ipc_changed(output->server);
	struct workspace *keep = NULL, *workspace, *next;
	if (!occupied(output, output->workspace)) {
		keep = output->workspace;
	} else {
		struct workspace *last = wl_container_of(output->workspaces.prev, last, link);
		if (!occupied(output, last)) {
			keep = last;
		}
	}
	wl_list_for_each_safe(workspace, next, &output->workspaces, link) {
		if (workspace != keep && !occupied(output, workspace)) {
			remove_workspace(workspace);
		}
	}
	if (!keep) {
		append_workspace(output);
	} else {
		wl_list_remove(&keep->link);
		wl_list_insert(output->workspaces.prev, &keep->link);
		keep->scroll = keep->scroll_goal = 0;
		if (keep == output->workspace) {
			output->scroll = output->scroll_goal = 0;
		}
	}
}

void workspace_step(struct server *server, int direction, bool move) {
	struct view *moving = move ? server->focused : NULL;
	struct output *output = server->focused ? server->focused->output : active_output(server);
	if (!output || (move && (!moving || !view_on_workspace(moving, output))) || server->grabbed) {
		return;
	}
	struct workspace *from = output->workspace;
	struct wl_list *link = direction < 0 ? from->link.prev : from->link.next;
	if (link == &output->workspaces) {
		return;
	}
	struct workspace *to = wl_container_of(link, to, link);
	workspace_activate(output, to, moving);
}

bool workspace_activate(struct output *output, struct workspace *to, struct view *moving) {
	struct server *server = output->server;
	if (server->grabbed) return false;
	struct workspace *from = output->workspace;
	if (from == to) {
		server->workspace_output = output;
		focus_view(server, to->focused);
		ipc_changed(server);
		return true;
	}
	struct view *view;
	struct wlr_scene_node *node;
	wl_list_for_each(node, &server->windows->children, link) {
		view = node->data;
		if (view_on_workspace(view, output)) {
			effects_damage_view(view);
			/* Release game buffers immediately instead of retaining them for a fade. */
			if (!view->fullscreened && view->tree->node.enabled)
				fade_view_out(view, &view->tree->node, NULL);
			wlr_scene_node_set_enabled(&view->tree->node, false);
		}
	}
	if (moving) {
		if (from->focused == moving) from->focused = NULL;
		moving->workspace = to;
		moving->column = 0;
		moving->stack_height = 0;
		wl_list_remove(&moving->link);
		wl_list_insert(server->views.prev, &moving->link);
		moving->positioned = false;
	}
	from->scroll = output->scroll;
	from->scroll_goal = output->scroll_goal;
	output->workspace = to;
	server->workspace_output = output;
	output->scroll = to->scroll;
	output->scroll_goal = to->scroll_goal;
	workspace_prune(output);

	/* Restore each visible node's clipping and position in output coordinates. */
	wl_list_for_each(view, &server->views, link) {
		if (view_on_workspace(view, output)) {
			view->positioned = false;
			if (view->fullscreened) view->alpha = 1;
			else fade_view_in(view);
		}
	}
	layout_output(output);
	struct view *focus = moving ? moving : to->focused;
	if (!focus) {
		wl_list_for_each_reverse(node, &server->windows->children, link) {
			struct view *candidate = node->data;
			if (view_on_workspace(candidate, output)) {
				focus = candidate;
				break;
			}
		}
	}
	to->focused = focus;
	focus_view(server, focus);
	update_pointer(server, (uint32_t)(uint64_t)(monotime() * 1000));
	wlr_damage_ring_add_whole(&output->scene->damage_ring);
	wlr_output_schedule_frame(output->wlr);
	return true;
}
