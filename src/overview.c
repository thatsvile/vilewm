#include "vile.h"
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <unistd.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>

struct row {
	uint64_t workspace;
	int first, count, start, end, number, y, height;
};

struct card {
	uint64_t id;
	int row;
	struct wlr_box extents;
	double scale;
	struct wlr_box box;
	struct wlr_scene_rect *outline;
};

struct overview {
	struct output *output;
	struct wlr_scene_tree *tree;
	struct wl_event_source *refresh;
	struct row *rows;
	struct card *cards;
	int count, nrows, selected, first_row, visible_rows;
	struct wlr_box track;
	float panel[4], active[4], inactive[4];
	double scroll, drag_offset;
	bool dragging;
	uint64_t reveal_terminal;
};

bool overview_active(struct output *output) {
	return output && output->server->overview && output->server->overview->output == output;
}

/* Let wlroots manage client synchronization and releases. Each preview has
 * independent scene nodes, so it never resizes the real application. */
struct preview {
	struct wlr_scene_buffer *buffer;
	struct wl_listener commit, destroy;
	int width, height;
};

static void preview_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct preview *part = wl_container_of(listener, part, commit);
	wlr_scene_buffer_set_dest_size(part->buffer, part->width, part->height);
}

static void preview_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct preview *part = wl_container_of(listener, part, destroy);
	wl_list_remove(&part->commit.link);
	wl_list_remove(&part->destroy.link);
	free(part);
}

struct thumbnail {
	struct wlr_scene_tree *tree;
	double x, y, scale;
};

static void add_surface(struct wlr_surface *surface, int x, int y, void *data) {
	struct thumbnail *thumb = data;
	int left = lround(thumb->x + x * thumb->scale);
	int top = lround(thumb->y + y * thumb->scale);
	int w = lround(thumb->x + (x + surface->current.width) * thumb->scale) - left;
	int h = lround(thumb->y + (y + surface->current.height) * thumb->scale) - top;
	if (w < 1 || h < 1) return;
	struct preview *part = calloc(1, sizeof(*part));
	if (!part) return;
	struct wlr_scene_surface *scene = wlr_scene_surface_create(thumb->tree, surface);
	if (!scene) {
		free(part);
		return;
	}
	part->buffer = scene->buffer;
	part->width = w;
	part->height = h;
	wlr_scene_node_set_position(&part->buffer->node, left, top);
	/* The scene surface restores its natural size on each client commit. */
	LISTEN(&surface->events.commit, part->commit, preview_commit);
	LISTEN(&part->buffer->node.events.destroy, part->destroy, preview_destroy);
	preview_commit(&part->commit, NULL);
}

static struct view *find_view(struct overview *o, uint64_t id) {
	struct view *view;
	wl_list_for_each(view, &o->output->server->views, link) {
		if (view->id == id && view->mapped && view->output == o->output && view->workspace)
			return view;
	}
	return NULL;
}

/* Keep IDs across asynchronous launches. The picker, workspace, or anchor
 * can disappear before a terminal maps. */
struct terminal_launch {
	struct wl_list link;
	struct wl_event_source *timeout;
	pid_t session;
	uint64_t workspace, anchor;
};

static int expire_launch(void *data) {
	struct terminal_launch *launch = data;
	wl_list_remove(&launch->link);
	wl_event_source_remove(launch->timeout);
	free(launch);
	return 0;
}

void finish_terminal_launches(struct server *server) {
	struct terminal_launch *launch, *next;
	wl_list_for_each_safe(launch, next, &server->terminal_launches, link)
		expire_launch(launch);
}

void overview_spawn_terminal(struct server *server) {
	struct overview *o = server->overview;
	pid_t session = spawn(server->terminal);
	if (session < 0) return;
	struct terminal_launch *launch = calloc(1, sizeof(*launch));
	if (!launch) return;
	launch->session = session;
	launch->workspace = o->output->workspace->id;
	if (o->count) {
		struct card *card = &o->cards[o->selected];
		launch->workspace = o->rows[card->row].workspace;
		launch->anchor = card->id;
	}
	launch->timeout = wl_event_loop_add_timer(wl_display_get_event_loop(server->display),
		expire_launch, launch);
	if (!launch->timeout) {
		free(launch);
		return;
	}
	wl_list_insert(&server->terminal_launches, &launch->link);
	if (wl_event_source_timer_update(launch->timeout, 15000) < 0) expire_launch(launch);
}

