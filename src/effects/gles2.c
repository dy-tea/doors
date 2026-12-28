#include "effects/backend.h"
#include "str.h"

#include <drm_fourcc.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/config.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/util/log.h>

#ifdef WLR_HAS_GLES2_RENDERER
const struct wlr_drm_format_set *wlr_renderer_get_render_formats(struct wlr_renderer *renderer);

#include "gl_blit_frag_src.h"
#include "gl_blur_acrylic_frag_src.h"
#include "gl_blur_box_h_frag_src.h"
#include "gl_blur_box_v_frag_src.h"
#include "gl_blur_gauss_h_frag_src.h"
#include "gl_blur_gauss_v_frag_src.h"
#include "gl_blur_kawase_frag_src.h"
#include "gl_blur_down_frag_src.h"
#include "gl_blur_up_frag_src.h"
#include "gl_blur_mica_frag_src.h"
#include "gl_blur_refraction_frag_src.h"
#include "gl_border_corner_mask_frag_src.h"
#include "gl_border_frag_src.h"
#include "gl_rounding_frag_src.h"
#include "gl_rounding_ext_frag_src.h"
#include "gl_region_mask_frag_src.h"
#include "gl_effect_tex_vert_src.h"
#include "gl_ext_blit_frag_src.h"
#include "gl_grayscale_frag_src.h"
#include "gl_invert_frag_src.h"
#include "gl_nightlight_frag_src.h"
#include "gl_sepia_frag_src.h"
#include "gl_glow_frag_src.h"
#include "gl_shadow_frag_src.h"

struct gles2_data {
	EGLDisplay egl_display;
	EGLContext egl_context;

	GLuint prog_kawase;
	GLuint prog_blur_down;
	GLuint prog_blur_up;
	GLuint prog_gauss_h, prog_gauss_v;
	GLuint prog_box_h, prog_box_v;
	GLuint prog_blit;
	GLuint prog_mica_tint;
	GLuint prog_acrylic_tint;
	GLuint prog_refraction;
	GLuint prog_ext_blit;
	GLuint prog_border;
	GLuint prog_rounding;
	GLuint prog_rounding_ext;
	GLuint prog_region_mask;
	GLuint region_mask_tex;
	int region_mask_w, region_mask_h;
	GLuint prog_corner_mask;
	GLuint prog_shadow;
	GLuint prog_glow;

	struct {
		GLint tex, halfpixel, offset, noise_strength, vibrancy, vibrancy_darkness, brightness, contrast;
	} u_kawase;
	struct {
		GLint tex, halfpixel, offset;
	} u_blur_down;
	struct {
		GLint tex, halfpixel, offset, adjust, saturation, noise_strength, vibrancy, vibrancy_darkness,
			brightness, contrast;
	} u_blur_up;
	struct {
		GLint tex, texel_size, radius, vibrancy, vibrancy_darkness, brightness, contrast;
	} u_gauss;
	struct {
		GLint tex, texel_size, radius, vibrancy, vibrancy_darkness, brightness, contrast;
	} u_box;
	struct {
		GLint tex;
	} u_blit;
	struct {
		GLint tex, tint, tint_strength;
	} u_mica;
	struct {
		GLint tex, tint, tint_strength, noise_strength, resolution, light_anchor;
	} u_acrylic;
	struct {
		GLint tex;
		GLint offset;
		GLint halfpixel;
		GLint refraction_rect_size;
		GLint refraction_edge_size_pixels;
		GLint refraction_corner_radius_pixels;
		GLint refraction_strength;
		GLint refraction_normal_pow;
		GLint refraction_RGB_fringing;
		GLint refraction_texture_repeat_mode;
		GLint refraction_mode;
	} u_refraction;
	struct {
		GLint tex;
	} u_ext_blit;
	struct {
		GLint resolution, border_radius, inner_rect, inner_size, inner_radius, border_color, scale;
		GLint gradient_colors, gradient_count, gradient_angle;
		GLint gradient2_colors, gradient2_count, gradient2_angle;
		GLint gradient_lerp;
	} u_border;
	struct {
		GLint tex, win_pos_uv, win_size_uv, win_size_px, border_radius_px, scale, bg_pos_uv, bg_size_uv;
	} u_corner_mask;
	struct {
		GLint tex, dst_rect, uv_affine_x, uv_affine_y, solid_color, radii, extra;
	} u_rounding;
	struct {
		GLint tex, mask_tex, src_rect;
	} u_region_mask;
	struct {
		GLint resolution, shadow_size, shadow_color, border_radius, inner_size, hole_pos, hole_size;
	} u_shadow;
	struct {
		GLint resolution, size, glow_color, glow_range, glow_power, border_radius;
		GLint gradient_colors, gradient_count, gradient_angle;
		GLint gradient2_colors, gradient2_count, gradient2_angle;
		GLint gradient_lerp;
	} u_glow;
	uint8_t *readback_pixels;
	size_t readback_pixels_size;

	GLuint screen_shader_prog;
	GLint screen_shader_u_tex;
	GLint screen_shader_u_resolution;
	GLint screen_shader_u_time;

	GLuint vbo;
	GLint attr_pos;

	const struct wlr_drm_format *render_fmt;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
};

static struct gles2_data *g = NULL;

static bool egl_make_current(void) {
	return eglMakeCurrent(g->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, g->egl_context) == EGL_TRUE;
}

