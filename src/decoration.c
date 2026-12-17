#include "vile.h"

#include <cairo.h>
#include <drm_fourcc.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>

struct image_buffer {
	struct wlr_buffer base;
	cairo_surface_t *image;
	struct wlr_texture *texture;
};

static bool image_buffer_access(struct wlr_buffer *buffer, uint32_t flags,
		void **data, uint32_t *format, size_t *stride) {
	struct image_buffer *title = wl_container_of(buffer, title, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) return false;
	*data = cairo_image_surface_get_data(title->image);
	*format = DRM_FORMAT_ARGB8888;
	*stride = cairo_image_surface_get_stride(title->image);
	return true;
}

static void image_buffer_end_access(struct wlr_buffer *buffer) {
	(void)buffer;
}

static void image_buffer_destroy(struct wlr_buffer *buffer) {
	struct image_buffer *title = wl_container_of(buffer, title, base);
	if (title->texture) wlr_texture_destroy(title->texture);
	cairo_surface_destroy(title->image);
	free(title);
}

static const struct wlr_buffer_impl image_buffer_impl = {
	.destroy = image_buffer_destroy,
	.begin_data_ptr_access = image_buffer_access,
	.end_data_ptr_access = image_buffer_end_access,
};

static struct image_buffer *create_image_buffer(int width, int height) {
	struct image_buffer *buffer = calloc(1, sizeof(*buffer));
	if (!buffer) return NULL;
	buffer->image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	if (cairo_surface_status(buffer->image) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(buffer->image);
		free(buffer);
		return NULL;
	}
	wlr_buffer_init(&buffer->base, &image_buffer_impl, width, height);
	return buffer;
}

/* Shadow buffers have no input region, including the strips next to resize handles. */
static bool shadow_input(struct wlr_scene_buffer *buffer, double *x, double *y) {
	(void)buffer;
	(void)x;
	(void)y;
	return false;
}

struct wlr_texture *decoration_texture(struct wlr_buffer *buffer) {
	if (!buffer || buffer->impl != &image_buffer_impl) return NULL;
	struct image_buffer *image = wl_container_of(buffer, image, base);
	return image->texture;
}

static double edge_distance(const struct scene_shadow *shadow, double x, double y) {
	double r = y < shadow->height * .5 ? shadow->top : shadow->bottom;
	double dx = r - fmin(x, shadow->width - x);
	double dy = r - fmin(y, shadow->height - y);
	return (dx > 0 && dy > 0 ? hypot(dx, dy) : fmax(dx, dy)) - r;
}

static struct image_buffer *shadow_tile(struct scene_shadow *shadow, struct server *server,
		int left, int top, int width, int height) {
	const struct shadow_config *style = &shadow->style;
	int pw = width == 1 ? 1 : ceil(width * shadow->scale);
	int ph = height == 1 ? 1 : ceil(height * shadow->scale);
	struct image_buffer *tile = create_image_buffer(pw, ph);
	if (!tile) return NULL;
	uint8_t *data = cairo_image_surface_get_data(tile->image);
	int stride = cairo_image_surface_get_stride(tile->image);
	for (int j = 0; j < ph; j++) {
		uint32_t *row = (uint32_t *)(data + j * stride);
		double y = top + (j + .5) * height / ph;
		for (int i = 0; i < pw; i++) {
			double x = left + (i + .5) * width / pw;
			/* Punch out the caster so transparent content stays untinted. */
			double outside = edge_distance(shadow, x, y);
			double a = fmin(1, .5 + outside * shadow->scale);
			if (a <= 0) continue;
			double d = edge_distance(shadow, x - style->offset_x, y - style->offset_y);
			if (style->softness == 0) {
				a *= fmin(1, .5 - d * shadow->scale);
			} else if (d > 0) {
				double t = d / style->softness;
				a *= exp(-t * t);
			}
			if (a <= 0) continue;
			a *= style->opacity * 255;
			uint32_t pixel = lround(a);
			for (int c = 0; c < 3; c++) pixel = (pixel << 8) | lround(a * style->color[c]);
			row[i] = pixel;
		}
	}
	cairo_surface_mark_dirty(tile->image);
	/* The optional custom renderer samples the same cached pixels. */
	if (server->effects)
		tile->texture = wlr_texture_from_pixels(server->renderer, DRM_FORMAT_ARGB8888, stride, pw, ph, data);
	return tile;
}

