#include "vile.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <wlr/backend.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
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
	"  if (params.x > 7.5) {\n"
	"    float d = distanceToEdge(pixel);\n"
	"    float a = coverage(d) * smoothstep(-params.z-1., -params.z+.5, d) * color.a * params.y;\n"
	"    gl_FragColor = vec4(color.rgb*a, a); return;\n"
	"  }\n"
	"  if (params.x > 6.5) {\n"
	"    vec2 sample_uv = params.z > .5 ? (pixel - mask.xy) / mask.zw : uv;\n"
	"    float a = coverage(distanceToEdge(pixel)) * params.y;\n"
	"    gl_FragColor = texture2D(tex, sample_uv) * a; return;\n"
	"  }\n"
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
	glDeleteTextures(1, &gpu->wallpaper_texture);
	gpu->wallpaper_texture = 0;
	gpu->wallpaper_dirty = true;
	glDeleteFramebuffers(1, &gpu->fbo);
	glDeleteTextures(1, &gpu->cache_texture);
	glDeleteFramebuffers(1, &gpu->cache_fbo);
	gpu->cache_fbo = gpu->cache_texture = 0;
	gpu->cache_failed = false;
	gpu->direct_failed = false;
	gpu->logged_direct_mode = false;
	gpu->scene_texture = gpu->fbo = 0;
	gpu->width = gpu->height = 0;
}