static void egl_unset_current(void) {
	eglMakeCurrent(g->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

static GLuint compile_shader(GLenum type, const char *src) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		GLsizei len = 0;
		glGetShaderInfoLog(s, sizeof(log), &len, log);
		const char *shader_type = (type == GL_VERTEX_SHADER) ? "vertex" : "fragment";
		wlr_log(WLR_ERROR, "%s shader compilation error: %.*s", shader_type, len, log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static GLuint link_program(const char *frag_src) {
	GLuint vert = compile_shader(GL_VERTEX_SHADER, gl_effect_tex_vert_src);
	GLuint frag = compile_shader(GL_FRAGMENT_SHADER, frag_src);
	if (!vert || !frag) {
		glDeleteShader(vert);
		glDeleteShader(frag);
		return 0;
	}
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vert);
	glAttachShader(prog, frag);
	glBindAttribLocation(prog, 0, "pos");
	glLinkProgram(prog);
	glDeleteShader(vert);
	glDeleteShader(frag);
	GLint ok;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[1024];
		GLsizei len = 0;
		glGetProgramInfoLog(prog, sizeof(log), &len, log);
		wlr_log(WLR_ERROR, "Program linking error: %.*s", len, log);
		glDeleteProgram(prog);
		return 0;
	}
	return prog;
}

static bool create_fbo(int w, int h, GLuint *fbo_out, GLuint *tex_out) {
	GLuint tex, fbo;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	if (status != GL_FRAMEBUFFER_COMPLETE) {
		wlr_log(WLR_ERROR, "FBO incomplete (0x%x)", status);
		glDeleteTextures(1, &tex);
		glDeleteFramebuffers(1, &fbo);
		return false;
	}
	*fbo_out = fbo;
	*tex_out = tex;
	return true;
}

static void destroy_fbo(GLuint *fbo, GLuint *tex) {
	if (*fbo) {
		glDeleteFramebuffers(1, fbo);
		*fbo = 0;
	}
	if (*tex) {
		glDeleteTextures(1, tex);
		*tex = 0;
	}
}

static GLuint gles2_ensure_blur_level(be_output_state_t *state, int i, int w, int h) {
	if (w <= 0 || h <= 0)
		return 0;
	be_buffer_t *lv = &state->blur_levels[i];
	if (lv->native_handle[0] && lv->width == w && lv->height == h)
		return (GLuint)lv->native_handle[0];
	if (lv->native_handle[0])
		destroy_fbo((GLuint *)&lv->native_handle[0], (GLuint *)&lv->native_handle[1]);
	if (!create_fbo(w, h, (GLuint *)&lv->native_handle[0], (GLuint *)&lv->native_handle[1]))
		return 0;
	lv->width = w;
	lv->height = h;
	return (GLuint)lv->native_handle[0];
}

static void gles2_destroy_blur_levels(be_output_state_t *state) {
	for (int i = 0; i < BLUR_MAX_LEVELS; i++)
		destroy_fbo((GLuint *)&state->blur_levels[i].native_handle[0],
			(GLuint *)&state->blur_levels[i].native_handle[1]);
	memset(state->blur_levels, 0, sizeof(state->blur_levels));
}

static void draw_quad(void) {
	glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
	glEnableVertexAttribArray(g->attr_pos);
	glVertexAttribPointer(g->attr_pos, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), NULL);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glDisableVertexAttribArray(g->attr_pos);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// draw the full-screen quad once, or once per scissor box (y-flipped to GL coords).
static void draw_quad_scissored(const pixman_box32_t *scissor, int n_scissor, int h) {
	if (n_scissor > 0 && scissor) {
		glEnable(GL_SCISSOR_TEST);
		for (int i = 0; i < n_scissor; i++) {
			glScissor(scissor[i].x1, h - scissor[i].y2, scissor[i].x2 - scissor[i].x1,
				scissor[i].y2 - scissor[i].y1);
			draw_quad();
		}
		glDisable(GL_SCISSOR_TEST);
	} else {
		draw_quad();
	}
}

static void gles2_draw_begin(GLuint dst_fbo, GLuint src_tex, GLenum target, GLuint prog,
		GLint tex_uniform, int w, int h) {
	glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
	glViewport(0, 0, w, h);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(target, src_tex);
	glUseProgram(prog);
	if (tex_uniform >= 0)
		glUniform1i(tex_uniform, 0);
}

static void gles2_draw_end(int h, const pixman_box32_t *scissor, int n_scissor, bool flush) {
	draw_quad_scissored(scissor, n_scissor, h);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	if (flush)
		glFlush();
}

static void blur_pass(GLuint src_tex, GLuint dst_fbo, int w, int h, int pass_index,
		struct be_blur_params *p, const pixman_box32_t *scissor, int n_scissor) {
	gles2_draw_begin(dst_fbo, src_tex, GL_TEXTURE_2D, g->prog_kawase, g->u_kawase.tex, w, h);

	glUniform2f(g->u_kawase.halfpixel, 0.5f / (float)w, 0.5f / (float)h);
	glUniform1f(g->u_kawase.offset, p->radius * (float)(pass_index + 1));
	if (g->u_kawase.noise_strength >= 0)
		glUniform1f(g->u_kawase.noise_strength, p->noise_strength);
	if (g->u_kawase.vibrancy >= 0)
		glUniform1f(g->u_kawase.vibrancy, p->vibrancy);
	if (g->u_kawase.vibrancy_darkness >= 0)
		glUniform1f(g->u_kawase.vibrancy_darkness, p->vibrancy_darkness);
	if (g->u_kawase.brightness >= 0)
		glUniform1f(g->u_kawase.brightness, p->brightness);
	if (g->u_kawase.contrast >= 0)
		glUniform1f(g->u_kawase.contrast, p->contrast);

	gles2_draw_end(h, scissor, n_scissor, true);
}

static void refraction_pass(GLuint src_tex, GLuint dst_fbo, int w, int h, struct be_blur_params *p,
		int refraction_mode, const pixman_box32_t *scissor, int n_scissor) {
	gles2_draw_begin(dst_fbo, src_tex, GL_TEXTURE_2D, g->prog_refraction, g->u_refraction.tex, w, h);

	if (g->u_refraction.offset >= 0)
		glUniform1f(g->u_refraction.offset, p->refraction_offset);
	if (g->u_refraction.halfpixel >= 0)
		glUniform2f(g->u_refraction.halfpixel, 0.5f / (float)w, 0.5f / (float)h);
	if (g->u_refraction.refraction_rect_size >= 0)
		glUniform2f(g->u_refraction.refraction_rect_size, (float)w, (float)h);

	float max_edge = 0.5f * (float)((w < h) ? w : h);
	float edge = p->refraction_edge_size_px;
	if (edge > max_edge)
		edge = max_edge;
	if (edge < 0.0f)
		edge = 0.0f;
	if (g->u_refraction.refraction_edge_size_pixels >= 0)
		glUniform1f(g->u_refraction.refraction_edge_size_pixels, edge);

	float max_corner = 0.5f * (float)((w < h) ? w : h);
	float corner = p->refraction_corner_radius_px;
	if (corner > max_corner)
		corner = max_corner;
	if (corner < 0.0f)
		corner = 0.0f;
	if (g->u_refraction.refraction_corner_radius_pixels >= 0)
		glUniform1f(g->u_refraction.refraction_corner_radius_pixels, corner);

	float strength_norm = p->refraction_strength / 30.0f;
	if (strength_norm < 0.0f)
		strength_norm = 0.0f;
	if (strength_norm > 1.0f)
		strength_norm = 1.0f;
	if (g->u_refraction.refraction_strength >= 0)
		glUniform1f(g->u_refraction.refraction_strength, strength_norm);

	if (g->u_refraction.refraction_normal_pow >= 0)
		glUniform1f(g->u_refraction.refraction_normal_pow, p->refraction_normal_pow);

	float fringing = p->refraction_rgb_fringing;
	if (fringing < 0.0f)
		fringing = 0.0f;
	if (fringing > 1.0f)
		fringing = 1.0f;
	if (g->u_refraction.refraction_RGB_fringing >= 0)
		glUniform1f(g->u_refraction.refraction_RGB_fringing, fringing);

	if (g->u_refraction.refraction_texture_repeat_mode >= 0)
		glUniform1i(g->u_refraction.refraction_texture_repeat_mode, p->refraction_texture_repeat_mode);

	if (g->u_refraction.refraction_mode >= 0)
		glUniform1i(g->u_refraction.refraction_mode, refraction_mode);

	gles2_draw_end(h, scissor, n_scissor, false);
}

static void box_pass_dir(GLuint prog, GLuint src_tex, GLuint dst_fbo, int w, int h,
		struct be_blur_params *p, const pixman_box32_t *scissor, int n_scissor) {
	gles2_draw_begin(dst_fbo, src_tex, GL_TEXTURE_2D, prog, g->u_box.tex, w, h);
	glUniform2f(g->u_box.texel_size, 1.0f / w, 1.0f / h);
	glUniform1f(g->u_box.radius, p->radius);
	if (g->u_box.vibrancy >= 0)
		glUniform1f(g->u_box.vibrancy, p->vibrancy);
	if (g->u_box.vibrancy_darkness >= 0)
		glUniform1f(g->u_box.vibrancy_darkness, p->vibrancy_darkness);
	if (g->u_box.brightness >= 0)
		glUniform1f(g->u_box.brightness, p->brightness);
	if (g->u_box.contrast >= 0)
		glUniform1f(g->u_box.contrast, p->contrast);
	gles2_draw_end(h, scissor, n_scissor, true);
}

static void box_pass(GLuint src_tex, GLuint ping_fbo, GLuint ping_tex, GLuint pong_fbo, int w, int h,
		struct be_blur_params *p, const pixman_box32_t *scissor, int n_scissor) {
	box_pass_dir(g->prog_box_h, src_tex, ping_fbo, w, h, p, scissor, n_scissor);
	box_pass_dir(g->prog_box_v, ping_tex, pong_fbo, w, h, p, scissor, n_scissor);
}

static void gaussian_pass_dir(GLuint prog, GLuint src_tex, GLuint dst_fbo, int w, int h,
		struct be_blur_params *p, const pixman_box32_t *scissor, int n_scissor) {
	gles2_draw_begin(dst_fbo, src_tex, GL_TEXTURE_2D, prog, g->u_gauss.tex, w, h);
	glUniform2f(g->u_gauss.texel_size, 1.0f / w, 1.0f / h);
	glUniform1f(g->u_gauss.radius, p->radius);
	if (g->u_gauss.vibrancy >= 0)
		glUniform1f(g->u_gauss.vibrancy, p->vibrancy);
	if (g->u_gauss.vibrancy_darkness >= 0)
		glUniform1f(g->u_gauss.vibrancy_darkness, p->vibrancy_darkness);
	if (g->u_gauss.brightness >= 0)
		glUniform1f(g->u_gauss.brightness, p->brightness);
	if (g->u_gauss.contrast >= 0)
		glUniform1f(g->u_gauss.contrast, p->contrast);
	gles2_draw_end(h, scissor, n_scissor, true);
}

static void gaussian_pass(GLuint src_tex, GLuint ping_fbo, GLuint ping_tex, GLuint pong_fbo, int w,
		int h, struct be_blur_params *p, const pixman_box32_t *scissor, int n_scissor) {
	gaussian_pass_dir(g->prog_gauss_h, src_tex, ping_fbo, w, h, p, scissor, n_scissor);
	gaussian_pass_dir(g->prog_gauss_v, ping_tex, pong_fbo, w, h, p, scissor, n_scissor);
}

static bool gles2_init(struct wlr_renderer *r, struct wlr_allocator *a) {
	g = calloc(1, sizeof(struct gles2_data));
	if (!g)
		return false;

	if (!wlr_renderer_is_gles2(r)) {
		wlr_log(WLR_INFO, "Renderer is not GLES2");
		free(g);
		g = NULL;
		return false;
	}

	struct wlr_egl *egl = wlr_gles2_renderer_get_egl(r);
	g->egl_display = wlr_egl_get_display(egl);
	g->egl_context = wlr_egl_get_context(egl);
	g->renderer = r;
	g->allocator = a;

	{
		const struct wlr_drm_format_set *fmts = wlr_renderer_get_render_formats(r);
		g->render_fmt = fmts ? wlr_drm_format_set_get(fmts, DRM_FORMAT_ARGB8888) : NULL;
		if (!g->render_fmt)
			g->render_fmt = fmts ? wlr_drm_format_set_get(fmts, DRM_FORMAT_XRGB8888) : NULL;
		if (!g->render_fmt) {
			wlr_log(WLR_ERROR, "Failed to find a suitable DRM render format");
			free(g);
			g = NULL;
			return false;
		}
	}

	if (!egl_make_current()) {
		wlr_log(WLR_ERROR, "Failed to make EGL context current");
		free(g);
		g = NULL;
		return false;
	}

	g->prog_kawase = link_program(gl_blur_kawase_frag_src);
	g->prog_blur_down = link_program(gl_blur_down_frag_src);
	g->prog_blur_up = link_program(gl_blur_up_frag_src);
	g->prog_gauss_h = link_program(gl_blur_gauss_h_frag_src);
	g->prog_gauss_v = link_program(gl_blur_gauss_v_frag_src);
	g->prog_box_h = link_program(gl_blur_box_h_frag_src);
	g->prog_box_v = link_program(gl_blur_box_v_frag_src);
	g->prog_blit = link_program(gl_blit_frag_src);
	g->prog_mica_tint = link_program(gl_blur_mica_frag_src);
	g->prog_acrylic_tint = link_program(gl_blur_acrylic_frag_src);
	g->prog_refraction = link_program(gl_blur_refraction_frag_src);
	g->prog_ext_blit = link_program(gl_ext_blit_frag_src);
	g->prog_border = link_program(gl_border_frag_src);
	g->prog_rounding = link_program(gl_rounding_frag_src);
	g->prog_rounding_ext = link_program(gl_rounding_ext_frag_src);
	g->prog_region_mask = link_program(gl_region_mask_frag_src);
	g->prog_corner_mask = link_program(gl_border_corner_mask_frag_src);
	g->prog_shadow = link_program(gl_shadow_frag_src);
	g->prog_glow = link_program(gl_glow_frag_src);

	if (!g->prog_kawase || !g->prog_blur_down || !g->prog_blur_up || !g->prog_gauss_h ||
			!g->prog_gauss_v || !g->prog_box_h || !g->prog_box_v || !g->prog_blit || !g->prog_mica_tint ||
			!g->prog_acrylic_tint || !g->prog_refraction) {
		wlr_log(WLR_ERROR, "One or more required shaders failed to compile");
		egl_unset_current();
		free(g);
		g = NULL;
		return false;
	}

	g->u_kawase.tex = glGetUniformLocation(g->prog_kawase, "tex");
	g->u_kawase.halfpixel = glGetUniformLocation(g->prog_kawase, "halfpixel");
	g->u_kawase.offset = glGetUniformLocation(g->prog_kawase, "offset");
	g->u_kawase.noise_strength = glGetUniformLocation(g->prog_kawase, "noise_strength");
	g->u_kawase.vibrancy = glGetUniformLocation(g->prog_kawase, "vibrancy");
	g->u_kawase.vibrancy_darkness = glGetUniformLocation(g->prog_kawase, "vibrancy_darkness");
	g->u_kawase.brightness = glGetUniformLocation(g->prog_kawase, "brightness");
	g->u_kawase.contrast = glGetUniformLocation(g->prog_kawase, "contrast");

	g->u_blur_down.tex = glGetUniformLocation(g->prog_blur_down, "tex");
	g->u_blur_down.halfpixel = glGetUniformLocation(g->prog_blur_down, "halfpixel");
	g->u_blur_down.offset = glGetUniformLocation(g->prog_blur_down, "offset");

	g->u_blur_up.tex = glGetUniformLocation(g->prog_blur_up, "tex");
	g->u_blur_up.halfpixel = glGetUniformLocation(g->prog_blur_up, "halfpixel");
	g->u_blur_up.offset = glGetUniformLocation(g->prog_blur_up, "offset");
	g->u_blur_up.adjust = glGetUniformLocation(g->prog_blur_up, "adjust");
	g->u_blur_up.saturation = glGetUniformLocation(g->prog_blur_up, "saturation");
	g->u_blur_up.noise_strength = glGetUniformLocation(g->prog_blur_up, "noise_strength");
	g->u_blur_up.vibrancy = glGetUniformLocation(g->prog_blur_up, "vibrancy");
	g->u_blur_up.vibrancy_darkness = glGetUniformLocation(g->prog_blur_up, "vibrancy_darkness");
	g->u_blur_up.brightness = glGetUniformLocation(g->prog_blur_up, "brightness");
	g->u_blur_up.contrast = glGetUniformLocation(g->prog_blur_up, "contrast");

	g->u_gauss.tex = glGetUniformLocation(g->prog_gauss_h, "tex");
	g->u_gauss.texel_size = glGetUniformLocation(g->prog_gauss_h, "texel_size");
	g->u_gauss.radius = glGetUniformLocation(g->prog_gauss_h, "radius");
	g->u_gauss.vibrancy = glGetUniformLocation(g->prog_gauss_h, "vibrancy");
	g->u_gauss.vibrancy_darkness = glGetUniformLocation(g->prog_gauss_h, "vibrancy_darkness");
	g->u_gauss.brightness = glGetUniformLocation(g->prog_gauss_h, "brightness");
	g->u_gauss.contrast = glGetUniformLocation(g->prog_gauss_h, "contrast");

	g->u_box.tex = glGetUniformLocation(g->prog_box_h, "tex");
	g->u_box.texel_size = glGetUniformLocation(g->prog_box_h, "texel_size");
	g->u_box.radius = glGetUniformLocation(g->prog_box_h, "radius");
	g->u_box.vibrancy = glGetUniformLocation(g->prog_box_h, "vibrancy");
	g->u_box.vibrancy_darkness = glGetUniformLocation(g->prog_box_h, "vibrancy_darkness");
	g->u_box.brightness = glGetUniformLocation(g->prog_box_h, "brightness");
	g->u_box.contrast = glGetUniformLocation(g->prog_box_h, "contrast");

	g->u_blit.tex = glGetUniformLocation(g->prog_blit, "tex");

	if (g->prog_ext_blit)
		g->u_ext_blit.tex = glGetUniformLocation(g->prog_ext_blit, "tex");

	g->u_mica.tex = glGetUniformLocation(g->prog_mica_tint, "tex");
	g->u_mica.tint = glGetUniformLocation(g->prog_mica_tint, "tint");
	g->u_mica.tint_strength = glGetUniformLocation(g->prog_mica_tint, "tint_strength");

	g->u_acrylic.tex = glGetUniformLocation(g->prog_acrylic_tint, "tex");
	g->u_acrylic.tint = glGetUniformLocation(g->prog_acrylic_tint, "tint");
	g->u_acrylic.tint_strength = glGetUniformLocation(g->prog_acrylic_tint, "tint_strength");
	g->u_acrylic.noise_strength = glGetUniformLocation(g->prog_acrylic_tint, "noise_strength");
	g->u_acrylic.resolution = glGetUniformLocation(g->prog_acrylic_tint, "resolution");
	g->u_acrylic.light_anchor = glGetUniformLocation(g->prog_acrylic_tint, "light_anchor");

	g->u_refraction.tex = glGetUniformLocation(g->prog_refraction, "tex");
	g->u_refraction.offset = glGetUniformLocation(g->prog_refraction, "offset");
	g->u_refraction.halfpixel = glGetUniformLocation(g->prog_refraction, "halfpixel");
	g->u_refraction.refraction_rect_size = glGetUniformLocation(g->prog_refraction,
		"refraction_rect_size");
	g->u_refraction.refraction_edge_size_pixels = glGetUniformLocation(g->prog_refraction,
		"refraction_edge_size_pixels");
	g->u_refraction.refraction_corner_radius_pixels = glGetUniformLocation(g->prog_refraction,
		"refraction_corner_radius_pixels");
	g->u_refraction.refraction_strength = glGetUniformLocation(g->prog_refraction,
		"refraction_strength");
	g->u_refraction.refraction_normal_pow = glGetUniformLocation(g->prog_refraction,
		"refraction_normal_pow");
	g->u_refraction.refraction_RGB_fringing = glGetUniformLocation(g->prog_refraction,
		"refraction_RGB_fringing");
	g->u_refraction.refraction_texture_repeat_mode = glGetUniformLocation(g->prog_refraction,
		"refraction_texture_repeat_mode");
	g->u_refraction.refraction_mode = glGetUniformLocation(g->prog_refraction, "refraction_mode");

	if (g->prog_border) {
		g->u_border.resolution = glGetUniformLocation(g->prog_border, "resolution");
		g->u_border.border_radius = glGetUniformLocation(g->prog_border, "border_radius");
		g->u_border.inner_rect = glGetUniformLocation(g->prog_border, "inner_rect");
		g->u_border.inner_size = glGetUniformLocation(g->prog_border, "inner_size");
		g->u_border.inner_radius = glGetUniformLocation(g->prog_border, "inner_radius");
		g->u_border.border_color = glGetUniformLocation(g->prog_border, "border_color");
		g->u_border.scale = glGetUniformLocation(g->prog_border, "scale");
		g->u_border.gradient_colors = glGetUniformLocation(g->prog_border, "gradient_colors");
		g->u_border.gradient_count = glGetUniformLocation(g->prog_border, "gradient_count");
		g->u_border.gradient_angle = glGetUniformLocation(g->prog_border, "gradient_angle");
		g->u_border.gradient2_colors = glGetUniformLocation(g->prog_border, "gradient2_colors");
		g->u_border.gradient2_count = glGetUniformLocation(g->prog_border, "gradient2_count");
		g->u_border.gradient2_angle = glGetUniformLocation(g->prog_border, "gradient2_angle");
		g->u_border.gradient_lerp = glGetUniformLocation(g->prog_border, "gradient_lerp");
	}
	if (g->prog_rounding) {
		g->u_rounding.tex = glGetUniformLocation(g->prog_rounding, "tex");
		g->u_rounding.dst_rect = glGetUniformLocation(g->prog_rounding, "dst_rect");
		g->u_rounding.uv_affine_x = glGetUniformLocation(g->prog_rounding, "uv_affine_x");
		g->u_rounding.uv_affine_y = glGetUniformLocation(g->prog_rounding, "uv_affine_y");
		g->u_rounding.solid_color = glGetUniformLocation(g->prog_rounding, "solid_color");
		g->u_rounding.radii = glGetUniformLocation(g->prog_rounding, "radii");
		g->u_rounding.extra = glGetUniformLocation(g->prog_rounding, "extra");
	}
	if (g->prog_region_mask) {
		g->u_region_mask.tex = glGetUniformLocation(g->prog_region_mask, "tex");
		g->u_region_mask.mask_tex = glGetUniformLocation(g->prog_region_mask, "mask_tex");
		g->u_region_mask.src_rect = glGetUniformLocation(g->prog_region_mask, "src_rect");
	}
	if (g->prog_corner_mask) {
		g->u_corner_mask.tex = glGetUniformLocation(g->prog_corner_mask, "tex");
		g->u_corner_mask.win_pos_uv = glGetUniformLocation(g->prog_corner_mask, "win_pos_uv");
		g->u_corner_mask.win_size_uv = glGetUniformLocation(g->prog_corner_mask, "win_size_uv");
		g->u_corner_mask.win_size_px = glGetUniformLocation(g->prog_corner_mask, "win_size_px");
		g->u_corner_mask.border_radius_px = glGetUniformLocation(g->prog_corner_mask, "border_radius_px");
		g->u_corner_mask.scale = glGetUniformLocation(g->prog_corner_mask, "scale");
		g->u_corner_mask.bg_pos_uv = glGetUniformLocation(g->prog_corner_mask, "bg_pos_uv");
		g->u_corner_mask.bg_size_uv = glGetUniformLocation(g->prog_corner_mask, "bg_size_uv");
	}
	if (g->prog_glow) {
		g->u_glow.resolution = glGetUniformLocation(g->prog_glow, "resolution");
		g->u_glow.size = glGetUniformLocation(g->prog_glow, "size");
		g->u_glow.glow_color = glGetUniformLocation(g->prog_glow, "glow_color");
		g->u_glow.glow_range = glGetUniformLocation(g->prog_glow, "glow_range");
		g->u_glow.glow_power = glGetUniformLocation(g->prog_glow, "glow_power");
		g->u_glow.border_radius = glGetUniformLocation(g->prog_glow, "border_radius");
		g->u_glow.gradient_colors = glGetUniformLocation(g->prog_glow, "gradient_colors");
		g->u_glow.gradient_count = glGetUniformLocation(g->prog_glow, "gradient_count");
		g->u_glow.gradient_angle = glGetUniformLocation(g->prog_glow, "gradient_angle");
		g->u_glow.gradient2_colors = glGetUniformLocation(g->prog_glow, "gradient2_colors");
		g->u_glow.gradient2_count = glGetUniformLocation(g->prog_glow, "gradient2_count");
		g->u_glow.gradient2_angle = glGetUniformLocation(g->prog_glow, "gradient2_angle");
		g->u_glow.gradient_lerp = glGetUniformLocation(g->prog_glow, "gradient_lerp");
	}
	if (g->prog_shadow) {
		g->u_shadow.resolution = glGetUniformLocation(g->prog_shadow, "resolution");
		g->u_shadow.shadow_size = glGetUniformLocation(g->prog_shadow, "shadow_size");
		g->u_shadow.shadow_color = glGetUniformLocation(g->prog_shadow, "shadow_color");
		g->u_shadow.border_radius = glGetUniformLocation(g->prog_shadow, "border_radius");
		g->u_shadow.inner_size = glGetUniformLocation(g->prog_shadow, "inner_size");
		g->u_shadow.hole_pos = glGetUniformLocation(g->prog_shadow, "hole_pos");
		g->u_shadow.hole_size = glGetUniformLocation(g->prog_shadow, "hole_size");
	}

	g->attr_pos = 0;

	static const float quad[] = {
		-1.0f,
		-1.0f,
		1.0f,
		-1.0f,
		-1.0f,
		1.0f,
		1.0f,
		1.0f,
	};
	glGenBuffers(1, &g->vbo);
	glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
	glBindBuffer(GL_ARRAY_BUFFER, 0);

	egl_unset_current();
	wlr_log(WLR_INFO, "Initialised");
	return true;
}

static void gles2_fini(void) {
	if (!g)
		return;
	egl_make_current();
	glFinish();
	glDeleteProgram(g->prog_kawase);
	glDeleteProgram(g->prog_blur_down);
	glDeleteProgram(g->prog_blur_up);
	glDeleteProgram(g->prog_gauss_h);
	glDeleteProgram(g->prog_gauss_v);
	glDeleteProgram(g->prog_box_h);
	glDeleteProgram(g->prog_box_v);
	glDeleteProgram(g->prog_blit);
	glDeleteProgram(g->prog_mica_tint);
	glDeleteProgram(g->prog_acrylic_tint);
	glDeleteProgram(g->prog_refraction);
	if (g->prog_ext_blit)
		glDeleteProgram(g->prog_ext_blit);
	if (g->prog_border)
		glDeleteProgram(g->prog_border);
	if (g->prog_rounding)
		glDeleteProgram(g->prog_rounding);
	if (g->prog_rounding_ext)
		glDeleteProgram(g->prog_rounding_ext);
	if (g->prog_region_mask)
		glDeleteProgram(g->prog_region_mask);
	if (g->region_mask_tex)
		glDeleteTextures(1, &g->region_mask_tex);
	if (g->prog_corner_mask)
		glDeleteProgram(g->prog_corner_mask);
	if (g->prog_shadow)
		glDeleteProgram(g->prog_shadow);
	if (g->prog_glow)
		glDeleteProgram(g->prog_glow);
	if (g->screen_shader_prog)
		glDeleteProgram(g->screen_shader_prog);
	glDeleteBuffers(1, &g->vbo);
	free(g->readback_pixels);
	egl_unset_current();
	g->screen_shader_prog = 0;
	free(g);
	g = NULL;
}

static bool gles2_output_init(be_output_state_t *state, int width, int height, int blur_w,
		int blur_h) {
	(void)width;
	(void)height;
	egl_make_current();
	be_buffer_t *bufs[] = {
		&state->capture,
		&state->combined_capture,
		&state->ping,
		&state->pong,
		&state->blur_scratch,
	};
	bool ok = true;
	for (size_t i = 0; i < sizeof(bufs) / sizeof(bufs[0]); i++) {
		if (!create_fbo(blur_w, blur_h, (GLuint *)&bufs[i]->native_handle[0],
				(GLuint *)&bufs[i]->native_handle[1])) {
			ok = false;
			break;
		}
		bufs[i]->width = blur_w;
		bufs[i]->height = blur_h;
		bufs[i]->state = BE_RESOURCE_SHADER_READ;
	}
	if (!ok) {
		for (size_t i = 0; i < sizeof(bufs) / sizeof(bufs[0]); i++)
			destroy_fbo((GLuint *)&bufs[i]->native_handle[0], (GLuint *)&bufs[i]->native_handle[1]);
		egl_unset_current();
		return false;
	}
	state->capture.owned = true;
	state->combined_capture.owned = true;
	state->blur_scratch.owned = true;

	// staging and screen_shader buffers are allocated on first use
	egl_unset_current();
	return true;
}

static bool gles2_ensure_screen_shader(be_output_state_t *state, int width, int height) {
	if (state->screen_shader.native_handle[0] && state->screen_shader.width == width &&
		state->screen_shader.height == height)
		return true;
	// called during a frame, keep the EGL context current
	egl_make_current();
	if (state->screen_shader.native_handle[0])
		destroy_fbo((GLuint *)&state->screen_shader.native_handle[0],
			(GLuint *)&state->screen_shader.native_handle[1]);
	if (!create_fbo(width, height, (GLuint *)&state->screen_shader.native_handle[0],
			(GLuint *)&state->screen_shader.native_handle[1])) {
		wlr_log(WLR_ERROR, "Screen shader FBO creation failed (non-fatal)");
		return false;
	}
	state->screen_shader.width = width;
	state->screen_shader.height = height;
	state->screen_shader.state = BE_RESOURCE_SHADER_READ;
	return true;
}

static void gles2_output_fini(be_output_state_t *state) {
	if (!g)
		return;
	egl_make_current();
	glFinish();
	destroy_fbo((GLuint *)&state->capture.native_handle[0],
		(GLuint *)&state->capture.native_handle[1]);
	destroy_fbo((GLuint *)&state->combined_capture.native_handle[0],
		(GLuint *)&state->combined_capture.native_handle[1]);
	destroy_fbo((GLuint *)&state->ping.native_handle[0], (GLuint *)&state->ping.native_handle[1]);
	destroy_fbo((GLuint *)&state->pong.native_handle[0], (GLuint *)&state->pong.native_handle[1]);
	destroy_fbo((GLuint *)&state->blur_scratch.native_handle[0],
		(GLuint *)&state->blur_scratch.native_handle[1]);
	destroy_fbo((GLuint *)&state->screen_shader.native_handle[0],
		(GLuint *)&state->screen_shader.native_handle[1]);
	destroy_fbo((GLuint *)&state->staging.native_handle[0],
		(GLuint *)&state->staging.native_handle[1]);
	gles2_destroy_blur_levels(state);
	memset(&state->capture, 0, sizeof(state->capture));
	memset(&state->combined_capture, 0, sizeof(state->combined_capture));
	egl_unset_current();
}

static void gles2_output_resize(be_output_state_t *state, int width, int height, int blur_w,
		int blur_h) {
	gles2_output_fini(state);
	if (!gles2_output_init(state, width, height, blur_w, blur_h))
		wlr_log(WLR_ERROR, "Output resize FBO creation failed (non-fatal)");
}

static void gles2_destroy_buffer(struct wlr_buffer *buf, uint64_t native[2]);

static bool gles2_ensure_buffer(struct wlr_buffer **buf, uint64_t native[2], int w, int h,
		struct wlr_renderer *r, struct wlr_allocator *a) {
	if (*buf) {
		if ((*buf)->width == w && (*buf)->height == h)
			return native[0] != 0;
		gles2_destroy_buffer(*buf, native);
	}
	if (!g->render_fmt)
		return false;

	struct wlr_buffer *new_buf = wlr_allocator_create_buffer(a, w, h, g->render_fmt);
	if (!new_buf) {
		wlr_log(WLR_DEBUG, "Alloc create_buffer failed %dx%d", w, h);
		return false;
	}

	GLuint fbo = wlr_gles2_renderer_get_buffer_fbo(r, new_buf);
	if (!fbo) {
		wlr_log(WLR_DEBUG, "Get_buffer_fbo failed %dx%d", w, h);
		wlr_buffer_drop(new_buf);
		return false;
	}

	struct wlr_texture *tex = wlr_texture_from_buffer(r, new_buf);
	if (!tex) {
		wlr_log(WLR_DEBUG, "Texture_from_buffer failed %dx%d", w, h);
		wlr_buffer_drop(new_buf);
		return false;
	}
	struct wlr_gles2_texture_attribs attribs;
	wlr_gles2_texture_get_attribs(tex, &attribs);
	if (!attribs.tex) {
		wlr_log(WLR_DEBUG, "No GL texture attrib %dx%d", w, h);
		wlr_texture_destroy(tex);
		wlr_buffer_drop(new_buf);
		return false;
	}
	// a fresh texture defaults to mipmap filtering and samples black without one.
	// wlroots only sets this on textures it draws itself, which this may never be
	glBindTexture(attribs.target, attribs.tex);
	glTexParameteri(attribs.target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(attribs.target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(attribs.target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(attribs.target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(attribs.target, 0);
	wlr_texture_destroy(tex);

	wlr_buffer_lock(new_buf);
	wlr_buffer_drop(new_buf);
	*buf = new_buf;
	native[0] = (uint64_t)fbo;
	native[1] = (uint64_t)attribs.tex;
	wlr_log(WLR_DEBUG, "Created buf %dx%d, fbo=%lu, tex=%lu", w, h, (unsigned long)fbo,
		(unsigned long)attribs.tex);
	return true;
}

static void gles2_destroy_buffer(struct wlr_buffer *buf, uint64_t native[2]) {
	if (!buf)
		return;
	wlr_buffer_unlock(buf);
	native[0] = native[1] = 0;
}

static void gles2_frame_begin(void) {
	egl_make_current();
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
}

static void gles2_frame_end(void) {
	glFlush();
	egl_unset_current();
}

static void gles2_frame_flush(void) {
	gles2_frame_end();
	gles2_frame_begin();
}

static bool gles2_blit(be_effect_resource_t src, be_effect_resource_t dst, int w, int h,
		const pixman_box32_t *scissor, int n_scissor) {
	if (!be_resource_readable(&src) || !be_resource_valid(&dst)) {
		wlr_log(WLR_DEBUG, "Validation failed src.valid=%d src.state=%d "
			"dst.valid=%d dst.handle=%lu", src.valid, src.state, dst.valid, (unsigned long)dst.handle);
		return false;
	}
	gles2_draw_begin((GLuint)dst.handle, (GLuint)src.handle, GL_TEXTURE_2D, g->prog_blit, g->u_blit.tex,
		w, h);
	gles2_draw_end(h, scissor, n_scissor, true);
	return true;
}

static bool gles2_blur(be_output_state_t *state, be_effect_resource_t src, int src_w, int src_h,
		struct be_blur_params *p, be_effect_resource_t dst, const pixman_box32_t *scissor, int n_scissor,
		be_effect_resource_t *out_resource) {
	if (!be_resource_readable(&src)) {
		wlr_log(WLR_DEBUG, "Src not readable (handle=%lu, valid=%d, state=%d)", (unsigned long)src.handle,
			src.valid, src.state);
		return false;
	}
	uint64_t src_handle = src.handle;

	if (p->passes <= 0 || p->algorithm == BLUR_ALGORITHM_NONE) {
		if (dst.valid) {
			gles2_blit(src, dst, src_w, src_h, NULL, 0);
			if (out_resource)
				*out_resource = (be_effect_resource_t){0};
		} else {
			*out_resource = src;
		}
		return true;
	}

	// full-res dual-kawase pyramid
	if (p->full_res && p->algorithm == BLUR_ALGORITHM_KAWASE) {
		int passes = p->passes > BLUR_MAX_LEVELS ? BLUR_MAX_LEVELS : p->passes;
		GLuint level_fbo[BLUR_MAX_LEVELS];
		GLuint level_tex[BLUR_MAX_LEVELS];
		int lw[BLUR_MAX_LEVELS], lh[BLUR_MAX_LEVELS];
		GLuint cur_tex = (GLuint)src_handle;
		int cur_w = src_w, cur_h = src_h;

		for (int i = 0; i < passes; i++) {
			int dw = cur_w > 1 ? cur_w / 2 : 1;
			int dh = cur_h > 1 ? cur_h / 2 : 1;
			GLuint fbo = gles2_ensure_blur_level(state, i, dw, dh);
			if (!fbo)
				return false;
			level_fbo[i] = fbo;
			level_tex[i] = (GLuint)state->blur_levels[i].native_handle[1];
			lw[i] = dw;
			lh[i] = dh;

			gles2_draw_begin(fbo, cur_tex, GL_TEXTURE_2D, g->prog_blur_down, g->u_blur_down.tex, dw, dh);
			glUniform2f(g->u_blur_down.halfpixel, 0.5f / dw, 0.5f / dh);
			glUniform1f(g->u_blur_down.offset, p->offset);
			gles2_draw_end(dh, NULL, 0, false);

			cur_tex = level_tex[i];
			cur_w = dw;
			cur_h = dh;
		}

		for (int i = passes - 1; i >= 0; i--) {
			bool final = (i == 0);
			int uw = final ? src_w : lw[i - 1];
			int uh = final ? src_h : lh[i - 1];
			GLuint target = final ? (dst.valid ? (GLuint)dst.handle :
				(GLuint)state->blur_scratch.native_handle[0]) : level_fbo[i - 1];

			gles2_draw_begin(target, cur_tex, GL_TEXTURE_2D, g->prog_blur_up, g->u_blur_up.tex, uw, uh);
			glUniform2f(g->u_blur_up.halfpixel, 0.5f / lw[i], 0.5f / lh[i]);
			glUniform1f(g->u_blur_up.offset, p->offset);
			glUniform1f(g->u_blur_up.adjust, final ? 1.0f : 0.0f);
			glUniform1f(g->u_blur_up.saturation, p->saturation);
			glUniform1f(g->u_blur_up.noise_strength, p->noise_strength);
			glUniform1f(g->u_blur_up.vibrancy, p->vibrancy);
			glUniform1f(g->u_blur_up.vibrancy_darkness, p->vibrancy_darkness);
			glUniform1f(g->u_blur_up.brightness, p->brightness);
			glUniform1f(g->u_blur_up.contrast, p->contrast);
			gles2_draw_end(uh, NULL, 0, false);

			if (final)
				cur_tex = dst.valid ? 0 : (GLuint)state->blur_scratch.native_handle[1];
			else
				cur_tex = level_tex[i - 1];
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		// free pyramid levels left over from a previous, deeper blur
		for (int i = passes; i < BLUR_MAX_LEVELS; i++) {
			if (!state->blur_levels[i].native_handle[0])
				continue;
			destroy_fbo((GLuint *)&state->blur_levels[i].native_handle[0],
				(GLuint *)&state->blur_levels[i].native_handle[1]);
			memset(&state->blur_levels[i], 0, sizeof(state->blur_levels[i]));
		}
		glFlush();
		if (out_resource)
			*out_resource = dst.valid ? (be_effect_resource_t){0} : (be_effect_resource_t){
				.handle = (uint64_t)state->blur_scratch.native_handle[1],
				.width = src_w,
				.height = src_h,
				.state = BE_RESOURCE_SHADER_READ,
				.valid = true
			};
		return true;
	}

	int ping = 0;
	GLuint current = (GLuint)src_handle;

	// Keep the captured backdrop in pong so partial damage never mixes with a previous blur.
	GLuint fbo0 = (GLuint)state->ping.native_handle[0];
	GLuint tex0 = (GLuint)state->ping.native_handle[1];
	GLuint fbo1 = (GLuint)state->blur_scratch.native_handle[0];
	GLuint tex1 = (GLuint)state->blur_scratch.native_handle[1];
	if (current == tex0) {
		fbo0 = (GLuint)state->pong.native_handle[0];
		tex0 = (GLuint)state->pong.native_handle[1];
	} else if (current == tex1) {
		fbo1 = (GLuint)state->pong.native_handle[0];
		tex1 = (GLuint)state->pong.native_handle[1];
	}

	for (int i = 0; i < p->passes; i++) {
		bool last = dst.valid && (i == p->passes - 1);
		int pong = ping ^ 1;
		if (p->algorithm == BLUR_ALGORITHM_GAUSSIAN) {
			if (last) {
				gaussian_pass_dir(g->prog_gauss_h, current, fbo0, src_w, src_h, p, scissor, n_scissor);
				gaussian_pass_dir(g->prog_gauss_v, tex0, (GLuint)dst.handle, src_w, src_h, p, scissor,
					n_scissor);
				current = (GLuint)dst.handle;
			} else {
				gaussian_pass(current, fbo0, tex0, fbo1, src_w, src_h, p, scissor, n_scissor);
				current = tex1;
			}
		} else if (p->algorithm == BLUR_ALGORITHM_BOX) {
			if (last) {
				box_pass_dir(g->prog_box_h, current, fbo0, src_w, src_h, p, scissor, n_scissor);
				box_pass_dir(g->prog_box_v, tex0, (GLuint)dst.handle, src_w, src_h, p, scissor, n_scissor);
				current = (GLuint)dst.handle;
			} else {
				box_pass(current, fbo0, tex0, fbo1, src_w, src_h, p, scissor, n_scissor);
				current = tex1;
			}
		} else if (p->algorithm == BLUR_ALGORITHM_REFRACTION ||
				p->algorithm == BLUR_ALGORITHM_LENS_REFRACTION) {
			int mode = (p->algorithm == BLUR_ALGORITHM_LENS_REFRACTION) ? 1 : 0;
			refraction_pass(current, last ? (GLuint)dst.handle : (pong ? fbo1 : fbo0), src_w, src_h, p, mode,
				scissor, n_scissor);
			current = last ? (GLuint)dst.handle : (pong ? tex1 : tex0);
			ping = pong;
		} else {
			blur_pass(current, last ? (GLuint)dst.handle : (ping ? fbo1 : fbo0), src_w, src_h, i, p, scissor,
				n_scissor);
			current = last ? (GLuint)dst.handle : (ping ? tex1 : tex0);
			ping ^= 1;
		}
	}

	// Copy the source when no pass produced a separate blur texture.
	if (!dst.valid && current == (GLuint)src_handle) {
		gles2_blit((be_effect_resource_t){
			.handle = current,
			.width = src_w,
			.height = src_h,
			.valid = true
		}, be_buffer_target_from_buffer(&state->ping, src.generation), src_w, src_h, NULL, 0);
		current = tex0;
	}

	if (out_resource)
		*out_resource = dst.valid ? (be_effect_resource_t){0} : (be_effect_resource_t){
			.handle = (uint64_t)current,
			.width = src_w,
			.height = src_h,
			.state = BE_RESOURCE_SHADER_READ,
			.valid = true
		};
	return true;
}

static bool gles2_apply_mica_tint(be_output_state_t *state, be_effect_resource_t bg, float tint[4],
		float tint_strength, be_effect_resource_t dst) {
	(void)state;
	if (!dst.valid || !dst.handle)
		return false;
	if (!bg.valid || !bg.handle)
		return false;
	int w = dst.width, h = dst.height;
	gles2_draw_begin((GLuint)dst.handle, (GLuint)bg.handle, GL_TEXTURE_2D, g->prog_mica_tint,
		g->u_mica.tex, w, h);
	glUniform4fv(g->u_mica.tint, 1, tint);
	glUniform1f(g->u_mica.tint_strength, tint_strength);
	gles2_draw_end(h, NULL, 0, false);
	return true;
}

static bool gles2_apply_acrylic(be_output_state_t *state, be_effect_resource_t bg,
		struct be_acrylic_params *p, be_effect_resource_t dst) {
	if (!bg.valid || !bg.handle || !dst.valid || !dst.handle)
		return false;
	uint64_t dst_fbo = dst.handle;
	int w = dst.width, h = dst.height;
	GLuint blurred = (GLuint)bg.handle;
	int blur_w = state->ping.width > 0 ? state->ping.width : w;
	int blur_h = state->ping.height > 0 ? state->ping.height : h;
	if (p->blur_passes > 0) {
		GLuint fbos[2] = {
			(GLuint)state->ping.native_handle[0],
			(GLuint)state->blur_scratch.native_handle[0],
		};
		GLuint texs[2] = {
			(GLuint)state->ping.native_handle[1],
			(GLuint)state->blur_scratch.native_handle[1],
		};
		GLuint current = (GLuint)bg.handle;
		int target = (current == texs[0]) ? 1 : 0;
		for (int i = 0; i < p->blur_passes; i++) {
			blur_pass(current, fbos[target], blur_w, blur_h, i, &(struct be_blur_params){
				.radius = p->blur_radius,
				.brightness = 1.0f,
				.contrast = 1.0f
			}, NULL, 0);
			current = texs[target];
			target ^= 1;
		}
		blurred = current;
	}

	gles2_draw_begin((GLuint)dst_fbo, blurred, GL_TEXTURE_2D, g->prog_acrylic_tint, g->u_acrylic.tex, w,
		h);
	glUniform4fv(g->u_acrylic.tint, 1, p->tint);
	glUniform1f(g->u_acrylic.tint_strength, p->tint_strength);
	glUniform1f(g->u_acrylic.noise_strength, p->noise_strength);
	glUniform2f(g->u_acrylic.resolution, p->res_w, p->res_h);
	glUniform2f(g->u_acrylic.light_anchor, p->light_anchor_x, p->light_anchor_y);
	gles2_draw_end(h, NULL, 0, false);
	return true;
}

static bool gles2_render_shadow(struct be_shadow_params *p, be_effect_resource_t dst) {
	if (!g->prog_shadow || !be_resource_valid(&dst))
		return false;

	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)dst.handle);
	glViewport(0, 0, p->buf_w, p->buf_h);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(g->prog_shadow);

	glUniform2f(g->u_shadow.resolution, (float)p->buf_w, (float)p->buf_h);
	glUniform1f(g->u_shadow.shadow_size, p->shadow_size);
	glUniform4fv(g->u_shadow.shadow_color, 1, p->shadow_color);
	glUniform1f(g->u_shadow.border_radius, p->border_radius);
	glUniform2f(g->u_shadow.inner_size, p->inner_width, p->inner_height);
	glUniform2f(g->u_shadow.hole_pos, p->hole_x, p->hole_y);
	glUniform2f(g->u_shadow.hole_size, p->hole_width, p->hole_height);

	draw_quad();
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return true;
}

static bool gles2_render_glow(struct be_glow_params *p, be_effect_resource_t dst) {
	if (!g->prog_glow || !be_resource_valid(&dst))
		return false;

	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)dst.handle);
	glViewport(0, 0, p->buf_w, p->buf_h);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(g->prog_glow);

	glUniform2f(g->u_glow.resolution, (float)p->buf_w, (float)p->buf_h);
	glUniform2f(g->u_glow.size, p->width, p->height);
	glUniform4fv(g->u_glow.glow_color, 1, p->color);
	glUniform1f(g->u_glow.glow_range, p->range);
	glUniform1f(g->u_glow.glow_power, p->power);
	glUniform1f(g->u_glow.border_radius, p->border_radius);

	if (g->u_glow.gradient_colors >= 0)
		glUniform4fv(g->u_glow.gradient_colors, 10, p->gradient_colors);
	if (g->u_glow.gradient_count >= 0)
		glUniform1i(g->u_glow.gradient_count, p->gradient_count);
	if (g->u_glow.gradient_angle >= 0)
		glUniform1f(g->u_glow.gradient_angle, p->gradient_angle);
	if (g->u_glow.gradient2_colors >= 0)
		glUniform4fv(g->u_glow.gradient2_colors, 10, p->gradient2_colors);
	if (g->u_glow.gradient2_count >= 0)
		glUniform1i(g->u_glow.gradient2_count, p->gradient2_count);
	if (g->u_glow.gradient2_angle >= 0)
		glUniform1f(g->u_glow.gradient2_angle, p->gradient2_angle);
	if (g->u_glow.gradient_lerp >= 0)
		glUniform1f(g->u_glow.gradient_lerp, p->gradient_lerp);

	draw_quad();
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return true;
}

static bool gles2_render_border(struct be_border_params *p, be_effect_resource_t dst) {
	if (!g->prog_border || !be_resource_valid(&dst))
		return false;

	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)dst.handle);
	glViewport(0, 0, p->buf_w, p->buf_h);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(g->prog_border);

	glUniform2f(g->u_border.resolution, p->res_w, p->res_h);
	glUniform1f(g->u_border.border_radius, p->border_radius);
	glUniform2f(g->u_border.inner_rect, p->inner_x, p->inner_y);
	glUniform2f(g->u_border.inner_size, p->inner_w, p->inner_h);
	glUniform1f(g->u_border.inner_radius, p->inner_radius);
	glUniform1f(g->u_border.scale, p->scale);
	glUniform4fv(g->u_border.border_color, 1, p->border_color);

	if (g->u_border.gradient_colors >= 0)
		glUniform4fv(g->u_border.gradient_colors, 10, p->gradient_colors);
	if (g->u_border.gradient_count >= 0)
		glUniform1i(g->u_border.gradient_count, p->gradient_count);
	if (g->u_border.gradient_angle >= 0)
		glUniform1f(g->u_border.gradient_angle, p->gradient_angle);
	if (g->u_border.gradient2_colors >= 0)
		glUniform4fv(g->u_border.gradient2_colors, 10, p->gradient2_colors);
	if (g->u_border.gradient2_count >= 0)
		glUniform1i(g->u_border.gradient2_count, p->gradient2_count);
	if (g->u_border.gradient2_angle >= 0)
		glUniform1f(g->u_border.gradient2_angle, p->gradient2_angle);
	if (g->u_border.gradient_lerp >= 0)
		glUniform1f(g->u_border.gradient_lerp, p->gradient_lerp);

	draw_quad();
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return true;
}

