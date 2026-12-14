#include "vile.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wlr/backend.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

struct program {
	GLuint id;
	GLint frame, rect, mask, radius, color, params, motion;
};

static struct program decoration, image, external;
static bool initialized, init_attempted;

static const char vertex_source[] =
	"attribute vec2 point; attribute vec2 texcoord;\n"
	"uniform vec2 frame; uniform vec4 rect; uniform vec2 motion;\n"
	"varying vec2 uv; varying vec2 pixel;\n"
	"void main() {\n"
	"  pixel = rect.xy + point * rect.zw + motion; uv = texcoord;\n"
	"  gl_Position = vec4(pixel / frame * 2. - 1., 0., 1.);\n"
	"}\n";

#define SHAPE \
	"precision highp float; varying vec2 pixel; uniform vec4 mask; uniform vec2 radius; uniform vec2 motion;\n" \
	"float distanceToEdge(vec2 p) {\n" \
	"  vec2 halfSize = mask.zw * .5; vec2 center = p - mask.xy - motion - halfSize;\n" \
	"  float r = min(center.y < 0. ? radius.x : radius.y, min(halfSize.x, halfSize.y));\n" \
	"  vec2 q = abs(center) - halfSize + r;\n" \
	"  return length(max(q, 0.)) + min(max(q.x, q.y), 0.) - r;\n" \
	"}\n" \
	"float coverage(float d) { return clamp(.5 - d, 0., 1.); }\n"

static const char decoration_source[] = SHAPE
	"uniform vec2 frame; uniform sampler2D tex; uniform vec4 color; uniform vec4 params;\n"
	"vec3 backdrop(vec2 uv) {\n"
	"  vec2 p = vec2(uv.x * frame.x / frame.y, uv.y);\n"
	"  vec3 c = mix(vec3(.028, .043, .068), vec3(.071, .112, .165), uv.y);\n"
	"  c += vec3(.073, .164, .202) * exp(-5. * length(p - vec2(.29, .72)));\n"
	"  c += vec3(.142, .079, .179) * exp(-4. * length(p - vec2(frame.x/frame.y-.24, .23)));\n"
	"  float wave = p.y + .18 * sin(2.8 * p.x + .5) + .095 * cos(7. * p.x);\n"
	"  c += vec3(.05, .105, .12) * exp(-abs(wave-.29)*19.);\n"
	"  c += vec3(.052, .063, .107) * exp(-abs(wave-.45)*26.);\n"
	"  return c;\n"
	"}\n"
	"void main() {\n"
	"  if (params.x < .5) { gl_FragColor = vec4(backdrop(pixel/frame), 1.); return; }\n"
	"  if (params.x < 1.5) {\n"
	"    float d = max(0., distanceToEdge(pixel - vec2(0., 4.*params.w)));\n"
	"    float a = (exp(-d*d/(49.*params.w*params.w)) - .006) * color.a;\n"
	"    gl_FragColor = vec4(0., 0., 0., max(0., a)); return;\n"
	"  }\n"
	"  vec2 uv = pixel/frame;\n"
	"  if (params.x > 6.5) { vec4 sample = texture2D(tex, uv); float a = coverage(distanceToEdge(pixel)) * params.y; gl_FragColor = sample * a; return; }\n"
	"  if (params.x > 5.5) { gl_FragColor = color; return; }\n"
	"  if (params.x > 3.5) {\n"
	"    vec2 d = (params.x < 4.5 ? vec2(params.w, 0.) : vec2(0., params.w)) / frame;\n"
	"    gl_FragColor = texture2D(tex, uv) * .4\n"
	"      + (texture2D(tex, uv+d) + texture2D(tex, uv-d)) * .24\n"
	"      + (texture2D(tex, uv+2.*d) + texture2D(tex, uv-2.*d)) * .06; return;\n"
	"  }\n"
	"  if (params.x > 2.5) { gl_FragColor = texture2D(tex, uv); return; }\n"
	"  float d = distanceToEdge(pixel);\n"
	"  vec3 glass = mix(texture2D(tex, uv).rgb, vec3(.075, .116, .165), .12);\n"
	"  float line = smoothstep(-params.z-1., -params.z+.5, d);\n"
	"  vec3 rgb = mix(glass, color.rgb, line * color.a);\n"
	"  float a = coverage(d) * params.y; gl_FragColor = vec4(rgb*a, a);\n"
	"}\n";

#define IMAGE_SOURCE(sampler) SHAPE \
	"varying vec2 uv; uniform " sampler " tex; uniform vec4 params;\n" \
	"void main() {\n" \
	"  vec4 rgba = texture2D(tex, uv); if (params.z > .5) rgba.a = 1.;\n" \
	"  float a = params.y; if (params.x > .5) a *= coverage(distanceToEdge(pixel));\n" \
	"  gl_FragColor = rgba * a;\n" \
	"}\n"