void effects_finish(struct output *output) {
	struct gpu_output *gpu = &output->gpu;
	if (gpu->width) {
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

static GLuint make_texture(int width, int height, GLenum format) {
	GLuint id;
	glGenTextures(1, &id);
	glBindTexture(GL_TEXTURE_2D, id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, format, GL_UNSIGNED_BYTE, NULL);
	return id;
}

static void configure_targets(struct gpu_output *gpu, int width, int height) {
	if (width == gpu->width && height == gpu->height)
		return;
	delete_targets(gpu);
	gpu->width = width;
	gpu->height = height;
}

static bool ensure_scene_target(struct gpu_output *gpu) {
	if (gpu->fbo) return true;
	gpu->scene_texture = make_texture(gpu->width, gpu->height, GL_RGBA);
	glGenFramebuffers(1, &gpu->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, gpu->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gpu->scene_texture, 0);
	bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	GLenum error = glGetError();
	if (complete && error == GL_NO_ERROR) return true;
	glDeleteFramebuffers(1, &gpu->fbo);
	glDeleteTextures(1, &gpu->scene_texture);
	gpu->fbo = gpu->scene_texture = 0;
	return false;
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

bool effects_output_needs_pass(struct output *output) {
	struct server *server = output->server;
	if (output->gpu.failed || server->repaint_mode == SCENE_REFERENCE)
		return false;
	if (server->repaint_mode != DAMAGE_DIRECT)
		return true;
	if (!server->config.has_background || !wl_list_empty(&output->scene_fades))
		return true;

	struct wlr_scene_node *node;
	wl_list_for_each(node, &server->windows->children, link) {
		struct view *view = node->data;
		if (glass_view(output, view))
			return true;
	}
	if (server->config.passes) {
		for (int z = 0; z < 4; z++) {
			wl_list_for_each(node, &server->layers[z]->children, link) {
				struct layer_surface *layer = node->data;
				if (node->enabled && layer->output == output && layer->blur)
					return true;
			}
		}
	}
	return false;
}

static struct wlr_box layer_bounds(struct output *output, struct layer_surface *layer) {
	struct wlr_scene_node *node = &layer->scene->tree->node;
	struct wlr_surface *surface = layer->wlr->surface;
	return pixels(output, node->x, node->y, surface->current.width, surface->current.height);
}

static struct wlr_box surface_rect(struct output *output, struct wlr_scene_buffer *buffer,
		struct wlr_scene_surface *scene, struct wlr_texture *texture, int x, int y) {
	int width = buffer->dst_width, height = buffer->dst_height;
	if (width <= 0 || height <= 0) {
		bool rotated = (buffer->transform & 1) != 0;
		if (scene) {
			width = scene->surface->current.width;
			height = scene->surface->current.height;
		} else {
			width = rotated ? texture->height : texture->width;
			height = rotated ? texture->width : texture->height;
		}
	}
	return pixels(output, x, y, width, height);
}

struct opaque_surfaces {
	struct output *output;
	struct wlr_surface *root;
	const struct view_clips *clips;
	pixman_region32_t *opaque;
};

static void opaque_surface(struct wlr_scene_buffer *buffer, int x, int y, void *data) {
	struct opaque_surfaces *surfaces = data;
	struct wlr_scene_surface *scene = wlr_scene_surface_try_from_buffer(buffer);
	if (!scene || buffer->opacity < 1 ||
			wlr_surface_get_root_surface(scene->surface) != surfaces->root) return;
	struct wlr_surface *surface = scene->surface;
	struct wlr_texture *texture = wlr_surface_get_texture(surface);
	if (!texture || !wlr_texture_is_gles2(texture)) return;

	struct wlr_gles2_texture_attribs attrs;
	wlr_gles2_texture_get_attribs(texture, &attrs);
	if (attrs.target != GL_TEXTURE_2D && !external.id) return;
	struct wlr_box rect = surface_rect(surfaces->output, buffer, scene, texture, x, y);
	if (wlr_box_empty(&rect)) return;
	if (surfaces->clips) {
		rect.x += surfaces->clips->motion[0];
		rect.y += surfaces->clips->motion[1];
	}
	pixman_box32_t surface_box = {0, 0, surface->current.width, surface->current.height};
	if (!attrs.has_alpha || pixman_region32_contains_rectangle(&surface->opaque_region, &surface_box) ==
			PIXMAN_REGION_IN) {
		pixman_region32_union_rect(surfaces->opaque, surfaces->opaque,
			rect.x, rect.y, rect.width, rect.height);
		return;
	}

	/* Map declared opaque rectangles through the same crop as the texture.
	 * For rotated partial regions keep the backdrop rather than assume coverage. */
	if (buffer->transform != WL_OUTPUT_TRANSFORM_NORMAL ||
			!pixman_region32_not_empty(&surface->opaque_region)) return;
	struct wlr_fbox natural;
	wlr_surface_get_buffer_source_box(surface, &natural);
	if (natural.width <= 0 || natural.height <= 0 || surface->current.width <= 0 ||
			surface->current.height <= 0) return;
	struct wlr_fbox source = buffer->src_box;
	if (source.width <= 0 || source.height <= 0)
		source = (struct wlr_fbox){0, 0, texture->width, texture->height};
	double nx = natural.width / surface->current.width, ny = natural.height / surface->current.height;
	double sx = rect.width / source.width, sy = rect.height / source.height;
	int count;
	pixman_box32_t *boxes = pixman_region32_rectangles(&surface->opaque_region, &count);
	for (int i = 0; i < count; i++) {
		/* Stay inside the opaque texels even when sampling linearly. */
		int left = fmax(rect.x, ceil(rect.x + (natural.x + boxes[i].x1 * nx - source.x + .5) * sx));
		int top = fmax(rect.y, ceil(rect.y + (natural.y + boxes[i].y1 * ny - source.y + .5) * sy));
		int right = fmin(rect.x + rect.width,
			floor(rect.x + (natural.x + boxes[i].x2 * nx - source.x - .5) * sx));
		int bottom = fmin(rect.y + rect.height,
			floor(rect.y + (natural.y + boxes[i].y2 * ny - source.y - .5) * sy));
		if (right > left && bottom > top)
			pixman_region32_union_rect(surfaces->opaque, surfaces->opaque,
				left, top, right - left, bottom - top);
	}
}

static void subtract_opaque_surfaces(struct output *output, struct wlr_scene_node *node,
		struct wlr_surface *root, const struct view_clips *clips, pixman_region32_t *region) {
	pixman_region32_t opaque;
	pixman_region32_init(&opaque);
	struct opaque_surfaces surfaces = {output, root, clips, &opaque};
	wlr_scene_node_for_each_buffer(node, opaque_surface, &surfaces);
	if (clips) {
		/* Leave the rounded and antialiased corners available to the backdrop. */
		struct wlr_box box = clips->body.box;
		box.x += clips->motion[0];
		box.y += clips->motion[1];
		int limit = fmin(box.width, box.height) / 2;
		int top = fmin(limit, ceil(clips->body.top_radius));
		int bottom = fmin(limit, ceil(clips->body.bottom_radius));
		int inset = fmax(top, bottom);
		pixman_region32_t interior;
		pixman_region32_init(&interior);
		if (box.width > 2 * inset && box.height > 0)
			pixman_region32_union_rect(&interior, &interior, box.x + inset, box.y,
				box.width - 2 * inset, box.height);
		if (box.width > 0 && box.height > top + bottom)
			pixman_region32_union_rect(&interior, &interior, box.x, box.y + top,
				box.width, box.height - top - bottom);
		pixman_region32_intersect(&opaque, &opaque, &interior);
		pixman_region32_fini(&interior);
	}
	pixman_region32_subtract(region, region, &opaque);
	pixman_region32_fini(&opaque);
}

static struct wlr_box glass_quad(const struct view_clips *clips, int title) {
	struct wlr_box quad = outset(clips->title.box, 1);
	if (title) {
		quad.height -= clips->body.box.y - quad.y;
		quad.y = clips->body.box.y;
	}
	return quad;
}

static void view_glass_region(struct output *output, struct view *view,
		const struct view_clips *clips, struct wlr_box quad, pixman_region32_t *region) {
	quad.x += clips->motion[0];
	quad.y += clips->motion[1];
	pixman_region32_init_rect(region, quad.x, quad.y, quad.width, quad.height);
	subtract_opaque_surfaces(output, &view->tree->node, view_surface(view), clips, region);
}

static void layer_blur_region(struct output *output, struct layer_surface *layer,
		struct wlr_box box, pixman_region32_t *region) {
	pixman_region32_init_rect(region, box.x, box.y, box.width, box.height);
	subtract_opaque_surfaces(output, &layer->tree->node, layer->wlr->surface, NULL, region);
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
	struct wlr_render_pass *pass;
	const pixman_region32_t *work;
	struct view_clips clips;
	bool retained;
};

/* Draw the fully covered pixels through wlroots. Leave antialiased edges
 * to the custom shader so the clipping and corner geometry stay identical. */
static void paint_native_surface(struct layer *layer, struct wlr_scene_buffer *buffer,
		struct wlr_texture *texture, const struct wlr_fbox *src, struct wlr_box rect,
		const struct surface_clip *clip, const float *motion, bool opaque,
		pixman_region32_t *shader_damage) {
	int dx = motion ? motion[0] : 0;
	int dy = motion ? motion[1] : 0;
	rect.x += dx;
	rect.y += dy;
	pixman_region32_t native;
	pixman_region32_init(&native);
	pixman_region32_intersect_rect(&native, shader_damage, rect.x, rect.y, rect.width, rect.height);
	if (clip) {
		struct wlr_box box = clip->box;
		int limit = (fmin(box.width, box.height) + 1) / 2;
		int top = fmin(limit, ceil(clip->top_radius + .5f));
		int bottom = fmin(limit, ceil(clip->bottom_radius + .5f));
		int inset = fmax(top, bottom);
		pixman_region32_t interior;
		pixman_region32_init(&interior);
		box.x += dx;
		box.y += dy;
		if (box.width > 2 * inset && box.height > 0)
			pixman_region32_union_rect(&interior, &interior, box.x + inset, box.y,
				box.width - 2 * inset, box.height);
		if (box.width > 0 && box.height > top + bottom)
			pixman_region32_union_rect(&interior, &interior, box.x, box.y + top,
				box.width, box.height - top - bottom);
		pixman_region32_intersect(&native, &native, &interior);
		pixman_region32_intersect_rect(shader_damage, shader_damage,
			box.x, box.y, box.width, box.height);
		pixman_region32_fini(&interior);
	}
	if (pixman_region32_not_empty(&native)) {
		struct wlr_color_primaries primaries;
		if (buffer->primaries)
			wlr_color_primaries_from_named(&primaries, buffer->primaries);
		bool unscaled = src->x == floor(src->x) && src->y == floor(src->y) &&
			src->width == rect.width && src->height == rect.height;
		/* wlroots clips against its own region. The shader's last scissor
		 * would silently clip that draw to the previous effect rectangle. */
		glDisable(GL_SCISSOR_TEST);
		wlr_render_pass_add_texture(layer->pass, &(struct wlr_render_texture_options){
			.texture = texture,
			.src_box = *src,
			.dst_box = rect,
			.alpha = &buffer->opacity,
			.clip = &native,
			.filter_mode = unscaled ? WLR_SCALE_FILTER_NEAREST : WLR_SCALE_FILTER_BILINEAR,
			.blend_mode = opaque && buffer->opacity == 1 ?
				WLR_RENDER_BLEND_MODE_NONE : WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
			.transfer_function = buffer->transfer_function,
			.primaries = buffer->primaries ? &primaries : NULL,
			.color_encoding = buffer->color_encoding,
			.color_range = buffer->color_range,
		});
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glActiveTexture(GL_TEXTURE0);
		glEnable(GL_SCISSOR_TEST);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		pixman_region32_subtract(shader_damage, shader_damage, &native);
	}
	pixman_region32_fini(&native);
}

static bool synchronize_surface(struct output *output, struct wlr_surface *surface) {
	struct wlr_linux_drm_syncobj_surface_v1_state *sync =
		wlr_linux_drm_syncobj_v1_get_surface_state(surface);
	if (!sync || !sync->acquire_timeline) return true;
	struct gpu_output *gpu = &output->gpu;
	if (!gpu->render_timeline) return false;

	static PFNEGLCREATESYNCKHRPROC create_sync;
	static PFNEGLWAITSYNCKHRPROC wait_sync;
	static PFNEGLDESTROYSYNCKHRPROC destroy_sync;
	if (!create_sync) {
		create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
		wait_sync = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
		destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
	}
	if (!create_sync || !wait_sync || !destroy_sync) return false;

	int fence_fd = wlr_drm_syncobj_timeline_export_sync_file(sync->acquire_timeline, sync->acquire_point);
	if (fence_fd < 0) return false;
	EGLDisplay display = eglGetCurrentDisplay();
	const EGLint attributes[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence_fd, EGL_NONE};
	EGLSyncKHR fence = create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
	if (fence == EGL_NO_SYNC_KHR) {
		close(fence_fd);
		return false;
	}
	/* EGL owns the imported FD. The wait is queued before any texture reads. */
	bool ok = wait_sync(display, fence, 0) == EGL_TRUE;
	destroy_sync(display, fence);
	return ok && wlr_linux_drm_syncobj_v1_state_add_release_point(sync,
		gpu->render_timeline, gpu->render_point, output->wlr->event_loop);
}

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
	struct wlr_box rect = surface_rect(layer->output, buffer, scene, texture, x, y);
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
	pixman_region32_t shader_damage;
	pixman_region32_init(&shader_damage);
	int dx = motion ? motion[0] : 0;
	int dy = motion ? motion[1] : 0;
	pixman_region32_intersect_rect(&shader_damage, layer->work,
		rect.x + dx, rect.y + dy, rect.width, rect.height);
	if (!pixman_region32_not_empty(&shader_damage)) {
		pixman_region32_fini(&shader_damage);
		return;
	}
	if (scene && !synchronize_surface(layer->output, scene->surface)) {
		layer->output->gpu.client_sync_failed = true;
		pixman_region32_fini(&shader_damage);
		return;
	}
	if (layer->pass && buffer->transform == WL_OUTPUT_TRANSFORM_NORMAL)
		paint_native_surface(layer, buffer, texture, &src, rect, clip, motion,
			!attrs.has_alpha, &shader_damage);
	if (!pixman_region32_not_empty(&shader_damage)) {
		pixman_region32_fini(&shader_damage);
		return;
	}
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
		params, NULL, uv, motion, &shader_damage);
	glBindTexture(attrs.target, 0);
	pixman_region32_fini(&shader_damage);
}

static void paint_layers(struct output *output, int z, const pixman_region32_t *work,
		struct wlr_render_pass *pass, bool transitions) {
	struct wlr_scene_node *node;
	wl_list_for_each(node, &output->server->layers[z]->children, link) {
		struct layer_surface *surface = node->data;
		if (!node->enabled || surface->output != output) continue;
		struct wlr_box box = layer_bounds(output, surface);
		if (z != ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND && surface->blur &&
				output->gpu.wallpaper_texture && !wlr_box_empty(&box)) {
			pixman_region32_t backdrop;
			layer_blur_region(output, surface, box, &backdrop);
			pixman_region32_intersect(&backdrop, &backdrop, work);
			float alpha = scene_fade_alpha(output, &surface->tree->node, monotime());
			float radius = surface->corner_radius * output->wlr->scale;
			const float params[] = {7, alpha, 0, 0};
			glBindTexture(GL_TEXTURE_2D, output->gpu.wallpaper_texture);
			draw(&output->gpu, &decoration, &box, &box, radius, radius, params,
				NULL, NULL, NULL, &backdrop);
			pixman_region32_fini(&backdrop);
		}
		struct layer layer = {.output = output, .pass = pass, .work = work};
		wlr_scene_node_for_each_buffer(node, surface_buffer, &layer);
	}
	struct layer retained = {.output = output, .pass = pass, .work = work, .retained = true};
	if (transitions)
		for_each_retained_buffer(output, output->server->layer_transitions[z], surface_buffer, NULL, &retained);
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

struct retained_outline effects_view_outline(struct output *output, struct view *view,
		int title, const struct view_clips *clips) {
	const struct config *cfg = &output->server->config;
	float scale = output->wlr->scale;
	int width = decoration_border(cfg);
	float radius = cfg->corner_radius ? (cfg->corner_radius + width) * scale : 0;
	struct wlr_box frame = title ? view_box(output, view, title, 0) : clips->body.box;
	struct retained_outline outline = {
		.quad = glass_quad(clips, title),
		.mask = clips->title.box,
		.top_radius = clips->title.top_radius,
		.bottom_radius = fminf(radius, (clips->title.box.height - (clips->body.box.y - frame.y)) * .5f),
		.width = width * scale,
		.motion = {clips->motion[0], clips->motion[1]},
	};
	outline_color(cfg, view->focus_highlight, outline.color);
	if (title) outline.color[3] = 1;
	outline.color[3] *= view->alpha;
	return outline;
}

static void paint_retained_outline(const struct retained_outline *outline, float alpha, void *data) {
	struct layer *layer = data;
	const float params[4] = {8, alpha, outline->width, 0};
	draw(&layer->output->gpu, &decoration, &outline->quad, &outline->mask,
		outline->top_radius, outline->bottom_radius, params,
		outline->color, NULL, outline->motion, layer->work);
}

static void paint_view(struct output *output, struct view *view, const pixman_region32_t *work,
		struct wlr_render_pass *pass) {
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
		float color[4];
		outline_color(cfg, view->focus_highlight, color);
		if (!width) color[3] = 0;
		else if (title) color[3] = 1;
		bool glass = gpu->wallpaper_texture && view->rule.blur >= 0;
		const float glass_params[4] = {glass ? 2 : 8, view->alpha, width * scale, scale};
		struct wlr_box quad = glass_quad(&clips, title);
		pixman_region32_t backdrop;
		view_glass_region(output, view, &clips, quad, &backdrop);
		pixman_region32_intersect(&backdrop, &backdrop, work);
		bool visible = pixman_region32_not_empty(&backdrop);
		const float darkness[4] = {0, 0, 0, .57f * view->alpha};
		const float shadow_params[4] = {1, 0, 0, scale};
		if (cfg->shadows)
			draw(gpu, &decoration, &shadow, &frame,
				title ? fminf(radius, body.y - frame.y) : radius, fminf(radius, body.height * .5f),
				shadow_params, darkness, NULL, motion, work);
		if (visible && (glass || width > 0)) {
			if (glass) glBindTexture(GL_TEXTURE_2D, gpu->wallpaper_texture);
			float bottom_radius = fminf(border_radius, (border.height - (body.y - frame.y)) * .5f);
			draw(gpu, &decoration, &quad, &border, clips.title.top_radius, bottom_radius,
				glass_params, color, NULL, motion, &backdrop);
		}
		pixman_region32_fini(&backdrop);
	}
	struct layer layer = {
		.output = output, .view = view, .pass = pass, .work = work, .clips = clips,
	};
	wlr_scene_node_for_each_buffer(&view->tree->node, surface_buffer, &layer);
}

static void begin_scene(struct gpu_output *gpu, GLuint target) {
	glBindFramebuffer(GL_FRAMEBUFFER, target);
	glViewport(0, 0, gpu->width, gpu->height);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glActiveTexture(GL_TEXTURE0);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glEnable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
}

static void paint_background(struct output *output, const pixman_region32_t *work,
		struct wlr_render_pass *pass, bool transitions) {
	struct gpu_output *gpu = &output->gpu;
	struct wlr_box screen = {0, 0, gpu->width, gpu->height};
	float background[4];
	const struct config *cfg = &output->server->config;
	background_color(cfg, background);
	const float params[4] = {cfg->has_background ? 6 : 0};
	draw(gpu, &decoration, &screen, &screen, 0, 0, params, background, NULL, NULL, work);

	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, work, pass, transitions);
}