static void insert_terminal(struct view *view, struct terminal_launch *launch) {
	struct server *server = view->server;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		struct workspace *ws;
		wl_list_for_each(ws, &output->workspaces, link) {
			if (ws->id != launch->workspace) continue;
			view->output = output;
			view->workspace = ws;
			struct view *anchor, *after = NULL;
			wl_list_for_each(anchor, &server->views, link) {
				if (anchor->workspace != ws || !anchor->mapped || anchor == view) continue;
				if (anchor->id == launch->anchor) after = anchor;
				/* A stacked column must stay contiguous. */
				else if (after && same_column(after, anchor)) after = anchor;
			}
			if (after) {
				wl_list_remove(&view->link);
				wl_list_insert(&after->link, &view->link);
			}
			struct overview *o = server->overview;
			if (o && o->output == output && (!o->count || o->cards[o->selected].id == launch->anchor))
				o->reveal_terminal = view->id;
			return;
		}
	}
}

void place_overview_terminal(struct view *view) {
	struct server *server = view->server;
	if (wl_list_empty(&server->terminal_launches)) return;
	pid_t pid = view->x11 ? view->x11->pid : 0;
	if (!view->x11)
		wl_client_get_credentials(wl_resource_get_client(view_surface(view)->resource), &pid, NULL, NULL);
	if (pid <= 0) return;
	pid_t session = getsid(pid);
	struct terminal_launch *launch;
	wl_list_for_each(launch, &server->terminal_launches, link) {
		if (launch->session != session) continue;
		insert_terminal(view, launch);
		expire_launch(launch);
		return;
	}
}

static struct wlr_scene_rect *rect(struct wlr_scene_tree *tree, int x, int y, int w, int h,
		const float color[4]) {
	struct wlr_scene_rect *r = wlr_scene_rect_create(tree, w, h, color);
	if (r) wlr_scene_node_set_position(&r->node, x, y);
	return r;
}

static void tint_rect(struct wlr_scene_rect *r, const float color[4], float alpha) {
	float tint[4];
	for (int i = 0; i < 4; i++) tint[i] = color[i] * alpha;
	wlr_scene_rect_set_color(r, tint);
}

static void fade_tree(struct wlr_scene_tree *tree, float from, float to) {
	struct wlr_scene_node *node;
	wl_list_for_each(node, &tree->children, link) {
		if (node->type == WLR_SCENE_NODE_RECT) {
			struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
			tint_rect(r, r->color, to / from);
		} else if (node->type == WLR_SCENE_NODE_BUFFER) {
			wlr_scene_buffer_set_opacity(wlr_scene_buffer_from_node(node), to);
		}
	}
}

static void highlight(struct overview *o, int index, bool selected) {
	struct wlr_scene_rect *r = o->cards[index].outline;
	if (!r) return;
	tint_rect(r, selected ? o->active : o->inactive, o->output->overview_alpha);
}

enum { GAP = 7, BORDER = 2, CAPTION = 23, HEADER = 33 };

static void draw_card(struct overview *o, int index, int x, int y) {
	struct card *card = &o->cards[index];
	struct view *view = find_view(o, card->id);
	if (!view) return;
	int w = card->box.width, h = card->box.height;
	card->box.x = x;
	card->box.y = y;
	card->outline = rect(o->tree, x, y, w, h, o->inactive);
	rect(o->tree, x+BORDER, y+BORDER, w-2*BORDER, h-2*BORDER, o->panel);
	struct thumbnail thumb = {
		.tree = o->tree, .scale = card->scale,
		.x = x + BORDER - card->extents.x * card->scale,
		.y = y + BORDER - card->extents.y * card->scale,
	};
	wlr_surface_for_each_surface(view_surface(view), add_surface, &thumb);
	const char *title = view_title(view);
	if (!title || !*title) title = view_app_id(view);
	overview_label(o->tree, o->output, title ? title : "Untitled", x+BORDER, y+h-BORDER-CAPTION, w-2*BORDER, CAPTION, OVERVIEW_LABEL);
}

static double thumb_top(struct overview *o) {
	return o->track.y + (double)o->track.height * o->first_row / o->nrows;
}