void update_shadow(struct scene_shadow *shadow, struct wlr_scene_tree *parent,
		struct output *output, const struct shadow_config *style, struct wlr_box frame,
		int top, int bottom, float alpha, const struct wlr_box *bounds) {
	if (!style || !style->opacity || wlr_box_empty(&frame) ||
			(!style->softness && !style->offset_x && !style->offset_y)) {
		if (shadow->tree) wlr_scene_node_destroy(&shadow->tree->node);
		*shadow = (struct scene_shadow){0};
		return;
	}
	/* The center is empty. Only the four corners and one sample across
	 * each straight edge are needed, even for a full-width bar. */
	int limit = fmin(frame.width, frame.height) / 2;
	top = fmin(top, limit);
	bottom = fmin(bottom, limit);
	int radius = fmax(top, bottom);
	int cx = radius + ceil(fabs(style->offset_x)) + 1;
	int cy = radius + ceil(fabs(style->offset_y)) + 1;
	int w = fmin(frame.width, 2 * cx + 1), h = fmin(frame.height, 2 * cy + 1);
	float scale = output->wlr->scale;
	bool rebuild = !shadow->tree || shadow->width != w || shadow->height != h ||
		shadow->top != top || shadow->bottom != bottom || shadow->scale != scale ||
		memcmp(&shadow->style, style, sizeof(*style));
	if (rebuild) {
		if (shadow->tree) wlr_scene_node_destroy(&shadow->tree->node);
		*shadow = (struct scene_shadow){.tree = wlr_scene_tree_create(parent), .style = *style,
			.width = w, .height = h, .top = top, .bottom = bottom, .scale = scale};
		if (!shadow->tree) return;
		wlr_scene_node_lower_to_bottom(&shadow->tree->node);
	}
	int pad = ceil(2.5 * style->softness) + 1;
	int x[] = {-fmax(0, pad - floor(style->offset_x)), fmin(cx, w / 2),
		w > 2 * cx ? cx + 1 : w / 2, w + fmax(0, pad + ceil(style->offset_x))};
	int y[] = {-fmax(0, pad - floor(style->offset_y)), fmin(cy, h / 2),
		h > 2 * cy ? cy + 1 : h / 2, h + fmax(0, pad + ceil(style->offset_y))};
	int index = 0;
	for (int j = 0; j < 3; j++) {
		for (int i = 0; i < 3; i++) {
			if (i == 1 && j == 1) continue;
			int k = index++, tw = x[i+1] - x[i], th = y[j+1] - y[j];
			if (!tw || !th) continue;
			if (rebuild) {
				struct image_buffer *tile = shadow_tile(shadow, output->server, x[i], y[j], tw, th);
				if (!tile) continue;
				shadow->tiles[k] = wlr_scene_buffer_create(shadow->tree, &tile->base);
				wlr_buffer_drop(&tile->base);
				if (shadow->tiles[k]) shadow->tiles[k]->point_accepts_input = shadow_input;
			}
			struct wlr_scene_buffer *node = shadow->tiles[k];
			if (!node) continue;
			int dx = frame.width - w, dy = frame.height - h;
			struct wlr_box dest = {
				parent->node.x + frame.x + x[i] + (i == 2 ? dx : 0),
				parent->node.y + frame.y + y[j] + (j == 2 ? dy : 0),
				tw + (i == 1 ? dx : 0), th + (j == 1 ? dy : 0)};
			struct wlr_box visible;
			bool show = wlr_box_intersection(&visible, &dest, bounds);
			wlr_scene_node_set_enabled(&node->node, show);
			if (!show) continue;
			double sx = (tw == 1 ? 1 : ceil(tw * scale)) / (double)dest.width;
			double sy = (th == 1 ? 1 : ceil(th * scale)) / (double)dest.height;
			struct wlr_fbox src = {(visible.x - dest.x) * sx, (visible.y - dest.y) * sy,
				visible.width * sx, visible.height * sy};
			wlr_scene_buffer_set_source_box(node, &src);
			wlr_scene_buffer_set_dest_size(node, visible.width, visible.height);
			wlr_scene_node_set_position(&node->node, visible.x - parent->node.x, visible.y - parent->node.y);
			wlr_scene_buffer_set_opacity(node, alpha);
		}
	}
}