static void update_wallpaper_texture(struct output *output) {
	struct gpu_output *gpu = &output->gpu;
	const struct config *cfg = &output->server->config;
	if (!gpu->wallpaper_dirty) return;
	gpu->wallpaper_dirty = false;
	glDeleteTextures(1, &gpu->wallpaper_texture);
	gpu->wallpaper_texture = 0;
	if (!cfg->passes) return;

	glActiveTexture(GL_TEXTURE0);
	GLuint wallpaper = make_texture(gpu->width, gpu->height, GL_RGBA);
	GLuint scratch = make_texture(gpu->width, gpu->height, GL_RGBA);
	GLuint fbo;
	glGenFramebuffers(1, &fbo);
	begin_scene(gpu, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scratch, 0);
	bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, wallpaper, 0);
	complete &= glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	glBindTexture(GL_TEXTURE_2D, 0);
	if (complete && wallpaper && scratch) {
		struct wlr_box screen = {0, 0, gpu->width, gpu->height};
		pixman_region32_t full;
		pixman_region32_init_rect(&full, 0, 0, screen.width, screen.height);
		/* Render only the wallpaper layers and built-in backdrop into the cache. */
		paint_background(output, &full, NULL, false);
		glDisable(GL_BLEND);
		for (int i = 0; i < cfg->passes; i++) {
			for (int axis = 0; axis < 2; axis++) {
				glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
					axis ? wallpaper : scratch, 0);
				glBindTexture(GL_TEXTURE_2D, axis ? scratch : wallpaper);
				const float params[] = {4 + axis, 0, 0, cfg->offset * output->wlr->scale};
				draw(gpu, &decoration, &screen, &screen, 0, 0, params, NULL, NULL, NULL, &full);
			}
		}
		pixman_region32_fini(&full);
	}
	GLenum error = glGetError();
	glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &scratch);
	if (complete && wallpaper && scratch && error == GL_NO_ERROR) {
		gpu->wallpaper_texture = wallpaper;
		wlr_log(WLR_DEBUG, "%s: rebuilt cached wallpaper blur", output->wlr->name);
	} else {
		glDeleteTextures(1, &wallpaper);
		wlr_log(WLR_ERROR, "%s: unable to cache wallpaper blur", output->wlr->name);
	}
}