static bool gles2_apply_rounding(be_effect_resource_t dst, struct be_round_params *p) {
	if (!p || !be_resource_valid(&dst) || !p->layers || p->layer_count <= 0)
		return false;
	if (!g->prog_rounding && !g->prog_rounding_ext)
		return false;

	struct wlr_gles2_texture_attribs fallback = {0};
	bool have_fallback = false;
	for (int i = 0; i < p->layer_count; i++) {
		if (p->layers[i].solid || !p->layers[i].tex)
			continue;
		wlr_gles2_texture_get_attribs(p->layers[i].tex, &fallback);
		if (fallback.tex) {
			have_fallback = true;
			break;
		}
	}

	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)dst.handle);
	glViewport(0, 0, p->buf_w, p->buf_h);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_BLEND);
	glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glActiveTexture(GL_TEXTURE0);

	float extra[4] = {
		(float)p->buf_w,
		(float)p->buf_h,
		p->aa,
		0.0f
	};
	bool drew = false;
	for (int i = 0; i < p->layer_count; i++) {
		const struct be_round_layer *layer = &p->layers[i];
		struct wlr_gles2_texture_attribs attrs = fallback;
		bool external = false;
		bool solid = layer->solid || !layer->tex;
		if (!solid) {
			wlr_gles2_texture_get_attribs(layer->tex, &attrs);
			if (!attrs.tex)
				continue;
			external = attrs.target != GL_TEXTURE_2D;
		} else {
			if (!have_fallback)
				continue;
			external = fallback.target != GL_TEXTURE_2D;
		}
		GLuint prog = external ? g->prog_rounding_ext : g->prog_rounding;
		if (!prog)
			continue;

		glBindTexture(attrs.target, attrs.tex);
		glTexParameteri(attrs.target, GL_TEXTURE_MIN_FILTER, solid ? GL_NEAREST : GL_LINEAR);
		glTexParameteri(attrs.target, GL_TEXTURE_MAG_FILTER, solid ? GL_NEAREST : GL_LINEAR);
		glTexParameteri(attrs.target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(attrs.target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glUseProgram(prog);
		if (g->u_rounding.tex >= 0)
			glUniform1i(g->u_rounding.tex, 0);
		if (g->u_rounding.dst_rect >= 0)
			glUniform4fv(g->u_rounding.dst_rect, 1, layer->dst);
		if (g->u_rounding.uv_affine_x >= 0)
			glUniform4fv(g->u_rounding.uv_affine_x, 1, layer->uv_affine);
		float uv_y[4] = {
			layer->uv_affine[4],
			layer->uv_affine[5],
			layer->uv_affine[6],
			external ? 1.0f : 0.0f
		};
		if (g->u_rounding.uv_affine_y >= 0)
			glUniform4fv(g->u_rounding.uv_affine_y, 1, uv_y);
		if (g->u_rounding.solid_color >= 0)
			glUniform4fv(g->u_rounding.solid_color, 1, layer->solid_color);
		if (g->u_rounding.radii >= 0)
			glUniform4fv(g->u_rounding.radii, 1, p->radii);
		extra[3] = solid ? 1.0f : 0.0f;
		if (g->u_rounding.extra >= 0)
			glUniform4fv(g->u_rounding.extra, 1, extra);
		draw_quad();
		drew = true;
	}

	glDisable(GL_BLEND);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return drew;
}

static bool gles2_apply_corner_mask(be_output_state_t *state, be_effect_resource_t dst,
		be_effect_resource_t bg, struct be_corner_mask_params *p) {
	(void)state;
	if (!dst.valid || !dst.handle || !bg.valid || !bg.handle)
		return false;
	if (!g->prog_corner_mask)
		return false;

	uint64_t dst_fbo = dst.handle;
	int dst_w = p->out_w > 0 ? p->out_w : dst.width;
	int dst_h = p->out_h > 0 ? p->out_h : dst.height;

	if (p->pre_blit) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
	} else {
		glDisable(GL_BLEND);
	}

	gles2_draw_begin((GLuint)dst_fbo, (GLuint)bg.handle, GL_TEXTURE_2D, g->prog_corner_mask,
		g->u_corner_mask.tex, dst_w, dst_h);

	if (!p->pre_blit) {
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT);
	}

	glUniform1i(g->u_corner_mask.tex, 0);
	glUniform2f(g->u_corner_mask.win_pos_uv, p->win_u, p->win_v);
	glUniform2f(g->u_corner_mask.win_size_uv, p->win_sw, p->win_sh);
	glUniform2f(g->u_corner_mask.win_size_px, p->win_size_px_w, p->win_size_px_h);
	glUniform1f(g->u_corner_mask.border_radius_px, p->border_radius_px);
	glUniform1f(g->u_corner_mask.scale, p->scale);
	glUniform2f(g->u_corner_mask.bg_pos_uv, p->bg_u, p->bg_v);
	glUniform2f(g->u_corner_mask.bg_size_uv, p->bg_sw, p->bg_sh);
	gles2_draw_end(dst_h, NULL, 0, false);

	if (p->pre_blit)
		glDisable(GL_BLEND);
	return true;
}

