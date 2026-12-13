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

static void configure(struct view *view, int width, int height) {
	if (view->requested_width == width && view->requested_height == height) {
		return;
	}
	view->requested_width = width;
	view->requested_height = height;
	wlr_xdg_toplevel_set_size(view->xdg, width, height);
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
	titlebar_invalidate(view);
	if (view_on_workspace(view, view->output) && view->tree->node.enabled) {
		struct wlr_box bounds = output_work_area(view->output);
		titlebar_update(view, &bounds);
	}
}

/* Scene order is shared by both renderers and pointer hit testing. */
static int stack_priority(const struct view *view) {
	return view->fullscreened ? 3 : view->maximized ? 2 : view->is_floating ? 1 : 0;
}

static void stack_view(struct view *view) {
	struct wlr_scene_node *node = &view->tree->node, *sibling;
	int priority = stack_priority(view);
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
	wlr_scene_buffer_set_opacity(buffer, view->fullscreened ? 1 : view->alpha * view_opacity(view));
}

void refresh_view_opacity(struct view *view) {
	wlr_scene_node_for_each_buffer(&view->content->node, opacity, view);
}

static void resolve_window_rule(struct view *view) {
	struct window_rule result = {0};
	const char *app_id = view->xdg->app_id ? view->xdg->app_id : "";
	const char *title = view->xdg->title ? view->xdg->title : "";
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
		if (rule->width) result.width = rule->width;
		if (rule->height) result.height = rule->height;
		if (rule->has_opacity) {
			result.has_opacity = true;
			result.opacity = rule->opacity;
		}
	}
	view->rule = result;
}

static void place(struct view *view);

void refresh_view_config(struct view *view) {
	resolve_window_rule(view);
	border_color(view);
	if (view->mapped) {
		refresh_view_opacity(view);
		place(view);
	}
}

