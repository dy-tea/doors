#include "animation.h"
#include "borders.h"
#include "decoration.h"
#include "desktop/capture_output.h"
#include "desktop/scene.h"
#include "dim.h"
#include "effects/backend.h"
#include "effects/effects.h"
#include "macros.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/layer.h"
#include "server.h"
#include "str.h"
#include "transaction.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <drm_fourcc.h>
#include <math.h>
#include <pixman.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/backend/interface.h>
#include <wlr/config.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/region.h>

// private wlroots functions
extern bool wlr_renderer_is_pixman(const struct wlr_renderer *wlr_renderer);

#ifdef WLR_HAS_GLES2_RENDERER
extern bool wlr_renderer_is_gles2(const struct wlr_renderer *wlr_renderer);
extern const effects_backend_t gles2_backend;
#endif

#ifdef WLR_HAS_VULKAN_RENDERER
extern bool wlr_renderer_is_vk(const struct wlr_renderer *wlr_renderer);
extern const effects_backend_t vk_backend;
#endif

static const struct wlr_drm_format *s_render_fmt = NULL;

effects_state_t effects_state = {0};
const effects_backend_t *effects_backend = NULL;

const struct wlr_drm_format_set *wlr_renderer_get_render_formats(struct wlr_renderer *renderer);

static struct wlr_swapchain *create_swapchain_sized(int w, int h) {
	const struct wlr_drm_format_set *fmts = wlr_renderer_get_render_formats(server.renderer);
	const struct wlr_drm_format *fmt = fmts ? wlr_drm_format_set_get(fmts, DRM_FORMAT_ARGB8888) : NULL;
	if (!fmt)
		fmt = fmts ? wlr_drm_format_set_get(fmts, DRM_FORMAT_XRGB8888) : NULL;
	if (!fmt) {
		wlr_log(WLR_ERROR, "No render format for capture swapchain");
		return NULL;
	}

	struct wlr_swapchain *swapchain = wlr_swapchain_create(server.allocator, w, h, fmt);
	if (!swapchain)
		wlr_log(WLR_ERROR, "Failed to create %dx%d capture swapchain", w, h);
	return swapchain;
}

static void destroy_capture_swapchains(effects_output_t *ctx) {
	if (ctx->blur_swapchain) {
		wlr_swapchain_destroy(ctx->blur_swapchain);
		ctx->blur_swapchain = NULL;
	}
	if (ctx->full_swapchain) {
		wlr_swapchain_destroy(ctx->full_swapchain);
		ctx->full_swapchain = NULL;
	}
}

static void recreate_capture_swapchains(effects_output_t *ctx, int w, int h) {
	destroy_capture_swapchains(ctx);
	ctx->full_swapchain = create_swapchain_sized(w, h);
	ctx->blur_swapchain = create_swapchain_sized(ctx->blur_w, ctx->blur_h);
}

static bool create_capture_output(effects_output_t *ctx, int width, int height) {
	ctx->capture_scene_output = offscreen_output_create(&ctx->capture_backend, &ctx->capture_output,
		"BLUR");
	if (!ctx->capture_scene_output)
		return false;

	wlr_output_state_init(&ctx->capture_state);
	wlr_output_state_set_enabled(&ctx->capture_state, true);
	wlr_output_state_set_custom_mode(&ctx->capture_state, width, height, 0);

	wlr_log(WLR_INFO, "Created capture output %s", ctx->capture_output->name);
	return true;
}

static void destroy_capture_output(effects_output_t *ctx) {
	offscreen_output_destroy(ctx->capture_backend, ctx->capture_output, ctx->capture_scene_output);
	ctx->capture_scene_output = NULL;
	ctx->capture_output = NULL;
	ctx->capture_backend = NULL;
	wlr_output_state_finish(&ctx->capture_state);
}

static bool ensure_output_buf(struct wlr_buffer **buf_out, uint64_t native[2], int w, int h) {
	return effects_backend->ensure_buffer(buf_out, native, w, h, server.renderer, server.allocator);
}

static bool ensure_sized_buf(struct wlr_buffer **buf_out, uint64_t native[2], int *w_stored,
		int *h_stored, int w, int h) {
	if (*buf_out && *w_stored == w && *h_stored == h)
		return native[0] != 0;

	if (*buf_out)
		effects_destroy_buffer(buf_out, native);

	if (!ensure_output_buf(buf_out, native, w, h))
		return false;

	*w_stored = w;
	*h_stored = h;
	return true;
}

static bool ensure_capacity_buf(struct wlr_buffer **buf_out, uint64_t native[2], int *cap_w,
		int *cap_h, int w, int h) {
	if (w <= 0 || h <= 0)
		return false;
	if (*buf_out && native[0] && *cap_w >= w && *cap_h >= h)
		return true;

	int nw = w + w / 4;
	int nh = h + h / 4;
	if (*cap_w > nw)
		nw = *cap_w;
	if (*cap_h > nh)
		nh = *cap_h;
	// round up so small size steps reuse allocation
	nw = ((nw + 63) / 64) * 64;
	nh = ((nh + 63) / 64) * 64;

	if (*buf_out)
		effects_destroy_buffer(buf_out, native);

	if (!ensure_output_buf(buf_out, native, nw, nh))
		return false;

	*cap_w = nw;
	*cap_h = nh;
	return true;
}

bool effects_init(void) {
	ONCE();
	effects_state = (effects_state_t){0};
	char *renderer_name = NULL;

	// renderer selector
#ifdef WLR_HAS_GLES2_RENDERER
	if (wlr_renderer_is_gles2(server.renderer)) {
		effects_state.backend = &gles2_backend;
		renderer_name = "gles2";
	}
#endif
#ifdef WLR_HAS_VULKAN_RENDERER
	if (renderer_name == NULL && wlr_renderer_is_vk(server.renderer)) {
		effects_state.backend = &vk_backend;
		renderer_name = "vk";
	}
#endif
	if (renderer_name == NULL) {
		if (wlr_renderer_is_pixman(server.renderer)) {
			wlr_log(WLR_INFO, "Pixman renderer detected - blur disabled");
			return false;
		}
		wlr_log(WLR_INFO, "Unknown renderer detected - blur disabled");
		return false;
	}

	effects_backend = effects_state.backend;

	if (!effects_state.backend->init(server.renderer, server.allocator)) {
		wlr_log(WLR_INFO, "Backend init failed - blur disabled");
		return false;
	}

	const struct wlr_drm_format_set *fmts = wlr_renderer_get_render_formats(server.renderer);
	s_render_fmt = fmts ? wlr_drm_format_set_get(fmts, DRM_FORMAT_ARGB8888) : NULL;
	if (!s_render_fmt)
		s_render_fmt = fmts ? wlr_drm_format_set_get(fmts, DRM_FORMAT_XRGB8888) : NULL;
	if (!s_render_fmt) {
		wlr_log(WLR_ERROR, "Failed to find a suitable DRM render format");
		effects_state.backend->fini();
		return false;
	}

	effects_state.available = true;
	wlr_log(WLR_INFO, "Initialised (%s)", renderer_name);
	return true;
}

void effects_fini(void) {
	ONCE();
	if (!effects_state.available)
		return;
	effects_state.backend->fini();
	settings.screen_shader_enabled = false;
	effects_state = (effects_state_t){0};
}

static void blur_output_sizes(int width, int height, int *bw, int *bh) {
	int ds = (settings.blur_full_res &&
		settings.blur_algorithm == BLUR_ALGORITHM_KAWASE) ? 1 : (settings.blur_downsample > 0 ?
		settings.blur_downsample : 1);
	*bw = (width / ds) > 0 ? (width / ds) : 1;
	*bh = (height / ds) > 0 ? (height / ds) : 1;
}

effects_output_t *effects_output_init(int width, int height) {
	if (!effects_state.available)
		return NULL;

	effects_output_t *ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;
	ctx->width = width;
	ctx->height = height;
	blur_output_sizes(width, height, &ctx->blur_w, &ctx->blur_h);
	if (!effects_state.backend->output_init(&ctx->be_state, width, height, ctx->blur_w, ctx->blur_h)) {
		free(ctx);
		return NULL;
	}
	pixman_region32_init(&ctx->scratch_region_a);
	pixman_region32_init(&ctx->scratch_region_b);
	pixman_region32_init(&ctx->scratch_region_c);
	pixman_region32_init(&ctx->damage_logical);
	pixman_region32_init(&ctx->moving_blur_region);
	pixman_region32_init(&ctx->moving_content_region);

	if (!create_capture_output(ctx, width, height)) {
		wlr_log(WLR_ERROR, "Failed to create capture output");
		pixman_region32_fini(&ctx->scratch_region_a);
		pixman_region32_fini(&ctx->scratch_region_b);
		pixman_region32_fini(&ctx->scratch_region_c);
		pixman_region32_fini(&ctx->damage_logical);
		pixman_region32_fini(&ctx->moving_blur_region);
		pixman_region32_fini(&ctx->moving_content_region);
		effects_state.backend->output_fini(&ctx->be_state);
		free(ctx);
		return NULL;
	}

	recreate_capture_swapchains(ctx, width, height);

	if (server.shader_tree) {
		ctx->screen_shader_node = wlr_scene_buffer_create(server.shader_tree, NULL);
		if (ctx->screen_shader_node) {
			// never let the full-screen overlay capture pointer input
			ctx->screen_shader_node->point_accepts_input = scene_buffer_no_input;
			wlr_scene_node_set_enabled(&ctx->screen_shader_node->node, false);
		}
	}

	ctx->mica_dirty = true;
	return ctx;
}

void effects_output_fini(effects_output_t *ctx) {
	if (!ctx)
		return;
	if (effects_state.available)
		effects_state.backend->output_fini(&ctx->be_state);
	effects_destroy_buffer(&ctx->mica_buf, ctx->mica_native);
	effects_destroy_buffer(&ctx->blur_buf, ctx->blur_native);
	effects_destroy_buffer(&ctx->layer_blur_buf, ctx->layer_blur_native);
	effects_destroy_buffer(&ctx->screen_shader_buf, ctx->screen_shader_native);
	if (ctx->screen_shader_node) {
		wlr_scene_node_destroy(&ctx->screen_shader_node->node);
		ctx->screen_shader_node = NULL;
	}
	pixman_region32_fini(&ctx->scratch_region_a);
	pixman_region32_fini(&ctx->scratch_region_b);
	pixman_region32_fini(&ctx->scratch_region_c);
	pixman_region32_fini(&ctx->damage_logical);
	pixman_region32_fini(&ctx->moving_blur_region);
	pixman_region32_fini(&ctx->moving_content_region);
	destroy_capture_output(ctx);
	destroy_capture_swapchains(ctx);
	free(ctx);
}

void effects_output_resize(effects_output_t *ctx, int width, int height) {
	if (!ctx || !effects_state.available)
		return;
	int new_bw, new_bh;
	blur_output_sizes(width, height, &new_bw, &new_bh);

	if (ctx->width == width && ctx->height == height && ctx->blur_w == new_bw && ctx->blur_h == new_bh)
		return;

	effects_state.backend->output_resize(&ctx->be_state, width, height, new_bw, new_bh);

	ctx->width = width;
	ctx->height = height;
	ctx->blur_w = new_bw;
	ctx->blur_h = new_bh;
	ctx->shared_bg_valid = false;
	ctx->combined_bg_valid = false;
	ctx->frame_capture.valid = false;
	ctx->frame_capture.generation = 0;
	ctx->combined_frame_capture.valid = false;
	ctx->combined_frame_capture.generation = 0;
	wlr_output_state_set_custom_mode(&ctx->capture_state, width, height, 0);
	recreate_capture_swapchains(ctx, width, height);

	effects_destroy_buffer(&ctx->mica_buf, ctx->mica_native);
	effects_destroy_buffer(&ctx->blur_buf, ctx->blur_native);
	ctx->blur_gen = 0;
	effects_destroy_buffer(&ctx->layer_blur_buf, ctx->layer_blur_native);
	ctx->layer_blur_gen = 0;
	effects_destroy_buffer(&ctx->screen_shader_buf, ctx->screen_shader_native);

	ctx->mica_src_valid = false;
	pixman_region32_clear(&ctx->moving_blur_region);
	pixman_region32_clear(&ctx->moving_content_region);

	// free per-toplevel blur/acrylic buffers since output dimensions changed
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (tl->blur) {
			effects_destroy_buffer(&tl->blur->blur_buf, tl->blur->blur_native);
			tl->blur->blur_buf_cap_w = 0;
			tl->blur->blur_buf_cap_h = 0;
			tl->blur->blur_mask_valid = false;
			tl->blur->blur_mask_gen = 0;
			tl->blur->last_damage_valid = false;
			effects_destroy_buffer(&tl->blur->acrylic_buf, tl->blur->acrylic_native);
			effects_destroy_buffer(&tl->blur->mica_win_buf, tl->blur->mica_win_native);
			tl->blur->mica_win_cap_w = 0;
			tl->blur->mica_win_cap_h = 0;
			tl->blur->mica_win_valid = false;
		}
		if (tl->rounded) {
			effects_destroy_buffer(&tl->rounded->round_buf, tl->rounded->round_native);
			tl->rounded->round_buf_w = 0;
			tl->rounded->round_buf_h = 0;
			tl->rounded->round_last_frame_valid = false;
			if (tl->rounded->round_overlay)
				wlr_scene_buffer_set_buffer(tl->rounded->round_overlay, NULL);
			tl->rounded->round_dirty = true;
			tl->rounded->round_params_valid = false;
			effects_destroy_buffer(&tl->rounded->border_shader_buf, tl->rounded->border_shader_native);
			tl->rounded->border_shader_buf_w = 0;
			tl->rounded->border_shader_buf_h = 0;
			tl->rounded->border_dirty = true;
			tl->rounded->border_cache_valid = false;
		}
	}

	ctx->mica_dirty = true;
}

void effects_invalidate_mica(effects_output_t *ctx) {
	if (ctx)
		ctx->mica_dirty = true;
}

static bool compute_src_box(output_t *output, const struct wlr_box *r, struct wlr_fbox *src_out,
		int *dw_out, int *dh_out) {
	float bw = (float)output->width;
	float bh = (float)output->height;
	float sx = (float)(r->x - output->lx);
	float sy = (float)(r->y - output->ly);
	float sw = (float)r->width;
	float sh = (float)r->height;

	if (sx < 0.0f) {
		sw += sx;
		sx = 0.0f;
	}
	if (sy < 0.0f) {
		sh += sy;
		sy = 0.0f;
	}
	if (sx >= bw || sy >= bh || sw <= 0.0f || sh <= 0.0f)
		return false;

	if (sx + sw > bw)
		sw = bw - sx;
	if (sy + sh > bh)
		sh = bh - sy;
	if (sw <= 0.0f || sh <= 0.0f)
		return false;

	*src_out = (struct wlr_fbox){
		.x = sx,
		.y = sy,
		.width = sw,
		.height = sh
	};
	*dw_out = (int)sw;
	*dh_out = (int)sh;
	return true;
}

static void hide_workspace_slide_out_tree(output_t *output, node_t *node,
		struct wlr_scene_tree *tree, struct wl_array *hidden_nodes) {
	if (!node || node->output != output || !tree || !tree->node.enabled)
		return;
	if (!animation_node_workspace_slide_out(node))
		return;

	struct wlr_scene_node **hidden = wl_array_add(hidden_nodes, sizeof(*hidden));
	if (!hidden)
		return;

	*hidden = &tree->node;
	wlr_scene_node_set_enabled(*hidden, false);
}

static struct wlr_box get_client_rect(view_t *tl);
static struct wlr_box get_animated_client_rect(view_t *tl);
static struct wlr_box get_animated_visible_rect(view_t *tl);

// union of rects hidden during shared backdrop capture
static void collect_hidden_blur_rects(output_t *output, pixman_region32_t *out,
	bool include_toplevels);

// returns true when the damaged area reaches any visible surface that is not
// hidden during the backdrop capture
static bool damage_reaches_visible_surface(output_t *output, effects_output_t *ctx,
	pixman_region32_t *damage, bool hide_blur_toplevels);

// scene setters that no-op when the value is unchanged
static void scene_set_pos_guarded(struct wlr_scene_node *n, int x, int y) {
	if (n->x == x && n->y == y)
		return;
	wlr_scene_node_set_position(n, x, y);
}

static void scene_set_source_box_guarded(struct wlr_scene_buffer *b, struct wlr_fbox *box) {
	if (b->src_box.x == box->x && b->src_box.y == box->y && b->src_box.width == box->width &&
		b->src_box.height == box->height)
		return;
	wlr_scene_buffer_set_source_box(b, box);
}

static void scene_set_dest_size_guarded(struct wlr_scene_buffer *b, int w, int h) {
	if (b->dst_width == w && b->dst_height == h)
		return;
	wlr_scene_buffer_set_dest_size(b, w, h);
}

static bool view_is_shown(const view_t *tl) {
	return tl && tl->node && tl->node->client && tl->node->client->flags.shown;
}

static bool view_on_output(const view_t *tl, const output_t *output) {
	return view_is_shown(tl) && tl->node->output == output;
}

// show full source buffer in rect of scene buffer node
static void scene_buffer_set_frame(struct wlr_scene_buffer *node, struct wlr_buffer *buf, int src_w,
		int src_h, int dst_x, int dst_y, int dst_w, int dst_h) {
	if (node->buffer != buf)
		wlr_scene_buffer_set_buffer(node, buf);
	struct wlr_fbox src = {
		.x = 0,
		.y = 0,
		.width = src_w,
		.height = src_h,
	};
	scene_set_source_box_guarded(node, &src);
	scene_set_dest_size_guarded(node, dst_w, dst_h);
	scene_set_pos_guarded(&node->node, dst_x, dst_y);
}

static bool src_box_fits(const struct wlr_fbox *src, const struct wlr_buffer *buf) {
	return src->x >= 0.0f && src->y >= 0.0f && src->x + src->width <= (float)buf->width &&
		src->y + src->height <= (float)buf->height;
}

// offset needed to clip a rect that starts before output's left or top edge
static int output_clip_offset(const int pos, const int output_origin) {
	return pos < output_origin ? output_origin - pos : 0;
}

// map source box from output coordinates into downscaled blur buffer
static struct wlr_fbox scale_blur_src_box(const struct wlr_fbox src, const effects_output_t *ctx,
		const output_t *output) {
	const float sx = (float)ctx->blur_w / (float)output->width;
	const float sy = (float)ctx->blur_h / (float)output->height;
	return (struct wlr_fbox){
		.x = src.x * sx,
		.y = src.y * sy,
		.width = src.width * sx,
		.height = src.height * sy,
	};
}

