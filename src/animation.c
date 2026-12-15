#include "vile.h"

#include <math.h>
#include <stdlib.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>

struct scene_fade {
	struct wl_list link;
	struct wl_listener destroy;
	struct wlr_scene_node *node;
	double started;
	bool outgoing;
	struct retained_outline outline;
};

struct retained_buffer {
	struct wl_listener destroy;
	struct wlr_texture *texture;
	float opacity;
	struct surface_clip clip;
	float motion[2];
	bool clipped;
};

double animation_progress(const struct config *cfg, double elapsed, double duration) {
	return cfg->animations ? fmin(1, fmax(0, elapsed * cfg->animation_speed / duration)) : 1;
}

void fade_view_in(struct view *view) {
	if (view->server->config.animations) view->alpha = fmin(view->alpha, .55);
}

float animated_view_opacity(struct view *view, double now) {
	float target = view_opacity(view);
	if (!view->opacity_started) return target;
	double progress = animation_progress(&view->server->config, now - view->opacity_started, .18);
	if (progress == 1) {
		view->opacity_started = 0;
		return target;
	}
	double eased = progress * progress * (3 - 2 * progress);
	return (1 - eased) * view->opacity_from + eased * target;
}

static void destroy_retained_buffer(struct wl_listener *listener, void *data) {
	(void)data;
	struct retained_buffer *retained = wl_container_of(listener, retained, destroy);
	if (retained->texture) wlr_texture_destroy(retained->texture);
	wl_list_remove(&retained->destroy.link);
	free(retained);
}

static bool ignore_input(struct wlr_scene_buffer *buffer, double *x, double *y) {
	(void)buffer;
	(void)x;
	(void)y;
	return false;
}

static void retain_rect(struct wlr_scene_tree *tree, struct wlr_scene_node *node) {
	struct wlr_scene_rect *source = wlr_scene_rect_from_node(node);
	struct retained_buffer *retained = calloc(1, sizeof(*retained));
	if (!retained) return;
	struct wlr_buffer *pixel = scene_color_buffer(source->color);
	struct wlr_scene_buffer *copy = pixel ? wlr_scene_buffer_create(tree, pixel) : NULL;
	if (pixel) wlr_buffer_drop(pixel);
	if (!copy) {
		free(retained);
		return;
	}
	/* The shader path draws its own retained outline. This buffer is for the scene. */
	retained->opacity = 1;
	copy->node.data = retained;
	copy->point_accepts_input = ignore_input;
	LISTEN(&copy->node.events.destroy, retained->destroy, destroy_retained_buffer);
	wlr_scene_buffer_set_dest_size(copy, source->width, source->height);
	int x, y;
	wlr_scene_node_coords(node, &x, &y);
	wlr_scene_node_set_position(&copy->node, x, y);
}

static void retain_node(struct output *output, struct wlr_scene_tree *tree,
		struct wlr_scene_node *node, struct wlr_scene_node *unmapped,
		struct view *view, const struct view_clips *clips) {
	if (!node->enabled && node != unmapped) return;
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_node *child;
		wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link)
			retain_node(output, tree, child, unmapped, view, clips);
		return;
	}
	if (node->type == WLR_SCENE_NODE_RECT) {
		retain_rect(tree, node);
		return;
	}
	if (node->type != WLR_SCENE_NODE_BUFFER) return;

	struct wlr_scene_buffer *source = wlr_scene_buffer_from_node(node);
	if (!source->buffer) return;
	/* Explicit-sync clients may reuse a buffer once its original release fence signals. */
	struct wlr_scene_surface *surface = wlr_scene_surface_try_from_buffer(source);
	if (surface && wlr_linux_drm_syncobj_v1_get_surface_state(surface->surface)) return;
	struct retained_buffer *retained = calloc(1, sizeof(*retained));
	if (!retained) return;
	struct wlr_scene_buffer *copy = wlr_scene_buffer_create(tree, source->buffer);
	if (!copy) {
		free(retained);
		return;
	}
	if (output->server->effects) {
		struct wlr_client_buffer *client = wlr_client_buffer_get(source->buffer);
		if (!client)
			retained->texture = wlr_texture_from_buffer(output->server->renderer, source->buffer);
	}
	if (clips && source == view->titlebar) {
		retained->clip = clips->title;
		retained->clipped = true;
	} else if (clips && surface && !view->fullscreened &&
			wlr_surface_get_root_surface(surface->surface) == view_surface(view)) {
		retained->clip = clips->body;
		retained->clipped = true;
	}
	if (retained->clipped) {
		retained->motion[0] = clips->motion[0];
		retained->motion[1] = clips->motion[1];
	}
	retained->opacity = source->opacity;
	copy->node.data = retained;
	copy->point_accepts_input = ignore_input;
	LISTEN(&copy->node.events.destroy, retained->destroy, destroy_retained_buffer);
	wlr_scene_buffer_set_source_box(copy, &source->src_box);
	int width = source->dst_width, height = source->dst_height;
	if (surface && (width <= 0 || height <= 0)) {
		width = surface->surface->current.width;
		height = surface->surface->current.height;
	}
	wlr_scene_buffer_set_dest_size(copy, width, height);
	wlr_scene_buffer_set_transform(copy, source->transform);
	wlr_scene_buffer_set_opacity(copy, retained->opacity);
	int x, y;
	wlr_scene_node_coords(node, &x, &y);
	wlr_scene_node_set_position(&copy->node, x, y);
}

