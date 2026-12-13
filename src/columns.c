#include "vile.h"

#include <math.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output_layout.h>

bool same_column(const struct view *a, const struct view *b) {
	return a == b || (a->column && a->column == b->column);
}

static struct view *neighbor(struct view *view, int direction) {
	struct wl_list *head = &view->server->views;
	struct wl_list *link = &view->link;
	while ((link = direction < 0 ? link->prev : link->next) != head) {
		struct view *other = wl_container_of(link, other, link);
		if (view_on_workspace(other, view->output) && view_is_tiled(other)) return other;
	}
	return NULL;
}

static struct view *column_end(struct view *view, int direction) {
	struct view *next;
	while ((next = neighbor(view, direction)) && same_column(view, next)) view = next;
	return view;
}

static void insert_at(struct view *view, struct view *target, bool after, bool join) {
	if (view == target) return;
	if (join) {
		if (!target->column) target->column = ++view->server->next_column;
		view->column = target->column;
		view->column_width = target->column_width;
		view->width_preset = target->width_preset;
	} else {
		view->column = 0;
	}
	view->stack_height = 0;
	wl_list_remove(&view->link);
	wl_list_insert(after ? &target->link : target->link.prev, &view->link);
	layout_output(view->output);
	reveal_view(view);
}

void focus_column(struct server *server, int direction) {
	struct view *view = server->focused;
	if (!view || !view_is_tiled(view) || !view_on_workspace(view, view->output)) {
		focus_step(server, direction);
		return;
	}
	struct view *target = neighbor(column_end(view, direction), direction);
	if (!target) {
		return;
	}
	double center = view->target.y + view->target.height * .5;
	struct view *best = target;
	double distance = HUGE_VAL;
	for (struct view *row = column_end(target, -1); row && same_column(row, target);
			row = neighbor(row, 1)) {
		double delta = fabs(row->target.y + row->target.height * .5 - center);
		if (delta < distance) {
			best = row;
			distance = delta;
		}
	}
	focus_view(server, best);
}

void focus_stack_row(struct view *view, int direction) {
	if (!view || !view_is_tiled(view) || !view_on_workspace(view, view->output)) return;
	struct view *row = neighbor(view, direction);
	if (row && same_column(view, row)) focus_view(view->server, row);
}

void move_tile(struct view *view, int dx, int dy, bool join_single) {
	if (!view || !view_is_tiled(view) || !view_on_workspace(view, view->output) || view->server->grabbed) return;
	int direction = dx ? dx : dy;
	struct view *next = neighbor(view, direction);
	if (!dx) {
		if (next && same_column(view, next)) {
			wl_list_remove(&view->link);
			wl_list_insert(dy > 0 ? &next->link : next->link.prev, &view->link);
			layout_output(view->output);
		}
		return;
	}
	struct view *edge = column_end(view, direction);
	struct view *destination = neighbor(edge, direction);
	if (destination) {
		struct view *far_edge = column_end(destination, direction);
		if (join_single || destination != far_edge) {
			insert_at(view, destination, direction < 0, true);
		} else {
			insert_at(view, destination, direction > 0, false);
		}
	} else if (edge != view) {
		insert_at(view, edge, direction > 0, false);
	} else if (column_end(view, -direction) != view) {
		view->column = 0;
		view->stack_height = 0;
		layout_output(view->output);
		reveal_view(view);
	}
}

bool column_last_row(struct view *view) {
	return column_end(view, 1) == view && column_end(view, -1) != view;
}

bool column_is_centered(struct view *view) {
	if (!view_is_tiled(view) || !view->server->config.center_single) return false;
	struct view *other;
	wl_list_for_each(other, &view->server->views, link) {
		if (view_on_workspace(other, view->output) && view_is_tiled(other) &&
				!same_column(view, other)) return false;
	}
	return view->target.width < column_available_width(view);
}

