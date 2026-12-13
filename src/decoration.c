#include "vile.h"

#include <cairo.h>
#include <drm_fourcc.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdlib.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>

struct title_buffer {
	struct wlr_buffer base;
	cairo_surface_t *image;
};

static bool title_buffer_access(struct wlr_buffer *buffer, uint32_t flags,
		void **data, uint32_t *format, size_t *stride) {
	struct title_buffer *title = wl_container_of(buffer, title, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) return false;
	*data = cairo_image_surface_get_data(title->image);
	*format = DRM_FORMAT_ARGB8888;
	*stride = cairo_image_surface_get_stride(title->image);
	return true;
}

static void title_buffer_end_access(struct wlr_buffer *buffer) {
	(void)buffer;
}

static void title_buffer_destroy(struct wlr_buffer *buffer) {
	struct title_buffer *title = wl_container_of(buffer, title, base);
	cairo_surface_destroy(title->image);
	free(title);
}

static const struct wlr_buffer_impl title_buffer_impl = {
	.destroy = title_buffer_destroy,
	.begin_data_ptr_access = title_buffer_access,
	.end_data_ptr_access = title_buffer_end_access,
};

int decoration_border(const struct config *cfg) {
	return cfg->decorations == DECORATION_NONE ? 0 : cfg->border;
}

int titlebar_height(const struct view *view) {
	const struct config *cfg = &view->server->config;
	return cfg->decorations == DECORATION_VILEWM && !view->fullscreened && view->titlebar ?
		cfg->title_height : 0;
}

static int title_button_width(int width, int height) {
	return fmin(height, width / 2);
}

static void draw_title_buttons(cairo_t *cr, int width, int height, bool maximized) {
	int button = title_button_width(width, height);
	double radius = fmin(5, (button - 2) / 2.0);
	if (radius <= 0) return;
	double cx = width - button / 2.0, cy = height / 2.0;
	cairo_set_line_width(cr, 1.25);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, cx - radius, cy - radius);
	cairo_line_to(cr, cx + radius, cy + radius);
	cairo_move_to(cr, cx + radius, cy - radius);
	cairo_line_to(cr, cx - radius, cy + radius);
	cairo_stroke(cr);

	cx -= button;
	double offset = maximized ? radius * .4 : 0;
	if (maximized) {
		cairo_move_to(cr, cx - radius + offset, cy - radius - offset);
		cairo_line_to(cr, cx + radius + offset, cy - radius - offset);
		cairo_line_to(cr, cx + radius + offset, cy + radius - offset);
	}
	cairo_rectangle(cr, cx - radius, cy - radius, 2 * radius, 2 * radius);
	cairo_stroke(cr);
}

enum title_button titlebar_button_at(const struct view *view, double x, double y) {
	const struct wlr_scene_buffer *bar = view->titlebar;
	if (!bar || !bar->node.enabled) return TITLE_BUTTON_NONE;
	int bar_x = view->tree->node.x + bar->node.x;
	int bar_y = view->tree->node.y + bar->node.y;
	if (x < bar_x || x >= bar_x + bar->dst_width || y < bar_y || y >= bar_y + bar->dst_height)
		return TITLE_BUTTON_NONE;
	int right = view->tree->node.x - decoration_border(&view->server->config) + view->title_width;
	int button = title_button_width(view->title_width, view->title_height);
	if (x >= right - button) return TITLE_BUTTON_CLOSE;
	if (x >= right - 2 * button) return TITLE_BUTTON_MAXIMIZE;
	return TITLE_BUTTON_NONE;
}

static struct title_buffer *render_title(struct view *view, int width, int height,
		int pixel_width, int pixel_height) {
	const struct config *cfg = &view->server->config;
	struct title_buffer *buffer = calloc(1, sizeof(*buffer));
	if (!buffer) return NULL;
	buffer->image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pixel_width, pixel_height);
	cairo_t *cr = cairo_create(buffer->image);
	bool focused = view->server->focused == view;
	const float *background = focused ? cfg->active : cfg->inactive;
	const float *text = focused ? cfg->title_focused_text : cfg->title_unfocused_text;
	cairo_scale(cr, (double)pixel_width / width, (double)pixel_height / height);
	cairo_set_source_rgb(cr, background[0], background[1], background[2]);
	cairo_paint(cr);

	cairo_set_source_rgb(cr, text[0], text[1], text[2]);
	draw_title_buttons(cr, width, height, view->maximized);
	int padding = cfg->title_padding + decoration_border(cfg);
	int text_width = width - 2 * padding - 2 * title_button_width(width, height);
	if (text_width > 0) {
		const char *title = view->xdg->title;
		if (!title || !*title) title = view->xdg->app_id;
		if (title && *title) {
			char *valid_title = g_utf8_make_valid(title, -1);
			PangoLayout *layout = pango_cairo_create_layout(cr);
			PangoFontDescription *font = pango_font_description_from_string(cfg->title_font);
			pango_font_description_set_absolute_size(font, cfg->title_font_size * PANGO_SCALE);
			pango_layout_set_font_description(layout, font);
			pango_layout_set_single_paragraph_mode(layout, TRUE);
			pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
			pango_layout_set_width(layout, text_width * PANGO_SCALE);
			pango_layout_set_height(layout, -1);
			pango_layout_set_text(layout, valid_title, -1);
			PangoRectangle logical;
			pango_layout_get_pixel_extents(layout, NULL, &logical);
			cairo_move_to(cr, padding, (height - logical.height) / 2.0 - logical.y);
			pango_cairo_show_layout(cr, layout);
			pango_font_description_free(font);
			g_object_unref(layout);
			g_free(valid_title);
		}
	}
	cairo_status_t status = cairo_status(cr);
	cairo_destroy(cr);
	if (status != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(buffer->image);
		free(buffer);
		return NULL;
	}
	cairo_surface_flush(buffer->image);
	wlr_buffer_init(&buffer->base, &title_buffer_impl, pixel_width, pixel_height);
	return buffer;
}