static void scene_fade_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct scene_fade *fade = wl_container_of(listener, fade, destroy);
	wl_list_remove(&fade->destroy.link);
	wl_list_remove(&fade->link);
	free(fade);
}

struct fade_opacity {
	float alpha;
	bool outgoing;
};

static void scene_fade_opacity(struct wlr_scene_buffer *buffer, int x, int y, void *data) {
	(void)x;
	(void)y;
	const struct fade_opacity *fade = data;
	const struct retained_buffer *retained = fade->outgoing ? buffer->node.data : NULL;
	wlr_scene_buffer_set_opacity(buffer, fade->alpha * (retained ? retained->opacity : 1));
}

static struct scene_fade *start_scene_fade(struct output *output, struct wlr_scene_node *node, bool outgoing) {
	struct scene_fade *fade = calloc(1, sizeof(*fade));
	if (!fade) return NULL;
	fade->node = node;
	fade->started = monotime();
	fade->outgoing = outgoing;
	wl_list_insert(output->scene_fades.prev, &fade->link);
	LISTEN(&node->events.destroy, fade->destroy, scene_fade_destroy);
	wlr_output_schedule_frame(output->wlr);
	return fade;
}

void fade_scene_in(struct output *output, struct wlr_scene_node *node) {
	if (!output || output->closing) return;
	if (!output->server->config.animations) {
		struct fade_opacity opacity = {.alpha = 1};
		wlr_scene_node_for_each_buffer(node, scene_fade_opacity, &opacity);
		return;
	}
	struct scene_fade *fade;
	wl_list_for_each(fade, &output->scene_fades, link) {
		if (fade->node == node) {
			fade->started = monotime();
			return;
		}
	}
	if (start_scene_fade(output, node, false)) {
		struct fade_opacity opacity = {.alpha = .15};
		wlr_scene_node_for_each_buffer(node, scene_fade_opacity, &opacity);
	}
}

static void fade_out(struct output *output, struct wlr_scene_node *node,
		struct wlr_scene_node *unmapped, struct view *view) {
	if (!output || output->closing || !output->server->config.animations) return;
	struct server *server = output->server;
	struct wlr_scene_tree *parent = server->transitions;
	for (struct wlr_scene_tree *ancestor = node->parent; ancestor; ancestor = ancestor->node.parent) {
		for (int i = 0; i < 4; i++) {
			if (ancestor == server->layers[i]) parent = server->layer_transitions[i];
		}
	}
	if (!parent) return;
	struct wlr_scene_tree *tree = wlr_scene_tree_create(parent);
	if (!tree) return;
	struct view_clips clips;
	bool clip_view = view && server->effects;
	int title = 0;
	if (clip_view) {
		title = titlebar_height(view);
		if (view->titlebar && node == &view->titlebar->node)
			title = view->title_height - decoration_border(&server->config);
		clips = effects_view_clips(output, view, title);
	}
	retain_node(output, tree, node, unmapped, view, clip_view ? &clips : NULL);
	struct retained_outline outline = {0};
	if (clip_view && node == &view->tree->node && !view->fullscreened)
		outline = effects_view_outline(output, view, title, &clips);
	struct scene_fade *fade = NULL;
	if (!wl_list_empty(&tree->children) || outline.width > 0)
		fade = start_scene_fade(output, &tree->node, true);
	if (fade)
		fade->outline = outline;
	else
		wlr_scene_node_destroy(&tree->node);
}