static bool gles2_apply_region_mask(be_effect_resource_t dst, be_effect_resource_t src,
		const uint8_t *mask_rgba, int mask_w, int mask_h, struct be_region_mask_params *p) {
	if (!g->prog_region_mask || !be_resource_readable(&src) || !be_resource_valid(&dst) || !mask_rgba ||
		mask_w <= 0 || mask_h <= 0)
		return false;

	if (!g->region_mask_tex) {
		glGenTextures(1, &g->region_mask_tex);
		g->region_mask_w = 0;
		g->region_mask_h = 0;
	}
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, g->region_mask_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	if (g->region_mask_w != mask_w || g->region_mask_h != mask_h) {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, mask_w, mask_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, mask_rgba);
		g->region_mask_w = mask_w;
		g->region_mask_h = mask_h;
	} else {
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, mask_w, mask_h, GL_RGBA, GL_UNSIGNED_BYTE, mask_rgba);
	}

	int w = p->dst_w, h = p->dst_h;
	gles2_draw_begin((GLuint)dst.handle, (GLuint)src.handle, GL_TEXTURE_2D, g->prog_region_mask,
		g->u_region_mask.tex, w, h);
	glUniform1i(g->u_region_mask.mask_tex, 1);
	glUniform4f(g->u_region_mask.src_rect, p->u, p->v, p->su, p->sv);
	gles2_draw_end(h, NULL, 0, false);

	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, 0);
	glActiveTexture(GL_TEXTURE0);
	return true;
}