// capture scene with all blur/mica/acrylic toplevel scene trees hidden
static be_effect_resource_t capture_backdrop_ex(output_t *output, effects_output_t *ctx,
	bool mica_only, struct wlr_scene_node *hide_node, bool *hide_flag, bool hide_blur_toplevels,
	bool exclude_slide_out, bool *changed);

static be_effect_resource_t capture_backdrop(output_t *output, effects_output_t *ctx, bool mica_only,
		struct wlr_scene_node *hide_node, bool *hide_flag) {
	return capture_backdrop_ex(output, ctx, mica_only, hide_node, hide_flag, true, false, NULL);
}

static be_effect_resource_t capture_backdrop_ex(output_t *output, effects_output_t *ctx,
		bool mica_only, struct wlr_scene_node *hide_node, bool *hide_flag, bool hide_blur_toplevels,
		bool exclude_slide_out, bool *changed) {
	int w = output->width, h = output->height;
	if (changed)
		*changed = false;
	if (!ctx->capture_output || !ctx->capture_scene_output)
		return (be_effect_resource_t){0};
	wlr_scene_output_set_position(ctx->capture_scene_output, output->lx, output->ly);
	if (w <= 0 || h <= 0)
		return (be_effect_resource_t){0};

	struct wlr_box region = {
		0,
		0,
		ctx->blur_w,
		ctx->blur_h
	};
	bool region_capture = false;
	bool force_full = animation_workspace_switch_active(output) ||
		!pixman_region32_empty(&ctx->moving_content_region);
	bool bg_valid = hide_blur_toplevels ? ctx->shared_bg_valid : ctx->combined_bg_valid;
	if (!exclude_slide_out && !mica_only && bg_valid && !force_full) {
		if (!pixman_region32_empty(&ctx->damage_logical)) {
			pixman_region32_copy(&ctx->scratch_region_b, &ctx->damage_logical);
			collect_hidden_blur_rects(output, &ctx->scratch_region_a, hide_blur_toplevels);
			bool reaches_visible = damage_reaches_visible_surface(output, ctx, &ctx->scratch_region_b,
				hide_blur_toplevels);
			pixman_region32_t *cap_rgn = &ctx->scratch_region_b;
			if (!reaches_visible) {
				pixman_region32_subtract(&ctx->scratch_region_c, &ctx->scratch_region_b,
					&ctx->scratch_region_a);
				if (pixman_region32_empty(&ctx->scratch_region_c)) {
					wlr_scene_output_set_position(ctx->capture_scene_output, -0x7fff, -0x7fff);
					if (changed)
						*changed = false;
					if (hide_blur_toplevels ? ctx->frame_capture.valid : ctx->combined_frame_capture.valid)
						return hide_blur_toplevels ? ctx->frame_capture : ctx->combined_frame_capture;
				}
				cap_rgn = &ctx->scratch_region_c;
			}
			wlr_region_scale_xy(cap_rgn, cap_rgn, (float)ctx->blur_w / (float)w,
				(float)ctx->blur_h / (float)h);
			pixman_region32_intersect_rect(cap_rgn, cap_rgn, 0, 0, ctx->blur_w, ctx->blur_h);
			if (!pixman_region32_empty(cap_rgn)) {
				pixman_box32_t *ext = pixman_region32_extents(cap_rgn);
				region = (struct wlr_box){
					ext->x1,
					ext->y1,
					ext->x2 - ext->x1,
					ext->y2 - ext->y1
				};
				region_capture = true;
			}
		}
		if (!region_capture) {
			wlr_scene_output_set_position(ctx->capture_scene_output, -0x7fff, -0x7fff);
			if (changed)
				*changed = false;
			if (hide_blur_toplevels ? ctx->frame_capture.valid : ctx->combined_frame_capture.valid)
				return hide_blur_toplevels ? ctx->frame_capture : ctx->combined_frame_capture;
		}
	}

	struct wl_array hidden_slide_out;
	wl_array_init(&hidden_slide_out);
	if (exclude_slide_out) {
		view_t *tl;
		wl_list_for_each(tl, &server.views, link)
			hide_workspace_slide_out_tree(output, tl->node, tl->scene_tree, &hidden_slide_out);
	}

	if (server.trees[STACK_TOP]->node.enabled)
		wlr_scene_node_set_enabled(&server.trees[STACK_TOP]->node, false);
	if (server.trees[STACK_FULLSCREEN]->node.enabled)
		wlr_scene_node_set_enabled(&server.trees[STACK_FULLSCREEN]->node, false);
	if (server.trees[STACK_OVERLAY]->node.enabled)
		wlr_scene_node_set_enabled(&server.trees[STACK_OVERLAY]->node, false);
	if (server.lock_tree->node.enabled)
		wlr_scene_node_set_enabled(&server.lock_tree->node, false);

	// don't create feedback loop in overview
	struct wlr_scene_tree *overview_tree = overview_get_scene_tree();
	const bool hide_overview = overview_tree != NULL && overview_tree->node.enabled;
	if (hide_overview)
		wlr_scene_node_set_enabled(&overview_tree->node, false);

	if (mica_only) {
		if (server.trees[STACK_TILED]->node.enabled)
			wlr_scene_node_set_enabled(&server.trees[STACK_TILED]->node, false);
		if (server.trees[STACK_FLOATING]->node.enabled)
			wlr_scene_node_set_enabled(&server.trees[STACK_FLOATING]->node, false);
	}

	view_t *tl;
	if (hide_node) {
		*hide_flag = false;
		if (hide_node->enabled) {
			wlr_scene_node_set_enabled(hide_node, false);
			*hide_flag = true;
		}
	} else if (hide_blur_toplevels) {
		wl_list_for_each(tl, &server.views, link) {
			if (!tl->blur)
				continue;
			tl->blur->blur_scene_hidden = false;
			if ((blur_count(tl->blur) > 0 || tl->blur->mica_node || tl->blur->acrylic_node) &&
					tl->scene_tree && tl->scene_tree->node.enabled) {
				wlr_scene_node_set_enabled(&tl->scene_tree->node, false);
				tl->blur->blur_scene_hidden = true;
			}
		}
	}

	// hide blur layer surfaces
	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link) {
			if (blur_pool_count(&ls->blur_pool) > 0 && ls->mapped) {
				ls->blur_scene_hidden = false;
				if (ls->scene_tree->node.enabled) {
					wlr_scene_node_set_enabled(&ls->scene_tree->node, false);
					ls->blur_scene_hidden = true;
				}
			}
		}
	}

	// render the scene directly into a blur-resolution buffer by scaling the capture output down
	struct wlr_output_state cap_state;
	wlr_output_state_init(&cap_state);
	wlr_output_state_set_enabled(&cap_state, true);
	wlr_output_state_set_custom_mode(&cap_state, ctx->blur_w, ctx->blur_h, 0);
	wlr_output_state_set_scale(&cap_state, (float)ctx->blur_w / (float)w);

	if (region_capture)
		wlr_damage_ring_add_box(&ctx->capture_scene_output->damage_ring, &region);
	else
		wlr_damage_ring_add_whole(&ctx->capture_scene_output->damage_ring);
	struct wlr_scene_output_state_options opts = {
		.swapchain = ctx->blur_swapchain,
	};
	bool ok = wlr_scene_output_build_state(ctx->capture_scene_output, &cap_state, &opts);

	if (hide_node) {
		if (*hide_flag)
			wlr_scene_node_set_enabled(hide_node, true);
	} else if (hide_blur_toplevels) {
		wl_list_for_each(tl, &server.views, link)
			if (tl->blur && tl->blur->blur_scene_hidden)
				wlr_scene_node_set_enabled(&tl->scene_tree->node, true);
	}

	// restore blur layer surfaces
	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link)
			if (ls->blur_scene_hidden)
				wlr_scene_node_set_enabled(&ls->scene_tree->node, true);
	}

	struct wlr_scene_node **hidden;
	wl_array_for_each(hidden, &hidden_slide_out)
		wlr_scene_node_set_enabled(*hidden, true);
	wl_array_release(&hidden_slide_out);

	if (!server.trees[STACK_TOP]->node.enabled)
		wlr_scene_node_set_enabled(&server.trees[STACK_TOP]->node, true);
	if (!server.trees[STACK_FULLSCREEN]->node.enabled)
		wlr_scene_node_set_enabled(&server.trees[STACK_FULLSCREEN]->node, true);
	if (!server.trees[STACK_OVERLAY]->node.enabled)
		wlr_scene_node_set_enabled(&server.trees[STACK_OVERLAY]->node, true);
	if (!server.lock_tree->node.enabled)
		wlr_scene_node_set_enabled(&server.lock_tree->node, true);
	if (hide_overview)
		wlr_scene_node_set_enabled(&overview_tree->node, true);
	if (mica_only) {
		if (!server.trees[STACK_TILED]->node.enabled)
			wlr_scene_node_set_enabled(&server.trees[STACK_TILED]->node, true);
		if (!server.trees[STACK_FLOATING]->node.enabled)
			wlr_scene_node_set_enabled(&server.trees[STACK_FLOATING]->node, true);
	}

	wlr_scene_output_set_position(ctx->capture_scene_output, -0x7fff, -0x7fff);

	if (!ok || !cap_state.buffer) {
		wlr_log(WLR_INFO, "No buffer from build_state");
		wlr_output_state_finish(&cap_state);
		return (be_effect_resource_t){0};
	}

	be_effect_resource_t result = {0};
	bool combined_variant = !hide_blur_toplevels;
	be_buffer_t *dst_buf = combined_variant ? &ctx->be_state.combined_capture : &ctx->be_state.capture;
	be_effect_resource_t dst = be_buffer_resource_make(dst_buf->native_handle, dst_buf->width,
		dst_buf->height, 0, BE_RESOURCE_COLOR_ATTACHMENT, 0);
	effects_backend->capture_readback(cap_state.buffer, &ctx->be_state, dst, region.x, region.y,
		region.width, region.height, region.x, region.y, region.width, region.height,
		ctx->backdrop_gen + 1, &result);
	wlr_output_state_finish(&cap_state);

	if (result.valid) {
		if (hide_node) {
			ctx->shared_bg_valid = false;
			ctx->combined_bg_valid = false;
		} else if (combined_variant) {
			ctx->combined_frame_capture = result;
			ctx->combined_bg_valid = !mica_only;
			ctx->backdrop_gen = result.generation;
		} else {
			ctx->frame_capture = result;
			ctx->shared_bg_valid = !mica_only;
			ctx->backdrop_gen = result.generation;
		}
		if (changed)
			*changed = true;
	}

	return result;
}

// captures scene with blur layer surfaces hidden but blur toplevels visible (for layer blur)
static be_effect_resource_t capture_backdrop_combined(output_t *output, effects_output_t *ctx) {
	return capture_backdrop_ex(output, ctx, false, NULL, NULL, false, false, NULL);
}

static bool region_intersects_damage(effects_output_t *ctx, pixman_region32_t *damage, int x, int y,
		int w, int h) {
	if (!damage || w <= 0 || h <= 0 || pixman_region32_empty(damage))
		return false;
	pixman_region32_clear(&ctx->scratch_region_a);
	pixman_region32_union_rect(&ctx->scratch_region_a, &ctx->scratch_region_a, x, y, w, h);
	pixman_region32_intersect(&ctx->scratch_region_b, damage, &ctx->scratch_region_a);
	return !pixman_region32_empty(&ctx->scratch_region_b);
}

static void build_blur_mask_params(view_t *tl, output_t *output, int w, int h, bool pre_blit,
		struct be_corner_mask_params *params) {
	client_t *c = tl->node->client;
	struct wlr_box frame = effects_rounded_frame_rect(tl);
	int bw_i = (c->state == STATE_FULLSCREEN) ? 0 : node_border_width(tl->node);
	float inner_r = (c->border_radius > (float)bw_i) ? c->border_radius - (float)bw_i : 0.0f;
	float frame_u = (float)(frame.x - output->lx) / (float)w;
	float frame_v = (float)(frame.y - output->ly) / (float)h;
	float frame_sw = (float)frame.width / (float)w;
	float frame_sh = (float)frame.height / (float)h;
	memset(params, 0, sizeof(*params));
	params->win_size_px_w = (float)frame.width;
	params->win_size_px_h = (float)frame.height;
	params->border_radius_px = inner_r;
	params->scale = output->wlr_output->scale;
	params->pre_blit = pre_blit;
	if (pre_blit) {
		params->win_u = frame_u;
		params->win_v = frame_v;
		params->win_sw = frame_sw;
		params->win_sh = frame_sh;
		params->bg_sw = 1.0f;
		params->bg_sh = 1.0f;
	} else {
		params->out_w = frame.width;
		params->out_h = frame.height;
		params->win_sw = 1.0f;
		params->win_sh = 1.0f;
		params->bg_u = frame_u;
		params->bg_v = frame_v;
		params->bg_sw = frame_sw;
		params->bg_sh = frame_sh;
	}
}

static void fill_blur_params(struct be_blur_params *bp) {
	*bp = (struct be_blur_params){
		.algorithm = settings.blur_algorithm,
		.passes = settings.blur_passes,
		.radius = settings.blur_radius,
		.full_res = settings.blur_full_res && settings.blur_algorithm == BLUR_ALGORITHM_KAWASE,
		.offset = settings.blur_offset,
		.saturation = settings.blur_saturation,
		.vibrancy = settings.blur_vibrancy,
		.vibrancy_darkness = settings.blur_vibrancy_darkness,
		.noise_strength = settings.blur_noise_strength,
		.brightness = settings.blur_brightness,
		.contrast = settings.blur_contrast,
	};
}

static bool blur_into_retained(effects_output_t *ctx, be_effect_resource_t src,
		struct be_blur_params *bp, uint64_t native[2]) {
	be_effect_resource_t result = {0};
	be_effect_resource_t no_dst = {0};
	if (!effects_backend->blur(&ctx->be_state, src, ctx->blur_w, ctx->blur_h, bp, no_dst, NULL, 0,
		&result) || !result.valid)
		return false;
	be_effect_resource_t dst = be_buffer_resource_make(native, ctx->blur_w, ctx->blur_h, 0,
		BE_RESOURCE_COLOR_ATTACHMENT, 0);
	return effects_backend->blit(result, dst, ctx->blur_w, ctx->blur_h, NULL, 0);
}

static void clear_view_blur_buffers(output_t *output) {
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || blur_count(tl->blur) == 0 || !view_on_output(tl, output))
			continue;
		blur_set_buffer_null(tl->blur);
	}
}

static bool rebuild_live_blur(output_t *output, be_effect_resource_t shared_blurred) {
	effects_output_t *ctx = output->effects;
	int w = output->width, h = output->height;
	bool any = false;

	struct be_blur_params bp;
	fill_blur_params(&bp);
	bp.refraction_strength = settings.refraction_strength;
	bp.refraction_edge_size_px = settings.refraction_edge_size_px;
	bp.refraction_corner_radius_px = settings.refraction_corner_radius_px;
	bp.refraction_normal_pow = settings.refraction_normal_pow;
	bp.refraction_rgb_fringing = settings.refraction_rgb_fringing;
	bp.refraction_texture_repeat_mode = settings.refraction_texture_repeat_mode;
	bp.refraction_offset = settings.refraction_offset;

	if (!(ctx->blur_buf && ctx->blur_native[0] && ctx->blur_gen == ctx->backdrop_gen)) {
		// capture shared background if not provided (fallback for non-damaged frames)
		if (!shared_blurred.valid) {
			shared_blurred = capture_backdrop(output, ctx, false, NULL, NULL);
			if (!shared_blurred.valid) {
				clear_view_blur_buffers(output);
				return false;
			}
		}

		// blur the shared background once and reuse it for every window
		// buffer stays at blur resolution, scene upscales it when drawing
		if (!ensure_sized_buf(&ctx->blur_buf, ctx->blur_native, &ctx->blur_buf_w, &ctx->blur_buf_h,
				ctx->blur_w, ctx->blur_h)) {
			clear_view_blur_buffers(output);
			return false;
		}

		// Blur in RGBA scratch buffers, then copy the finished frame into the retained buffer.
		if (!blur_into_retained(ctx, shared_blurred, &bp, ctx->blur_native)) {
			ctx->blur_gen = 0;
			wlr_log(WLR_ERROR, "Blur pass failed for output %s", output->name);
			return false;
		}
		ctx->blur_gen = ctx->backdrop_gen;
	}
	any = true;

	// only windows with compositor-rounded corners need a per-window buffer
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || blur_count(tl->blur) == 0 || !view_on_output(tl, output))
			continue;

		bool region_dirty = tl->blur->blur_region_dirty;

		client_t *c = tl->node->client;
		bool masked = c->border_radius > 0.0f && c->state != STATE_FULLSCREEN;
		if (!masked) {
			// free the per-window buffer once it's no longer needed
			if (tl->blur->blur_buf)
				effects_destroy_buffer(&tl->blur->blur_buf, tl->blur->blur_native);
			tl->blur->blur_buf_cap_w = 0;
			tl->blur->blur_buf_cap_h = 0;
			tl->blur->blur_mask_valid = false;
			tl->blur->blur_mask_gen = 0;
			tl->blur->blur_region_dirty = false;
			continue;
		}

		struct be_corner_mask_params params;
		build_blur_mask_params(tl, output, w, h, false, &params);

		if (tl->blur->blur_mask_valid && !region_dirty && memcmp(&tl->blur->blur_mask_params, &params,
			sizeof(params)) == 0 && tl->blur->blur_mask_gen == ctx->blur_gen)
			continue;
		tl->blur->blur_region_dirty = false;

		if (params.out_w <= 0 || params.out_h <= 0)
			continue;
		// reuse buffer across animated resizes
		if (!ensure_capacity_buf(&tl->blur->blur_buf, tl->blur->blur_native, &tl->blur->blur_buf_cap_w,
				&tl->blur->blur_buf_cap_h, params.out_w, params.out_h)) {
			blur_set_buffer_null(tl->blur);
			continue;
		}

		be_effect_resource_t win_blur_dst = be_buffer_resource_make(tl->blur->blur_native,
			tl->blur->blur_buf_cap_w, tl->blur->blur_buf_cap_h, 0, BE_RESOURCE_COLOR_ATTACHMENT, 0);
		be_effect_resource_t shared_blur = be_buffer_resource_make(ctx->blur_native, ctx->blur_w,
			ctx->blur_h, 1, BE_RESOURCE_SHADER_READ, ctx->blur_gen);
		effects_backend->apply_corner_mask(&ctx->be_state, win_blur_dst, shared_blur, &params);
		tl->blur->blur_mask_params = params;
		tl->blur->blur_mask_valid = true;
		tl->blur->blur_mask_gen = ctx->blur_gen;
		any = true;
	}
	return any;
}