static void draw_scrollbar(struct overview *o) {
	struct wlr_box t = o->track;
	double slot = (double)t.height / o->nrows;
	int top = lround(thumb_top(o));
	int bottom = lround(thumb_top(o) + slot * o->visible_rows);
	rect(o->tree, t.x, t.y, t.width, t.height, o->panel);
	rect(o->tree, t.x, top, t.width, fmax(1, bottom-top), o->active);
	/* Thin out labels when there are more workspaces than text lines. */
	int stride = ceil(24 / slot);
	for (int i = 0; i < o->nrows; i += stride) {
		char number[16];
		snprintf(number, sizeof(number), "%d", o->rows[i].number);
		int y = t.y + lround((i + .5) * slot) - 11;
		y = fmax(t.y, fmin(y, t.y+t.height-22));
		overview_label(o->tree, o->output, number, t.x, y, t.width, 22,
			i >= o->first_row && i < o->first_row + o->visible_rows ? OVERVIEW_ACTIVE : OVERVIEW_LABEL);
	}
}

static void draw_rows(struct overview *o, struct wlr_box area) {
	struct output *output = o->output;
	if (!o->count) {
		o->track = (struct wlr_box){0};
		o->dragging = false;
		overview_label(o->tree, output, "No open windows", area.x,
			area.y + area.height / 2 - 14, area.width, 28, OVERVIEW_HEADING);
		return;
	}
	o->track = (struct wlr_box){0};
	if (o->nrows > o->visible_rows) {
		int width = area.width >= 160 ? 46 : 30;
		o->track = (struct wlr_box){area.x + area.width - width - GAP,
			area.y + GAP, width, area.height - 2*GAP};
		area.width -= width + GAP;
	} else o->dragging = false;
	int available = area.width - 2*GAP;
	int pitch = fmin(340, (area.height - GAP) / o->visible_rows);
	int max_height = pitch - HEADER - CAPTION - 2*BORDER - 2*GAP;
	int selected_row = o->cards[o->selected].row;
	o->first_row = fmax(0, fmin(o->first_row, o->nrows - o->visible_rows));
	if (selected_row < o->first_row) o->first_row = selected_row;
	if (selected_row >= o->first_row + o->visible_rows)
		o->first_row = selected_row - o->visible_rows + 1;
	for (int i = 0; i < o->count; i++) o->cards[i].outline = NULL;
	int total = 0;
	for (int i = o->first_row; i < o->first_row + o->visible_rows; i++) {
		struct row *row = &o->rows[i];
		row->height = 0;
		for (int j = 0; j < row->count; j++) {
			struct card *card = &o->cards[row->first+j];
			struct view *view = find_view(o, card->id);
			if (view) wlr_surface_get_extents(view_surface(view), &card->extents);
			int w = fmax(1, card->extents.width), h = fmax(1, card->extents.height);
			card->scale = fmin(.28, fmin((double)max_height/h, (double)(available-2*BORDER)/w));
			card->box.width = fmax(1, lround(w * card->scale)) + 2*BORDER;
			card->box.height = fmax(1, lround(h * card->scale)) + 2*BORDER + CAPTION;
			row->height = fmax(row->height, card->box.height);
		}
		total += HEADER + row->height + 2*GAP;
	}
	int y = area.y + (area.height - total) / 2 + GAP;
	for (int i = o->first_row; i < o->first_row + o->visible_rows; i++) {
		struct row *row = &o->rows[i];
		struct card *cards = &o->cards[row->first];
		/* Snap to whole windows so no surface spills onto a neighboring output. */
		int target = i == selected_row ? o->selected - row->first : 0;
		row->start = fmin(row->start, i == selected_row ? target : row->count-1);
		int width = -GAP;
		row->end = row->start;
		while (row->end < row->count) {
			int next = cards[row->end].box.width + GAP;
			if (width + next > available && row->end > target) break;
			width += next;
			row->end++;
			while (width > available) width -= cards[row->start++].box.width + GAP;
		}
		while (row->start && width + cards[row->start-1].box.width + GAP <= available)
			width += cards[--row->start].box.width + GAP;
		row->y = y;
		char label[96];
		if (!row->start && row->end == row->count)
			snprintf(label, sizeof(label), "Workspace %d   ·   %d window%s",
				row->number, row->count, row->count == 1 ? "" : "s");
		else
			snprintf(label, sizeof(label), "Workspace %d   ·   %d–%d of %d windows",
				row->number, row->start+1, row->end, row->count);
		overview_label(o->tree, output, label, area.x+GAP, y, available, 28, OVERVIEW_HEADING);
		int x = area.x + (area.width - width) / 2;
		for (int j = row->start; j < row->end; j++) {
			draw_card(o, row->first+j, x, y+HEADER+(row->height-cards[j].box.height)/2);
			x += cards[j].box.width + GAP;
		}
		y += HEADER + row->height + 2*GAP;
	}
	if (o->track.width) draw_scrollbar(o);
}