static bool gles2_apply_screen_shader(be_effect_resource_t src, be_effect_resource_t dst, int w,
		int h, struct be_screen_shader_params *p) {
	if (!g->screen_shader_prog || !be_resource_readable(&src) || !be_resource_valid(&dst))
		return false;

	gles2_draw_begin((GLuint)dst.handle, (GLuint)src.handle, GL_TEXTURE_2D, g->screen_shader_prog,
		g->screen_shader_u_tex, w, h);

	if (g->screen_shader_u_resolution >= 0)
		glUniform2f(g->screen_shader_u_resolution, (float)w * p->scale, (float)h * p->scale);
	if (g->screen_shader_u_time >= 0)
		glUniform1f(g->screen_shader_u_time, p->time);

	gles2_draw_end(h, NULL, 0, false);
	return true;
}

static bool gles2_capture_readback(struct wlr_buffer *capture_buffer, be_output_state_t *state,
		be_effect_resource_t dst, int dst_x, int dst_y, int dst_w, int dst_h, int src_x, int src_y,
		int src_w, int src_h, uint32_t generation, be_effect_resource_t *out_resource) {
	if (!be_resource_valid(&dst))
		return false;
	GLuint dst_fbo = (GLuint)dst.handle;
	GLuint capture_fbo = wlr_gles2_renderer_get_buffer_fbo(g->renderer, capture_buffer);
	if (!capture_fbo) {
		wlr_log(WLR_INFO, "No FBO for capture_readback");
		return false;
	}

	GLuint result_tex = 0;

	glBindFramebuffer(GL_FRAMEBUFFER, capture_fbo);
	GLint attach_type = 0, attach_name = 0;
	glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &attach_type);
	if (attach_type == GL_TEXTURE) {
		glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attach_name);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	GLuint shared_tex = (GLuint)state->capture.native_handle[1];
	if (dst_fbo == (GLuint)state->combined_capture.native_handle[0])
		shared_tex = (GLuint)state->combined_capture.native_handle[1];
	else if (dst_fbo == (GLuint)state->screen_shader.native_handle[0])
		shared_tex = (GLuint)state->screen_shader.native_handle[1];

	if (attach_type == GL_TEXTURE && attach_name > 0 && g->prog_ext_blit) {
		glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
		glViewport(dst_x, dst_y, dst_w, dst_h);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_EXTERNAL_OES, (GLuint)attach_name);
		glUseProgram(g->prog_ext_blit);
		glUniform1i(g->u_ext_blit.tex, 0);
		draw_quad();
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		result_tex = shared_tex;
	} else if (attach_type == GL_TEXTURE && attach_name > 0) {
		glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
		glViewport(dst_x, dst_y, dst_w, dst_h);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, (GLuint)attach_name);
		glUseProgram(g->prog_blit);
		glUniform1i(g->u_blit.tex, 0);
		draw_quad();
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		result_tex = shared_tex;
	} else if (attach_type == GL_RENDERBUFFER) {
		// resize staging texture to match so blit below is a 1:1 copy
		if (state->staging.width != src_w || state->staging.height != src_h) {
			destroy_fbo((GLuint *)&state->staging.native_handle[0],
				(GLuint *)&state->staging.native_handle[1]);
			if (!create_fbo(src_w, src_h, (GLuint *)&state->staging.native_handle[0],
				(GLuint *)&state->staging.native_handle[1]))
				return false;
			state->staging.width = src_w;
			state->staging.height = src_h;
		}

		GLuint staging_tex = (GLuint)state->staging.native_handle[1];
		if (src_w <= 0 || src_h <= 0 || (size_t)src_w > SIZE_MAX / 4 / (size_t)src_h)
			return false;
		size_t buf_size = (size_t)src_w * (size_t)src_h * 4;
		if (buf_size > g->readback_pixels_size) {
			uint8_t *pixels = realloc(g->readback_pixels, buf_size);
			if (!pixels)
				return false;
			g->readback_pixels = pixels;
			g->readback_pixels_size = buf_size;
		}

		// Read through RGBA because NVIDIA rejects copying this renderbuffer into an RGBA texture.
		glBindFramebuffer(GL_FRAMEBUFFER, capture_fbo);
		glReadPixels(src_x, src_y, src_w, src_h, GL_RGBA, GL_UNSIGNED_BYTE, g->readback_pixels);
		glBindTexture(GL_TEXTURE_2D, staging_tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, src_w, src_h, GL_RGBA, GL_UNSIGNED_BYTE,
			g->readback_pixels);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);

		glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
		glViewport(dst_x, dst_y, dst_w, dst_h);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, staging_tex);
		glUseProgram(g->prog_blit);
		glUniform1i(g->u_blit.tex, 0);
		draw_quad();
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		result_tex = shared_tex;
	}

	if (!result_tex) {
		wlr_log(WLR_DEBUG, "No result texture (attach_type=%d, attach_name=%u)", attach_type,
			attach_name);
		return false;
	}
	out_resource->handle = (uint64_t)result_tex;
	out_resource->width = dst_w;
	out_resource->height = dst_h;
	out_resource->state = BE_RESOURCE_SHADER_READ;
	out_resource->generation = generation;
	out_resource->valid = true;
	return true;
}