// clip blur region rect to window frame, relative to frame
static struct wlr_box clip_blur_rect_to_frame(const pixman_box32_t *box, const int rel_x,
		const int rel_y, const struct wlr_box frame) {
	int x0 = rel_x + box->x1;
	int y0 = rel_y + box->y1;
	int x1 = rel_x + box->x2;
	int y1 = rel_y + box->y2;
	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;
	if (x1 > frame.width)
		x1 = frame.width;
	if (y1 > frame.height)
		y1 = frame.height;
	return (struct wlr_box){
		.x = x0,
		.y = y0,
		.width = x1 > x0 ? x1 - x0 : 0,
		.height = y1 > y0 ? y1 - y0 : 0,
	};
}

static void update_masked_blur_window(view_t *tl, output_t *output, struct wlr_buffer *buf,
		const pixman_box32_t *boxes, int n_rects) {
	struct wlr_box frame = effects_rounded_frame_rect(tl);
	int tree_x = 0, tree_y = 0, sox = 0, soy = 0;
	if (!wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y) || !view_get_surface_offset(tl,
			&sox, &soy)) {
		blur_set_buffer_null(tl->blur);
		return;
	}
	int frame_lx = frame.x - tree_x;
	int frame_ly = frame.y - tree_y;
	int rel_x = sox - frame_lx;
	int rel_y = soy - frame_ly;

	if (boxes) {
		// one node per blur region rectangle, clipped to frame
		int visible = 0;
		for (int i = 0; i < n_rects; i++) {
			struct wlr_box r = clip_blur_rect_to_frame(&boxes[i], rel_x, rel_y, frame);
			if (r.width > 0 && r.height > 0)
				visible++;
		}
		blur_set_node_count(tl->blur, tl->scene_tree, visible);
		blur_set_buffer(tl->blur, visible > 0 ? buf : NULL);
		int out_i = 0;
		for (int i = 0; i < n_rects && out_i < visible; i++) {
			struct wlr_box r = clip_blur_rect_to_frame(&boxes[i], rel_x, rel_y, frame);
			if (r.width <= 0 || r.height <= 0)
				continue;
			struct wlr_fbox src = {
				r.x,
				r.y,
				r.width,
				r.height
			};
			struct wlr_scene_buffer *node = blur_get(tl->blur, out_i++);
			if (!node)
				break;
			if (!src_box_fits(&src, buf)) {
				blur_set_buffer_null(tl->blur);
				break;
			}
			scene_set_pos_guarded(&node->node, frame_lx + r.x, frame_ly + r.y);
			scene_set_source_box_guarded(node, &src);
			scene_set_dest_size_guarded(node, r.width, r.height);
		}
		return;
	}

	struct wlr_fbox src;
	int dw = 0, dh = 0;
	if (frame.width <= 0 || frame.height <= 0 || !compute_src_box(output, &frame, &src, &dw, &dh)) {
		blur_set_buffer_null(tl->blur);
		return;
	}
	int off_x = output_clip_offset(frame.x, output->lx);
	int off_y = output_clip_offset(frame.y, output->ly);
	src = (struct wlr_fbox){
		off_x,
		off_y,
		dw,
		dh
	};
	blur_set_node_count(tl->blur, tl->scene_tree, 1);
	struct wlr_scene_buffer *node = blur_get(tl->blur, 0);
	if (!node || !src_box_fits(&src, buf)) {
		blur_set_buffer_null(tl->blur);
		return;
	}
	blur_set_buffer(tl->blur, buf);
	scene_set_pos_guarded(&node->node, frame_lx + off_x, frame_ly + off_y);
	scene_set_source_box_guarded(node, &src);
	scene_set_dest_size_guarded(node, dw, dh);
}

// render blur region into single masked buffer and display through scene node
static bool render_region_blur_src(output_t *output, struct wlr_scene_tree *parent_tree,
		region_blur_cache_t *cache, const pixman_region32_t *region, int local_x, int local_y,
		int canvas_w, int canvas_h, const uint64_t blur_native[2], int src_w, int src_h, float src_u,
		float src_v, float src_su, float src_sv) {
	if (!output || !parent_tree || !cache || !region || !effects_backend->apply_region_mask ||
		pixman_region32_empty(region) || output->width <= 0 || output->height <= 0 || src_w <= 0 ||
		src_h <= 0 || canvas_w <= 0 || canvas_h <= 0)
		return false;

	size_t need = (size_t)canvas_w * (size_t)canvas_h * 4;
	if (need > cache->mask_cap) {
		uint8_t *mask = realloc(cache->mask, need);
		if (!mask)
			return false;
		cache->mask = mask;
		cache->mask_cap = need;
	}
	memset(cache->mask, 0, need);
	int n_rects = 0;
	const pixman_box32_t *boxes = pixman_region32_rectangles(region, &n_rects);
	for (int i = 0; i < n_rects; i++) {
		int x1 = MAX(boxes[i].x1, 0);
		int y1 = MAX(boxes[i].y1, 0);
		int x2 = MIN(boxes[i].x2, canvas_w);
		int y2 = MIN(boxes[i].y2, canvas_h);
		if (x2 <= x1 || y2 <= y1)
			continue;
		size_t row_bytes = (size_t)(x2 - x1) * 4;
		for (int y = y1; y < y2; y++)
			memset(cache->mask + ((size_t)y * (size_t)canvas_w + (size_t)x1) * 4, 0xFF, row_bytes);
	}

	if (!ensure_output_buf(&cache->buf, cache->native, canvas_w, canvas_h))
		return false;
	cache->buf_w = canvas_w;
	cache->buf_h = canvas_h;

	if (!cache->node) {
		cache->node = wlr_scene_buffer_create(parent_tree, NULL);
		if (!cache->node)
			return false;
		wlr_scene_node_lower_to_bottom(&cache->node->node);
		cache->node->point_accepts_input = scene_buffer_no_input;
		cache->node_destroy.notify = region_blur_cache_node_destroy;
		wl_signal_add(&cache->node->node.events.destroy, &cache->node_destroy);
	}

	be_effect_resource_t dst = be_buffer_resource_make(cache->native, canvas_w, canvas_h, 0,
		BE_RESOURCE_COLOR_ATTACHMENT, 0);
	be_effect_resource_t src = be_buffer_resource_make(blur_native, src_w, src_h, 1,
		BE_RESOURCE_SHADER_READ, 0);
	struct be_region_mask_params params = {
		.dst_w = canvas_w,
		.dst_h = canvas_h,
		.u = src_u,
		.v = src_v,
		.su = src_su,
		.sv = src_sv,
	};
	if (!effects_backend->apply_region_mask(dst, src, cache->mask, canvas_w, canvas_h, &params))
		return false;

	scene_buffer_set_frame(cache->node, cache->buf, canvas_w, canvas_h, local_x, local_y, canvas_w,
		canvas_h);
	if (!cache->node->node.enabled)
		wlr_scene_node_set_enabled(&cache->node->node, true);

	int ax = 0, ay = 0;
	if (wlr_scene_node_coords(&cache->node->node, &ax, &ay))
		output_damage_rect(output, ax - output->lx, ay - output->ly, canvas_w, canvas_h);
	return true;
}

static bool render_region_blur(output_t *output, effects_output_t *ctx,
		struct wlr_scene_tree *parent_tree, region_blur_cache_t *cache, const pixman_region32_t *region,
		int local_x, int local_y, int canvas_w, int canvas_h, int parent_abs_x, int parent_abs_y,
		const uint64_t blur_native[2]) {
	if (!ctx || pixman_region32_empty(region))
		return false;
	int output_x = parent_abs_x - output->lx + local_x;
	int output_y = parent_abs_y - output->ly + local_y;
	return render_region_blur_src(output, parent_tree, cache, region, local_x, local_y, canvas_w,
		canvas_h, blur_native, ctx->blur_w, ctx->blur_h, (float)output_x / (float)output->width,
		(float)output_y / (float)output->height, (float)canvas_w / (float)output->width,
		(float)canvas_h / (float)output->height);
}

static bool scale_region(const pixman_region32_t *region, int src_w, int src_h, int dst_w, int dst_h,
		pixman_region32_t *out) {
	if (!region || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 || !out)
		return false;
	pixman_region32_init(out);
	int n_rects = 0;
	const pixman_box32_t *boxes = pixman_region32_rectangles(region, &n_rects);
	for (int i = 0; i < n_rects; i++) {
		int x1 = (int)floor((double)boxes[i].x1 * (double)dst_w / (double)src_w);
		int x2 = (int)ceil((double)boxes[i].x2 * (double)dst_w / (double)src_w);
		int y1 = (int)floor((double)boxes[i].y1 * (double)dst_h / (double)src_h);
		int y2 = (int)ceil((double)boxes[i].y2 * (double)dst_h / (double)src_h);
		if (x2 > x1 && y2 > y1)
			pixman_region32_union_rect(out, out, x1, y1, x2 - x1, y2 - y1);
	}
	return true;
}

// fit blur region to animated window frame during resize animation
static bool animated_blur_region(view_t *tl, const pixman_region32_t *region, int *canvas_w,
		int *canvas_h, pixman_region32_t *out) {
	if (!tl || !canvas_w || !canvas_h || *canvas_w <= 0 || *canvas_h <= 0)
		return false;

	const bool live_client = tl->content_tree && tl->content_tree->node.enabled;
	const bool frozen_snapshot = !live_client && tl->saved_surface_tree &&
		tl->saved_surface_tree->node.enabled;
	if (!live_client && !frozen_snapshot)
		return false;

	struct wlr_box anim = get_animated_visible_rect(tl);
	if (anim.width <= 0 || anim.height <= 0)
		return false;

	const int src_w = *canvas_w;
	const int src_h = *canvas_h;
	if ((anim.width == src_w && anim.height == src_h) || !scale_region(region, src_w, src_h, anim.width,
		anim.height, out))
		return false;
	*canvas_w = anim.width;
	*canvas_h = anim.height;
	return true;
}

static void hide_region_blur_node(region_blur_cache_t *cache) {
	if (cache && cache->node && cache->node->node.enabled)
		wlr_scene_node_set_enabled(&cache->node->node, false);
}

// place one blur scene node per blur region rectangle, sampled from shared blur buffer
static void update_region_blur_nodes(output_t *output, effects_output_t *ctx, view_t *tl,
		struct wlr_buffer *buf, const pixman_box32_t *boxes, int n_rects) {
	int lx = 0, ly = 0, sox = 0, soy = 0;
	if (!wlr_scene_node_coords(&tl->scene_tree->node, &lx, &ly) || !view_get_surface_offset(tl, &sox,
			&soy)) {
		blur_set_buffer_null(tl->blur);
		return;
	}
	blur_set_node_count(tl->blur, tl->scene_tree, n_rects);
	blur_set_buffer(tl->blur, buf);
	for (int i = 0; i < n_rects; i++) {
		int bx = boxes[i].x1;
		int by = boxes[i].y1;
		struct wlr_box blur_rect = {
			.x = lx + sox + bx,
			.y = ly + soy + by,
			.width = boxes[i].x2 - bx,
			.height = boxes[i].y2 - by,
		};
		struct wlr_scene_buffer *node = blur_get(tl->blur, i);
		if (!node)
			break;
		struct wlr_fbox src;
		int dw = 0, dh = 0;
		if (!compute_src_box(output, &blur_rect, &src, &dw, &dh)) {
			if (node->buffer)
				wlr_scene_buffer_set_buffer(node, NULL);
			continue;
		}
		int offset_x = output_clip_offset(blur_rect.x, output->lx);
		int offset_y = output_clip_offset(blur_rect.y, output->ly);
		scene_set_pos_guarded(&node->node, sox + bx + offset_x, soy + by + offset_y);
		src = scale_blur_src_box(src, ctx, output);
		scene_set_source_box_guarded(node, &src);
		scene_set_dest_size_guarded(node, dw, dh);
	}
}

static void push_blur_to_toplevels(output_t *output) {
	effects_output_t *ctx = output->effects;
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || blur_count(tl->blur) == 0 || !view_on_output(tl, output))
			continue;

		client_t *c = tl->node->client;
		bool masked = c && c->border_radius > 0.0f && c->state != STATE_FULLSCREEN;

		// masked windows display their corner-masked per-window buffer,
		// everything else shares the output-wide blurred texture
		struct wlr_buffer *buf = masked ? tl->blur->blur_buf : ctx->blur_buf;
		if (!buf) {
			blur_set_buffer_null(tl->blur);
			continue;
		}

		int n_rects = 0;
		const pixman_box32_t *boxes = NULL;
		if (!pixman_region32_empty(&tl->blur->blur_region))
			boxes = pixman_region32_rectangles(&tl->blur->blur_region, &n_rects);

		if (masked) {
			if (boxes && buf == tl->blur->blur_buf && tl->blur->blur_mask_valid) {
				struct wlr_box frame = effects_rounded_frame_rect(tl);
				int tree_x = 0, tree_y = 0, sox = 0, soy = 0;
				int buf_w = tl->blur->blur_buf_cap_w;
				int buf_h = tl->blur->blur_buf_cap_h;
				if (wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y) && view_get_surface_offset(tl,
						&sox, &soy) && buf_w > 0 && buf_h > 0) {
					int frame_lx = frame.x - tree_x;
					int frame_ly = frame.y - tree_y;
					int rel_x = sox - frame_lx;
					int rel_y = soy - frame_ly;
					int canvas_w = tl->geometry.width;
					int canvas_h = tl->geometry.height;
					pixman_region32_t scaled_region = {0};
					const pixman_region32_t *region = &tl->blur->blur_region;
					const bool scaled = animated_blur_region(tl, &tl->blur->blur_region, &canvas_w, &canvas_h,
						&scaled_region);
					if (scaled)
						region = &scaled_region;
					bool rendered = canvas_w > 0 && canvas_h > 0 && render_region_blur_src(output, tl->scene_tree,
						&tl->blur->region_cache, region, frame_lx + rel_x, frame_ly + rel_y, canvas_w, canvas_h,
						tl->blur->blur_native, buf_w, buf_h, (float)rel_x / (float)buf_w, (float)rel_y / (float)buf_h,
						(float)canvas_w / (float)buf_w, (float)canvas_h / (float)buf_h);
					if (scaled)
						pixman_region32_fini(&scaled_region);
					if (rendered) {
						blur_set_buffer_null(tl->blur);
						continue;
					}
				}
			}
			hide_region_blur_node(&tl->blur->region_cache);
			update_masked_blur_window(tl, output, buf, boxes, n_rects);
			continue;
		}

		if (boxes) {
			int lx = 0, ly = 0, sox = 0, soy = 0;
			int canvas_w = tl->geometry.width;
			int canvas_h = tl->geometry.height;
			pixman_region32_t scaled_region = {0};
			const pixman_region32_t *region = &tl->blur->blur_region;
			const bool scaled = animated_blur_region(tl, &tl->blur->blur_region, &canvas_w, &canvas_h,
				&scaled_region);
			if (scaled)
				region = &scaled_region;
			if (canvas_w > 0 && canvas_h > 0 && wlr_scene_node_coords(&tl->scene_tree->node, &lx,
					&ly) && view_get_surface_offset(tl, &sox, &soy)) {
				if (render_region_blur(output, ctx, tl->scene_tree, &tl->blur->region_cache, region, sox, soy,
						canvas_w, canvas_h, lx, ly, ctx->blur_native)) {
					if (scaled)
						pixman_region32_fini(&scaled_region);
					blur_set_buffer_null(tl->blur);
					continue;
				}
			}
			hide_region_blur_node(&tl->blur->region_cache);
			const pixman_box32_t *draw_boxes = boxes;
			int draw_rects = n_rects;
			if (scaled)
				draw_boxes = pixman_region32_rectangles(region, &draw_rects);
			update_region_blur_nodes(output, ctx, tl, buf, draw_boxes, draw_rects);
			if (scaled)
				pixman_region32_fini(&scaled_region);
			continue;
		}
		hide_region_blur_node(&tl->blur->region_cache);

		blur_set_node_count(tl->blur, tl->scene_tree, 1);
		struct wlr_scene_buffer *node = blur_get(tl->blur, 0);
		if (!node) {
			blur_set_buffer_null(tl->blur);
			continue;
		}
		// clip to the same visible rect the border follows during a resize
		struct wlr_box r = get_animated_visible_rect(tl);
		int lx = 0, ly = 0;
		wlr_scene_node_coords(&tl->scene_tree->node, &lx, &ly);

		struct wlr_fbox src;
		int dw, dh;
		if (!compute_src_box(output, &r, &src, &dw, &dh)) {
			blur_set_buffer_null(tl->blur);
			continue;
		}
		src = scale_blur_src_box(src, ctx, output);
		int node_ox = output_clip_offset(r.x, output->lx);
		int node_oy = output_clip_offset(r.y, output->ly);
		blur_set_buffer(tl->blur, buf);
		scene_set_pos_guarded(&node->node, (r.x - lx) + node_ox, (r.y - ly) + node_oy);
		scene_set_source_box_guarded(node, &src);
		scene_set_dest_size_guarded(node, dw, dh);
	}
}

void effects_update_slide_blur(output_t *output, view_t *tl) {
	if (!output || !tl || !tl->blur || blur_count(tl->blur) == 0 || !tl->node || !tl->node->client ||
		!tl->scene_tree)
		return;
	effects_output_t *ctx = output->effects;
	if (!ctx || !settings.blur_enabled)
		return;

	client_t *c = tl->node->client;
	if (c->state == STATE_FULLSCREEN)
		return;

	int n_rects = 0;
	const pixman_box32_t *boxes = NULL;
	if (!pixman_region32_empty(&tl->blur->blur_region))
		boxes = pixman_region32_rectangles(&tl->blur->blur_region, &n_rects);

	if (c->border_radius <= 0.0f) {
		struct wlr_box r = get_animated_visible_rect(tl);
		int lx = 0, ly = 0;
		if (!wlr_scene_node_coords(&tl->scene_tree->node, &lx, &ly) || !ctx->blur_buf) {
			blur_set_buffer_null(tl->blur);
			return;
		}
		if (boxes) {
			update_region_blur_nodes(output, ctx, tl, ctx->blur_buf, boxes, n_rects);
			return;
		}
		struct wlr_fbox src;
		int dw = 0, dh = 0;
		if (!compute_src_box(output, &r, &src, &dw, &dh)) {
			blur_set_buffer_null(tl->blur);
			return;
		}
		src = scale_blur_src_box(src, ctx, output);
		int off_x = output_clip_offset(r.x, output->lx);
		int off_y = output_clip_offset(r.y, output->ly);
		blur_set_node_count(tl->blur, tl->scene_tree, 1);
		struct wlr_scene_buffer *node = blur_get(tl->blur, 0);
		if (!node || !src_box_fits(&src, ctx->blur_buf)) {
			blur_set_buffer_null(tl->blur);
			return;
		}
		blur_set_buffer(tl->blur, ctx->blur_buf);
		scene_set_pos_guarded(&node->node, r.x - lx + off_x, r.y - ly + off_y);
		scene_set_source_box_guarded(node, &src);
		scene_set_dest_size_guarded(node, dw, dh);
		return;
	}

	struct wlr_buffer *buf = tl->blur->blur_buf;
	if (!buf) {
		blur_set_buffer_null(tl->blur);
		return;
	}
	update_masked_blur_window(tl, output, buf, boxes, n_rects);
}