static const char image_source[] = IMAGE_SOURCE("sampler2D");
static const char external_source[] =
	"#extension GL_OES_EGL_image_external : require\n" IMAGE_SOURCE("samplerExternalOES");

static GLuint compile(GLenum type, const char *source) {
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	GLint ok;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		wlr_log(WLR_ERROR, "Shader compile: %s", log);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

static bool link_program(struct program *program, GLuint vertex, const char *fragment) {
	GLuint shader = compile(GL_FRAGMENT_SHADER, fragment);
	if (!shader) {
		return false;
	}
	GLuint id = glCreateProgram();
	glAttachShader(id, vertex);
	glAttachShader(id, shader);
	glBindAttribLocation(id, 0, "point");
	glBindAttribLocation(id, 1, "texcoord");
	glLinkProgram(id);
	glDeleteShader(shader);
	GLint ok;
	glGetProgramiv(id, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetProgramInfoLog(id, sizeof(log), NULL, log);
		wlr_log(WLR_ERROR, "Shader link: %s", log);
		glDeleteProgram(id);
		return false;
	}
	*program = (struct program){
		.id = id,
		.frame = glGetUniformLocation(id, "frame"),
		.rect = glGetUniformLocation(id, "rect"),
		.mask = glGetUniformLocation(id, "mask"),
		.radius = glGetUniformLocation(id, "radius"),
		.color = glGetUniformLocation(id, "color"),
		.params = glGetUniformLocation(id, "params"),
		.motion = glGetUniformLocation(id, "motion"),
	};
	return true;
}

static bool init_programs(void) {
	if (init_attempted) {
		return initialized;
	}
	init_attempted = true;
	GLuint vertex = compile(GL_VERTEX_SHADER, vertex_source);
	if (!vertex) {
		return false;
	}
	bool ok = link_program(&decoration, vertex, decoration_source) &&
		link_program(&image, vertex, image_source);
	const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
	if (ok && extensions && strstr(extensions, "GL_OES_EGL_image_external")) {
		ok = link_program(&external, vertex, external_source);
	}
	glDeleteShader(vertex);
	initialized = ok;
	return ok;
}

static bool current(struct server *server, EGLDisplay *display) {
	struct wlr_egl *egl = wlr_gles2_renderer_get_egl(server->renderer);
	*display = wlr_egl_get_display(egl);
	return eglMakeCurrent(*display, EGL_NO_SURFACE, EGL_NO_SURFACE, wlr_egl_get_context(egl));
}

static void delete_targets(struct gpu_output *gpu) {
	glDeleteTextures(1, &gpu->scene_texture);
	glDeleteTextures(1, &gpu->sample_texture);
	glDeleteTextures(1, &gpu->blur_texture);
	glDeleteFramebuffers(1, &gpu->blur_fbo);
	gpu->blur_texture = gpu->blur_fbo = 0;
	glDeleteFramebuffers(1, &gpu->fbo);
	glDeleteTextures(1, &gpu->cache_texture);
	glDeleteFramebuffers(1, &gpu->cache_fbo);
	gpu->cache_fbo = gpu->cache_texture = 0;
	gpu->cache_failed = false;
	gpu->scene_texture = gpu->sample_texture = gpu->fbo = 0;
	gpu->width = gpu->height = 0;
}

void effects_finish(struct output *output) {
	struct gpu_output *gpu = &output->gpu;
	if (gpu->fbo) {
		EGLDisplay display;
		if (current(output->server, &display)) {
			delete_targets(gpu);
			eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		}
	}
	wlr_damage_ring_finish(&gpu->history);
	wlr_drm_syncobj_timeline_unref(gpu->render_timeline);
}

void effects_shutdown(struct server *server) {
	if (!server->renderer || !wlr_renderer_is_gles2(server->renderer)) {
		return;
	}
	EGLDisplay display;
	if (current(server, &display)) {
		glDeleteProgram(decoration.id);
		glDeleteProgram(image.id);
		glDeleteProgram(external.id);
		eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	}
}

static GLuint make_texture(int width, int height) {
	GLuint id;
	glGenTextures(1, &id);
	glBindTexture(GL_TEXTURE_2D, id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	return id;
}

static bool ensure_targets(struct gpu_output *gpu, int width, int height) {
	if (width == gpu->width && height == gpu->height) {
		return true;
	}
	delete_targets(gpu);
	gpu->scene_texture = make_texture(width, height);
	gpu->sample_texture = make_texture(width, height);
	glGenFramebuffers(1, &gpu->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, gpu->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gpu->scene_texture, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || glGetError() != GL_NO_ERROR) {
		delete_targets(gpu);
		return false;
	}
	gpu->width = width;
	gpu->height = height;
	return true;
}

static struct wlr_box pixels(struct output *output, int x, int y, int w, int h) {
	float scale = output->wlr->scale;
	int ox = output->scene->x, oy = output->scene->y;
	int left = lround((x - ox) * scale), top = lround((y - oy) * scale);
	return (struct wlr_box){left, top, lround((x - ox + w) * scale) - left,
		lround((y - oy + h) * scale) - top};
}

static struct wlr_box view_box(struct output *output, struct view *view, int title, int border) {
	return pixels(output, view->tree->node.x - border, view->tree->node.y - title - border,
		view->geometry.width + 2 * border, view->geometry.height + title + 2 * border);
}

static struct wlr_box outset(struct wlr_box box, int amount) {
	return (struct wlr_box){box.x - amount, box.y - amount,
		box.width + amount * 2, box.height + amount * 2};
}

static struct wlr_box glass_bounds(struct output *output, struct view *view) {
	float scale = output->wlr->scale;
	/* Outline width, maximum subpixel displacement, and coverage fringe. */
	return outset(view_box(output, view, titlebar_height(view), 0),
		ceil(decoration_border(&view->server->config) * scale) + ceil(.5 * scale) + 2);
}

static int blur_radius(struct output *output) {
	const struct config *cfg = &output->server->config;
	return cfg->passes * (ceil(2 * cfg->offset * output->wlr->scale) + 1);
}

static void damage_view_on_output(struct output *output, struct view *view) {
	if (output->gpu.failed || !output->wlr->enabled) return;
	struct wlr_box box = view_box(output, view, titlebar_height(view), 0);
	struct wlr_box screen = {0, 0, output->wlr->width, output->wlr->height};
	box = outset(box, ceil(fmax(SHADOW, decoration_border(&view->server->config)) * output->wlr->scale) + 2);
	struct wlr_box clipped;
	if (wlr_box_intersection(&clipped, &box, &screen)) {
		wlr_damage_ring_add_box(&output->scene->damage_ring, &clipped);
		wlr_output_schedule_frame(output->wlr);
	}
}

void effects_damage_view(struct view *view) {
	if (!view->server->effects || !view->output || !view->mapped || !view->tree->node.enabled) return;
	if (!view_is_moving(view)) {
		damage_view_on_output(view->output, view);
		return;
	}
	struct output *output;
	wl_list_for_each(output, &view->server->outputs, link)
		damage_view_on_output(output, view);
}

void effects_damage_outline(struct view *view) {
	struct output *output = view->output;
	if (!view->server->effects || !output || output->gpu.failed || !view->mapped ||
			view->fullscreened || !view->tree->node.enabled) {
		return;
	}
	struct wlr_box box = glass_bounds(output, view);
	int fringe = ceil((4 + output->server->config.corner_radius + decoration_border(&output->server->config)) * output->wlr->scale) + 2;
	int top = fmin(fringe + ceil(titlebar_height(view) * output->wlr->scale), box.height);
	int horizontal = fmin(fringe, box.height);
	int vertical = fmin(fringe, box.width);
	struct wlr_box edges[] = {
		{box.x, box.y, box.width, top},
		{box.x, box.y + box.height - horizontal, box.width, horizontal},
		{box.x, box.y, vertical, box.height},
		{box.x + box.width - vertical, box.y, vertical, box.height},
	};
	struct wlr_box screen = {0, 0, output->wlr->width, output->wlr->height};
	struct wlr_box clipped;
	for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
		if (wlr_box_intersection(&clipped, &edges[i], &screen)) {
			wlr_damage_ring_add_box(&output->scene->damage_ring, &clipped);
		}
	}
	wlr_output_schedule_frame(output->wlr);
}

static bool glass_view(struct output *output, struct view *view) {
	return (view->output == output || view_is_moving(view)) && view->mapped && view->tree->node.enabled &&
		!view->fullscreened && !wlr_box_empty(&view->geometry);
}

static struct wlr_box layer_bounds(struct output *output, struct layer_surface *layer) {
	struct wlr_scene_node *node = &layer->scene->tree->node;
	struct wlr_surface *surface = layer->wlr->surface;
	return pixels(output, node->x, node->y, surface->current.width, surface->current.height);
}

static void grow(pixman_region32_t *result, const pixman_region32_t *source, int radius) {
	int count;
	pixman_box32_t *rects = pixman_region32_rectangles(source, &count);
	for (int i = 0; i < count; i++) {
		pixman_box32_t b = rects[i];
		pixman_region32_union_rect(result, result, b.x1 - radius, b.y1 - radius,
			b.x2 - b.x1 + radius * 2, b.y2 - b.y1 + radius * 2);
	}
}

static void blur_damage(pixman_region32_t *region, struct wlr_box box, int radius, bool samples) {
	if (wlr_box_empty(&box)) return;
	pixman_region32_t affected;
	pixman_region32_init(&affected);
	if (samples) {
		pixman_region32_intersect_rect(&affected, region, box.x, box.y, box.width, box.height);
		grow(region, &affected, radius);
	} else {
		grow(&affected, region, radius);
		pixman_region32_intersect_rect(&affected, &affected, box.x, box.y, box.width, box.height);
		pixman_region32_union(region, region, &affected);
	}
	pixman_region32_fini(&affected);
}

static void blur_tree_damage(struct output *output, struct wlr_scene_tree *tree,
		pixman_region32_t *region, bool samples) {
	int radius = blur_radius(output);
	if (!radius) return;
	struct wl_list *head = &tree->children;
	for (struct wl_list *link = samples ? head->prev : head->next; link != head;
			link = samples ? link->prev : link->next) {
		struct wlr_scene_node *node = wl_container_of(link, node, link);
		if (!node->enabled) continue;
		if (tree == output->server->windows) {
			struct view *view = node->data;
			if (glass_view(output, view) && view->rule.blur >= 0)
				blur_damage(region, glass_bounds(output, view), radius, samples);
		} else {
			struct layer_surface *layer = node->data;
			if (layer->output == output && layer->blur)
				blur_damage(region, layer_bounds(output, layer), radius, samples);
		}
	}
}

static void blur_scene_damage(struct output *output, pixman_region32_t *region, bool samples) {
	struct server *server = output->server;
	struct wlr_scene_tree *order[] = {
		server->layers[0], server->layers[1], server->windows, server->layers[2], server->layers[3],
	};
	for (int i = 0; i < 5; i++) blur_tree_damage(output, order[samples ? 4 - i : i], region, samples);
}

static void dependencies(struct output *output, pixman_region32_t *work,
		const pixman_region32_t *damage) {
	pixman_region32_copy(work, damage);
	blur_scene_damage(output, work, true);
	pixman_region32_intersect_rect(work, work, 0, 0, output->wlr->width, output->wlr->height);
}

/* The wlroots GLES FBO maps buffer row zero to GL row zero. */
static void scissor(const pixman_box32_t *box) {
	glScissor(box->x1, box->y1, box->x2 - box->x1, box->y2 - box->y1);
}

static void draw(const struct gpu_output *gpu, const struct program *p, const struct wlr_box *rect,
		const struct wlr_box *mask, float top_radius, float bottom_radius, const float params[4],
		const float *color, const GLfloat *uv, const float *motion, const pixman_region32_t *damage) {
	int outset_px = motion ? ceilf(fmaxf(fabsf(motion[0]), fabsf(motion[1]))) : 0;
	struct wlr_box bounds = outset(*rect, outset_px);
	pixman_region32_t clip;
	pixman_region32_init(&clip);
	pixman_region32_intersect_rect(&clip, damage, bounds.x, bounds.y, bounds.width, bounds.height);
	int n;
	pixman_box32_t *rects = pixman_region32_rectangles(&clip, &n);
	if (n) {
		static const GLfloat points[] = {0, 0, 1, 0, 0, 1, 1, 1};
		glUseProgram(p->id);
		glUniform2f(p->frame, gpu->width, gpu->height);
		glUniform4f(p->rect, rect->x, rect->y, rect->width, rect->height);
		glUniform4f(p->mask, mask->x, mask->y, mask->width, mask->height);
		glUniform2f(p->radius, top_radius, bottom_radius);
		glUniform2f(p->motion, motion ? motion[0] : 0, motion ? motion[1] : 0);
		glUniform4fv(p->params, 1, params);
		if (color) {
			glUniform4fv(p->color, 1, color);
		}
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, points);
		if (uv) {
			glEnableVertexAttribArray(1);
			glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uv);
		}
		for (int i = 0; i < n; i++) {
			scissor(&rects[i]);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		}
		if (uv) {
			glDisableVertexAttribArray(1);
		}
		glDisableVertexAttribArray(0);
	}
	pixman_region32_fini(&clip);
}