/* A preview and the real window both present the same wl_surface during a
 * fade. Removing the preview while the real node stays visible can leave
 * frame callbacks stalled. Re-enter the scene through overview_visibility()
 * after teardown so wlroots refreshes the surviving surface's output. */
static void destroy_previews(struct output *output, struct wlr_scene_tree *tree) {
	struct view *view;
	wl_list_for_each(view, &output->server->views, link) {
		if (view_on_workspace(view, output))
			wlr_scene_node_set_enabled(&view->tree->node, false);
	}
	wlr_scene_node_destroy(&tree->node);
}

static void draw(struct overview *o) {
	struct output *output = o->output;
	struct server *server = output->server;
	struct wlr_box full, area = output_work_area(output);
	wlr_output_layout_get_box(server->layout, output->wlr, &full);
	if (area.width < 96 || area.height < 112) {
		overview_close(server, false);
		return;
	}
	struct wlr_scene_tree *old = o->tree;
	o->tree = wlr_scene_tree_create(&server->scene->tree);
	if (!o->tree) {
		o->tree = old;
		overview_close(server, false);
		return;
	}
	wlr_scene_node_place_below(&o->tree->node, &server->layers[2]->node);
	const struct config *cfg = &server->config;
	background_color(cfg, o->panel);
	for (int i = 0; i < 3; i++) {
		o->active[i] = cfg->active[i];
		o->inactive[i] = cfg->inactive[i];
	}
	o->active[3] = o->inactive[3] = 1;
	const float *color = cfg->inactive;
	float a = server->config.overview_opacity;
	float tint[4] = {a*color[0], a*color[1], a*color[2], a};
	rect(o->tree, full.x, full.y, full.width, full.height, tint);

	o->visible_rows = fmin(o->nrows, fmax(1, area.height / 210));
	draw_rows(o, area);
	fade_tree(o->tree, 1, output->overview_alpha);
	if (o->count) highlight(o, o->selected, true);
	if (old) {
		destroy_previews(output, old);
		if (output->overview_alpha < 1) overview_visibility(output, false);
	}
	wlr_damage_ring_add_whole(&output->scene->damage_ring);
	wlr_output_schedule_frame(output->wlr);
}

struct wlr_scene_tree *overview_tree(struct output *output) {
	return overview_active(output) ? output->server->overview->tree : output->fading_overview;
}

void finish_overview_fade(struct output *output) {
	if (!output->fading_overview) return;
	destroy_previews(output, output->fading_overview);
	output->fading_overview = NULL;
	output->overview_alpha = 0;
	overview_visibility(output, false);
}

bool animate_overview(struct output *output, double now) {
	struct wlr_scene_tree *tree = overview_tree(output);
	bool opening = overview_active(output);
	if (!tree || (opening && output->overview_alpha == 1)) return false;
	double t = animation_progress(&output->server->config, now - output->overview_started, .12);
	double eased = t * t * (3 - 2 * t);
	wlr_damage_ring_add_whole(&output->scene->damage_ring);
	if (!opening && t >= 1) {
		finish_overview_fade(output);
		return false;
	}
	/* Keep premultiplied rectangle colors recoverable until the tree is destroyed. */
	float alpha = fmax(.001, output->overview_from + (opening - output->overview_from) * eased);
	fade_tree(tree, output->overview_alpha, alpha);
	output->overview_alpha = alpha;
	overview_visibility(output, false);
	return t < 1;
}