static bool rebuild_live_blur_layers(output_t *output, be_effect_resource_t bg_tex) {
	effects_output_t *ctx = output->effects;

	struct be_blur_params bp;
	fill_blur_params(&bp);

	// capture the background with blur toplevels visible
	if (!bg_tex.valid)
		bg_tex = capture_backdrop_combined(output, ctx);
	if (!bg_tex.valid)
		return false;

	if (ctx->layer_blur_buf && ctx->layer_blur_native[0] && ctx->layer_blur_gen == ctx->backdrop_gen)
		return true;

	if (!ensure_sized_buf(&ctx->layer_blur_buf, ctx->layer_blur_native, &ctx->layer_blur_buf_w,
		&ctx->layer_blur_buf_h, ctx->blur_w, ctx->blur_h))
		return false;

	if (!blur_into_retained(ctx, bg_tex, &bp, ctx->layer_blur_native)) {
		ctx->layer_blur_gen = 0;
		return false;
	}
	ctx->layer_blur_gen = ctx->backdrop_gen;
	return true;
}

static bool layer_blur_needs_rebuild(output_t *output, pixman_region32_t *damage) {
	effects_output_t *ctx = output->effects;
	if (ctx->applying_effect_nodes)
		return false;
	if (!ctx->layer_blur_buf || ctx->layer_blur_gen != ctx->backdrop_gen)
		return true;

	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link) {
			if (blur_pool_count(&ls->blur_pool) == 0 || !ls->mapped)
				continue;
			if (ls->blur_region_dirty)
				return true;
			if (pixman_region32_empty(&ls->blur_region))
				continue;
			int lx, ly;
			if (!wlr_scene_node_coords(&ls->scene_tree->node, &lx, &ly))
				continue;
			int n;
			const pixman_box32_t *boxes = pixman_region32_rectangles(&ls->blur_region, &n);
			for (int j = 0; j < n; j++) {
				if (region_intersects_damage(ctx, damage, boxes[j].x1 + lx - output->lx,
					boxes[j].y1 + ly - output->ly, boxes[j].x2 - boxes[j].x1, boxes[j].y2 - boxes[j].y1))
					return true;
			}
		}
	}
	return false;
}

static void push_blur_to_layers(output_t *output, struct wlr_buffer *buf) {
	effects_output_t *ctx = output->effects;
	ctx->applying_effect_nodes = true;
	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link) {
			if (blur_pool_count(&ls->blur_pool) == 0)
				continue;

			ls->blur_region_dirty = false;

			if (!buf || pixman_region32_empty(&ls->blur_region)) {
				blur_pool_set_buffer_null(&ls->blur_pool);
				hide_region_blur_node(&ls->region_cache);
				continue;
			}

			// get surface position for source box calculation
			int lx, ly;
			if (!wlr_scene_node_coords(&ls->scene_tree->node, &lx, &ly)) {
				blur_pool_set_buffer_null(&ls->blur_pool);
				hide_region_blur_node(&ls->region_cache);
				continue;
			}

			// render whole blur region as masked buffer
			int canvas_w = ls->layer_surface ? (int)ls->layer_surface->current.actual_width : 0;
			int canvas_h = ls->layer_surface ? (int)ls->layer_surface->current.actual_height : 0;
			if (canvas_w > 0 && canvas_h > 0 && render_region_blur(output, ctx, ls->scene_tree,
					&ls->region_cache, &ls->blur_region, 0, 0, canvas_w, canvas_h, lx, ly,
					ctx->layer_blur_native)) {
				blur_pool_set_buffer_null(&ls->blur_pool);
				continue;
			}
			hide_region_blur_node(&ls->region_cache);

			// one node per blur region rectangle, each sampling the shared
			// blurred texture at the region's location
			int n;
			const pixman_box32_t *boxes = pixman_region32_rectangles(&ls->blur_region, &n);
			blur_pool_set_count(&ls->blur_pool, ls->scene_tree, n);
			blur_pool_set_buffer(&ls->blur_pool, buf);
			for (int j = 0; j < n; j++) {
				int blur_r_x = boxes[j].x1;
				int blur_r_y = boxes[j].y1;
				int blur_r_w = boxes[j].x2 - blur_r_x;
				int blur_r_h = boxes[j].y2 - blur_r_y;

				// compute the source box in output-local coordinates
				struct wlr_box r = {
					.x = lx + blur_r_x,
					.y = ly + blur_r_y,
					.width = blur_r_w,
					.height = blur_r_h
				};

				struct wlr_fbox src;
				int dw, dh;
				struct wlr_scene_buffer *node = blur_pool_get(&ls->blur_pool, j);
				if (!node)
					break;
				if (!compute_src_box(output, &r, &src, &dw, &dh)) {
					if (node->buffer)
						wlr_scene_buffer_set_buffer(node, NULL);
					continue;
				}

				int offset_x = output_clip_offset(r.x, output->lx);
				int offset_y = output_clip_offset(r.y, output->ly);

				// position at blur region offset within surface
				scene_set_pos_guarded(&node->node, blur_r_x + offset_x, blur_r_y + offset_y);
				src = scale_blur_src_box(src, ctx, output);
				scene_set_source_box_guarded(node, &src);
				scene_set_dest_size_guarded(node, dw, dh);
			}
		}
	}
	ctx->applying_effect_nodes = false;
	ctx->effect_nodes_updated = true;
}

static bool rebuild_live_acrylic(output_t *output, pixman_region32_t *damage,
		be_effect_resource_t shared_capture, bool only_missing) {
	effects_output_t *ctx = output->effects;
	int w = output->width, h = output->height;
	bool any = false;

	pixman_region32_t *overlap_rgn = &ctx->scratch_region_a;

	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || !tl->blur->acrylic_node || !view_on_output(tl, output))
			continue;
		if (only_missing && tl->blur->acrylic_buf)
			continue;

		// skip if toplevel already has a valid acrylic buffer and the damage doesn't overlap it
		if (tl->blur->acrylic_buf && damage && !pixman_region32_empty(damage)) {
			struct wlr_box r = get_animated_client_rect(tl);
			pixman_region32_clear(overlap_rgn);
			pixman_region32_union_rect(overlap_rgn, overlap_rgn, r.x - output->lx, r.y - output->ly, r.width,
				r.height);
			pixman_region32_intersect(overlap_rgn, overlap_rgn, damage);
			if (pixman_region32_empty(overlap_rgn))
				continue;
		}

		be_effect_resource_t src;
		if (shared_capture.valid) {
			src = shared_capture;
		} else {
			src = capture_backdrop(output, ctx, false, &tl->scene_tree->node, &tl->blur->blur_scene_hidden);
			if (!src.valid)
				continue;
		}

		if (!ensure_output_buf(&tl->blur->acrylic_buf, tl->blur->acrylic_native, w, h))
			continue;

		struct be_acrylic_params ap = {
			.tint = {settings.acrylic_tint[0], settings.acrylic_tint[1], settings.acrylic_tint[2],
				settings.acrylic_tint[3]},
			.tint_strength = settings.acrylic_tint_strength,
			.noise_strength = settings.acrylic_noise_strength,
			.res_w = (float)w,
			.res_h = (float)h,
			.light_anchor_x = settings.acrylic_light_anchor[0],
			.light_anchor_y = settings.acrylic_light_anchor[1],
			.blur_passes = settings.acrylic_blur_passes,
			.blur_radius = settings.blur_radius,
		};
		be_effect_resource_t acrylic_buf = be_buffer_resource_make(tl->blur->acrylic_native, w, h, 0,
			BE_RESOURCE_COLOR_ATTACHMENT, 0);
		effects_backend->apply_acrylic(&ctx->be_state, src, &ap, acrylic_buf);

		client_t *c = tl->node->client;
		if (c && c->border_radius > 0.0f && c->state != STATE_FULLSCREEN) {
			struct be_corner_mask_params params;
			build_blur_mask_params(tl, output, w, h, true, &params);
			effects_backend->apply_corner_mask(&ctx->be_state, acrylic_buf, src, &params);
		}

		any = true;
	}
	return any;
}

static void push_acrylic_to_toplevels(output_t *output) {
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || !tl->blur->acrylic_node || !view_on_output(tl, output))
			continue;

		if (!tl->blur->acrylic_buf) {
			if (tl->blur->acrylic_node->buffer)
				wlr_scene_buffer_set_buffer(tl->blur->acrylic_node, NULL);
			continue;
		}

		if (tl->blur->acrylic_node->buffer != tl->blur->acrylic_buf)
			wlr_scene_buffer_set_buffer(tl->blur->acrylic_node, tl->blur->acrylic_buf);

		client_t *c = tl->node->client;
		bool masked = c && c->border_radius > 0.0f && c->state != STATE_FULLSCREEN;
		struct wlr_box r = masked ? effects_rounded_frame_rect(tl) : get_animated_client_rect(tl);

		struct wlr_fbox src;
		int dw, dh;
		if (!compute_src_box(output, &r, &src, &dw, &dh)) {
			wlr_scene_buffer_set_buffer(tl->blur->acrylic_node, NULL);
			scene_set_pos_guarded(&tl->blur->acrylic_node->node, 0, 0);
			continue;
		}

		int tree_x = 0, tree_y = 0;
		if (!wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y)) {
			wlr_scene_buffer_set_buffer(tl->blur->acrylic_node, NULL);
			continue;
		}

		int node_ox = output_clip_offset(r.x, output->lx);
		int node_oy = output_clip_offset(r.y, output->ly);
		scene_set_pos_guarded(&tl->blur->acrylic_node->node, r.x - tree_x + node_ox,
			r.y - tree_y + node_oy);
		scene_set_source_box_guarded(tl->blur->acrylic_node, &src);
		scene_set_dest_size_guarded(tl->blur->acrylic_node, dw, dh);
	}
}

static bool rebuild_mica(output_t *output, be_effect_resource_t pre_captured_bg) {
	effects_output_t *ctx = output->effects;

	be_effect_resource_t src;
	if (pre_captured_bg.valid) {
		src = pre_captured_bg;
	} else {
		src = capture_backdrop(output, ctx, true, NULL, NULL);
		if (!src.valid) {
			ctx->mica_dirty = false;
			return false;
		}
	}

	struct be_blur_params bp;
	fill_blur_params(&bp);
	be_effect_resource_t mica_blur = {0};
	be_effect_resource_t no_dst = {0};
	effects_backend->blur(&ctx->be_state, src, ctx->blur_w, ctx->blur_h, &bp, no_dst, NULL, 0,
		&mica_blur);
	if (!mica_blur.valid)
		return false;

	// mica only needs blur resolution; the scene upscales it when drawing
	if (!ensure_output_buf(&ctx->mica_buf, ctx->mica_native, ctx->blur_w, ctx->blur_h)) {
		ctx->mica_dirty = false;
		return false;
	}
	be_effect_resource_t mica_dst = be_buffer_resource_make(ctx->mica_native, ctx->blur_w, ctx->blur_h,
		0, BE_RESOURCE_COLOR_ATTACHMENT, 0);
	effects_backend->apply_mica_tint(&ctx->be_state, mica_blur, settings.mica_tint,
		settings.mica_tint_strength, mica_dst);

	ctx->mica_gen++;
	if (ctx->mica_gen == 0)
		ctx->mica_gen = 1;
	ctx->mica_dirty = false;
	ctx->mica_src_gen = src.generation;
	ctx->mica_src_valid = true;
	return true;
}

static void push_mica_to_toplevels(output_t *output) {
	effects_output_t *ctx = output->effects;
	struct wlr_buffer *buf = ctx->mica_buf;
	if (!buf)
		return;
	int w = output->width, h = output->height;

	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || !tl->blur->mica_node || !view_on_output(tl, output))
			continue;

		client_t *c = tl->node->client;
		if (c->border_radius > 0.0f && c->state != STATE_FULLSCREEN) {
			struct be_corner_mask_params params;
			build_blur_mask_params(tl, output, w, h, false, &params);
			if (!tl->blur->mica_win_valid || tl->blur->mica_win_gen != ctx->mica_gen ||
					memcmp(&tl->blur->mica_win_params, &params, sizeof(params)) != 0) {
				if (params.out_w <= 0 || params.out_h <= 0 || !ensure_capacity_buf(&tl->blur->mica_win_buf,
						tl->blur->mica_win_native, &tl->blur->mica_win_cap_w, &tl->blur->mica_win_cap_h, params.out_w,
						params.out_h)) {
					wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);
					continue;
				}
				be_effect_resource_t win_dst = be_buffer_resource_make(tl->blur->mica_win_native,
					tl->blur->mica_win_cap_w, tl->blur->mica_win_cap_h, 0, BE_RESOURCE_COLOR_ATTACHMENT, 0);
				be_effect_resource_t mica_src = be_buffer_resource_make(ctx->mica_native, ctx->blur_w,
					ctx->blur_h, 1, BE_RESOURCE_SHADER_READ, ctx->mica_gen);
				effects_backend->apply_corner_mask(&ctx->be_state, win_dst, mica_src, &params);
				tl->blur->mica_win_params = params;
				tl->blur->mica_win_gen = ctx->mica_gen;
				tl->blur->mica_win_valid = true;
			}
			struct wlr_box frame = effects_rounded_frame_rect(tl);
			int tree_x = 0, tree_y = 0;
			if (!wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y)) {
				wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);
				continue;
			}
			struct wlr_fbox src;
			int dw = 0, dh = 0;
			if (frame.width <= 0 || frame.height <= 0 || !compute_src_box(output, &frame, &src, &dw, &dh)) {
				wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);
				continue;
			}
			int off_x = output_clip_offset(frame.x, output->lx);
			int off_y = output_clip_offset(frame.y, output->ly);
			src = (struct wlr_fbox){
				off_x,
				off_y,
				dw,
				dh
			};
			if (!src_box_fits(&src, tl->blur->mica_win_buf)) {
				wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);
				continue;
			}
			if (tl->blur->mica_node->buffer != tl->blur->mica_win_buf)
				wlr_scene_buffer_set_buffer(tl->blur->mica_node, tl->blur->mica_win_buf);
			scene_set_pos_guarded(&tl->blur->mica_node->node, frame.x - tree_x + off_x,
				frame.y - tree_y + off_y);
			scene_set_source_box_guarded(tl->blur->mica_node, &src);
			scene_set_dest_size_guarded(tl->blur->mica_node, dw, dh);
			continue;
		}

		if (tl->blur->mica_node->buffer != buf)
			wlr_scene_buffer_set_buffer(tl->blur->mica_node, buf);

		struct wlr_box r = get_animated_client_rect(tl);

		struct wlr_fbox src;
		int dw, dh;
		if (!compute_src_box(output, &r, &src, &dw, &dh)) {
			wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);
			scene_set_pos_guarded(&tl->blur->mica_node->node, 0, 0);
			continue;
		}
		src = scale_blur_src_box(src, ctx, output);

		int tree_x = 0, tree_y = 0;
		if (!wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y)) {
			wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);
			continue;
		}
		int node_ox = output_clip_offset(r.x, output->lx);
		int node_oy = output_clip_offset(r.y, output->ly);
		scene_set_pos_guarded(&tl->blur->mica_node->node, r.x - tree_x + node_ox, r.y - tree_y + node_oy);
		scene_set_source_box_guarded(tl->blur->mica_node, &src);
		scene_set_dest_size_guarded(tl->blur->mica_node, dw, dh);
	}
}

static struct wlr_box get_client_rect(view_t *tl) {
	client_t *c = tl->node->client;
	if (c->state == STATE_FULLSCREEN && tl->node->output)
		return tl->node->output->rectangle;
	else if (c->state == STATE_FLOATING)
		return c->floating_rectangle;
	else
		return c->tiled_rectangle;
}

static struct wlr_box view_blur_damage_rect(view_t *tl, const output_t *output) {
	struct wlr_box r = effects_rounded_frame_rect(tl);
	client_t *c = tl->node->client;
	int expand = node_border_width(tl->node) + 2;
	if (tl->shadow && c->flags.shadow) {
		int s = (int)settings.shadow_size;
		if (s < 0)
			s = 0;
		float ox = fabsf(settings.shadow_offset_x);
		float oy = fabsf(settings.shadow_offset_y);
		expand += s + (int)ceilf(ox > oy ? ox : oy);
	}
	r.x = r.x - expand - output->lx;
	r.y = r.y - expand - output->ly;
	r.width += 2 * expand;
	r.height += 2 * expand;
	return r;
}

static void update_moving_blur_region(output_t *output, effects_output_t *ctx) {
	pixman_region32_clear(&ctx->moving_blur_region);
	pixman_region32_clear(&ctx->moving_content_region);
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		bool on_output = view_on_output(tl, output) && tl->scene_tree && tl->scene_tree->node.enabled;
		bool has = tl->blur && (blur_count(tl->blur) > 0 || tl->blur->mica_node ||
			tl->blur->acrylic_node);
		if (!has) {
			if (!on_output) {
				if (tl->effects_last_rect_valid) {
					pixman_region32_union_rect(&ctx->moving_content_region, &ctx->moving_content_region, 0, 0,
						output->width, output->height);
					tl->effects_last_rect_valid = false;
				}
				continue;
			}
			struct wlr_box r = get_animated_client_rect(tl);
			r.x -= output->lx;
			r.y -= output->ly;
			const struct wlr_box *prev = &tl->effects_last_rect;
			if (tl->effects_last_rect_valid && (prev->x != r.x || prev->y != r.y || prev->width != r.width ||
					prev->height != r.height)) {
				pixman_region32_union_rect(&ctx->moving_content_region, &ctx->moving_content_region, prev->x,
					prev->y, prev->width, prev->height);
				pixman_region32_union_rect(&ctx->moving_content_region, &ctx->moving_content_region, r.x, r.y,
					r.width, r.height);
			}
			tl->effects_last_rect = r;
			tl->effects_last_rect_valid = true;
			continue;
		}
		tl->effects_last_rect_valid = false;
		if (!on_output) {
			tl->blur->last_damage_valid = false;
			continue;
		}
		struct wlr_box r = view_blur_damage_rect(tl, output);
		const struct wlr_box *prev = &tl->blur->last_damage_rect;
		if (tl->blur->last_damage_valid && (prev->x != r.x || prev->y != r.y || prev->width != r.width ||
				prev->height != r.height)) {
			pixman_region32_union_rect(&ctx->moving_blur_region, &ctx->moving_blur_region, prev->x, prev->y,
				prev->width, prev->height);
			pixman_region32_union_rect(&ctx->moving_blur_region, &ctx->moving_blur_region, r.x, r.y, r.width,
				r.height);
		}
		tl->blur->last_damage_rect = r;
		tl->blur->last_damage_valid = true;
	}
}