void fade_scene_out(struct output *output, struct wlr_scene_node *node, struct wlr_scene_node *unmapped) {
	fade_out(output, node, unmapped, NULL);
}

void fade_view_out(struct view *view, struct wlr_scene_node *node, struct wlr_scene_node *unmapped) {
	fade_out(view->output, node, unmapped, view);
}

const struct surface_clip *retained_buffer_clip(struct wlr_scene_buffer *buffer, const float **motion) {
	const struct retained_buffer *retained = buffer->node.data;
	*motion = retained->clipped ? retained->motion : NULL;
	return retained->clipped ? &retained->clip : NULL;
}

static double scene_fade_progress(struct output *output, struct scene_fade *fade, double now) {
	return animation_progress(&output->server->config, now - fade->started, .16);
}

static float scene_fade_value(bool outgoing, double progress) {
	double eased = progress * progress * (3 - 2 * progress);
	return outgoing ? 1 - eased : .15 + .85 * eased;
}

float scene_fade_alpha(struct output *output, struct wlr_scene_node *node, double now) {
	struct scene_fade *fade;
	wl_list_for_each(fade, &output->scene_fades, link) {
		if (fade->node == node)
			return scene_fade_value(fade->outgoing, scene_fade_progress(output, fade, now));
	}
	return 1;
}

bool animate_scene_fades(struct output *output, double now) {
	bool moving = false;
	struct scene_fade *fade, *next;
	wl_list_for_each_safe(fade, next, &output->scene_fades, link) {
		double p = scene_fade_progress(output, fade, now);
		if (fade->outline.width > 0) {
			struct wlr_box box = fade->outline.quad;
			box.x += fade->outline.motion[0];
			box.y += fade->outline.motion[1];
			wlr_damage_ring_add_box(&output->scene->damage_ring, &box);
		}
		if (fade->outgoing && p == 1) {
			wlr_scene_node_destroy(fade->node);
			continue;
		}
		struct fade_opacity opacity = {
			.alpha = scene_fade_value(fade->outgoing, p),
			.outgoing = fade->outgoing,
		};
		wlr_scene_node_for_each_buffer(fade->node, scene_fade_opacity, &opacity);
		if (p == 1) scene_fade_destroy(&fade->destroy, NULL);
		else moving = true;
	}
	return moving;
}

void for_each_retained_buffer(struct output *output, struct wlr_scene_tree *parent,
		wlr_scene_buffer_iterator_func_t iterator,
		void (*outline)(const struct retained_outline *, float, void *), void *data) {
	double now = monotime();
	struct scene_fade *fade;
	wl_list_for_each(fade, &output->scene_fades, link) {
		if (!fade->outgoing || fade->node->parent != parent) continue;
		if (outline && fade->outline.width > 0)
			outline(&fade->outline, scene_fade_value(true, scene_fade_progress(output, fade, now)), data);
		wlr_scene_node_for_each_buffer(fade->node, iterator, data);
	}
}

struct wlr_texture *retained_buffer_texture(struct wlr_scene_buffer *buffer) {
	struct retained_buffer *retained = buffer->node.data;
	struct wlr_client_buffer *client = buffer->buffer ? wlr_client_buffer_get(buffer->buffer) : NULL;
	return client ? client->texture : retained->texture;
}

void finish_scene_fades(struct output *output) {
	struct scene_fade *fade, *next;
	wl_list_for_each_safe(fade, next, &output->scene_fades, link) {
		if (fade->outgoing) wlr_scene_node_destroy(fade->node);
		else scene_fade_destroy(&fade->destroy, NULL);
	}
}