static void paint_scene(struct output *output, GLuint target, const pixman_region32_t *work,
		struct wlr_render_pass *pass) {
	struct gpu_output *gpu = &output->gpu;
	update_wallpaper_texture(output);
	begin_scene(gpu, target);
	paint_background(output, work, pass, true);
	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, work, pass, true);
	struct wlr_scene_node *node;
	wl_list_for_each(node, &output->server->windows->children, link) {
		struct view *view = node->data;
		if (node->enabled && (view->output == output || view_is_moving(view))) {
			paint_view(output, view, work, pass);
		}
	}

	struct layer retained = {.output = output, .pass = pass, .work = work, .retained = true};
	for_each_retained_buffer(output, output->server->transitions, surface_buffer, paint_retained_outline, &retained);
	struct layer popups = {.output = output, .pass = pass, .work = work};
	wlr_scene_node_for_each_buffer(&output->server->x11_popups->node, surface_buffer, &popups);

	struct wlr_scene_rect *indicator = output->server->drop_indicator;
	if (indicator && indicator->node.enabled) {
		struct wlr_box marker = pixels(output, indicator->node.x, indicator->node.y,
			indicator->width, indicator->height);
		const float params[] = {6, 0, 0, 0};
		draw(gpu, &decoration, &marker, &marker, 0, 0, params, indicator->color, NULL, NULL, work);
	}

	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, work, pass, true);
	paint_layers(output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, work, pass, true);
	wlr_scene_node_for_each_buffer(&output->server->drag_icons->node, surface_buffer, &popups);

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
	gpu->cache_texture = make_texture(gpu->width, gpu->height, GL_RGBA);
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