static bool mica_backdrop_damaged(output_t *output, effects_output_t *ctx) {
	if (animation_workspace_switch_active(output))
		return true;
	if (!pixman_region32_empty(&ctx->moving_content_region))
		return true;
	if (pixman_region32_empty(&ctx->damage_logical))
		return false;

	pixman_region32_t dmg;
	pixman_region32_init(&dmg);
	pixman_region32_copy(&dmg, &ctx->damage_logical);
	if (!pixman_region32_empty(&ctx->moving_blur_region))
		pixman_region32_subtract(&dmg, &dmg, &ctx->moving_blur_region);

	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!view_on_output(tl, output) || !tl->scene_tree || !tl->scene_tree->node.enabled)
			continue;
		struct wlr_box r = view_blur_damage_rect(tl, output);
		pixman_region32_t rgn;
		pixman_region32_init_rect(&rgn, r.x, r.y, r.width, r.height);
		pixman_region32_subtract(&dmg, &dmg, &rgn);
		pixman_region32_fini(&rgn);
		if (pixman_region32_empty(&dmg))
			break;
	}

	bool damaged = !pixman_region32_empty(&dmg);
	pixman_region32_fini(&dmg);
	return damaged;
}

// interpolate client rect with active animation progress (resize, move, or slide)
static struct wlr_box get_animated_client_rect(view_t *tl) {
	struct wlr_box r = get_client_rect(tl);
	if (tl->node && tl->node->desktop && !node_is_pinned(tl->node)) {
		int dx = 0, dy = 0;
		desktop_scene_get_position(tl->node->desktop, &dx, &dy);
		r.x += dx;
		r.y += dy;
	}
	struct wlr_box anim;
	if (animation_get_geometry_progress(tl, &anim)) {
		r.x = anim.x;
		r.y = anim.y;
		r.width = anim.width;
		r.height = anim.height;
	}
	return r;
}

static struct wlr_box get_animated_visible_rect(view_t *tl) {
	struct wlr_box r = get_animated_client_rect(tl);
	struct wlr_box off = {0};
	struct wlr_box size = {0};

	if (animation_get_resize_border(tl, &off, &size) && size.width > 0 && size.height > 0) {
		r.x += off.x;
		r.y += off.y;
		r.width = size.width;
		r.height = size.height;
	}
	return r;
}

// union of rects hidden during backdrop capture
static void collect_hidden_blur_rects(output_t *output, pixman_region32_t *out,
		bool include_toplevels) {
	pixman_region32_clear(out);

	if (include_toplevels) {
		view_t *tl;
		wl_list_for_each(tl, &server.views, link) {
			if (!tl->blur || !view_is_shown(tl))
				continue;
			if (blur_count(tl->blur) == 0 && !tl->blur->mica_node && !tl->blur->acrylic_node)
				continue;
			if (!tl->scene_tree || !tl->scene_tree->node.enabled)
				continue;
			struct wlr_box r = get_animated_client_rect(tl);
			pixman_region32_union_rect(out, out, r.x, r.y, r.width, r.height);
		}
	}

	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link) {
			if (blur_pool_count(&ls->blur_pool) == 0 || !ls->mapped)
				continue;
			if (!ls->scene_tree || !ls->scene_tree->node.enabled)
				continue;
			int lx, ly;
			if (!wlr_scene_node_coords(&ls->scene_tree->node, &lx, &ly))
				continue;
			int w = (int)ls->layer_surface->current.actual_width;
			int h = (int)ls->layer_surface->current.actual_height;
			if (w <= 0 || h <= 0)
				continue;
			pixman_region32_union_rect(out, out, lx, ly, w, h);
		}
	}
}

// returns true when the damaged area reaches any visible surface that is not
// hidden during the backdrop capture
static bool damage_reaches_visible_surface(output_t *output, effects_output_t *ctx,
		pixman_region32_t *damage, bool hide_blur_toplevels) {
	if (!damage || pixman_region32_empty(damage))
		return false;

	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!view_on_output(tl, output) || !tl->scene_tree || !tl->scene_tree->node.enabled)
			continue;
		// surfaces hidden during the capture cannot change it
		if (hide_blur_toplevels && tl->blur && (blur_count(tl->blur) > 0 || tl->blur->mica_node ||
			tl->blur->acrylic_node))
			continue;
		struct wlr_box r = get_animated_client_rect(tl);
		pixman_region32_clear(&ctx->scratch_region_a);
		pixman_region32_union_rect(&ctx->scratch_region_a, &ctx->scratch_region_a, r.x, r.y, r.width,
			r.height);
		pixman_region32_intersect(&ctx->scratch_region_c, damage, &ctx->scratch_region_a);
		if (!pixman_region32_empty(&ctx->scratch_region_c))
			return true;
	}

	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link) {
			if (!ls->mapped)
				continue;
			if (blur_pool_count(&ls->blur_pool) > 0)
				continue;
			if (!ls->scene_tree || !ls->scene_tree->node.enabled)
				continue;
			int lx, ly;
			if (!wlr_scene_node_coords(&ls->scene_tree->node, &lx, &ly))
				continue;
			int lw = (int)ls->layer_surface->current.actual_width;
			int lh = (int)ls->layer_surface->current.actual_height;
			if (lw <= 0 || lh <= 0)
				continue;
			pixman_region32_clear(&ctx->scratch_region_a);
			pixman_region32_union_rect(&ctx->scratch_region_a, &ctx->scratch_region_a, lx, ly, lw, lh);
			pixman_region32_intersect(&ctx->scratch_region_c, damage, &ctx->scratch_region_a);
			if (!pixman_region32_empty(&ctx->scratch_region_c))
				return true;
		}
	}
	return false;
}

static bool render_view_shadow(view_t *tl) {
	if (!tl->shadow)
		return false;
	if (!tl->node || !tl->node->client)
		return false;

	client_t *c = tl->node->client;
	if (!c->flags.shadow)
		return false;
	if (c->state == STATE_FULLSCREEN)
		return false;

	const struct wlr_box frame = effects_rounded_frame_rect(tl);
	if (frame.width <= 0 || frame.height <= 0)
		return false;

	int size = (int)settings.shadow_size;
	if (size <= 0)
		return false;
	int bw_i = node_border_width(tl->node);
	int buf_w = frame.width + 2 * (bw_i + size);
	int buf_h = frame.height + 2 * (bw_i + size);
	if (buf_w <= 0 || buf_h <= 0)
		return false;

	if (!tl->shadow->shadow_node) {
		tl->shadow->shadow_node = wlr_scene_buffer_create(tl->scene_tree, tl->shadow->shadow_buf);
		if (!tl->shadow->shadow_node)
			return false;
		wlr_scene_node_raise_to_top(&tl->shadow->shadow_node->node);
		tl->shadow->shadow_node->point_accepts_input = scene_buffer_no_input;
	}

	int tree_x = 0, tree_y = 0;
	wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y);
	int local_x = frame.x - tree_x;
	int local_y = frame.y - tree_y;

	float scale = tl->node->output ? tl->node->output->wlr_output->scale : 1.0f;
	int phys_buf_w = (int)ceil((double)buf_w * scale);
	int phys_buf_h = (int)ceil((double)buf_h * scale);

	if (!ensure_sized_buf(&tl->shadow->shadow_buf, tl->shadow->shadow_native, &tl->shadow->shadow_buf_w,
		&tl->shadow->shadow_buf_h, phys_buf_w, phys_buf_h))
		return false;

	struct be_shadow_params sp = {
		.shadow_size = size * scale,
		.shadow_offset_x = settings.shadow_offset_x,
		.shadow_offset_y = settings.shadow_offset_y,
		.shadow_color = {c->shadow_color[0], c->shadow_color[1], c->shadow_color[2], c->shadow_color[3]},
		.border_radius = c->border_radius * scale,
		.inner_width = (frame.width + 2 * bw_i) * scale,
		.inner_height = (frame.height + 2 * bw_i) * scale,
		.hole_x = (size - settings.shadow_offset_x) * scale,
		.hole_y = (size - settings.shadow_offset_y) * scale,
		.hole_width = (frame.width + 2 * bw_i) * scale,
		.hole_height = (frame.height + 2 * bw_i) * scale,
		.scale = scale,
		.buf_w = phys_buf_w,
		.buf_h = phys_buf_h,
	};
	be_effect_resource_t shadow_dst = be_buffer_resource_make(tl->shadow->shadow_native, phys_buf_w,
		phys_buf_h, 0, BE_RESOURCE_COLOR_ATTACHMENT, 0);
	effects_backend->render_shadow(&sp, shadow_dst);

	scene_buffer_set_frame(tl->shadow->shadow_node, tl->shadow->shadow_buf, phys_buf_w, phys_buf_h,
		local_x + settings.shadow_offset_x - bw_i - size, local_y + settings.shadow_offset_y - bw_i - size,
		buf_w, buf_h);
	wlr_scene_node_set_enabled(&tl->shadow->shadow_node->node, true);

	return true;
}

static int view_border_state(const view_t *tl) {
	if (!tl->node || !tl->node->desktop || !tl->node->desktop->focus)
		return 0;
	if (tl->node->desktop->focus == tl->node)
		return 2; // focused
	if (tl->node->desktop->focus->client)
		return 1; // another window holds the focus
	return 0;
}

static void glow_colors(const int state, float color[4], border_theme_t *bt) {
	memset(bt, 0, sizeof(*bt));

	if (settings.glow_follow_border_color) {
		const border_theme_t *theme = &settings.normal_border_theme;
		const float *base = settings.normal_border_color_rgba;
		if (state == 2) {
			theme = &settings.focused_border_theme;
			base = settings.focused_border_color_rgba;
		} else if (state == 1) {
			theme = &settings.active_border_theme;
			base = settings.active_border_color_rgba;
		}

		memcpy(color, base, sizeof(float) * 4);
		*bt = *theme;
	} else {
		memcpy(color, settings.glow_color_rgba, sizeof(float) * 4);
	}

	// the opacity scales the colour and every gradient stop
	color[3] *= settings.glow_opacity;
	for (int i = 0; i < bt->gradient_count * 4; i += 4)
		bt->gradient[i + 3] *= settings.glow_opacity;
	for (int i = 0; i < bt->gradient2_count * 4; i += 4)
		bt->gradient2[i + 3] *= settings.glow_opacity;
}

static bool render_view_glow(view_t *tl) {
	if (!tl->node || !tl->node->client)
		return false;

	client_t *c = tl->node->client;
	if (!settings.glow_enabled || !c->flags.glow)
		return false;
	if (c->state == STATE_FULLSCREEN)
		return false;
	if (settings.glow_range <= 0.0f)
		return false;

	const struct wlr_box frame = effects_rounded_frame_rect(tl);
	if (frame.width <= 0 || frame.height <= 0)
		return false;

	if (!tl->glow) {
		tl->glow = calloc(1, sizeof(*tl->glow));
		if (!tl->glow)
			return false;
	}

	if (!tl->glow->glow_node) {
		tl->glow->glow_node = wlr_scene_buffer_create(tl->scene_tree, NULL);
		if (!tl->glow->glow_node)
			return false;
		wlr_scene_node_raise_to_top(&tl->glow->glow_node->node);
		tl->glow->glow_node->point_accepts_input = scene_buffer_no_input;
	}

	float scale = tl->node->output ? tl->node->output->wlr_output->scale : 1.0f;
	int phys_buf_w = (int)ceil((double)frame.width * scale);
	int phys_buf_h = (int)ceil((double)frame.height * scale);
	if (!ensure_sized_buf(&tl->glow->glow_buf, tl->glow->glow_native, &tl->glow->glow_buf_w,
		&tl->glow->glow_buf_h, phys_buf_w, phys_buf_h))
		return false;

	const int state = view_border_state(tl);
	float color[4];
	border_theme_t bt;
	glow_colors(state, color, &bt);

	struct be_glow_params gp = {
		.range = settings.glow_range * scale,
		.power = settings.glow_render_power,
		.color = {color[0], color[1], color[2], color[3]},
		.border_radius = c->border_radius * scale,
		.width = (float)phys_buf_w,
		.height = (float)phys_buf_h,
		.scale = scale,
		.buf_w = phys_buf_w,
		.buf_h = phys_buf_h,
		.gradient_count = bt.gradient_count,
		.gradient_angle = bt.gradient_angle,
		.gradient2_count = bt.gradient2_count,
		.gradient2_angle = bt.gradient2_angle,
		.gradient_lerp = bt.gradient_lerp,
	};
	memcpy(gp.gradient_colors, bt.gradient, sizeof(gp.gradient_colors));
	memcpy(gp.gradient2_colors, bt.gradient2, sizeof(gp.gradient2_colors));

	be_effect_resource_t glow_dst = be_buffer_resource_make(tl->glow->glow_native, phys_buf_w,
		phys_buf_h, 0, BE_RESOURCE_COLOR_ATTACHMENT, 0);
	if (!effects_backend->render_glow || !effects_backend->render_glow(&gp, glow_dst))
		return false;

	int tree_x = 0, tree_y = 0;
	wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y);
	scene_buffer_set_frame(tl->glow->glow_node, tl->glow->glow_buf, phys_buf_w, phys_buf_h,
		frame.x - tree_x, frame.y - tree_y, frame.width, frame.height);
	wlr_scene_node_set_enabled(&tl->glow->glow_node->node, true);
	tl->glow->glow_state = state;

	return true;
}

static int round_px(double v) {
	return (int)(v >= 0.0 ? v + 0.5 : v - 0.5);
}

static bool render_view_border(view_t *tl, struct wlr_box content) {
	if (!tl->border_tree)
		return false;
	if (!tl->rounded)
		return false;
	if (content.width <= 0 || content.height <= 0)
		return false;
	if (tl->node && tl->node->client && tl->node->client->state == STATE_FULLSCREEN) {
		if (tl->rounded->border_shader_node)
			wlr_scene_node_set_enabled(&tl->rounded->border_shader_node->node, false);
		return false;
	}

	float scale = tl->node->output ? tl->node->output->wlr_output->scale : 1.0f;
	client_t *c = tl->node->client;
	int bw_i = node_border_width(tl->node);
	if (bw_i <= 0) {
		if (tl->rounded->border_shader_node && tl->rounded->border_shader_node->node.enabled)
			wlr_scene_node_set_enabled(&tl->rounded->border_shader_node->node, false);
		return false;
	}

	int ring_w = content.width + 2 * bw_i;
	int ring_h = content.height + 2 * bw_i;
	if (ring_w <= 0 || ring_h <= 0)
		return false;

	// the scene draws the ring at this rect, scaled to the output
	double ring_x = (double)content.x - bw_i;
	double ring_y = (double)content.y - bw_i;
	double dst_w = (double)ring_w * scale;
	double dst_h = (double)ring_h * scale;

	int phys_w = round_px(dst_w);
	int phys_h = round_px(dst_h);
	if (phys_w <= 0 || phys_h <= 0)
		return false;

	int px0 = (int)floor((double)content.x * scale - 0.5) + 1;
	int px1 = (int)ceil(((double)content.x + content.width) * scale - 0.5) - 1;
	int py0 = (int)floor((double)content.y * scale - 0.5) + 1;
	int py1 = (int)ceil(((double)content.y + content.height) * scale - 0.5) - 1;

	double texel_w = (double)phys_w / dst_w;
	double texel_h = (double)phys_h / dst_h;
	int origin_x = round_px(ring_x * scale);
	int origin_y = round_px(ring_y * scale);
	tl->rounded->border_shader_origin_x = origin_x;
	tl->rounded->border_shader_origin_y = origin_y;
	int ix0 = px0 - origin_x;
	int ix1 = px1 + 1 - origin_x;
	int iy0 = py0 - origin_y;
	int iy1 = py1 + 1 - origin_y;
	ix0 = ix0 < 0 ? 0 : (ix0 > phys_w ? phys_w : ix0);
	iy0 = iy0 < 0 ? 0 : (iy0 > phys_h ? phys_h : iy0);
	ix1 = ix1 < ix0 ? ix0 : (ix1 > phys_w ? phys_w : ix1);
	iy1 = iy1 < iy0 ? iy0 : (iy1 > phys_h ? phys_h : iy1);

	if (!tl->rounded->border_shader_node) {
		tl->rounded->border_shader_node = wlr_scene_buffer_create(tl->border_tree, NULL);
		if (!tl->rounded->border_shader_node)
			return false;
		wlr_scene_node_set_position(&tl->rounded->border_shader_node->node, 0, 0);
		tl->rounded->border_shader_node->point_accepts_input = scene_buffer_no_input;
	}

	if (!ensure_sized_buf(&tl->rounded->border_shader_buf, tl->rounded->border_shader_native,
		&tl->rounded->border_shader_buf_w, &tl->rounded->border_shader_buf_h, phys_w, phys_h))
		return false;

	// one texel is one output pixel, therefore antialiasing is a single texel wide
	float texel = (float)((texel_w + texel_h) * 0.5);
	float outer_r = (float)((double)c->border_radius * scale * texel);

	// the hole's corner radius must not exceed the ring width on any side, or
	// the arc would spill past the hole and cut the ring at the corners
	int inset_x = ix0 < phys_w - ix1 ? ix0 : phys_w - ix1;
	int inset_y = iy0 < phys_h - iy1 ? iy0 : phys_h - iy1;
	int corner = inset_x < inset_y ? inset_x : inset_y;
	float inner_r = outer_r - (float)corner;
	if (inner_r < 0.0f)
		inner_r = 0.0f;

	struct be_border_params bp;
	memset(&bp, 0, sizeof(bp));
	bp.res_w = (float)phys_w;
	bp.res_h = (float)phys_h;
	bp.border_radius = outer_r;
	bp.inner_x = (float)ix0;
	bp.inner_y = (float)iy0;
	bp.inner_w = (float)(ix1 - ix0);
	bp.inner_h = (float)(iy1 - iy0);
	bp.inner_radius = inner_r;
	bp.scale = 1.0f;
	memcpy(bp.border_color, tl->rounded->border_color, sizeof(bp.border_color));
	memcpy(bp.gradient_colors, tl->rounded->gradient_colors, sizeof(bp.gradient_colors));
	bp.gradient_count = tl->rounded->gradient_count;
	bp.gradient_angle = tl->rounded->gradient_angle;
	memcpy(bp.gradient2_colors, tl->rounded->gradient2_colors, sizeof(bp.gradient2_colors));
	bp.gradient2_count = tl->rounded->gradient2_count;
	bp.gradient2_angle = tl->rounded->gradient2_angle;
	bp.gradient_lerp = tl->rounded->gradient_lerp;
	bp.buf_w = phys_w;
	bp.buf_h = phys_h;

	if (!tl->rounded->border_cache_valid ||
			tl->rounded->border_shader_buf != tl->rounded->cached_border_buf || memcmp(&bp,
			&tl->rounded->cached_border_params, sizeof(bp)) != 0) {
		be_effect_resource_t border_dst = be_buffer_resource_make(tl->rounded->border_shader_native,
			phys_w, phys_h, 0, BE_RESOURCE_COLOR_ATTACHMENT, 0);
		effects_backend->render_border(&bp, border_dst);
		tl->rounded->cached_border_params = bp;
		tl->rounded->cached_border_buf = tl->rounded->border_shader_buf;
		tl->rounded->border_cache_valid = true;
	}

	scene_buffer_set_frame(tl->rounded->border_shader_node, tl->rounded->border_shader_buf, phys_w,
		phys_h, 0, 0, ring_w, ring_h);
	wlr_scene_node_set_enabled(&tl->rounded->border_shader_node->node, true);

	for (int i = 0; i < 4; i++)
		if (tl->border_rects[i])
			wlr_scene_rect_set_color(tl->border_rects[i], COLOR_TRANSPARENT);

	return true;
}