struct layer {
	struct output *output;
	struct view *view;
	const pixman_region32_t *work;
	struct view_clips clips;
	bool retained;
};

static void surface_buffer(struct wlr_scene_buffer *buffer, int x, int y, void *data) {
	struct layer *layer = data;
	struct wlr_scene_surface *scene = wlr_scene_surface_try_from_buffer(buffer);
	struct view *view = layer->view;
	bool body = scene && view &&
		wlr_surface_get_root_surface(scene->surface) == view_surface(view);
	bool title = view && buffer == view->titlebar;
	struct wlr_texture *texture = scene ? wlr_surface_get_texture(scene->surface) :
		title ? view->title_texture : layer->retained ? retained_buffer_texture(buffer) : NULL;
	if (!texture || !wlr_texture_is_gles2(texture)) {
		return;
	}
	struct wlr_gles2_texture_attribs attrs;
	wlr_gles2_texture_get_attribs(texture, &attrs);
	const struct program *p = attrs.target == GL_TEXTURE_2D ? &image : &external;
	if (!p->id) {
		return;
	}
	int w = buffer->dst_width, h = buffer->dst_height;
	if (w <= 0 || h <= 0) {
		bool rotated = (buffer->transform & 1) != 0;
		if (scene) {
			w = scene->surface->current.width;
			h = scene->surface->current.height;
		} else {
			w = rotated ? texture->height : texture->width;
			h = rotated ? texture->width : texture->height;
		}
	}
	struct wlr_box rect = pixels(layer->output, x, y, w, h);
	if (wlr_box_empty(&rect)) {
		return;
	}
	struct wlr_fbox src = buffer->src_box;
	if (src.width <= 0 || src.height <= 0) {
		src = (struct wlr_fbox){0, 0, texture->width, texture->height};
	}
	/* Inverse of the client buffer transform for each destination corner. */
	static const GLfloat corners[8][8] = {
		{0,0, 1,0, 0,1, 1,1}, {0,1, 0,0, 1,1, 1,0},
		{1,1, 0,1, 1,0, 0,0}, {1,0, 1,1, 0,0, 0,1},
		{1,0, 0,0, 1,1, 0,1}, {0,0, 0,1, 1,0, 1,1},
		{0,1, 1,1, 0,0, 1,0}, {1,1, 1,0, 0,1, 0,0},
	};
	GLfloat uv[8];
	for (int i = 0; i < 8; i += 2) {
		uv[i] = (src.x + src.width * corners[buffer->transform][i]) / texture->width;
		uv[i + 1] = (src.y + src.height * corners[buffer->transform][i + 1]) / texture->height;
	}
	const struct surface_clip *clip = NULL;
	const float *motion = layer->clips.motion;
	if (layer->retained) clip = retained_buffer_clip(buffer, &motion);
	else if (title) clip = &layer->clips.title;
	else if (body && !view->fullscreened) clip = &layer->clips.body;
	const float params[4] = {clip != NULL, buffer->opacity, !attrs.has_alpha, 0};
	/* An unscaled, pixel-aligned client needs no interpolation. Keep
	 * linear filtering for viewport crops and scaled surfaces. */
	bool rotated = (buffer->transform & 1) != 0;
	bool one_to_one = src.x == floor(src.x) && src.y == floor(src.y) &&
		src.width == (rotated ? rect.height : rect.width) &&
		src.height == (rotated ? rect.width : rect.height);
	GLint filter = one_to_one ? GL_NEAREST : GL_LINEAR;
	glBindTexture(attrs.target, attrs.tex);
	glTexParameteri(attrs.target, GL_TEXTURE_MIN_FILTER, filter);
	glTexParameteri(attrs.target, GL_TEXTURE_MAG_FILTER, filter);
	glTexParameteri(attrs.target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(attrs.target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	draw(&layer->output->gpu, p, &rect, clip ? &clip->box : &rect,
		clip ? clip->top_radius : 0, clip ? clip->bottom_radius : 0,
		params, NULL, uv, motion, layer->work);
	glBindTexture(attrs.target, 0);
}

static void blur_snapshot(struct output *output, const pixman_region32_t *region) {
	struct gpu_output *gpu = &output->gpu;
	const struct config *cfg = &output->server->config;
	if (!cfg->passes || !pixman_region32_not_empty(region)) return;
	if (!gpu->blur_fbo) {
		gpu->blur_texture = make_texture(gpu->width, gpu->height);
		glGenFramebuffers(1, &gpu->blur_fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, gpu->blur_fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gpu->blur_texture, 0);
		bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
		GLenum error = glGetError();
		if (!complete || error != GL_NO_ERROR) {
			glDeleteTextures(1, &gpu->blur_texture);
			glDeleteFramebuffers(1, &gpu->blur_fbo);
			gpu->blur_texture = gpu->blur_fbo = 0;
			glBindFramebuffer(GL_FRAMEBUFFER, gpu->fbo);
			glBindTexture(GL_TEXTURE_2D, gpu->sample_texture);
			return;
		}
	}
	struct wlr_box screen = {0, 0, gpu->width, gpu->height};
	glBindFramebuffer(GL_FRAMEBUFFER, gpu->blur_fbo);
	glDisable(GL_BLEND);
	for (int pass = 0; pass < cfg->passes; pass++) {
		for (int axis = 0; axis < 2; axis++) {
			GLuint source = axis ? gpu->blur_texture : gpu->sample_texture;
			GLuint destination = axis ? gpu->sample_texture : gpu->blur_texture;
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, destination, 0);
			glBindTexture(GL_TEXTURE_2D, source);
			const float params[4] = {4 + axis, 0, 0, cfg->offset * output->wlr->scale};
			draw(gpu, &decoration, &screen, &screen, 0, 0, params, NULL, NULL, NULL, region);
		}
	}
	glBindFramebuffer(GL_FRAMEBUFFER, gpu->fbo);
	glBindTexture(GL_TEXTURE_2D, gpu->sample_texture);
	glEnable(GL_BLEND);
}

static void sample_backdrop(struct output *output, const struct wlr_box *bounds,
		const pixman_region32_t *work, bool blur) {
	pixman_region32_t copy, visible;
	pixman_region32_init(&copy);
	pixman_region32_init(&visible);
	pixman_region32_intersect_rect(&visible, work, bounds->x, bounds->y, bounds->width, bounds->height);
	grow(&copy, &visible, blur ? blur_radius(output) : 0);
	pixman_region32_intersect(&copy, &copy, work);
	int count;
	pixman_box32_t *rects = pixman_region32_rectangles(&copy, &count);
	glBindTexture(GL_TEXTURE_2D, output->gpu.sample_texture);
	for (int i = 0; i < count; i++) {
		int x = rects[i].x1, y = rects[i].y1;
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, x, y, x, y, rects[i].x2 - x, rects[i].y2 - y);
	}
	if (blur) blur_snapshot(output, &copy);
	pixman_region32_fini(&copy);
	pixman_region32_fini(&visible);
}