static void output_repaint(struct output *output, struct wlr_buffer *buffer,
		const pixman_region32_t *damage, pixman_region32_t *repaint) {
	struct wlr_output_cursor *cursor;
	pixman_region32_t current;
	pixman_region32_init(&current);
	wl_list_for_each(cursor, &output->wlr->cursors, link) {
		if (!cursor->enabled || !cursor->visible || cursor == output->wlr->hardware_cursor ||
				!cursor->texture) continue;
		int x = floor(cursor->x - cursor->hotspot_x);
		int y = floor(cursor->y - cursor->hotspot_y);
		pixman_region32_union_rect(&current, &current, x, y, cursor->width + 1, cursor->height + 1);
	}
	struct wlr_damage_ring *history = &output->gpu.history;
	wlr_damage_ring_add(history, damage);
	wlr_damage_ring_add(history, &output->output_damage);
	if (!pixman_region32_equal(&current, &output->cursor_region)) {
		wlr_damage_ring_add(history, &output->cursor_region);
		wlr_damage_ring_add(history, &current);
		pixman_region32_copy(&output->cursor_region, &current);
	}
	wlr_damage_ring_rotate_buffer(history, buffer, repaint);
	/* Refresh the software cursor together with the scene beneath it. */
	pixman_region32_union(repaint, repaint, &current);
	pixman_region32_intersect_rect(repaint, repaint, 0, 0, output->wlr->width, output->wlr->height);
	pixman_region32_fini(&current);
}

