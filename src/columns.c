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

bool has_row_below(struct view *view) {
	struct view *below = neighbor(view, 1);
	return below && same_column(view, below);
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
	/* Fullscreen windows remain keyboard destinations, but never tile drop targets. */
	struct wl_list *head = &server->views, *link = &view->link;
	while ((link = direction < 0 ? link->prev : link->next) != head) {
		struct view *other = wl_container_of(link, other, link);
		if (!view_on_workspace(other, view->output)) continue;
		if (other->fullscreened) {
			focus_view(server, other);
			return;
		}
		if (view_is_tiled(other) && !same_column(view, other)) break;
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

uint32_t prepare_column_resize(struct view *view, uint32_t edges) {
	if (!(edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM))) return edges;

	struct view *first = column_end(view, -1), *last = column_end(view, 1);
	if (first != last) {
		if (view == first && (edges & WLR_EDGE_TOP))
			edges = (edges & ~WLR_EDGE_TOP) | WLR_EDGE_BOTTOM;
		else if (view == last && (edges & WLR_EDGE_BOTTOM))
			edges = (edges & ~WLR_EDGE_BOTTOM) | WLR_EDGE_TOP;
	}
	struct view *row;
	wl_list_for_each(row, &view->server->views, link) {
		if (view_on_workspace(row, view->output) && view_is_tiled(row) && same_column(view, row))
			row->grab_stack_height = row->target.height;
		else
			row->grab_stack_height = 0;
	}
	return edges;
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

static void resize_stack(struct view *view, struct view *first, struct view *last, int height) {
	struct server *server = view->server;
	bool dragging = server->grabbed == view && (server->grab_edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM));
	bool resize_top = dragging ? (server->grab_edges & WLR_EDGE_TOP) != 0 : view == last;
	int direction = resize_top ? -1 : 1;
	struct view *adjacent = neighbor(view, direction);
	if (!adjacent || !same_column(view, adjacent)) return;

	for (struct view *row = first;; row = neighbor(row, 1)) {
		int start = dragging && row->grab_stack_height ? row->grab_stack_height : row->target.height;
		row->stack_height = start + titlebar_height(row);
		if (row == last) break;
	}
	int start = view->stack_height - titlebar_height(view);
	int minimum = fmin(start, fmax(50, view_size_hints(view).min_height));
	int delta = fmax(minimum, height) - start;
	if (delta < 0) {
		view->stack_height += delta;
		adjacent->stack_height -= delta;
		return;
	}

	/* Move the rows beyond the dragged edge, borrowing from the nearest first. */
	for (struct view *row = adjacent; delta > 0 && row && same_column(view, row);
			row = neighbor(row, direction)) {
		int floor = fmax(50, view_size_hints(row).min_height) + titlebar_height(row);
		int space = fmin(delta, fmax(0, row->stack_height - floor));
		row->stack_height -= space;
		view->stack_height += space;
		delta -= space;
	}
}

void resize_view(struct view *view, int width, int height) {
	if (!view || !view->output || view->fullscreened || view->maximized) return;
	if (view->is_floating) {
		struct view_size_hints hints = view_size_hints(view);
		if (width) {
			width = fmax(hints.min_width ? hints.min_width : 80, width);
			view->floating.width = hints.max_width ? fmin(hints.max_width, width) : width;
		}
		if (height) {
			height = fmax(hints.min_height ? hints.min_height : 60, height);
			view->floating.height = hints.max_height ? fmin(hints.max_height, height) : height;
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
		if (height && first != last)
			resize_stack(view, first, last, height);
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
	server->drop_fade_started = 0;
	if (server->drop_indicator) {
		wlr_scene_node_set_enabled(&server->drop_indicator->node, false);
	}
}

static struct wlr_box tile_frame(const struct view *view) {
	int border = decoration_border(&view->server->config);
	int title = titlebar_height(view);
	return (struct wlr_box){
		view->tree->node.x - border, view->tree->node.y - border - title,
		view->geometry.width + 2 * border, view->geometry.height + 2 * border + title,
	};
}

void update_tile_drop(struct view *view, bool commit) {
	struct server *server = view->server;
	if (pointer_output(server) != view->output) {
		clear_tile_drop(server);
		return;
	}
	double x = server->cursor->x, y = server->cursor->y;
	struct wlr_box area = output_work_area(view->output);
	if (!wlr_box_contains_point(&area, x, y)) {
		clear_tile_drop(server);
		return;
	}
	struct view *candidate, *target = NULL;
	double best = HUGE_VAL;
	wl_list_for_each(candidate, &server->views, link) {
		if (candidate == view || !view_on_workspace(candidate, view->output) ||
				!view_is_tiled(candidate) || !candidate->tree->node.enabled) continue;
		struct wlr_box frame = tile_frame(candidate), visible;
		if (!wlr_box_intersection(&visible, &frame, &area)) continue;
		double distance = hypot(fmax(0, fmax(visible.x - x, x - visible.x - visible.width)),
			fmax(0, fmax(visible.y - y, y - visible.y - visible.height)));
		if (distance < best) {
			best = distance;
			target = candidate;
		}
	}
	if (!target) {
		clear_tile_drop(server);
		return;
	}
	struct wlr_box frame = tile_frame(target);
	int edge = fmin(48, frame.width / 4);
	bool join = x >= frame.x + edge && x < frame.x + frame.width - edge;
	bool after = join ? y >= frame.y + frame.height / 2.0 : x >= frame.x + frame.width / 2.0;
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
	/* Highlight the hovered frame's edge, even when the insertion point
	 * in the column list belongs to a different row. */
	int thickness = fmin(5, join ? frame.height : frame.width);
	struct wlr_box marker = join ?
		(struct wlr_box){frame.x, frame.y + (after ? frame.height - thickness : 0),
			frame.width, thickness} :
		(struct wlr_box){frame.x + (after ? frame.width - thickness : 0), frame.y,
			thickness, frame.height};
	struct wlr_box visible;
	if (!wlr_box_intersection(&visible, &marker, &area)) {
		clear_tile_drop(server);
		return;
	}
	struct wlr_scene_rect *indicator = server->drop_indicator;
	if (!indicator->node.enabled) {
		server->drop_fade_started = monotime();
		animate_drop_indicator(view->output, server->drop_fade_started);
	}
	wlr_scene_node_set_position(&indicator->node, visible.x, visible.y);
	wlr_scene_rect_set_size(indicator, visible.width, visible.height);
	wlr_scene_node_set_enabled(&indicator->node, true);
}

void set_drop_indicator_color(struct server *server, float alpha) {
	const float *rgb = server->config.drop_indicator_color;
	const float color[] = {rgb[0] * alpha, rgb[1] * alpha, rgb[2] * alpha, alpha};
	wlr_scene_rect_set_color(server->drop_indicator, color);
}

bool animate_drop_indicator(struct output *output, double now) {
	struct server *server = output->server;
	if (!server->drop_fade_started || !server->grabbed || server->grabbed->output != output)
		return false;
	double p = animation_progress(&server->config, now - server->drop_fade_started, .12);
	float alpha = .96f * (.35 + .65 * p);
	set_drop_indicator_color(server, alpha);
	if (p == 1) server->drop_fade_started = 0;
	return p < 1;
}