static void paint_layers(struct output *output, int z, const pixman_region32_t *work) {
	struct wlr_scene_node *node;
	wl_list_for_each(node, &output->server->layers[z]->children, link) {
		struct layer_surface *surface = node->data;
		if (!node->enabled || surface->output != output) continue;
		struct wlr_box box = layer_bounds(output, surface);
		if (surface->blur && output->server->config.passes && !wlr_box_empty(&box)) {
			sample_backdrop(output, &box, work, true);
			const float params[4] = {7, scene_fade_alpha(output, node, monotime()), 0, 0};
			float radius = surface->corner_radius * output->wlr->scale;
			draw(&output->gpu, &decoration, &box, &box,
				radius, radius, params, NULL, NULL, NULL, work);
		}
		struct layer layer = {.output = output, .work = work};
		wlr_scene_node_for_each_buffer(node, surface_buffer, &layer);
	}
	struct layer retained = {.output = output, .work = work, .retained = true};
	for_each_retained_buffer(output, output->server->layer_transitions[z], surface_buffer, &retained);
}

struct view_clips effects_view_clips(struct output *output, struct view *view, int title) {
	const struct config *cfg = &output->server->config;
	float scale = output->wlr->scale;
	int width = decoration_border(cfg);
	struct wlr_box body = view_box(output, view, 0, 0);
	struct wlr_box border = title ? view_box(output, view, title, width) :
		outset(body, ceil(width * scale));
	float radius = cfg->corner_radius * scale;
	float border_radius = cfg->corner_radius ? (cfg->corner_radius + width) * scale : 0;
	bool scrolls = !view->is_floating && !view->fullscreened && !view->maximized;
	return (struct view_clips){
		.body = {body, title ? 0 : radius, radius},
		.title = {border, title ? fminf(border_radius, body.y - border.y) : border_radius, 0},
		.motion = {
			round((view->x - (scrolls ? view->output->scroll : 0) - output->scene->x) * scale) -
				round((view->tree->node.x - output->scene->x) * scale),
			round((view->y - output->scene->y) * scale) -
				round((view->tree->node.y - output->scene->y) * scale),
		},
	};
}