void effects_dirty_rounded_view(view_t *view) {
	if (!view || !view->rounded || !view->node || !view->node->client)
		return;
	view->rounded->round_dirty = true;
	surface_rounded_damage_output(view);
}

// the box the rounded border, corner masks and material effects wrap, in output
// coordinates
struct wlr_box effects_rounded_frame_rect(view_t *tl) {
	tl->decoration_insets = decoration_insets_for(tl);
	struct wlr_box container_r = get_animated_client_rect(tl);
	view_layout_t layout = {0};
	view_resolve_layout(tl, container_r, tl->decoration_insets, &layout);

	if (tl->rounded && tl->rounded->round_last_frame_valid && tl->saved_surface_tree &&
		tl->saved_surface_tree->node.enabled && !tl->content_tree->node.enabled &&
		!animation_is_resizing(tl->node) && !animation_get_geometry_progress(tl, NULL))
		return tl->rounded->round_last_frame;

	// a resize animation owns the border geometry while it runs
	struct wlr_box anim_offset = {0};
	struct wlr_box anim_size = {0};
	if (animation_get_resize_border(tl, &anim_offset, &anim_size)) {
		layout.frame = (struct wlr_box){
			.x = anim_offset.x,
			.y = anim_offset.y,
			.width = anim_size.width,
			.height = anim_size.height,
		};
	}

	return (struct wlr_box){
		.x = container_r.x + layout.frame.x,
		.y = container_r.y + layout.frame.y,
		.width = layout.frame.width,
		.height = layout.frame.height,
	};
}

static void rounded_commit_cb(struct wl_listener *listener, void *data) {
	(void)data;
	surface_rounded_t *r = wl_container_of(listener, r, round_commit);
	r->round_dirty = true;
	if (r->view)
		surface_rounded_damage_output(r->view);
}

static void rounded_raw_destroy_cb(struct wl_listener *listener, void *data) {
	(void)data;
	surface_rounded_t *r = wl_container_of(listener, r, round_raw_destroy);
	wl_list_remove(&r->round_raw_destroy.link);
	wl_list_init(&r->round_raw_destroy.link);
	r->round_raw_destroy_registered = false;
	if (r->round_raw_opaque_valid) {
		pixman_region32_fini(&r->round_raw_opaque);
		r->round_raw_opaque_valid = false;
	}
	r->round_raw_buf = NULL;
	r->round_active = false;
	r->round_dirty = true;
	if (r->view)
		surface_rounded_damage_output(r->view);
}

typedef struct {
	struct wlr_surface *surface;
	struct wlr_scene_buffer *found;
} raw_buffer_search_t;

static void find_raw_buffer_cb(struct wlr_scene_buffer *buffer, int x, int y, void *data) {
	(void)x;
	(void)y;
	raw_buffer_search_t *search = data;
	if (search->found || !buffer->buffer)
		return;
	struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
	if (scene_surface && scene_surface->surface == search->surface)
		search->found = buffer;
}

static bool rounded_view_eligible(view_t *tl, output_t *output) {
	if (!tl->rounded || !tl->node || !tl->node->client)
		return false;
	client_t *c = tl->node->client;
	if (!c->flags.shown || c->flags.minimized)
		return false;
	if (!tl->node->output || tl->node->output != output)
		return false;
	if (c->border_radius <= 0.0f || c->state == STATE_FULLSCREEN)
		return false;
	return true;
}

static bool rounded_is_dirty(output_t *output) {
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->rounded || !tl->node || !tl->node->client)
			continue;
		if (!tl->node->output || tl->node->output != output)
			continue;
		if (rounded_view_eligible(tl, output)) {
			if (tl->rounded->round_dirty || !tl->rounded->round_active || !tl->rounded->round_params_valid)
				return true;
			continue;
		}
		if (tl->rounded->round_active || tl->rounded->round_raw_buf || tl->rounded->round_overlay)
			return true;
	}
	return false;
}

typedef struct round_layer_scan {
	surface_rounded_t *r;
	view_t *tl;
	int frame_x, frame_y;
	int tree_x, tree_y;
	float scale;
	struct be_round_layer *layers;
	size_t count, cap;
} round_layer_scan_t;

static void round_affine_uv(const struct wlr_fbox *src, int bw, int bh, enum wl_output_transform tr,
		float affine[8]) {
	double W = bw > 0 ? (double)bw : 1.0;
	double H = bh > 0 ? (double)bh : 1.0;
	double u0 = src->x / W, v0 = src->y / H;
	double uw = src->width / W, vh = src->height / H;
	double ou = u0, ov = v0, xu = uw, xv = 0.0, yu = 0.0, yv = vh;
	switch (tr) {
	case WL_OUTPUT_TRANSFORM_NORMAL:
		break;
	case WL_OUTPUT_TRANSFORM_180:
		ou = u0 + uw;
		ov = v0 + vh;
		xu = -uw;
		yv = -vh;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED:
		ou = u0 + uw;
		xu = -uw;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_180:
		ov = v0 + vh;
		yv = -vh;
		break;
	case WL_OUTPUT_TRANSFORM_90:
		ov = v0 + vh;
		xu = 0.0;
		xv = -vh;
		yu = uw;
		yv = 0.0;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		ou = u0 + uw;
		xu = 0.0;
		xv = vh;
		yu = -uw;
		yv = 0.0;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_90:
		xu = 0.0;
		xv = vh;
		yu = uw;
		yv = 0.0;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_270:
		ou = u0 + uw;
		ov = v0 + vh;
		xu = 0.0;
		xv = -vh;
		yu = -uw;
		yv = 0.0;
		break;
	default:
		break;
	}
	affine[0] = (float)ou;
	affine[1] = (float)ov;
	affine[2] = (float)xu;
	affine[3] = (float)xv;
	affine[4] = (float)yu;
	affine[5] = (float)yv;
	affine[6] = 0.0f;
	affine[7] = 0.0f;
}

static bool round_scan_add(round_layer_scan_t *s, const struct be_round_layer *layer) {
	if (s->count == s->cap) {
		size_t cap = s->cap ? s->cap * 2 : 8;
		struct be_round_layer *layers = realloc(s->layers, cap *sizeof(*layers));
		if (!layers)
			return false;
		s->layers = layers;
		s->cap = cap;
	}
	s->layers[s->count++] = *layer;
	return true;
}

static void round_collect_layer_cb(struct wlr_scene_buffer *buffer, int sx, int sy, void *data) {
	round_layer_scan_t *s = data;
	if (!buffer || !buffer->buffer)
		return;
	surface_rounded_t *r = s->r;
	if (r->round_has_saved_opacity && r->round_saved_opacity <= 0.0f)
		return;
	if (buffer != r->round_raw_buf) {
		surface_round_hidden_t *hidden = surface_rounded_hidden_find(r, buffer);
		if (!hidden)
			hidden = surface_rounded_hide_buffer(r, buffer);
		if (!hidden)
			return;
		if (buffer->opacity != 0.0f) {
			hidden->saved_opacity = buffer->opacity;
			wlr_scene_buffer_set_opacity(buffer, 0.0f);
		}
		if (hidden->saved_opacity <= 0.0f)
			return;
	}

	struct wlr_texture *tex = NULL;
	struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
	if (scene_surface && scene_surface->surface) {
		surface_rounded_watch_surface(r, scene_surface->surface);
		tex = wlr_surface_get_texture(scene_surface->surface);
	}
	if (!tex)
		tex = buffer->WLR_PRIVATE.texture;
	if (!tex && buffer->buffer) {
		struct wlr_client_buffer *client_buffer = wlr_client_buffer_get(buffer->buffer);
		if (client_buffer)
			tex = client_buffer->texture;
	}
	if (!tex || tex->width <= 0 || tex->height <= 0)
		return;

	int bw = buffer->WLR_PRIVATE.buffer_width;
	int bh = buffer->WLR_PRIVATE.buffer_height;
	if (bw <= 0 && buffer->buffer)
		bw = buffer->buffer->width;
	if (bh <= 0 && buffer->buffer)
		bh = buffer->buffer->height;
	if (bw <= 0)
		bw = tex->width;
	if (bh <= 0)
		bh = tex->height;

	struct wlr_fbox src = buffer->src_box;
	if (wlr_fbox_empty(&src))
		src = (struct wlr_fbox){
			0,
			0,
			(double)bw,
			(double)bh
		};
	struct wlr_fbox tbox = {0};
	wlr_fbox_transform(&tbox, &src, buffer->transform, bw, bh);
	double dw = buffer->dst_width > 0 ? buffer->dst_width : tbox.width;
	double dh = buffer->dst_height > 0 ? buffer->dst_height : tbox.height;
	if (dw <= 0.0 || dh <= 0.0)
		return;

	int gx = s->tree_x + sx;
	int gy = s->tree_y + sy;
	struct be_round_layer layer;
	memset(&layer, 0, sizeof(layer));
	layer.tex = tex;
	layer.keepalive = buffer->buffer;
	layer.dst[0] = (float)(gx - s->frame_x) * s->scale;
	layer.dst[1] = (float)(gy - s->frame_y) * s->scale;
	layer.dst[2] = (float)dw * s->scale;
	layer.dst[3] = (float)dh * s->scale;
	round_affine_uv(&src, bw, bh, buffer->transform, layer.uv_affine);
	layer.uv_affine[6] = 1.0f;
	layer.solid = false;
	round_scan_add(s, &layer);
}

static uint64_t round_params_hash(int buf_w, int buf_h, const struct be_round_params *p) {
	uint64_t h = 1469598103934665603ULL;
	const uint8_t *parts[] = {
		(const uint8_t *) & buf_w,
		(const uint8_t *)&buf_h,
		(const uint8_t *)p->radii,
		(const uint8_t *)&p->aa,
	};
	size_t lens[] = {
		sizeof(buf_w),
		sizeof(buf_h),
		sizeof(p->radii),
		sizeof(p->aa)
	};
	for (size_t i = 0; i < 4; i++) {
		for (size_t j = 0; j < lens[i]; j++) {
			h ^= parts[i][j];
			h *= 1099511628211ULL;
		}
	}
	for (int i = 0; i < p->layer_count; i++) {
		const uint8_t *bytes = (const uint8_t *)&p->layers[i];
		for (size_t j = 0; j < sizeof(p->layers[i]); j++) {
			h ^= bytes[j];
			h *= 1099511628211ULL;
		}
	}
	return h;
}

static bool process_rounded_view(output_t *output, view_t *tl) {
	surface_rounded_t *r = tl->rounded;
	if (!rounded_view_eligible(tl, output)) {
		if (r->round_active || r->round_overlay || r->round_raw_buf)
			surface_rounded_clear_buffers(tl);
		r->round_dirty = false;
		return false;
	}

	struct wlr_surface *wlr_surface = view_wlr_surface(tl);
	if (!wlr_surface) {
		surface_rounded_clear_buffers(tl);
		r->round_dirty = false;
		return false;
	}

	if (r->round_surface != wlr_surface || !r->round_commit_registered) {
		if (r->round_commit_registered) {
			wl_list_remove(&r->round_commit.link);
			wl_list_init(&r->round_commit.link);
		}
		r->round_commit.notify = rounded_commit_cb;
		wl_signal_add(&wlr_surface->events.commit, &r->round_commit);
		r->round_commit_registered = true;
		r->round_surface = wlr_surface;
		r->round_dirty = true;
	}

	if (!r->round_deco_synced) {
		r->round_deco_synced = true;
		decoration_view_update(tl);
	}

	if ((!r->round_raw_buf || r->round_dirty) && tl->content_tree && tl->content_tree->node.enabled) {
		raw_buffer_search_t search = {
			.surface = wlr_surface,
		};
		wlr_scene_node_for_each_buffer(&tl->content_tree->node, find_raw_buffer_cb, &search);
		struct wlr_scene_buffer *raw = search.found;
		if (raw != r->round_raw_buf) {
			if (r->round_raw_buf && r->round_raw_opaque_valid)
				wlr_scene_buffer_set_opaque_region(r->round_raw_buf, &r->round_raw_opaque);
			if (r->round_raw_opaque_valid) {
				pixman_region32_fini(&r->round_raw_opaque);
				r->round_raw_opaque_valid = false;
			}
			if (r->round_raw_destroy_registered) {
				wl_list_remove(&r->round_raw_destroy.link);
				wl_list_init(&r->round_raw_destroy.link);
				r->round_raw_destroy_registered = false;
			}
			r->round_raw_buf = raw;
			if (raw) {
				r->round_raw_destroy.notify = rounded_raw_destroy_cb;
				wl_signal_add(&raw->node.events.destroy, &r->round_raw_destroy);
				r->round_raw_destroy_registered = true;
			}
		}
	}

	struct wlr_scene_buffer *raw = r->round_raw_buf;
	if (!raw) {
		surface_rounded_clear_buffers(tl);
		r->round_dirty = false;
		return false;
	}

	if (!r->round_active && !r->round_has_saved_opacity && raw->node.enabled) {
		r->round_saved_opacity = raw->opacity;
		r->round_has_saved_opacity = true;
	}
	if (raw->opacity != 0.0f)
		wlr_scene_buffer_set_opacity(raw, 0.0f);
	if (!pixman_region32_empty(&raw->opaque_region)) {
		if (r->round_raw_opaque_valid)
			pixman_region32_fini(&r->round_raw_opaque);
		pixman_region32_init(&r->round_raw_opaque);
		pixman_region32_copy(&r->round_raw_opaque, &raw->opaque_region);
		r->round_raw_opaque_valid = true;
		pixman_region32_t empty_region;
		pixman_region32_init(&empty_region);
		wlr_scene_buffer_set_opaque_region(raw, &empty_region);
		pixman_region32_fini(&empty_region);
	}

	struct wlr_texture *tex = wlr_surface_get_texture(wlr_surface);
	if (!tex || tex->width <= 0 || tex->height <= 0)
		return false;

	client_t *c = tl->node->client;
	struct wlr_box frame = effects_rounded_frame_rect(tl);
	if (frame.width <= 0 || frame.height <= 0)
		return false;

	int tree_x, tree_y;
	if (!wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y))
		return false;

	float scale = output->wlr_output->scale;
	int buf_w = round_px((double)frame.width * scale);
	int buf_h = round_px((double)frame.height * scale);
	if (buf_w <= 0 || buf_h <= 0)
		return false;

	int titlebar_h = 0;
	float titlebar_color[4] = {0};
	bool has_titlebar = decoration_titlebar_appearance(tl, &titlebar_h,
		titlebar_color) && titlebar_h > 0;

	float bw_i = (float)node_border_width(tl->node);
	float inner_r = c->border_radius > bw_i ? c->border_radius - bw_i : 0.0f;
	if (inner_r < 0.0f)
		inner_r = 0.0f;
	float r_px = inner_r * scale;
	float max_r = 0.5f * (float)(buf_w < buf_h ? buf_w : buf_h);
	if (r_px > max_r)
		r_px = max_r;

	round_layer_scan_t scan = {
		.r = r,
		.tl = tl,
		.frame_x = frame.x,
		.frame_y = frame.y,
		.tree_x = tree_x,
		.tree_y = tree_y,
		.scale = scale,
	};
	if (has_titlebar) {
		int tb_px = round_px((double)titlebar_h * scale);
		if (tb_px > buf_h)
			tb_px = buf_h;
		if (tb_px > 0) {
			struct be_round_layer layer;
			memset(&layer, 0, sizeof(layer));
			layer.solid = true;
			layer.dst[0] = 0;
			layer.dst[1] = 0;
			layer.dst[2] = (float)buf_w;
			layer.dst[3] = (float)tb_px;
			layer.uv_affine[6] = 1.0f;
			layer.solid_color[0] = titlebar_color[0] * titlebar_color[3];
			layer.solid_color[1] = titlebar_color[1] * titlebar_color[3];
			layer.solid_color[2] = titlebar_color[2] * titlebar_color[3];
			layer.solid_color[3] = titlebar_color[3];
			round_scan_add(&scan, &layer);
		}
	}
	// only scan tree that is currently visible during a resize
	if (tl->saved_surface_tree && tl->saved_surface_tree->node.enabled)
		wlr_scene_node_for_each_buffer(&tl->saved_surface_tree->node, round_collect_layer_cb, &scan);
	else if (tl->content_tree && tl->content_tree->node.enabled)
		wlr_scene_node_for_each_buffer(&tl->content_tree->node, round_collect_layer_cb, &scan);
	if (scan.count == 0) {
		free(scan.layers);
		if (r->round_overlay)
			wlr_scene_node_set_enabled(&r->round_overlay->node, false);
		r->round_dirty = false;
		return false;
	}

	struct be_round_params params = {0};
	params.buf_w = buf_w;
	params.buf_h = buf_h;
	for (int i = 0; i < 4; i++)
		params.radii[i] = r_px;
	params.aa = scale > 1.0f ? scale : 1.0f;
	params.layer_count = (int)scan.count;
	params.layers = scan.layers;
	uint64_t layer_hash = round_params_hash(buf_w, buf_h, &params);

	bool buf_resized = buf_w != r->round_buf_w || buf_h != r->round_buf_h || !r->round_buf;
	if (buf_resized) {
		if (r->round_buf)
			effects_destroy_buffer(&r->round_buf, r->round_native);
		if (!ensure_output_buf(&r->round_buf, r->round_native, buf_w, buf_h)) {
			r->round_buf_w = 0;
			r->round_buf_h = 0;
			free(scan.layers);
			return false;
		}
		r->round_buf_w = buf_w;
		r->round_buf_h = buf_h;
		r->round_params_valid = false;
	}

	bool updated = false;
	bool content_changed = r->round_dirty || !r->round_params_valid || r->round_hash != layer_hash;
	if (content_changed) {
		be_effect_resource_t target = be_buffer_resource_make(r->round_native, buf_w, buf_h, 0,
			BE_RESOURCE_COLOR_ATTACHMENT, 0);
		if (!effects_backend->apply_rounding(target, &params)) {
			free(scan.layers);
			r->round_dirty = false;
			return false;
		}
		updated = true;
		r->round_hash = layer_hash;
		r->round_params_valid = true;
		r->round_dirty = false;
	}
	free(scan.layers);
	r->round_active = true;

	if (!r->round_overlay) {
		r->round_overlay = wlr_scene_buffer_create(tl->scene_tree, NULL);
		if (!r->round_overlay)
			return false;
		wlr_scene_node_place_above(&r->round_overlay->node, &tl->content_tree->node);
		if (tl->decoration_tree)
			wlr_scene_node_place_below(&r->round_overlay->node, &tl->decoration_tree->node);
		if (tl->border_tree)
			wlr_scene_node_place_below(&r->round_overlay->node, &tl->border_tree->node);
		r->round_overlay->point_accepts_input = scene_buffer_no_input;
	}

	if (tl->saved_surface_tree && tl->saved_surface_tree->node.enabled) {
		wlr_scene_node_place_above(&r->round_overlay->node, &tl->saved_surface_tree->node);
		if (tl->decoration_tree)
			wlr_scene_node_place_below(&r->round_overlay->node, &tl->decoration_tree->node);
		if (tl->border_tree)
			wlr_scene_node_place_below(&r->round_overlay->node, &tl->border_tree->node);
	}
	scene_buffer_set_frame(r->round_overlay, r->round_buf, buf_w, buf_h, frame.x - tree_x,
		frame.y - tree_y, frame.width, frame.height);
	wlr_scene_node_set_enabled(&r->round_overlay->node, true);
	float overlay_opacity = r->round_has_saved_opacity ? r->round_saved_opacity : 1.0f;
	if (r->round_overlay->opacity != overlay_opacity)
		wlr_scene_buffer_set_opacity(r->round_overlay, overlay_opacity);
	r->round_last_frame = frame;
	r->round_last_frame_valid = true;
	return updated;
}