static bool gles2_compile_screen_shader(const char *frag_src) {
	if (g->screen_shader_prog)
		glDeleteProgram(g->screen_shader_prog);
	g->screen_shader_prog = 0;

	GLuint prog = link_program(frag_src);
	if (!prog)
		return false;

	g->screen_shader_prog = prog;
	g->screen_shader_u_tex = glGetUniformLocation(prog, "tex");
	g->screen_shader_u_resolution = glGetUniformLocation(prog, "resolution");
	g->screen_shader_u_time = glGetUniformLocation(prog, "time");
	return true;
}

static void gles2_destroy_screen_shader(void) {
	if (g->screen_shader_prog) {
		glDeleteProgram(g->screen_shader_prog);
		g->screen_shader_prog = 0;
	}
	g->screen_shader_u_tex = -1;
	g->screen_shader_u_resolution = -1;
	g->screen_shader_u_time = -1;
}

static const char *gles2_get_screen_shader_source(const char *name) {
	if (streq(name, "grayscale"))
		return gl_grayscale_frag_src;
	if (streq(name, "invert"))
		return gl_invert_frag_src;
	if (streq(name, "sepia"))
		return gl_sepia_frag_src;
	if (streq(name, "nightlight"))
		return gl_nightlight_frag_src;
	return NULL;
}