static void paint_view(struct output *output, struct view *view, const pixman_region32_t *work) {
	struct gpu_output *gpu = &output->gpu;
	const struct config *cfg = &output->server->config;
	float scale = output->wlr->scale;
	int title = titlebar_height(view);
	int width = decoration_border(cfg);
	struct view_clips clips = effects_view_clips(output, view, title);
	struct wlr_box body = clips.body.box;
	struct wlr_box frame = title ? view_box(output, view, title, 0) : body;
	struct wlr_box border = clips.title.box;
	float radius = clips.body.bottom_radius;
	float border_radius = cfg->corner_radius ? (cfg->corner_radius + width) * scale : 0;
	const float *motion = clips.motion;
	if (glass_view(output, view)) {
		struct wlr_box shadow = outset(frame, ceil(SHADOW * scale));
		struct wlr_box coverage = glass_bounds(output, view);
		sample_backdrop(output, &coverage, work, view->rule.blur >= 0);

		const float darkness[4] = {0, 0, 0, .57f * view->alpha};
		const float shadow_params[4] = {1, 0, 0, scale};
		if (cfg->shadows)
			draw(gpu, &decoration, &shadow, &frame,
				title ? fminf(radius, body.y - frame.y) : radius, fminf(radius, body.height * .5f),
				shadow_params, darkness, NULL, motion, work);
		float color[4];
		outline_color(cfg, view->focus_highlight, color);
		if (!width) color[3] = 0;
		else if (title) color[3] = 1;
		const float glass_params[4] = {2, view->alpha, width * scale, scale};
		struct wlr_box glass_quad = outset(border, 1);
		if (title) {
			/* The title texture fills the frame above the client. */
			glass_quad.height -= body.y - glass_quad.y;
			glass_quad.y = body.y;
		}
		float bottom_radius = fminf(border_radius, (border.height - (body.y - frame.y)) * .5f);
		draw(gpu, &decoration, &glass_quad, &border, clips.title.top_radius, bottom_radius,
			glass_params, color, NULL, motion, work);
	}
	struct layer layer = {
		.output = output, .view = view, .work = work, .clips = clips,
	};
	wlr_scene_node_for_each_buffer(&view->tree->node, surface_buffer, &layer);
}