static bool process_rounded_surfaces(output_t *output) {
	bool updated = false;
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->rounded || !tl->node || !tl->node->client)
			continue;
		if (!tl->node->output || tl->node->output != output)
			continue;
		if (process_rounded_view(output, tl))
			updated = true;
	}
	return updated;
}

static be_effect_resource_t capture_full_scene_to_tex(output_t *output, effects_output_t *ctx) {
	int w = output->width, h = output->height;
	if (!ctx->capture_output || !ctx->capture_scene_output)
		return (be_effect_resource_t){0};
	if (w <= 0 || h <= 0)
		return (be_effect_resource_t){0};

	if (!effects_backend->ensure_screen_shader || !effects_backend->ensure_screen_shader(&ctx->be_state,
		w, h))
		return (be_effect_resource_t){0};

	wlr_scene_output_set_position(ctx->capture_scene_output, output->lx, output->ly);

	// hide the shader overlay to avoid a feedback loop
	if (server.shader_tree && server.shader_tree->node.enabled)
		wlr_scene_node_set_enabled(&server.shader_tree->node, false);

	wlr_damage_ring_add_whole(&ctx->capture_scene_output->damage_ring);

	struct wlr_scene_output_state_options opts = {
		.swapchain = ctx->full_swapchain
	};
	bool ok = wlr_scene_output_build_state(ctx->capture_scene_output, &ctx->capture_state, &opts);

	if (server.shader_tree && !server.shader_tree->node.enabled)
		wlr_scene_node_set_enabled(&server.shader_tree->node, true);

	wlr_scene_output_set_position(ctx->capture_scene_output, -0x7fff, -0x7fff);

	if (!ok || !ctx->capture_state.buffer) {
		if (ctx->capture_state.buffer)
			wlr_buffer_unlock(ctx->capture_state.buffer);
		ctx->capture_state.buffer = NULL;
		return (be_effect_resource_t){0};
	}

	be_effect_resource_t result = {0};
	be_effect_resource_t dst = be_buffer_resource_make(ctx->be_state.screen_shader.native_handle,
		ctx->be_state.screen_shader.width, ctx->be_state.screen_shader.height, 0,
		BE_RESOURCE_COLOR_ATTACHMENT, 0);
	effects_backend->capture_readback(ctx->capture_state.buffer, &ctx->be_state, dst, 0, 0, w, h, 0, 0,
		w, h, ctx->backdrop_gen, &result);

	wlr_buffer_unlock(ctx->capture_state.buffer);
	ctx->capture_state.buffer = NULL;
	return result;
}

static void handle_screen_shader_frame(output_t *output) {
	effects_output_t *ctx = output->effects;
	if (!ctx || !ctx->screen_shader_node)
		return;

	if (!settings.screen_shader_enabled) {
		wlr_scene_node_set_enabled(&ctx->screen_shader_node->node, false);
		return;
	}

	int w = output->width, h = output->height;
	if (w <= 0 || h <= 0)
		return;

	be_effect_resource_t src = capture_full_scene_to_tex(output, ctx);
	if (!src.valid) {
		wlr_scene_node_set_enabled(&ctx->screen_shader_node->node, false);
		return;
	}

	if (!ensure_output_buf(&ctx->screen_shader_buf, ctx->screen_shader_native, w, h)) {
		wlr_scene_node_set_enabled(&ctx->screen_shader_node->node, false);
		return;
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	// the screen shader program and time tracking are managed by the backend
	struct be_screen_shader_params ssp = {
		.type = SCREEN_SHADER_CUSTOM,
		.time = (float)now.tv_sec + (float)now.tv_nsec * 1e-9f,
		.scale = output->wlr_output->scale
	};
	be_effect_resource_t ss_dst = be_buffer_resource_make(ctx->screen_shader_native, w, h, 0,
		BE_RESOURCE_COLOR_ATTACHMENT, 0);
	effects_backend->apply_screen_shader(src, ss_dst, w, h, &ssp);

	scene_buffer_set_frame(ctx->screen_shader_node, ctx->screen_shader_buf, w, h, output->lx,
		output->ly, w, h);
	wlr_scene_node_set_enabled(&ctx->screen_shader_node->node, true);
}

void effects_evict_buffers(void) {
	if (!effects_state.available)
		return;

	effects_state.eviction_counter++;
	if (effects_state.eviction_counter % 10 != 0)
		return;

	// free output-wide buffers when their feature is disabled
	if (!settings.blur_enabled || !settings.mica_enabled) {
		output_t *o;
		wl_list_for_each(o, &mon_list, link) {
			effects_output_t *ctx = o->effects;
			if (!ctx)
				continue;
			if (!settings.blur_enabled) {
				if (ctx->blur_buf) {
					effects_destroy_buffer(&ctx->blur_buf, ctx->blur_native);
					ctx->blur_gen = 0;
				}
				if (ctx->layer_blur_buf) {
					effects_destroy_buffer(&ctx->layer_blur_buf, ctx->layer_blur_native);
					ctx->layer_blur_gen = 0;
				}
			}
			if (!settings.mica_enabled && ctx->mica_buf) {
				effects_destroy_buffer(&ctx->mica_buf, ctx->mica_native);
				ctx->mica_dirty = true;
			}
		}
	}

	if (wl_list_empty(&server.views))
		return;

	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		bool visible = tl->node && tl->node->client && tl->node->client->flags.shown;
		if (!visible && tl->scene_tree && animation_has_fade_out(tl->scene_tree))
			visible = true;

		if (tl->blur) {
			// visual eviction
			if (blur_count(tl->blur) > 0 && !settings.blur_enabled)
				blur_set_buffer_null(tl->blur);
			if (tl->blur->acrylic_node && !settings.blur_enabled)
				wlr_scene_buffer_set_buffer(tl->blur->acrylic_node, NULL);
			if (tl->blur->mica_node && !settings.mica_enabled)
				wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);

			// memory eviction
			if (tl->blur->blur_buf && (!visible || !settings.blur_enabled)) {
				blur_set_buffer_null(tl->blur);
				effects_destroy_buffer(&tl->blur->blur_buf, tl->blur->blur_native);
				tl->blur->blur_buf_cap_w = 0;
				tl->blur->blur_buf_cap_h = 0;
				tl->blur->blur_mask_valid = false;
				tl->blur->blur_mask_gen = 0;
			}
			if (tl->blur->acrylic_buf && (!visible || !settings.blur_enabled)) {
				if (tl->blur->acrylic_node && tl->blur->acrylic_node->buffer == tl->blur->acrylic_buf)
					wlr_scene_buffer_set_buffer(tl->blur->acrylic_node, NULL);
				effects_destroy_buffer(&tl->blur->acrylic_buf, tl->blur->acrylic_native);
			}
			if (tl->blur->mica_win_buf && (!visible || !settings.mica_enabled)) {
				if (tl->blur->mica_node && tl->blur->mica_node->buffer == tl->blur->mica_win_buf)
					wlr_scene_buffer_set_buffer(tl->blur->mica_node, NULL);
				effects_destroy_buffer(&tl->blur->mica_win_buf, tl->blur->mica_win_native);
				tl->blur->mica_win_cap_w = 0;
				tl->blur->mica_win_cap_h = 0;
				tl->blur->mica_win_valid = false;
			}
		}

		// only evict from hidden toplevels
		if (tl->rounded) {
			if (tl->rounded->border_shader_buf && !visible) {
				if (tl->rounded->border_shader_node)
					wlr_scene_buffer_set_buffer(tl->rounded->border_shader_node, NULL);
				effects_destroy_buffer(&tl->rounded->border_shader_buf, tl->rounded->border_shader_native);
				tl->rounded->border_shader_buf_w = 0;
				tl->rounded->border_shader_buf_h = 0;
				tl->rounded->border_cache_valid = false;
			}
		}
	}
}

// returns true if the current damage overlaps any active effect region on this output
static bool effect_regions_damaged(output_t *output, pixman_region32_t *damage) {
	if (pixman_region32_empty(damage))
		return false;

	effects_output_t *ctx = output->effects;
	pixman_region32_t *region = &ctx->scratch_region_a;
	pixman_region32_clear(region);

	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!view_on_output(tl, output))
			continue;
		if (!tl->blur || (blur_count(tl->blur) == 0 && !tl->blur->acrylic_node && !tl->blur->mica_node))
			continue;

		if (blur_count(tl->blur) > 0 && !pixman_region32_empty(&tl->blur->blur_region)) {
			int lx, ly;
			if (!wlr_scene_node_coords(&tl->scene_tree->node, &lx, &ly))
				continue;
			int sox, soy;
			if (!view_get_surface_offset(tl, &sox, &soy))
				continue;
			int n;
			const pixman_box32_t *boxes = pixman_region32_rectangles(&tl->blur->blur_region, &n);
			for (int i = 0; i < n; i++) {
				pixman_region32_union_rect(region, region, lx - output->lx + sox + boxes[i].x1,
					ly - output->ly + soy + boxes[i].y1, boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1);
			}
			continue;
		}

		struct wlr_box r = get_animated_client_rect(tl);
		r.x -= output->lx;
		r.y -= output->ly;
		if (r.width <= 0 || r.height <= 0)
			continue;
		pixman_region32_union_rect(region, region, r.x, r.y, r.width, r.height);
	}

	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link) {
			if (blur_pool_count(&ls->blur_pool) == 0 || !ls->mapped)
				continue;
			if (pixman_region32_empty(&ls->blur_region))
				continue;
			int lx, ly;
			if (!wlr_scene_node_coords(&ls->scene_tree->node, &lx, &ly))
				continue;
			int n;
			const pixman_box32_t *boxes = pixman_region32_rectangles(&ls->blur_region, &n);
			for (int j = 0; j < n; j++) {
				pixman_region32_union_rect(region, region, lx - output->lx + boxes[j].x1,
					ly - output->ly + boxes[j].y1, boxes[j].x2 - boxes[j].x1, boxes[j].y2 - boxes[j].y1);
			}
		}
	}

	if (pixman_region32_empty(region))
		return false;

	pixman_region32_intersect(&ctx->scratch_region_b, damage, region);
	return !pixman_region32_empty(&ctx->scratch_region_b);
}

// returns true if a window/layer has a pending change that must be pushed to the
// scene even when no backdrop damage intersects an effect region
static bool effects_pending_update(output_t *output) {
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!view_on_output(tl, output))
			continue;
		if (tl->blur && blur_count(tl->blur) > 0 && tl->blur->blur_region_dirty)
			return true;
		if (tl->shadow && tl->node->client->flags.shadow && (tl->shadow->shadow_dirty ||
			tl->shadow->shadow_geometry_dirty))
			return true;
		if (settings.glow_enabled && tl->node->client->flags.glow &&
			tl->node->client->state != STATE_FULLSCREEN && settings.glow_range > 0.0f && (!tl->glow ||
			tl->glow->glow_dirty || tl->glow->glow_geometry_dirty ||
			tl->glow->glow_state != view_border_state(tl)))
			return true;
		if (tl->rounded && tl->rounded->round_dirty)
			return true;
	}
	for (int i = 0; i < 4; i++) {
		layer_surface_t *ls;
		wl_list_for_each(ls, &output->layers[i], link)
			if (blur_pool_count(&ls->blur_pool) > 0 && ls->mapped && ls->blur_region_dirty)
				return true;
	}
	return false;
}

// returns true if a toplevel border must be re-rendered
static bool effects_border_pending(output_t *output) {
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->rounded || !tl->rounded->border_dirty)
			continue;
		if (!view_on_output(tl, output))
			continue;
		return true;
	}
	return false;
}

// render shader borders for toplevels whose border changed
static void render_dirty_borders(output_t *output) {
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->rounded)
			continue;
		if (!view_on_output(tl, output))
			continue;
		client_t *c = tl->node->client;

		// use shader if rounded corners or a gradient is set
		bool has_gradient = (tl->rounded->gradient_count >= 2);
		if (c->border_radius <= 0.0f && !has_gradient) {
			tl->rounded->border_dirty = false;
			continue;
		}

		// fullscreen toplevels never show their rounded border
		if (c->state == STATE_FULLSCREEN) {
			if (tl->rounded->border_shader_node)
				wlr_scene_node_set_enabled(&tl->rounded->border_shader_node->node, false);
			tl->rounded->border_dirty = false;
			continue;
		}

		if (transaction_layout_pending(tl->node))
			continue;

		struct wlr_box content = effects_rounded_frame_rect(tl);

		if (tl->geometry.width <= 0 || tl->geometry.height <= 0)
			continue;

		float scale = tl->node->output->wlr_output->scale;
		int bw = node_border_width(tl->node);
		if (tl->rounded->border_shader_origin_x != round_px(((double)content.x - bw) * scale) ||
			tl->rounded->border_shader_origin_y != round_px(((double)content.y - bw) * scale))
			tl->rounded->border_dirty = true;

		if (!tl->rounded->border_dirty)
			continue;

		render_view_border(tl, content);
		tl->rounded->border_dirty = false;
	}
}

// invalidate cached backdrop and blur buffers after active desktop changes
static void invalidate_output_backdrop(effects_output_t *ctx) {
	ctx->shared_bg_valid = false;
	ctx->combined_bg_valid = false;
	ctx->frame_capture.valid = false;
	ctx->frame_capture.generation = 0;
	ctx->combined_frame_capture.valid = false;
	ctx->combined_frame_capture.generation = 0;
	ctx->blur_gen = 0;
	ctx->layer_blur_gen = 0;
	ctx->mica_dirty = true;
	ctx->mica_src_valid = false;
	ctx->workspace_buffers_invalid = true;
	pixman_region32_clear(&ctx->moving_blur_region);
	pixman_region32_clear(&ctx->moving_content_region);

	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		tl->effects_last_rect_valid = false;
		if (!tl->blur)
			continue;
		tl->blur->blur_mask_valid = false;
		tl->blur->blur_mask_gen = 0;
		tl->blur->last_damage_valid = false;
		tl->blur->mica_win_valid = false;
		effects_destroy_buffer(&tl->blur->acrylic_buf, tl->blur->acrylic_native);
	}
}

// force output to redraw effect surfaces after content change
static void damage_effect_windows(output_t *output) {
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || !view_on_output(tl, output))
			continue;
		if (blur_count(tl->blur) == 0 && !tl->blur->mica_node && !tl->blur->acrylic_node)
			continue;
		struct wlr_box r = view_blur_damage_rect(tl, output);
		output_damage_rect(output, r.x, r.y, r.width, r.height);
	}
}

static bool workspace_effect_buffers_missing(output_t *output) {
	effects_output_t *ctx = output->effects;
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur || !view_on_output(tl, output))
			continue;

		client_t *c = tl->node->client;
		bool masked = c && c->border_radius > 0.0f && c->state != STATE_FULLSCREEN;
		if (settings.blur_enabled && blur_count(tl->blur) > 0) {
			if (ctx->workspace_buffers_invalid || (masked && (!tl->blur->blur_buf ||
				tl->blur->blur_mask_valid == false)) || (!masked && !ctx->blur_buf))
				return true;
		}
		if (tl->blur->acrylic_node && (ctx->workspace_buffers_invalid || !tl->blur->acrylic_buf))
			return true;
		if (settings.mica_enabled && tl->blur->mica_node && (ctx->workspace_buffers_invalid ||
			!ctx->mica_buf || (masked && !tl->blur->mica_win_valid)))
			return true;
	}

	return false;
}

static bool snapshot_effects_active = false;

// forget cached backdrop and blur buffers for later rebuild
static void effects_reset_backdrop_cache(effects_output_t *ctx) {
	ctx->shared_bg_valid = false;
	ctx->combined_bg_valid = false;
	ctx->frame_capture.valid = false;
	ctx->frame_capture.generation = 0;
	ctx->combined_frame_capture.valid = false;
	ctx->combined_frame_capture.generation = 0;
	ctx->blur_gen = 0;
	ctx->mica_gen = 0;
	ctx->mica_dirty = true;
	ctx->mica_src_valid = false;
	ctx->layer_blur_gen = 0;
	ctx->workspace_buffers_invalid = true;
	pixman_region32_clear(&ctx->moving_blur_region);
	pixman_region32_clear(&ctx->moving_content_region);
}