static void rebuild(void *data) {
	struct overview *o = data;
	o->refresh = NULL;
	struct output *output = o->output;
	struct server *server = output->server;
	uint64_t selected = o->count ? o->cards[o->selected].id :
		output->workspace->focused ? output->workspace->focused->id : 0;
	/* Reveal newly focused windows, but preserve browsing on other refreshes. */
	struct view *focus = server->focused;
	if (focus && focus->output == output && focus->mapped) {
		bool known = false;
		for (int i = 0; i < o->count; i++)
			if (o->cards[i].id == focus->id) known = true;
		if (!known) selected = focus->id;
	}
	if (o->reveal_terminal) {
		selected = o->reveal_terminal;
		o->reveal_terminal = 0;
	}
	int capacity = wl_list_length(&server->views);
	struct card *cards = calloc(capacity, sizeof(*cards));
	struct row *rows = calloc(wl_list_length(&output->workspaces), sizeof(*rows));
	if ((capacity && !cards) || !rows) {
		free(cards);
		free(rows);
		overview_close(server, false);
		return;
	}
	int n = 0, nr = 0, number = 0, choice = -1;
	struct workspace *ws;
	wl_list_for_each(ws, &output->workspaces, link) {
		struct row *row = &rows[nr];
		*row = (struct row){.workspace = ws->id, .first = n, .number = ++number};
		struct view *view;
		wl_list_for_each(view, &server->views, link) {
			if (!view->mapped || view->output != output || view->workspace != ws) continue;
			if (view->id == selected) choice = n;
			cards[n++] = (struct card){.id = view->id, .row = nr};
			row->count++;
		}
		if (!row->count) continue;
		for (int j = 0; j < o->nrows; j++)
			if (o->rows[j].workspace == ws->id) row->start = o->rows[j].start;
		nr++;
	}
	free(o->rows);
	free(o->cards);
	o->cards = cards;
	o->rows = rows;
	o->nrows = nr;
	o->count = n;
	if (choice < 0) choice = n ? fmin(o->selected, n-1) : 0;
	o->selected = choice;
	draw(o);
}

void overview_changed(struct server *server) {
	struct overview *o = server->overview;
	if (o && !o->refresh)
		o->refresh = wl_event_loop_add_idle(wl_display_get_event_loop(server->display), rebuild, o);
}

void overview_open(struct server *server) {
	struct output *output = pointer_output(server);
	if (!output) output = server->focused ? server->focused->output : active_output(server);
	if (!output || server->overview || server->grabbed || server->grab_button ||
			server->seat->drag || server->seat->pointer_state.button_count || server->layer_focus) return;
	struct overview *o = calloc(1, sizeof(*o));
	if (!o) return;
	o->output = output;
	float from = output->overview_alpha;
	finish_overview_fade(output);
	output->overview_from = from;
	output->overview_started = monotime();
	output->overview_alpha = server->config.animations ? fmax(.001, from) : 1;
	server->overview = o;
	server->center_on_focus = false;
	sync_keyboard_focus(server);
	wlr_seat_pointer_notify_clear_focus(server->seat);
	overview_visibility(output, false);
	rebuild(o);
}

void overview_close(struct server *server, bool select) {
	struct overview *o = server->overview;
	if (!o) return;
	struct output *output = o->output;
	struct view *target = select && o->count ? find_view(o, o->cards[o->selected].id) : NULL;
	server->overview = NULL;
	if (o->refresh) wl_event_source_remove(o->refresh);
	if (o->tree && server->config.animations && output->overview_alpha > .001f) {
		output->fading_overview = o->tree;
		output->overview_from = output->overview_alpha;
		output->overview_started = monotime();
	} else {
		if (o->tree) destroy_previews(output, o->tree);
		output->overview_alpha = 0;
	}
	free(o->rows);
	free(o->cards);
	free(o);
	/* Switch while the old workspace is hidden so it cannot fade over the target. */
	if (target && target->workspace != output->workspace)
		workspace_activate(output, target->workspace, NULL);
	if (target) focus_view(server, target);
	overview_visibility(output, target != NULL);
	sync_keyboard_focus(server);
	if (target) {
		server->center_on_focus = true;
		center_focus_cursor(output);
	}
	update_pointer(server, (uint32_t)(monotime() * 1000));
	wlr_damage_ring_add_whole(&output->scene->damage_ring);
	wlr_output_schedule_frame(output->wlr);
}

static void choose(struct overview *o, int index) {
	if (index == o->selected) return;
	highlight(o, o->selected, false);
	o->selected = index;
	if (o->cards[index].outline) highlight(o, index, true);
	else draw(o);
}

static void scroll_rows(struct overview *o, int first) {
	first = fmax(0, fmin(first, o->nrows - o->visible_rows));
	if (first == o->first_row) return;
	o->first_row = first;
	int r = o->cards[o->selected].row;
	if (r < first || r >= first + o->visible_rows) {
		struct row *row = &o->rows[r < first ? first : first + o->visible_rows - 1];
		o->selected = row->first + fmin(row->start, row->count-1);
	}
	draw(o);
}