struct wlr_buffer *scene_color_buffer(const float color[static 4]) {
	struct image_buffer *buffer = create_image_buffer(1, 1);
	if (!buffer) return NULL;
	/* Scene rectangle colors are premultiplied RGBA. Cairo stores native ARGB. */
	uint32_t pixel = (uint32_t)lroundf(255 * color[3]);
	for (size_t i = 0; i < 3; i++)
		pixel = (pixel << 8) | (uint32_t)lroundf(255 * color[i]);
	*(uint32_t *)cairo_image_surface_get_data(buffer->image) = pixel;
	cairo_surface_mark_dirty(buffer->image);
	return &buffer->base;
}

void update_scene_backdrop(struct output *output, const struct wlr_box *box) {
	struct wlr_scene_buffer *node = output->backdrop;
	if (!node) return;
	if (output->server->config.has_background) {
		wlr_scene_node_set_enabled(&node->node, false);
		return;
	}

	/* The backdrop is smooth and static. Cache a small, opaque image per aspect ratio. */
	const int height = 256;
	int width = lround(fmin(2048, fmax(1, (double)box->width * height / box->height)));
	if (width != output->backdrop_width) {
		struct image_buffer *buffer = create_image_buffer(width, height);
		if (!buffer) {
			wlr_scene_node_set_enabled(&node->node, false);
			return;
		}
		uint8_t *data = cairo_image_surface_get_data(buffer->image);
		int stride = cairo_image_surface_get_stride(buffer->image);
		double aspect = (double)width / height;
		const double base[] = {.028, .043, .068};
		const double top[] = {.071, .112, .165};
		const double glow1[] = {.073, .164, .202};
		const double glow2[] = {.142, .079, .179};
		const double wave1[] = {.05, .105, .12};
		const double wave2[] = {.052, .063, .107};
		for (int y = 0; y < height; y++) {
			uint32_t *row = (uint32_t *)(data + y * stride);
			double v = (y + .5) / height;
			for (int x = 0; x < width; x++) {
				double u = (x + .5) / height;
				double a = exp(-5 * hypot(u - .29, v - .72));
				double b = exp(-4 * hypot(u - (aspect - .24), v - .23));
				double wave = v + .18 * sin(2.8 * u + .5) + .095 * cos(7 * u);
				double c = exp(-19 * fabs(wave - .29));
				double d = exp(-26 * fabs(wave - .45));
				uint32_t pixel = 255;
				for (size_t i = 0; i < 3; i++) {
					double channel = base[i] + (top[i] - base[i]) * v +
						glow1[i] * a + glow2[i] * b + wave1[i] * c + wave2[i] * d;
					pixel = (pixel << 8) | (uint32_t)lround(255 * fmin(1, channel));
				}
				row[x] = pixel;
			}
		}
		cairo_surface_mark_dirty(buffer->image);
		wlr_scene_buffer_set_buffer(node, &buffer->base);
		pixman_region32_t opaque;
		pixman_region32_init_rect(&opaque, 0, 0, width, height);
		wlr_scene_buffer_set_opaque_region(node, &opaque);
		pixman_region32_fini(&opaque);
		wlr_buffer_drop(&buffer->base);
		output->backdrop_width = width;
	}
	wlr_scene_buffer_set_dest_size(node, box->width, box->height);
	wlr_scene_node_set_position(&node->node, box->x, box->y);
	wlr_scene_node_set_enabled(&node->node, true);
}