const effects_backend_t gles2_backend = {
	.init = gles2_init,
	.fini = gles2_fini,
	.output_init = gles2_output_init,
	.output_fini = gles2_output_fini,
	.output_resize = gles2_output_resize,
	.ensure_screen_shader = gles2_ensure_screen_shader,
	.ensure_buffer = gles2_ensure_buffer,
	.destroy_buffer = gles2_destroy_buffer,
	.frame_begin = gles2_frame_begin,
	.frame_end = gles2_frame_end,
	.frame_flush = gles2_frame_flush,
	.blit = gles2_blit,
	.blur = gles2_blur,
	.apply_mica_tint = gles2_apply_mica_tint,
	.apply_acrylic = gles2_apply_acrylic,
	.render_shadow = gles2_render_shadow,
	.render_glow = gles2_render_glow,
	.render_border = gles2_render_border,
	.apply_corner_mask = gles2_apply_corner_mask,
	.apply_rounding = gles2_apply_rounding,
	.apply_region_mask = gles2_apply_region_mask,
	.apply_screen_shader = gles2_apply_screen_shader,
	.capture_readback = gles2_capture_readback,
	.get_screen_shader_source = gles2_get_screen_shader_source,
	.compile_screen_shader = gles2_compile_screen_shader,
	.destroy_screen_shader = gles2_destroy_screen_shader,
};
#endif