static bool on_track(struct overview *o) {
	struct wlr_cursor *cursor = o->output->server->cursor;
	return wlr_box_contains_point(&o->track, cursor->x, cursor->y);
}

void overview_close_selected(struct server *server) {
	struct overview *o = server->overview;
	if (!o->count) return;
	struct view *target = find_view(o, o->cards[o->selected].id);
	if (target) view_close(target);
}

void overview_key(struct server *server, xkb_keysym_t sym, bool reverse) {
	struct overview *o = server->overview;
	if (sym == XKB_KEY_Escape) {
		overview_close(server, false);
		return;
	}
	if (!o->count) return;
	int i = o->selected, r = o->cards[i].row;
	struct row *row = &o->rows[r];
	switch (sym) {
	case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space:
		overview_close(server, true);
		break;
	case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab:
		choose(o, (i + (reverse ? o->count - 1 : 1)) % o->count);
		break;
	case XKB_KEY_Left: if (i > row->first) choose(o, i-1); break;
	case XKB_KEY_Right: if (i+1 < row->first + row->count) choose(o, i+1); break;
	case XKB_KEY_Home: choose(o, row->first); break;
	case XKB_KEY_End: choose(o, row->first + row->count - 1); break;
	case XKB_KEY_Page_Up: case XKB_KEY_Page_Down:
		r += sym == XKB_KEY_Page_Up ? -o->visible_rows : o->visible_rows;
		r = fmax(0, fmin(r, o->nrows-1));
		choose(o, o->rows[r].first + fmin(i - row->first, o->rows[r].count - 1));
		break;
	case XKB_KEY_Up: case XKB_KEY_Down:
		if (on_track(o)) {
			scroll_rows(o, o->first_row + (sym == XKB_KEY_Up ? -1 : 1));
			break;
		}
		r += sym == XKB_KEY_Up ? -1 : 1;
		if (r >= 0 && r < o->nrows)
			choose(o, o->rows[r].first + fmin(i - row->first, o->rows[r].count - 1));
		break;
	}
}

static int card_at(struct overview *o) {
	struct wlr_cursor *cursor = o->output->server->cursor;
	for (int i = 0; i < o->count; i++) {
		if (o->cards[i].outline && wlr_box_contains_point(&o->cards[i].box, cursor->x, cursor->y))
			return i;
	}
	return -1;
}

void overview_release(struct server *server) {
	server->overview->dragging = false;
}

void overview_motion(struct server *server) {
	struct overview *o = server->overview;
	if (o->dragging) {
		double top = server->cursor->y - o->drag_offset - o->track.y;
		scroll_rows(o, lround(top * o->nrows / o->track.height));
		return;
	}
	int i = card_at(o);
	if (i >= 0) choose(o, i);
}

void overview_click(struct server *server, bool left) {
	struct overview *o = server->overview;
	if (left && on_track(o)) {
		double height = (double)o->track.height * o->visible_rows / o->nrows;
		o->dragging = true;
		o->drag_offset = server->cursor->y - thumb_top(o);
		if (o->drag_offset < 0 || o->drag_offset >= height) {
			o->drag_offset = height / 2;
			overview_motion(server);
		}
		return;
	}
	int i = card_at(o);
	if (i >= 0) server->overview->selected = i;
	overview_close(server, left && i >= 0);
}

void overview_scroll(struct server *server, double delta, bool discrete) {
	struct overview *o = server->overview;
	if (!o->count || o->dragging || pointer_output(server) != o->output || !delta) return;
	o->scroll += delta;
	if (!discrete && fabs(o->scroll) < 24) return;
	int step = o->scroll > 0 ? 1 : -1;
	o->scroll = 0;
	int r = o->first_row;
	while (r+1 < o->first_row + o->visible_rows && server->cursor->y >= o->rows[r+1].y) r++;
	struct row *row = &o->rows[r];
	if (!on_track(o) && (row->start || row->end < row->count)) {
		int next = step > 0 ? row->end : row->start - 1;
		if (next >= 0 && next < row->count) choose(o, row->first + next);
		return;
	}
	if (o->track.width) scroll_rows(o, o->first_row + step);
	else overview_key(server, step > 0 ? XKB_KEY_Down : XKB_KEY_Up, false);
}