static void paint_scene(struct output *output, const pixman_region32_t *work) {
	struct gpu_output *gpu = &output->gpu;
	struct wlr_box screen = {0, 0, gpu->width, gpu->height};
	glBindFramebuffer(GL_FRAMEBUFFER, gpu->fbo);
	glViewport(0, 0, gpu->width, gpu->height);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glActiveTexture(GL_TEXTURE0);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glEnable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	float background[4];
	const struct config *cfg = &output->server->config;
	background_color(cfg, background);
	const float params[4] = {cfg->has_background ? 6 : 0};
	draw(gpu, &decoration, &screen, &screen, 0, 0, params, background, NULL, NULL, work);

	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, work);
	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, work);
	struct wlr_scene_node *node;
	wl_list_for_each(node, &output->server->windows->children, link) {
		struct view *view = node->data;
		if (node->enabled && (view->output == output || view_is_moving(view))) {
			paint_view(output, view, work);
		}
	}

	struct layer retained = {.output = output, .work = work, .retained = true};
	for_each_retained_buffer(output, output->server->transitions, surface_buffer, &retained);
	struct layer popups = {.output = output, .work = work};
	wlr_scene_node_for_each_buffer(&output->server->x11_popups->node, surface_buffer, &popups);

	struct wlr_scene_rect *indicator = output->server->drop_indicator;
	if (indicator && indicator->node.enabled) {
		struct wlr_box marker = pixels(output, indicator->node.x, indicator->node.y,
			indicator->width, indicator->height);
		const float params[] = {6, 0, 0, 0};
		draw(gpu, &decoration, &marker, &marker, 0, 0, params, indicator->color, NULL, NULL, work);
	}

	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, work);
	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, work);

	glDisable(GL_BLEND);
}