void effects_snapshot_prepare(output_t *output) {
	if (!effects_state.available || output == NULL)
		return;
	effects_output_t *ctx = output->effects;
	if (ctx == NULL)
		return;

	bool any_blur = false;
	bool any_mica = false;
	bool any_acrylic = false;
	bool border_dirty = false;
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!view_on_output(tl, output))
			continue;
		if (tl->rounded && tl->rounded->border_dirty)
			border_dirty = true;
		if (!tl->blur)
			continue;
		if (settings.blur_enabled && blur_count(tl->blur) > 0)
			any_blur = true;
		if (settings.mica_enabled && tl->blur->mica_node)
			any_mica = true;
		if (settings.blur_enabled && tl->blur->acrylic_node)
			any_acrylic = true;
	}
	const bool has_backdrop_effects = any_blur || any_mica || any_acrylic;
	const bool rounded_dirty = rounded_is_dirty(output);
	if (!rounded_dirty && !border_dirty && !has_backdrop_effects)
		return;

	if (rounded_dirty && effects_backend->flush_staging)
		effects_backend->flush_staging();
	effects_backend->frame_begin();
	const bool rounded_updated = process_rounded_surfaces(output);
	if (rounded_updated)
		effects_backend->frame_flush();
	render_dirty_borders(output);

	if (has_backdrop_effects) {
		snapshot_effects_active = true;
		effects_reset_backdrop_cache(ctx);
		pixman_region32_clear(&ctx->damage_logical);

		be_effect_resource_t shared_bg = {0};
		if (settings.blur_enabled && (any_blur || any_acrylic))
			shared_bg = capture_backdrop(output, ctx, false, NULL, NULL);
		if (any_blur && rebuild_live_blur(output, shared_bg))
			push_blur_to_toplevels(output);
		if (any_acrylic) {
			rebuild_live_acrylic(output, NULL, shared_bg, false);
			push_acrylic_to_toplevels(output);
		}
		if (any_mica) {
			be_effect_resource_t mica_bg = shared_bg.valid ? shared_bg : capture_backdrop(output, ctx, true,
				NULL, NULL);
			if (mica_bg.valid)
				rebuild_mica(output, mica_bg);
			push_mica_to_toplevels(output);
		}
	}
	effects_backend->frame_end();
}

void effects_snapshot_restore(output_t *output) {
	if (!effects_state.available || !snapshot_effects_active || output == NULL)
		return;
	snapshot_effects_active = false;
	effects_output_t *ctx = output->effects;
	if (ctx == NULL)
		return;
	effects_reset_backdrop_cache(ctx);
	pixman_region32_clear(&ctx->damage_logical);

	// force live pass to rebuild per-window blur and acrylic buffers
	view_t *tl;
	wl_list_for_each(tl, &server.views, link) {
		if (!tl->blur)
			continue;
		if (tl->blur->acrylic_buf) {
			if (tl->blur->acrylic_node && tl->blur->acrylic_node->buffer == tl->blur->acrylic_buf)
				wlr_scene_buffer_set_buffer(tl->blur->acrylic_node, NULL);
			effects_destroy_buffer(&tl->blur->acrylic_buf, tl->blur->acrylic_native);
		}
		tl->blur->blur_mask_valid = false;
		tl->blur->blur_mask_gen = 0;
		tl->blur->mica_win_valid = false;
	}
}

void effects_output_frame(output_t *output) {
	if (!effects_state.available)
		return;
	effects_output_t *ctx = output->effects;
	if (!ctx)
		return;

	output_get_damage_logical(output, &ctx->damage_logical);
	effects_evict_buffers();

	// desktop content changed
	if (ctx->desktop != output->desk) {
		invalidate_output_backdrop(ctx);
		ctx->desktop = output->desk;
	}

	bool workspace_switch = animation_workspace_switch_active(output);
	bool workspace_warmup = workspace_switch && workspace_effect_buffers_missing(output);

	// check if layer blur surfaces need rendering
	bool has_layer_blur = false;
	if (settings.blur_enabled) {
		for (int i = 0; i < 4 && !has_layer_blur; i++) {
			layer_surface_t *ls;
			wl_list_for_each(ls, &output->layers[i], link)
				if (blur_pool_count(&ls->blur_pool) > 0 && ls->mapped) {
					has_layer_blur = true;
				break;
			}
		}
	}

	// check if any visible toplevel blur is on this output
	bool has_window_blur = false;
	bool has_window_mica = false;
	bool has_window_acrylic = false;
	if (settings.blur_enabled || settings.mica_enabled) {
		view_t *tl;
		wl_list_for_each(tl, &server.views, link) {
			if (!tl->blur || !view_on_output(tl, output))
				continue;
			if (settings.blur_enabled && blur_count(tl->blur) > 0)
				has_window_blur = true;
			if (settings.mica_enabled && tl->blur->mica_node)
				has_window_mica = true;
			if (settings.blur_enabled && tl->blur->acrylic_node)
				has_window_acrylic = true;
		}
	}
	const bool has_window_effects = has_window_blur || has_window_mica || has_window_acrylic;

	const bool unified = settings.blur_enabled && has_window_blur && has_layer_blur;
	const bool rounded_dirty = rounded_is_dirty(output);
	if (workspace_switch) {
		if (!has_layer_blur && !rounded_dirty && !has_window_effects)
			return;
		if (!has_window_effects)
			goto layer_only_frame;
	}

	update_moving_blur_region(output, ctx);

	int want_bw, want_bh;
	blur_output_sizes(output->width, output->height, &want_bw, &want_bh);
	if (ctx->width != output->width || ctx->height != output->height || ctx->blur_w != want_bw ||
		ctx->blur_h != want_bh)
		effects_output_resize(ctx, output->width, output->height);

	bool bg_damaged = workspace_switch || !pixman_region32_empty(&ctx->moving_blur_region) ||
		!pixman_region32_empty(&ctx->moving_content_region) || effect_regions_damaged(output,
		&ctx->damage_logical) || effects_pending_update(output);
	if (ctx->effect_nodes_updated) {
		ctx->effect_nodes_updated = false;
		if (!workspace_switch && pixman_region32_empty(&ctx->moving_blur_region) &&
			pixman_region32_empty(&ctx->moving_content_region) && !effects_pending_update(output))
			bg_damaged = false;
	}
	bool mica_dirty = settings.mica_enabled && ctx->mica_dirty;
	bool blur_stale = settings.blur_enabled && has_window_blur && (!ctx->blur_buf ||
		!ctx->blur_native[0] || ctx->blur_gen != ctx->backdrop_gen);
	bool effects_work = bg_damaged || mica_dirty || blur_stale;
	if (!effects_work && !effects_border_pending(output) && !settings.screen_shader_enabled &&
		!rounded_dirty)
		return;

	if (rounded_dirty && effects_backend->flush_staging)
		effects_backend->flush_staging();
	effects_backend->frame_begin();
	bool rounded_updated = process_rounded_surfaces(output);

	// only the border / screen shader needs the context this frame
	if (!effects_work)
		goto after_capture;

	if (rounded_updated)
		effects_backend->frame_flush();

	{
		view_t *tl;
		wl_list_for_each(tl, &server.views, link) {
			if (!tl->shadow || (!tl->shadow->shadow_dirty && !tl->shadow->shadow_geometry_dirty))
				continue;
			if (!view_on_output(tl, output))
				continue;

			if (!tl->node->client->flags.shadow) {
				tl->shadow->shadow_dirty = false;
				tl->shadow->shadow_geometry_dirty = false;
				if (tl->shadow->shadow_node && tl->shadow->shadow_node->node.enabled)
					wlr_scene_node_set_enabled(&tl->shadow->shadow_node->node, false);
				continue;
			}

			if (tl->shadow->shadow_geometry_dirty && !tl->shadow->shadow_dirty) {
				int size = (int)settings.shadow_size;
				if (tl->shadow->shadow_node && size > 0) {
					int bw_i = node_border_width(tl->node);
					const struct wlr_box frame = effects_rounded_frame_rect(tl);
					int buf_w = frame.width + 2 * (bw_i + size);
					int buf_h = frame.height + 2 * (bw_i + size);
					if (buf_w > 0 && buf_h > 0) {
						float scale = tl->node->output ? tl->node->output->wlr_output->scale : 1.0f;
						if (tl->shadow->shadow_buf_w == (int)ceil((double)buf_w * scale) &&
								tl->shadow->shadow_buf_h == (int)ceil((double)buf_h * scale)) {
							int tree_x = 0, tree_y = 0;
							wlr_scene_node_coords(&tl->scene_tree->node, &tree_x, &tree_y);
							wlr_scene_node_set_position(&tl->shadow->shadow_node->node,
								frame.x - tree_x + settings.shadow_offset_x - bw_i - size,
								frame.y - tree_y + settings.shadow_offset_y - bw_i - size);
							if (!tl->shadow->shadow_node->node.enabled)
								wlr_scene_node_set_enabled(&tl->shadow->shadow_node->node, true);
							tl->shadow->shadow_geometry_dirty = false;
							continue;
						}
					}
				}
			}

			render_view_shadow(tl);
			tl->shadow->shadow_dirty = false;
			tl->shadow->shadow_geometry_dirty = false;
		}
	}

	{
		view_t *tl;
		wl_list_for_each(tl, &server.views, link) {
			if (!view_on_output(tl, output))
				continue;

			client_t *c = tl->node->client;
			bool enabled = settings.glow_enabled && c->flags.glow && c->state != STATE_FULLSCREEN &&
				settings.glow_range > 0.0f;
			if (!enabled) {
				if (tl->glow && tl->glow->glow_node && tl->glow->glow_node->node.enabled)
					wlr_scene_node_set_enabled(&tl->glow->glow_node->node, false);
				if (tl->glow) {
					tl->glow->glow_dirty = false;
					tl->glow->glow_geometry_dirty = false;
				}
				continue;
			}

			if (tl->glow && !tl->glow->glow_dirty && !tl->glow->glow_geometry_dirty &&
				tl->glow->glow_state == view_border_state(tl))
				continue;

			render_view_glow(tl);
			if (tl->glow) {
				tl->glow->glow_dirty = false;
				tl->glow->glow_geometry_dirty = false;
			}
		}
	}

	// capture background once for sharing across blur/acrylic/effects
	be_effect_resource_t shared_bg = {0};
	{
		bool needs_bg = false;
		view_t *tl;
		wl_list_for_each(tl, &server.views, link) {
			if (!view_on_output(tl, output))
				continue;
			if (tl->blur && (blur_count(tl->blur) > 0 || tl->blur->acrylic_node)) {
				needs_bg = true;
				break;
			}
		}
		if (needs_bg)
			shared_bg = capture_backdrop_ex(output, ctx, false, NULL, NULL, true, workspace_warmup, NULL);
	}

	uint32_t blur_gen_before = ctx->blur_gen;
	uint32_t mica_gen_before = ctx->mica_gen;
	bool acrylic_rebuilt = false;

	// toplevel blur
	if (settings.blur_enabled && has_window_blur) {
		if (bg_damaged || blur_stale)
			rebuild_live_blur(output, shared_bg);
		push_blur_to_toplevels(output);
	}

	// apply acrylic (before layer blur / corner masks so shared_bg in pong is still valid)
	{
		bool any_acrylic = false;
		view_t *tl;
		wl_list_for_each(tl, &server.views, link) {
			if (tl->blur && tl->blur->acrylic_node && view_on_output(tl, output)) {
				any_acrylic = true;
				break;
			}
		}
		if (any_acrylic) {
			acrylic_rebuilt = rebuild_live_acrylic(output, workspace_switch ? NULL : &ctx->damage_logical,
				shared_bg, false);
			push_acrylic_to_toplevels(output);
		}
	}

	// apply mica before corner masks, rebuild whenever backdrop changes
	if (mica_dirty || (settings.mica_enabled && bg_damaged && mica_backdrop_damaged(output,
			ctx) && (!shared_bg.valid || !ctx->mica_src_valid ||
			ctx->mica_src_gen != shared_bg.generation))) {
		be_effect_resource_t mica_bg = shared_bg.valid ? shared_bg : capture_backdrop(output, ctx, true,
			NULL, NULL);
		if (mica_bg.valid)
			rebuild_mica(output, mica_bg);
		else
			ctx->mica_dirty = false;
	}

	// apply layer blur if needed
	if (has_layer_blur) {
		if (unified) {
			be_effect_resource_t layer_bg = capture_backdrop_combined(output, ctx);
			if (layer_bg.valid && settings.blur_enabled)
				rebuild_live_blur_layers(output, layer_bg);
			else if (settings.blur_enabled)
				rebuild_live_blur_layers(output, (be_effect_resource_t){0});
			push_blur_to_layers(output, ctx->layer_blur_buf);
		} else {
			bool any_layer_needs_blur = settings.blur_enabled && layer_blur_needs_rebuild(output,
				&ctx->damage_logical);
			if (any_layer_needs_blur) {
				rebuild_live_blur_layers(output, (be_effect_resource_t){0});
				push_blur_to_layers(output, ctx->layer_blur_buf);
			}
		}
	}

	if (settings.mica_enabled && ctx->mica_buf)
		push_mica_to_toplevels(output);

	if (ctx->blur_gen != blur_gen_before || ctx->mica_gen != mica_gen_before || acrylic_rebuilt ||
		!pixman_region32_empty(&ctx->moving_blur_region) ||
		!pixman_region32_empty(&ctx->moving_content_region))
		damage_effect_windows(output);

	ctx->workspace_buffers_invalid = false;

after_capture:

	// shader border
	render_dirty_borders(output);

	if (settings.screen_shader_enabled && ctx->screen_shader_node)
		if (!ctx->screen_shader_node->node.enabled || !pixman_region32_empty(&ctx->damage_logical))
			handle_screen_shader_frame(output);

	if (!settings.screen_shader_enabled && ctx->screen_shader_node &&
			ctx->screen_shader_node->node.enabled) {
		wlr_scene_node_set_enabled(&ctx->screen_shader_node->node, false);
	}

	effects_backend->frame_end();
	return;

layer_only_frame:
	{
		int want_bw, want_bh;
		blur_output_sizes(output->width, output->height, &want_bw, &want_bh);
		if (ctx->width != output->width || ctx->height != output->height || ctx->blur_w != want_bw ||
			ctx->blur_h != want_bh)
			effects_output_resize(ctx, output->width, output->height);
	}

	if (rounded_dirty && effects_backend->flush_staging)
		effects_backend->flush_staging();
	effects_backend->frame_begin();
	process_rounded_surfaces(output);

	if (has_layer_blur) {
		bool any_layer_needs_blur = settings.blur_enabled && layer_blur_needs_rebuild(output,
			&ctx->damage_logical);
		if (any_layer_needs_blur) {
			rebuild_live_blur_layers(output, (be_effect_resource_t){0});
			push_blur_to_layers(output, ctx->layer_blur_buf);
		}
	}

	effects_backend->frame_end();
}

enum blur_algorithm blur_algorithm_from_str(const char *str) {
	if (!str)
		return BLUR_ALGORITHM_KAWASE;
	if (streq(str, "kawase"))
		return BLUR_ALGORITHM_KAWASE;
	if (streq(str, "gaussian"))
		return BLUR_ALGORITHM_GAUSSIAN;
	if (streq(str, "box"))
		return BLUR_ALGORITHM_BOX;
	if (streq(str, "refraction"))
		return BLUR_ALGORITHM_REFRACTION;
	if (streq(str, "lens_refraction"))
		return BLUR_ALGORITHM_LENS_REFRACTION;
	if (streq(str, "none"))
		return BLUR_ALGORITHM_NONE;
	wlr_log(WLR_ERROR, "Unknown algorithm '%s', using kawase", str);
	return BLUR_ALGORITHM_KAWASE;
}

const char *effects_algorithm_to_str(enum blur_algorithm algo) {
	switch (algo) {
	case BLUR_ALGORITHM_KAWASE:
		return "kawase";
	case BLUR_ALGORITHM_GAUSSIAN:
		return "gaussian";
	case BLUR_ALGORITHM_BOX:
		return "box";
	case BLUR_ALGORITHM_REFRACTION:
		return "refraction";
	case BLUR_ALGORITHM_LENS_REFRACTION:
		return "lens_refraction";
	default:
		return "none";
	}
}

bool screen_shader_valid(const char *name) {
	if (!effects_state.available)
		return false;
	if (!name || streq(name, "none"))
		return true;

	return effects_backend->get_screen_shader_source(name) != NULL;
}

bool screen_shader_set(const char *name) {
	if (!screen_shader_valid(name))
		return false;
	if (!name || streq(name, "none")) {
		screen_shader_clear();
		return true;
	}

	const char *frag_src = effects_backend->get_screen_shader_source(name);

	effects_backend->frame_begin();
	bool ok = effects_backend->compile_screen_shader(frag_src);
	if (ok) {
		settings.screen_shader_enabled = true;
		str_copy(settings.screen_shader, sizeof(settings.screen_shader), name);
	}
	effects_backend->frame_end();
	return ok;
}

bool screen_shader_load_file(const char *path) {
	if (!effects_state.available || !path)
		return false;

	FILE *f = fopen(path, "r");
	if (!f) {
		wlr_log(WLR_ERROR, "Cannot open '%s'", path);
		return false;
	}

	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	rewind(f);

	if (size <= 0 || size > 1024 * 1024) {
		fclose(f);
		wlr_log(WLR_ERROR, "File '%s' too large or empty", path);
		return false;
	}

	char *src = malloc((size_t)size + 1);
	if (!src) {
		fclose(f);
		return false;
	}

	size_t nread = fread(src, 1, (size_t)size, f);
	fclose(f);
	src[nread] = '\0';

	effects_backend->frame_begin();
	bool ok = effects_backend->compile_screen_shader(src);
	free(src);
	if (ok) {
		settings.screen_shader_enabled = true;
		str_copy(settings.screen_shader, sizeof(settings.screen_shader), path);
	}
	effects_backend->frame_end();
	return ok;
}

void screen_shader_clear(void) {
	if (effects_state.available) {
		effects_backend->frame_begin();
		effects_backend->destroy_screen_shader();
		effects_backend->frame_end();
	}
	settings.screen_shader_enabled = false;
	screen_shader_hide_nodes();
	snprintf(settings.screen_shader, sizeof(settings.screen_shader), "none");
}

void screen_shader_hide_nodes(void) {
	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		if (!m->effects || !m->effects->screen_shader_node)
			continue;
		struct wlr_scene_buffer *node = m->effects->screen_shader_node;
		if (node->buffer)
			wlr_scene_buffer_set_buffer(node, NULL);
		wlr_scene_node_set_enabled(&node->node, false);
		output_schedule_frame(m);
	}
}

const char *screen_shader_get_name(void) {
	return settings.screen_shader;
}