void titlebar_invalidate(struct view *view) {
	view->title_dirty = true;
}

void titlebar_update(struct view *view, const struct wlr_box *bounds) {
	if (!view->titlebar) return;
	int height = titlebar_height(view);
	if (!height || view->geometry.width <= 0) {
		wlr_scene_node_set_enabled(&view->titlebar->node, false);
		return;
	}
	int border = decoration_border(&view->server->config);
	int x = view->tree->node.x, y = view->tree->node.y;
	struct wlr_box frame = {x - border, y - height - border,
		view->geometry.width + 2 * border, height + border}, visible;
	if (!wlr_box_intersection(&visible, &frame, bounds)) {
		wlr_scene_node_set_enabled(&view->titlebar->node, false);
		return;
	}

	double scale = view->output->wlr->scale;
	int pixel_width = ceil(frame.width * scale), pixel_height = ceil(frame.height * scale);
	if (view->title_dirty || view->title_pixel_width != pixel_width ||
			view->title_pixel_height != pixel_height || view->title_width != frame.width ||
			view->title_height != frame.height) {
		struct title_buffer *buffer = render_title(view, frame.width, frame.height, pixel_width, pixel_height);
		if (!buffer) {
			wlr_scene_node_set_enabled(&view->titlebar->node, false);
			return;
		}
		struct wlr_texture *texture = view->server->effects ?
			wlr_texture_from_buffer(view->server->renderer, &buffer->base) : NULL;
		if (view->title_texture) wlr_texture_destroy(view->title_texture);
		view->title_texture = texture;
		wlr_scene_buffer_set_buffer(view->titlebar, &buffer->base);
		wlr_buffer_drop(&buffer->base);
		view->title_width = frame.width;
		view->title_height = frame.height;
		view->title_pixel_width = pixel_width;
		view->title_pixel_height = pixel_height;
		view->title_dirty = false;
	}
	double sx = (double)pixel_width / frame.width, sy = (double)pixel_height / frame.height;
	struct wlr_fbox source = {(visible.x - frame.x) * sx, (visible.y - frame.y) * sy,
		visible.width * sx, visible.height * sy};
	wlr_scene_buffer_set_source_box(view->titlebar, &source);
	wlr_scene_buffer_set_dest_size(view->titlebar, visible.width, visible.height);
	wlr_scene_node_set_position(&view->titlebar->node, visible.x - x, visible.y - y);
	wlr_scene_node_set_enabled(&view->titlebar->node, true);
}

struct decoration_client {
	struct server *server;
	struct wlr_xdg_toplevel_decoration_v1 *decoration;
	struct wl_list link;
	struct wl_listener request_mode, commit, destroy;
};

static void apply_mode(struct decoration_client *client) {
	enum wlr_xdg_toplevel_decoration_v1_mode mode =
		client->server->config.decorations == DECORATION_APPLICATION ?
		WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE : WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
	struct wlr_xdg_surface *surface = client->decoration->toplevel->base;
	if (surface->initialized && (surface->initial_commit || client->decoration->scheduled_mode != mode))
		wlr_xdg_toplevel_decoration_v1_set_mode(client->decoration, mode);
}

void refresh_decoration_modes(struct server *server) {
	struct decoration_client *client;
	wl_list_for_each(client, &server->decorations, link) apply_mode(client);
}

static void request_mode(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration_client *client = wl_container_of(listener, client, request_mode);
	apply_mode(client);
}

static void decoration_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration_client *client = wl_container_of(listener, client, commit);
	if (client->decoration->toplevel->base->initial_commit) apply_mode(client);
}

static void destroy_decoration(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration_client *client = wl_container_of(listener, client, destroy);
	wl_list_remove(&client->request_mode.link);
	wl_list_remove(&client->commit.link);
	wl_list_remove(&client->destroy.link);
	wl_list_remove(&client->link);
	free(client);
}

static void new_decoration(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_decoration);
	struct wlr_xdg_toplevel_decoration_v1 *decoration = data;
	struct decoration_client *client = calloc(1, sizeof(*client));
	if (!client) {
		wl_resource_post_no_memory(decoration->resource);
		return;
	}
	client->server = server;
	client->decoration = decoration;
	wl_list_insert(&server->decorations, &client->link);
	LISTEN(&decoration->events.request_mode, client->request_mode, request_mode);
	LISTEN(&decoration->toplevel->base->surface->events.commit, client->commit, decoration_commit);
	LISTEN(&decoration->events.destroy, client->destroy, destroy_decoration);
	apply_mode(client);
}

bool setup_decorations(struct server *server) {
	struct wlr_xdg_decoration_manager_v1 *manager = wlr_xdg_decoration_manager_v1_create(server->display);
	if (!manager) return false;
	LISTEN(&manager->events.new_toplevel_decoration, server->new_decoration, new_decoration);
	return true;
}