static int retry_commit(void *data) {
	struct output *output = data;
	wl_event_source_remove(output->commit_retry);
	output->commit_retry = NULL;
	if (output->wlr->enabled) wlr_output_schedule_frame(output->wlr);
	return 0;
}

static double elapsed_ms(double now, double then) {
	return then ? (now - then) * 1000 : -1;
}

static void commit_failed(struct output *output, double start, bool direct, bool cached) {
	struct gpu_output *gpu = &output->gpu;
	struct wlr_output *wlr = output->wlr;
	unsigned failures = ++output->commit_failures;
	/* A submitted render fence is still valid when presentation fails.
	 * Allow two fresh frames before falling back. Avoid idle-loop retries. */
	bool fallback = failures >= 3;
	bool implicit = fallback && !output->server->explicit_sync && gpu->render_timeline;
	int delay = wlr->refresh > 0 ? (999999 + wlr->refresh) / wlr->refresh : 17;
	wlr_log(WLR_ERROR, "%s: effects output commit failed #%u (%s), seq=%u presented=%u "
		"since_present_ms=%.2f since_effects_commit_ms=%.2f path_changes=%u since_switch_ms=%.2f "
		"pending=%d hw_cursor=%d explicit_sync=%d timeline=%d point=%llu, %s",
		wlr->name, failures, direct ? "direct" : cached ? "cached" : "buffered",
		wlr->commit_seq, output->presented_seq, elapsed_ms(start, output->last_present),
		elapsed_ms(start, output->last_commit), output->path_changes,
		elapsed_ms(start, output->last_path_change), wlr->frame_pending,
		wlr->hardware_cursor != NULL, output->server->explicit_sync,
		gpu->render_timeline != NULL, (unsigned long long)gpu->render_point,
		implicit ? "retrying with implicit sync" : fallback ? "switching to wlroots scene" : "retrying next refresh");
	if (fallback) {
		if (implicit) {
			wlr_drm_syncobj_timeline_unref(gpu->render_timeline);
			gpu->render_timeline = NULL;
		} else {
			gpu->failed = true;
		}
		wlr_output_schedule_frame(wlr);
		return;
	}
	output->commit_retry = wl_event_loop_add_timer(wlr->event_loop, retry_commit, output);
	if (!output->commit_retry || wl_event_source_timer_update(output->commit_retry, delay) < 0) {
		if (output->commit_retry) wl_event_source_remove(output->commit_retry);
		output->commit_retry = NULL;
		wlr_output_schedule_frame(wlr);
	}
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
			!output->needs_copy && !gpu->wallpaper_dirty) {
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
	if (output->server->explicit_sync && !gpu->render_timeline) {
		gpu->failed = true;
		wlr_damage_ring_add_whole(scene_damage);
		wlr_log(WLR_ERROR, "%s: shader timeline unavailable, using wlroots scene for explicit sync", wlr->name);
		return wlr_scene_output_commit(output->scene, NULL);
	}
	gpu->client_sync_failed = false;
	struct wlr_buffer_pass_options options = {0};
	if (gpu->render_timeline && wlr->backend->features.timeline) {
		options.signal_timeline = gpu->render_timeline;
		options.signal_point = ++gpu->render_point;
	}
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	struct wlr_render_pass *pass = wlr_output_begin_render_pass(wlr, &state, &options);
	if (!pass && options.signal_timeline && output->server->explicit_sync) {
		wlr_output_state_finish(&state);
		gpu->failed = true;
		wlr_damage_ring_add_whole(scene_damage);
		wlr_log(WLR_ERROR, "%s: shader render pass unavailable, using wlroots scene for explicit sync", wlr->name);
		return wlr_scene_output_commit(output->scene, NULL);
	}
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
	bool direct = output->server->repaint_mode == DAMAGE_DIRECT && (resize || !gpu->direct_failed);
	if (direct && target > 0) {
		GLint red, green, blue, alpha;
		glGetIntegerv(GL_RED_BITS, &red);
		glGetIntegerv(GL_GREEN_BITS, &green);
		glGetIntegerv(GL_BLUE_BITS, &blue);
		glGetIntegerv(GL_ALPHA_BITS, &alpha);
		/* Keep the buffered path for formats with different color precision. */
		direct = red == 8 && green == 8 && blue == 8 && (alpha == 0 || alpha == 8);
	}
	bool ok = target > 0 && init_programs();
	if (ok) configure_targets(gpu, wlr->width, wlr->height);
	direct &= !gpu->direct_failed;
	if (ok && !direct) ok = ensure_scene_target(gpu);
	if (!ok) {
		glBindFramebuffer(GL_FRAMEBUFFER, target);
		wlr_render_pass_submit(pass);
		wlr_output_state_finish(&state);
		gpu->failed = true;
		wlr_damage_ring_add_whole(scene_damage);
		wlr_log(WLR_ERROR, "Shader pipeline unavailable on %s. Using the wlroots scene renderer", wlr->name);
		return wlr_scene_output_commit(output->scene, NULL);
	}

	pixman_region32_t damage, repaint;
	pixman_region32_init(&damage);
	pixman_region32_init(&repaint);
	pixman_region32_intersect_rect(&damage, &scene_damage->current, 0, 0, wlr->width, wlr->height);
	bool partial_cache = output->server->repaint_mode == DAMAGE_CACHE_PARTIAL;
	bool want_cache = partial_cache || output->server->repaint_mode == DAMAGE_CACHE;
	bool new_cache = want_cache && !gpu->cache_fbo && !gpu->cache_failed;
	if (new_cache && !ensure_cache(gpu)) {
		wlr_log(WLR_ERROR, "%s: scene cache unavailable, using full repaint", wlr->name);
		gpu->cache_failed = true;
	}
	bool cached = want_cache && !gpu->cache_failed;
	if (resize || gpu->wallpaper_dirty || new_cache || (want_cache && !cached) ||
			output->server->repaint_mode == DAMAGE_FULL) {
		pixman_region32_union_rect(&damage, &damage, 0, 0, wlr->width, wlr->height);
	}
	pixman_region32_intersect_rect(&damage, &damage, 0, 0, wlr->width, wlr->height);
	if (cached) {
		/* Keep the authoritative scene free of software cursors. */
		if (pixman_region32_not_empty(&damage)) {
			paint_scene(output, gpu->fbo, &damage, NULL);
			copy_scene(gpu, gpu->cache_fbo, gpu->scene_texture, &damage);
		}
		if (partial_cache)
			output_repaint(output, state.buffer, &damage, &repaint);
		else
			pixman_region32_union_rect(&repaint, &repaint, 0, 0, wlr->width, wlr->height);
		copy_scene(gpu, target, gpu->cache_texture, &repaint);
	} else {
		output_repaint(output, state.buffer, &damage, &repaint);
		if (direct && pixman_region32_not_empty(&repaint))
			paint_scene(output, target, &repaint, pass);
		if (direct && glGetError() != GL_NO_ERROR) {
			direct = false;
			gpu->direct_failed = true;
			/* A failed direct frame may have already touched the output. */
			pixman_region32_union_rect(&repaint, &repaint, 0, 0, gpu->width, gpu->height);
			pixman_region32_copy(&damage, &repaint);
			wlr_damage_ring_add_whole(&gpu->history);
			wlr_log(WLR_ERROR, "%s: direct GLES painting failed, using the scene texture", wlr->name);
		}
		if (!direct) {
			ok = ok && ensure_scene_target(gpu);
			if (ok) {
				paint_scene(output, gpu->fbo, &repaint, NULL);
				copy_scene(gpu, target, gpu->scene_texture, &repaint);
			}
		}
		/* Include output-local cursor damage in the display commit as well. */
		wlr_output_state_set_damage(&state, &repaint);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, target);
	glDisable(GL_SCISSOR_TEST);
	if (ok) wlr_output_add_software_cursors_to_render_pass(wlr, pass, &repaint);
	pixman_region32_clear(&scene_damage->current);
	output->needs_copy = false;
	pixman_region32_clear(&output->output_damage);
	if (options.signal_timeline) {
		wlr_output_state_set_wait_timeline(&state, options.signal_timeline, options.signal_point);
	}
	bool rendered = wlr_render_pass_submit(pass);
	if (!rendered && options.signal_timeline && output->server->explicit_sync) {
		/* The renderer could not publish the fence promised to client surfaces.
		 * Drain our reads before signalling the point used for their release. */
		EGLDisplay display;
		if (current(output->server, &display)) {
			glFinish();
			wlr_drm_syncobj_timeline_signal(options.signal_timeline, options.signal_point);
			eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		}
	}
	if (!ok || gpu->client_sync_failed || (!rendered && output->server->explicit_sync)) {
		wlr_output_state_finish(&state);
		gpu->failed = true;
		wlr_damage_ring_add_whole(scene_damage);
		wlr_log(WLR_ERROR, "%s: shader frame failed, using the wlroots scene renderer", wlr->name);
		pixman_region32_fini(&repaint);
		pixman_region32_fini(&damage);
		return wlr_scene_output_commit(output->scene, NULL);
	}
	double start = monotime();
	ok = rendered && wlr_output_commit_state(wlr, &state);
	if (!ok) {
		wlr_damage_ring_add_whole(scene_damage);
		wlr_damage_ring_add_whole(&gpu->history);
		if (rendered) {
			commit_failed(output, start, direct, cached);
		} else {
			wlr_log(WLR_ERROR, "%s: effects render pass submission failed", wlr->name);
			if (options.signal_timeline) {
				wlr_drm_syncobj_timeline_unref(gpu->render_timeline);
				gpu->render_timeline = NULL;
				wlr_output_schedule_frame(wlr);
			}
		}
	} else {
		if (output->commit_failures) {
			wlr_log(WLR_INFO, "%s: effects commit recovered after %u failures",
				wlr->name, output->commit_failures);
			output->commit_failures = 0;
		}
		output->last_commit = start;
	}
	if (ok && options.signal_timeline && options.signal_point == 1) {
		wlr_log(WLR_INFO, "%s: output fence synchronization enabled", wlr->name);
	}
	if (ok && cached && !gpu->logged_cached_mode) {
		wlr_log(WLR_INFO, "%s: cached GLES rendering with %s output copies", wlr->name,
			partial_cache ? "damage-tracked" : "full");
		gpu->logged_cached_mode = true;
	}
	if (ok && direct && !gpu->logged_direct_mode) {
		wlr_log(WLR_INFO, "%s: GLES direct to output with tracked damage", wlr->name);
		gpu->logged_direct_mode = true;
	}
	if (ok && output->server->trace_damage) {
		wlr_log(WLR_DEBUG, "%s: scene-damage=%llu output-repaint=%llu pixels (%s)", wlr->name,
			(unsigned long long)area(&damage), (unsigned long long)area(&repaint), direct ? "direct" : cached && partial_cache ? "partial cache" : "buffered");
	}
	pixman_region32_fini(&repaint);
	pixman_region32_fini(&damage);
	wlr_output_state_finish(&state);
	return ok;
}