void resize_view(struct view *view, int width, int height) {
	if (!view || !view->output || view->fullscreened || view->maximized) return;
	if (view->is_floating) {
		const struct wlr_xdg_toplevel_state *state = &view->xdg->current;
		if (width) {
			width = fmax(state->min_width ? state->min_width : 80, width);
			view->floating.width = state->max_width ? fmin(state->max_width, width) : width;
		}
		if (height) {
			height = fmax(state->min_height ? state->min_height : 60, height);
			view->floating.height = state->max_height ? fmin(state->max_height, height) : height;
		}
	} else {
		struct view *first = column_end(view, -1), *last = column_end(view, 1);
		if (width) {
			for (struct view *row = first;; row = neighbor(row, 1)) {
				row->column_width = fmin(16000, fmax(80, width));
				row->width_preset = 0;
				if (row == last) break;
			}
		}
		if (height && first != last) {
			struct view *adjacent = neighbor(view, view == last ? -1 : 1);
			int pair = view->target.height + adjacent->target.height;
			int min_height = fmax(50, view->xdg->current.min_height);
			int other_min = fmax(50, adjacent->xdg->current.min_height);
			if (pair >= min_height + other_min) {
				for (struct view *row = first;; row = neighbor(row, 1)) {
					row->stack_height = row->target.height;
					if (row == last) break;
				}
				view->stack_height = fmin(pair - other_min, fmax(min_height, height));
				adjacent->stack_height = pair - view->stack_height;
			}
		}
	}
	struct server *server = view->server;
	server->animate_resize = !server->grabbed;
	layout_output(view->output);
	server->animate_resize = false;
}

void cycle_column_width(struct view *view) {
	if (!view || !view_is_tiled(view) || !view_on_workspace(view, view->output) ||
			view->server->grabbed) return;
	const double ratios[] = {.5, .75, 1};
	int preset = view->width_preset % 3 + 1;
	int width = lround(column_available_width(view) * ratios[preset - 1]);
	resize_view(view, width, 0);
	struct view *last = column_end(view, 1);
	for (struct view *row = column_end(view, -1);; row = neighbor(row, 1)) {
		row->width_preset = preset;
		if (row == last) break;
	}
	reveal_view(view);
}

void clear_tile_drop(struct server *server) {
	if (server->drop_indicator) {
		wlr_scene_node_set_enabled(&server->drop_indicator->node, false);
	}
}

void update_tile_drop(struct view *view, bool commit) {
	struct server *server = view->server;
	if (pointer_output(server) != view->output) {
		clear_tile_drop(server);
		return;
	}
	double x = server->cursor->x, y = server->cursor->y;
	struct view *candidate, *target = NULL;
	double best = HUGE_VAL;
	wl_list_for_each(candidate, &server->views, link) {
		if (candidate == view || !view_on_workspace(candidate, view->output) ||
				!view_is_tiled(candidate) || !candidate->tree->node.enabled) continue;
		double left = candidate->tree->node.x, top = candidate->tree->node.y;
		double width = candidate->target.width, height = candidate->target.height;
		double distance = hypot(fmax(0, fmax(left - x, x - left - width)),
			fmax(0, fmax(top - y, y - top - height)));
		if (distance < best) {
			best = distance;
			target = candidate;
		}
	}
	if (!target) {
		clear_tile_drop(server);
		return;
	}
	int left = target->tree->node.x, top = target->tree->node.y;
	int width = target->target.width, height = target->target.height;
	int edge = fmin(48, width / 4);
	bool join = x >= left + edge && x < left + width - edge;
	bool after = join ? y >= top + height / 2 : x >= left + width / 2;
	if (!join) target = column_end(target, after ? 1 : -1);
	/* Dropping beside the source's own stack can leave it in place as a
	 * singleton if it already occupies the boundary row. */
	if (target == view) {
		target = neighbor(view, after ? -1 : 1);
		if (!target) {
			clear_tile_drop(server);
			return;
		}
	}
	if (commit) {
		clear_tile_drop(server);
		insert_at(view, target, after, join);
		return;
	}
	struct wlr_box area;
	wlr_output_layout_get_box(server->layout, view->output->wlr, &area);
	int border = decoration_border(&server->config);
	struct wlr_box marker = join ?
		(struct wlr_box){left, top + (after ? height + border : -border - titlebar_height(target)) - 2, width, 5} :
		(struct wlr_box){left + (after ? width + border : -border) - 2,
			area.y + server->config.outer_gap, 5, (int)fmax(1, area.height - 2 * server->config.outer_gap)};
	struct wlr_box visible;
	if (!wlr_box_intersection(&visible, &marker, &area)) {
		clear_tile_drop(server);
		return;
	}
	struct wlr_scene_rect *indicator = server->drop_indicator;
	wlr_scene_node_set_position(&indicator->node, visible.x, visible.y);
	wlr_scene_rect_set_size(indicator, visible.width, visible.height);
	wlr_scene_node_set_enabled(&indicator->node, true);
}