int decoration_border(const struct config *cfg) {
	return cfg->decorations == DECORATION_NONE ? 0 : cfg->border;
}

static enum decoration_mode view_decoration_mode(const struct view *view) {
	return view->rule.has_decorations ? view->rule.decorations : view->server->config.decorations;
}

int titlebar_height(const struct view *view) {
	enum decoration_mode mode = view_decoration_mode(view);
	bool show = mode == DECORATION_VILEWM || (mode == DECORATION_AUTO && view->negotiated_titlebar);
	return show && !view->fullscreened && view->titlebar ? view->server->config.title_height : 0;
}

static int title_button_width(int width, int height) {
	return fmin(height, width / 2);
}

static int title_corner_padding(const struct config *cfg, int width, int height) {
	if (!cfg->corner_radius) return 0;
	int radius = fmin(cfg->corner_radius + decoration_border(cfg), fmin(height, width / 2));
	/* Short title bars need extra clearance around the button strokes. */
	int padding = fmax((radius + 2) / 3, radius - height / 2 + 4);
	/* Leave room for both controls when the window is squeezed. */
	return fmin(padding, fmax(0, (width - 6) / 2));
}

static void draw_title_buttons(cairo_t *cr, int right, int button, int height, bool maximized) {
	double radius = fmin(5, (button - 2) / 2.0);
	if (radius <= 0) return;
	double cx = right - button / 2.0, cy = height / 2.0;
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

bool titlebar_contains(const struct view *view, double x, double y) {
	const struct wlr_scene_buffer *bar = view->titlebar;
	if (!bar || !bar->node.enabled || !view->tree->node.enabled) return false;
	int bar_x = view->tree->node.x + bar->node.x;
	int bar_y = view->tree->node.y + bar->node.y;
	return x >= bar_x && x < bar_x + bar->dst_width &&
		y >= bar_y && y < bar_y + bar->dst_height;
}

enum title_button titlebar_button_at(const struct view *view, double x, double y) {
	if (!titlebar_contains(view, x, y)) return TITLE_BUTTON_NONE;
	const struct config *cfg = &view->server->config;
	int inset = title_corner_padding(cfg, view->title_width, view->title_height);
	int right = view->tree->node.x - decoration_border(cfg) + view->title_width - inset;
	int button = title_button_width(view->title_width - 2 * inset, view->title_height);
	if (x >= right || button <= 2) return TITLE_BUTTON_NONE;
	if (x >= right - button) return TITLE_BUTTON_CLOSE;
	if (x >= right - 2 * button) return TITLE_BUTTON_MAXIMIZE;
	return TITLE_BUTTON_NONE;
}

static struct image_buffer *render_title(struct view *view, int width, int height,
		int pixel_width, int pixel_height) {
	const struct config *cfg = &view->server->config;
	struct image_buffer *buffer = create_image_buffer(pixel_width, pixel_height);
	if (!buffer) return NULL;
	cairo_t *cr = cairo_create(buffer->image);
	float background[4], text[3];
	outline_color(cfg, view->focus_highlight, background);
	for (int i = 0; i < 3; i++)
		text[i] = cfg->title_unfocused_text[i] +
			(cfg->title_focused_text[i] - cfg->title_unfocused_text[i]) * view->focus_highlight;
	cairo_scale(cr, (double)pixel_width / width, (double)pixel_height / height);
	if (cfg->corner_radius && !view->server->effects) {
		double radius = fmin(cfg->corner_radius + decoration_border(cfg), fmin(height, width / 2.0));
		double pi = acos(-1);
		cairo_new_sub_path(cr);
		cairo_arc(cr, radius, radius, radius, pi, 1.5 * pi);
		cairo_arc(cr, width - radius, radius, radius, 1.5 * pi, 2 * pi);
		cairo_line_to(cr, width, height);
		cairo_line_to(cr, 0, height);
		cairo_close_path(cr);
		cairo_clip(cr);
	}
	cairo_set_source_rgb(cr, background[0], background[1], background[2]);
	cairo_paint(cr);

	cairo_set_source_rgb(cr, text[0], text[1], text[2]);
	int inset = title_corner_padding(cfg, width, height);
	int button = title_button_width(width - 2 * inset, height);
	draw_title_buttons(cr, width - inset, button, height, view->maximized);
	int padding = cfg->title_padding + decoration_border(cfg) + inset;
	int text_width = width - 2 * padding - 2 * button;
	if (text_width > 0) {
		const char *title = view_title(view);
		if (!title || !*title) title = view_app_id(view);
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
		wlr_buffer_drop(&buffer->base);
		return NULL;
	}
	cairo_surface_flush(buffer->image);
	return buffer;
}

void titlebar_invalidate(struct view *view) {
	view->title_dirty = true;
}

void titlebar_update(struct view *view, const struct wlr_box *bounds) {
	if (!view->titlebar) return;
	int height = titlebar_height(view);
	bool show = height > 0;
	if (show != view->title_mode_visible) {
		if (!show && view->titlebar->node.enabled && !view->fullscreened)
			fade_view_out(view, &view->titlebar->node, NULL);
		view->title_fade_started = show && view->alpha >= 1 && view->server->config.animations ?
			monotime() : 0;
		view->title_mode_visible = show;
	}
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
		struct image_buffer *buffer = render_title(view, frame.width, frame.height, pixel_width, pixel_height);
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
	double fade = 1;
	if (view->title_fade_started) {
		fade = animation_progress(&view->server->config, monotime() - view->title_fade_started, .16);
		if (fade == 1) view->title_fade_started = 0;
	}
	wlr_scene_buffer_set_opacity(view->titlebar, view_render_alpha(view) * fade);
	wlr_scene_node_set_enabled(&view->titlebar->node, true);
}

struct decoration_client {
	struct server *server;
	struct wlr_xdg_toplevel_decoration_v1 *decoration;
	struct wl_listener request_mode, destroy;
};

static struct view *decoration_view(const struct decoration_client *client) {
	struct view *view;
	wl_list_for_each(view, &client->server->views, link) {
		if (view->xdg == client->decoration->toplevel) return view;
	}
	return NULL;
}

void refresh_view_decoration(struct view *view) {
	struct wlr_xdg_toplevel_decoration_v1 *decoration = view->decoration;
	if (!decoration || !view->xdg->base->initialized) return;

	enum decoration_mode policy = view_decoration_mode(view);
	bool client_side = policy == DECORATION_APPLICATION ||
		(policy == DECORATION_AUTO &&
		 decoration->requested_mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
	enum wlr_xdg_toplevel_decoration_v1_mode mode = client_side ?
		WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE : WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
	if (view->xdg->base->initial_commit || decoration->scheduled_mode != mode)
		wlr_xdg_toplevel_decoration_v1_set_mode(decoration, mode);
}

void sync_view_decoration(struct view *view) {
	if (view->decoration)
		set_negotiated_titlebar(view,
			view->decoration->current.mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void request_mode(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration_client *client = wl_container_of(listener, client, request_mode);
	struct view *view = decoration_view(client);
	if (view) refresh_view_decoration(view);
}

static void destroy_decoration(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration_client *client = wl_container_of(listener, client, destroy);
	struct view *view = decoration_view(client);
	if (view) {
		view->decoration = NULL;
		set_negotiated_titlebar(view, false);
	}
	wl_list_remove(&client->request_mode.link);
	wl_list_remove(&client->destroy.link);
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
	LISTEN(&decoration->events.request_mode, client->request_mode, request_mode);
	LISTEN(&decoration->events.destroy, client->destroy, destroy_decoration);
	struct view *view = decoration_view(client);
	if (view) {
		view->decoration = decoration;
		refresh_view_decoration(view);
	}
}

bool setup_decorations(struct server *server) {
	struct wlr_xdg_decoration_manager_v1 *manager = wlr_xdg_decoration_manager_v1_create(server->display);
	if (!manager) return false;
	LISTEN(&manager->events.new_toplevel_decoration, server->new_decoration, new_decoration);
	return true;
}

static double luminance(const float rgb[3]) {
	double linear[3];
	for (int i = 0; i < 3; i++)
		linear[i] = rgb[i] <= .04045 ? rgb[i] / 12.92 : pow((rgb[i]+.055)/1.055, 2.4);
	return .2126*linear[0] + .7152*linear[1] + .0722*linear[2];
}

static double text_contrast(double background, const float text[3]) {
	double foreground = luminance(text);
	return (fmax(background, foreground)+.05) / (fmin(background, foreground)+.05);
}

void overview_label(struct wlr_scene_tree *tree, struct output *output, const char *text,
		int x, int y, int width, int height, enum overview_label_style style) {
	if (width <= 16) return;
	const struct config *cfg = &output->server->config;
	bool heading = style == OVERVIEW_HEADING;
	float panel[4];
	background_color(cfg, panel);
	/* Light palettes can use the same color for background and unfocused text. */
	double bg = luminance(style == OVERVIEW_ACTIVE ? cfg->active : panel);
	const float *ink = text_contrast(bg, cfg->title_focused_text) >
		text_contrast(bg, cfg->title_unfocused_text) ? cfg->title_focused_text : cfg->title_unfocused_text;
	float scale = output->wlr->scale;
	struct image_buffer *image = create_image_buffer(ceil(width * scale), ceil(height * scale));
	if (!image) return;
	cairo_t *cr = cairo_create(image->image);
	cairo_scale(cr, scale, scale);
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *font = pango_font_description_from_string(cfg->title_font);
	pango_font_description_set_absolute_size(font, (heading ? 14 : 13) * PANGO_SCALE);
	if (heading) pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
	pango_layout_set_font_description(layout, font);
	pango_layout_set_single_paragraph_mode(layout, true);
	pango_layout_set_text(layout, text, -1);
	if (heading) {
		int natural;
		pango_layout_get_pixel_size(layout, &natural, NULL);
		int panel_width = fmin(width, natural + 32);
		cairo_set_source_rgb(cr, panel[0], panel[1], panel[2]);
		cairo_rectangle(cr, (width - panel_width) / 2, 0, panel_width, height);
		cairo_fill(cr);
	}
	pango_layout_set_width(layout, (width - 16) * PANGO_SCALE);
	pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
	int h;
	pango_layout_get_pixel_size(layout, NULL, &h);
	cairo_move_to(cr, 8, (height - h) * .5);
	cairo_set_source_rgb(cr, ink[0], ink[1], ink[2]);
	pango_cairo_show_layout(cr, layout);
	pango_font_description_free(font);
	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_flush(image->image);
	if (output->server->effects)
		image->texture = wlr_texture_from_pixels(output->server->renderer, DRM_FORMAT_ARGB8888,
			cairo_image_surface_get_stride(image->image), image->base.width, image->base.height,
			cairo_image_surface_get_data(image->image));
	struct wlr_scene_buffer *node = wlr_scene_buffer_create(tree, &image->base);
	wlr_buffer_drop(&image->base);
	if (node) {
		wlr_scene_buffer_set_dest_size(node, width, height);
		wlr_scene_node_set_position(&node->node, x, y);
	}
}