static void copy_scene(struct gpu_output *gpu, GLuint target, GLuint texture,
		const pixman_region32_t *repaint) {
	struct wlr_box screen = {0, 0, gpu->width, gpu->height};
	glBindFramebuffer(GL_FRAMEBUFFER, target);
	glViewport(0, 0, gpu->width, gpu->height);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glActiveTexture(GL_TEXTURE0);
	glEnable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glBindTexture(GL_TEXTURE_2D, texture);
	const float copy[4] = {3, 0, 0, 0};
	draw(gpu, &decoration, &screen, &screen, 0, 0, copy, NULL, NULL, NULL, repaint);
	glBindTexture(GL_TEXTURE_2D, 0);
	glUseProgram(0);
}

static bool ensure_cache(struct gpu_output *gpu) {
	gpu->cache_texture = make_texture(gpu->width, gpu->height);
	glGenFramebuffers(1, &gpu->cache_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, gpu->cache_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gpu->cache_texture, 0);
	bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	if (!complete || glGetError() != GL_NO_ERROR) {
		glDeleteFramebuffers(1, &gpu->cache_fbo);
		glDeleteTextures(1, &gpu->cache_texture);
		gpu->cache_fbo = gpu->cache_texture = 0;
		return false;
	}
	return true;
}

static uint64_t area(const pixman_region32_t *region) {
	uint64_t sum = 0;
	int count;
	pixman_box32_t *rectangles = pixman_region32_rectangles(region, &count);
	for (int i = 0; i < count; i++) {
		const pixman_box32_t *r = &rectangles[i];
		sum += (uint64_t)(r->x2 - r->x1) * (r->y2 - r->y1);
	}
	return sum;
}