static void update_window_metadata(struct view *view) {
	ipc_changed(view->server);
	if (view->mapped && view->output) {
		resolve_window_rule(view);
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
	struct wlr_box bounds = view->fullscreened ? output_box(view->output) : output_work_area(view->output);
	bool scrolls = !view->is_floating && !view->fullscreened && !view->maximized;
	int x = lround(view->x - (scrolls ? view->output->scroll : 0));
	int y = lround(view->y);
	wlr_scene_node_set_position(&view->tree->node, x, y);
	struct wlr_box geo = view->xdg->base->geometry;
	int w = geo.width, h = geo.height;
	int border = decoration_border(&view->server->config);
	struct wlr_box frame = {x - border, y - border, w + 2 * border, h + 2 * border}, visible;
	struct wlr_box extent = frame;
	int title = titlebar_height(view);
	extent.y -= title;
	extent.height += title;
	bool intersects = wlr_box_intersection(&visible, &extent, &bounds);
	wlr_scene_node_set_enabled(&view->tree->node, intersects);
	if (!intersects) {
		return;
	}
	bool show_border = !view->fullscreened && border > 0 &&
		wlr_box_intersection(&visible, &frame, &bounds);
	if (show_border) {
		wlr_scene_node_set_position(&view->border->node, visible.x - x, visible.y - y);
		wlr_scene_rect_set_size(view->border, visible.width, visible.height);
	}
	wlr_scene_node_set_enabled(&view->border->node, show_border);
	titlebar_update(view, &bounds);

	/* Scene clipping is expressed in root surface coordinates. */
	struct wlr_box clip = {bounds.x - x + geo.x, bounds.y - y + geo.y,
		bounds.width, bounds.height};
	wlr_scene_subsurface_tree_set_clip(&view->content->node, &clip);
	wlr_scene_node_for_each_buffer(&view->content->node, opacity, view);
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
	struct wlr_box box = output_work_area(view->output);
	if (wlr_box_empty(&box)) return;
	effects_damage_view(view);
	view->x = clamp(lround(x), box.x - view->target.width + 1, box.x + box.width - 1) +
		view->output->scroll;
	view->y = clamp(lround(y), box.y - view->target.height + 1, box.y + box.height - 1);
	stack_view(view);
	place(view);
	effects_damage_view(view);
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
	bool fullscreen = false;
	struct view *previous = NULL, *candidate;
	wl_list_for_each(candidate, &server->views, link) {
		if (!view_on_workspace(candidate, output)) continue;
		fullscreen |= candidate->fullscreened;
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
		if (wlr_box_empty(&view->floating)) {
			int width = view->rule.width ? view->rule.width : fmax(1, box.width * .61);
			int height = view->rule.height ? view->rule.height : fmax(1, box.height * .72);
			int offset = 28 * (floating_count % 5);
			view->floating = (struct wlr_box){box.x + (box.width - width) / 2 + offset,
				box.y + (box.height - height) / 2 + offset, width, height};
		}
		struct wlr_box target;
		int title = titlebar_height(view);
		if (view->fullscreened) {
			target = full;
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
					column_width = fmax(column_width, candidate->xdg->current.min_width);
					occupied_width = fmax(occupied_width, candidate->geometry.width);
					remaining_rows++;
					minimum_height += (int)fmax(1, candidate->xdg->current.min_height) + titlebar_height(candidate);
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
			int minimum = (int)fmax(1, view->xdg->current.min_height) + title;
			minimum_height -= minimum;
			int height = clamp((int)((double)remaining_height * weight / remaining_weight),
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
		resize_changed |= size_changed && server->animate_resize;
		if (server->animate_resize && view->requested_width > 0 && size_changed &&
				!view->animating_size) {
			view->animated_width = view->geometry.width > 0 ? view->geometry.width : view->requested_width;
			view->animated_height = view->geometry.height > 0 ? view->geometry.height : view->requested_height;
			view->animating_size = true;
		}
		view->target = target;
		if (direct_resize || view->fullscreened || view->maximized) {
			view->animating_size = false;
		}
		if (!view->animating_size) {
			configure(view, target.width, target.height);
		}
		uint32_t edges = !view->is_floating && !view->fullscreened ?
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT : 0;
		if (view->xdg->scheduled.tiled != edges) {
			wlr_xdg_toplevel_set_tiled(view->xdg, edges);
		}
		if (!view->positioned || direct_resize || (server->grabbed == view && view->is_floating) || view->fullscreened) {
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
	ipc_changed(server);
	sync_keyboard_focus(server);
	if (!view) return;
	if (needs_raise(view)) {
		effects_damage_view(view);
		stack_view(view);
	} else {
		effects_damage_outline(view);
	}
	wlr_xdg_toplevel_set_activated(view->xdg, true);
	border_color(view);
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
			wlr_xdg_toplevel_set_resizing(view->xdg, false);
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
	double factor = 1 - exp(-16 * dt);
	double layout_factor = factor;
	if (output->resize_started) {
		/* Synchronize client resize, surrounding tiles, and scroll. */
		double progress = fmin(1, fmax(0, (now - output->resize_started) / .13));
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
	bool moving = output->scroll != output->scroll_goal;
	struct view *view;
	wl_list_for_each(view, &output->server->views, link) {
		if (!view_on_workspace(view, output)) {
			continue;
		}
		if (output->server->grabbed == view && !output->server->grab_edges && view_is_tiled(view)) {
			continue;
		}
		if (view->animating_size) {
			view->animated_width = approach(view->animated_width, view->target.width, layout_factor);
			view->animated_height = approach(view->animated_height, view->target.height, layout_factor);
			configure(view, lround(view->animated_width), lround(view->animated_height));
			view->animating_size = view->animated_width != view->target.width ||
				view->animated_height != view->target.height;
			moving |= view->animating_size;
		}
		double x = approach(view->x, view->target.x, layout_factor);
		double y = approach(view->y, view->target.y, layout_factor);
		double alpha = view->alpha + (1 - view->alpha) * factor;
		if (alpha > .994) {
			alpha = 1;
		}
		double focus_target = view == output->server->focused ? 1 : 0;
		double focus = focus_target;
		if (output->server->effects && !output->gpu.failed &&
				output->server->repaint_mode != SCENE_REFERENCE && view->tree->node.enabled &&
				!view->fullscreened && !titlebar_height(view)) {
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

static struct output *rule_output(struct view *view) {
	if (!*view->rule.output) return NULL;
	struct output *output;
	wl_list_for_each(output, &view->server->outputs, link) {
		if (!strcmp(output->wlr->name, view->rule.output)) return output;
	}
	return NULL;
}

static void opening_rules(struct view *view) {
	resolve_window_rule(view);
	struct output *output = rule_output(view);
	if (output) view->output = output;
	if (view->rule.floating) view->is_floating = view->rule.floating > 0;
	if (view->rule.width && !view->is_floating) view->column_width = view->rule.width;
	if (view->rule.fullscreen && view->fullscreened != (view->rule.fullscreen > 0)) {
		view->fullscreened = view->rule.fullscreen > 0;
		wlr_xdg_toplevel_set_fullscreen(view->xdg, view->fullscreened);
	}
	if (view->rule.maximized && view->maximized != (view->rule.maximized > 0)) {
		view->maximized = view->rule.maximized > 0;
		wlr_xdg_toplevel_set_maximized(view->xdg, view->maximized);
	}
	stack_view(view);
}

static void map(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, map);
	opening_rules(view);
	view->mapped = true;
	ipc_changed(view->server);
	view->focus_highlight = 0;
	view->geometry = view->xdg->base->geometry;
	view->positioned = false;
	if (!view->output) {
		view->output = spawn_output(view->server);
	}
	view->alpha = view->server->effects && !view->fullscreened ? .12 : 1;
	if (view->output) {
		view->workspace = view->output->workspace;
		struct wlr_xdg_toplevel *parent = view->xdg->parent;
		if (parent && !rule_output(view)) {
			struct view *owner;
			wl_list_for_each(owner, &view->server->views, link) {
				if (owner->xdg == parent && owner->mapped && owner->output) {
					view->output = owner->output;
					view->workspace = owner->workspace;
					break;
				}
			}
		}
		workspace_prune(view->output);
		if (view_on_workspace(view, view->output)) {
			layout_output(view->output);
			if (view->rule.focus >= 0) focus_view(view->server, view);
		}
	}
}

static void unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, unmap);
	struct server *server = view->server;
	effects_damage_view(view);
	view->mapped = false;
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
	if (view->xdg->base->initial_commit) {
		view->output = spawn_output(view->server);
		view->fullscreened = view->xdg->requested.fullscreen;
		stack_view(view);
		view->maximized = view->xdg->requested.maximized;
		wlr_xdg_toplevel_set_fullscreen(view->xdg, view->fullscreened);
		wlr_xdg_toplevel_set_maximized(view->xdg, view->maximized);
		opening_rules(view);
		wlr_xdg_surface_schedule_configure(view->xdg->base);
	}
	if (view->mapped && view->output) {
		struct wlr_box geometry = view->xdg->base->geometry;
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
		}
	}
}

static void destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, destroy);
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

static void request_resize(struct wl_listener *listener, void *data) {
	struct view *view = wl_container_of(listener, view, resize);
	struct wlr_xdg_toplevel_resize_event *event = data;
	if (event->seat->seat == view->server->seat &&
			wlr_seat_validate_pointer_grab_serial(view->server->seat,
				view->xdg->base->surface, event->serial)) {
		start_grab(view, event->edges, 0);
	}
}

void set_maximized(struct view *view, bool maximized) {
	if (!view->xdg->base->initialized) return;
	effects_damage_view(view);
	view->maximized = maximized;
	stack_view(view);
	titlebar_invalidate(view);
	wlr_xdg_toplevel_set_maximized(view->xdg, maximized);
	if (view->output && view->mapped) {
		view->positioned = false;
		layout_output(view->output);
		if (view == view->server->focused) reveal_view(view);
	}
}

static void request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct view *view = wl_container_of(listener, view, maximize);
	set_maximized(view, view->xdg->requested.maximized);
}

void set_fullscreen(struct view *view, bool fullscreen) {
	if (!view->xdg->base->initialized) {
		return;
	}
	effects_damage_view(view);
	view->animating_size = false;
	view->fullscreened = fullscreen;
	stack_view(view);
	wlr_xdg_toplevel_set_fullscreen(view->xdg, view->fullscreened);
	if (view->output && view->mapped) {
		view->positioned = false;
		layout_output(view->output);
		focus_view(view->server, view);
		reveal_view(view);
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
	view->id = ++server->next_object_id;
	view->xdg = xdg;
	view->requested_width = view->requested_height = -1;
	view->tree = wlr_scene_tree_create(server->windows);
	view->tree->node.data = view;
	view->is_floating = server->spawn_floating;
	stack_view(view);
	float color[4];
	outline_color(&server->config, 0, color);
	color[3] = 1;
	view->border = wlr_scene_rect_create(view->tree, 1, 1, color);
	view->titlebar = wlr_scene_buffer_create(view->tree, NULL);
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
	LISTEN(&xdg->events.set_title, view->title, title_changed);
	LISTEN(&xdg->events.request_move, view->move, request_move);
	LISTEN(&xdg->events.request_resize, view->resize, request_resize);
	LISTEN(&xdg->events.request_maximize, view->maximize, request_maximize);
	LISTEN(&xdg->events.request_fullscreen, view->fullscreen, request_fullscreen);
}

struct popup {
	struct wlr_xdg_popup *xdg;
	struct view *view;
	struct layer_surface *layer;
	struct wl_listener commit, destroy;
};

static void popup_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, commit);
	if (!popup->xdg->base->initial_commit) return;
	struct output *output = popup->view ? popup->view->output : popup->layer->output;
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
	xdg->base->data = wlr_scene_xdg_surface_create(parent, xdg->base);
	if (!xdg->base->data) {
		free(popup);
		wl_resource_post_no_memory(xdg->resource);
		return;
	}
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
	struct wlr_xdg_shell *shell = wlr_xdg_shell_create(server->display, 6);
	LISTEN(&shell->events.new_toplevel, server->new_toplevel, new_toplevel);
	LISTEN(&shell->events.new_popup, server->new_popup, new_popup);
}