bool effects_frame(struct output *output) {
	struct gpu_output *gpu = &output->gpu;
	struct wlr_output *wlr = output->wlr;
	struct wlr_damage_ring *scene_damage = &output->scene->damage_ring;
	if (gpu->failed) {
		return wlr_scene_output_commit(output->scene, NULL);
	}
	bool resize = gpu->width != wlr->width || gpu->height != wlr->height;
	if (!resize && !pixman_region32_not_empty(&scene_damage->current) && !wlr->needs_frame &&
			!output->needs_copy) {
		return true;
	}

	struct wlr_renderer *renderer = output->server->renderer;
	if (!gpu->timeline_checked && wlr->backend->features.timeline && renderer->features.timeline) {
		gpu->timeline_checked = true;
		int fd = wlr_renderer_get_drm_fd(renderer);
		if (fd >= 0) {
			gpu->render_timeline = wlr_drm_syncobj_timeline_create(fd);
		}
	}
	struct wlr_buffer_pass_options options = {0};
	if (gpu->render_timeline && wlr->backend->features.timeline) {
		options.signal_timeline = gpu->render_timeline;
		options.signal_point = ++gpu->render_point;
	}
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	struct wlr_render_pass *pass = wlr_output_begin_render_pass(wlr, &state, &options);
	if (!pass && options.signal_timeline) {
		wlr_log(WLR_ERROR, "%s: timeline render pass unavailable, using implicit sync", wlr->name);
		wlr_drm_syncobj_timeline_unref(gpu->render_timeline);
		gpu->render_timeline = NULL;
		options = (struct wlr_buffer_pass_options){0};
		pass = wlr_output_begin_render_pass(wlr, &state, &options);
	}
	if (!pass) {
		wlr_output_state_finish(&state);
		wlr_damage_ring_add_whole(scene_damage);
		return false;
	}
	/* The wlroots GLES pass has made its output FBO and EGL context current. */
	GLint target = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &target);
	bool ok = target > 0 && init_programs() && ensure_targets(gpu, wlr->width, wlr->height);
	if (!ok) {
		glBindFramebuffer(GL_FRAMEBUFFER, target);
		wlr_render_pass_submit(pass);
		wlr_output_state_finish(&state);
		gpu->failed = true;
		wlr_damage_ring_add_whole(scene_damage);
		wlr_log(WLR_ERROR, "Shader pipeline unavailable on %s. Using the wlroots scene renderer", wlr->name);
		return wlr_scene_output_commit(output->scene, NULL);
	}

	pixman_region32_t damage, repaint, work;
	pixman_region32_init(&damage);
	pixman_region32_init(&repaint);
	pixman_region32_init(&work);
	pixman_region32_intersect_rect(&damage, &scene_damage->current, 0, 0, wlr->width, wlr->height);
	blur_scene_damage(output, &damage, false);
	bool want_cache = output->server->repaint_mode == DAMAGE_CACHE;
	bool new_cache = want_cache && !gpu->cache_fbo && !gpu->cache_failed;
	if (new_cache && !ensure_cache(gpu)) {
		wlr_log(WLR_ERROR, "%s: scene cache unavailable, using full repaint", wlr->name);
		gpu->cache_failed = true;
	}
	bool cached = want_cache && !gpu->cache_failed;
	if (resize || new_cache || (want_cache && !cached) ||
			output->server->repaint_mode == DAMAGE_FULL) {
		pixman_region32_union_rect(&damage, &damage, 0, 0, wlr->width, wlr->height);
	}
	pixman_region32_intersect_rect(&damage, &damage, 0, 0, wlr->width, wlr->height);
	if (cached) {
		/* Keep authoritative pixels in our own texture. Swapchain contents
		 * and old cursors are irrelevant because every output pixel is copied. */
		if (pixman_region32_not_empty(&damage)) {
			dependencies(output, &work, &damage);
			paint_scene(output, &work);
			copy_scene(gpu, gpu->cache_fbo, gpu->scene_texture, &damage);
		}
		pixman_region32_union_rect(&repaint, &repaint, 0, 0, wlr->width, wlr->height);
		copy_scene(gpu, target, gpu->cache_texture, &repaint);
	} else {
		wlr_damage_ring_add(&gpu->history, &damage);
		wlr_damage_ring_rotate_buffer(&gpu->history, state.buffer, &repaint);
		pixman_region32_intersect_rect(&repaint, &repaint, 0, 0, wlr->width, wlr->height);
		dependencies(output, &work, &repaint);
		paint_scene(output, &work);
		copy_scene(gpu, target, gpu->scene_texture, &repaint);
		wlr_output_state_set_damage(&state, &damage);
	}
	wlr_output_add_software_cursors_to_render_pass(wlr, pass, &repaint);
	pixman_region32_clear(&scene_damage->current);
	output->needs_copy = false;
	if (options.signal_timeline) {
		wlr_output_state_set_wait_timeline(&state, options.signal_timeline, options.signal_point);
	}
	bool rendered = wlr_render_pass_submit(pass);
	ok = rendered && wlr_output_commit_state(wlr, &state);
	if (!ok) {
		if (options.signal_timeline) {
			wlr_log(WLR_ERROR, "%s: timeline frame failed, retrying with implicit sync", wlr->name);
			wlr_drm_syncobj_timeline_unref(gpu->render_timeline);
			gpu->render_timeline = NULL;
			wlr_output_schedule_frame(wlr);
		}
		wlr_damage_ring_add_whole(scene_damage);
		wlr_damage_ring_add_whole(&gpu->history);
	}
	if (ok && options.signal_timeline && options.signal_point == 1) {
		wlr_log(WLR_INFO, "%s: output fence synchronization enabled", wlr->name);
	}
	if (ok && cached && !gpu->logged_cached_mode) {
		wlr_log(WLR_INFO, "%s: cached GLES rendering with independent cursor updates", wlr->name);
		gpu->logged_cached_mode = true;
	}
	if (ok && output->server->trace_damage) {
		wlr_log(WLR_DEBUG, "%s: scene-damage=%llu output-copy=%llu scene-work=%llu pixels", wlr->name,
			(unsigned long long)area(&damage), (unsigned long long)area(&repaint),
			(unsigned long long)area(&work));
	}
	pixman_region32_fini(&work);
	pixman_region32_fini(&repaint);
	pixman_region32_fini(&damage);
	wlr_output_state_finish(&state);
	return ok;
}
