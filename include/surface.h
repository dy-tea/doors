#pragma once

#include "borders.h"
#include "effects/backend.h"
#include "fwd.h"
#include <wlr/types/wlr_scene.h>
#include <pixman.h>
#include <stdint.h>

bool scene_buffer_no_input(struct wlr_scene_buffer *buffer, double *sx, double *sy);

struct wlr_scene_tree;

typedef struct blur_node_pool_t {
	struct wlr_scene_buffer **nodes;
	size_t count;
	size_t cap;
} blur_node_pool_t;

static inline size_t blur_pool_count(const blur_node_pool_t *p) {
	return p ? p->count : 0;
}

static inline struct wlr_scene_buffer *blur_pool_get(const blur_node_pool_t *p, size_t i) {
	return (p && i < p->count) ? p->nodes[i] : NULL;
}

void blur_pool_set_count(blur_node_pool_t *p, struct wlr_scene_tree *parent, size_t count);
void blur_pool_set_buffer(blur_node_pool_t *p, struct wlr_buffer *buf);
void blur_pool_set_buffer_null(blur_node_pool_t *p);
void blur_pool_destroy(blur_node_pool_t *p);

typedef struct region_blur_cache_t {
	struct wlr_scene_buffer *node;
	struct wl_listener node_destroy;
	struct wlr_buffer *buf;
	uint64_t native[2];
	int buf_w, buf_h;
	uint8_t *mask;
	size_t mask_cap;
} region_blur_cache_t;

void region_blur_cache_fini(region_blur_cache_t *cache);
void region_blur_cache_node_destroy(struct wl_listener *listener, void *data);

typedef struct surface_blur_t {
	blur_node_pool_t blur_pool;
	region_blur_cache_t region_cache;
	struct wlr_scene_buffer *mica_node;
	struct wlr_scene_buffer *acrylic_node;
	bool blur_scene_hidden;
	struct wlr_buffer *blur_buf;
	uint64_t blur_native[2];
	int blur_buf_cap_w, blur_buf_cap_h;
	struct wlr_buffer *acrylic_buf;
	uint64_t acrylic_native[2];
	struct wlr_buffer *mica_win_buf;
	uint64_t mica_win_native[2];
	int mica_win_cap_w, mica_win_cap_h;
	bool mica_win_valid;
	uint32_t mica_win_gen;
	struct be_corner_mask_params mica_win_params;
	pixman_region32_t blur_region;
	bool blur_region_dirty, blur_mask_valid;
	uint32_t blur_mask_gen;
	struct be_corner_mask_params blur_mask_params;
	struct wlr_box last_damage_rect;
	bool last_damage_valid;
} surface_blur_t;

static inline size_t blur_count(const surface_blur_t *b) {
	return b ? blur_pool_count(&b->blur_pool) : 0;
}

static inline struct wlr_scene_buffer *blur_get(const surface_blur_t *b, size_t i) {
	return (b && i < b->blur_pool.count) ? b->blur_pool.nodes[i] : NULL;
}

static inline void blur_set_node_count(surface_blur_t *b, struct wlr_scene_tree *parent,
		size_t count) {
	if (b)
		blur_pool_set_count(&b->blur_pool, parent, count);
}

static inline void blur_set_buffer(surface_blur_t *b, struct wlr_buffer *buf) {
	if (b)
		blur_pool_set_buffer(&b->blur_pool, buf);
}

static inline void blur_set_buffer_null(surface_blur_t *b) {
	if (b)
		blur_pool_set_buffer_null(&b->blur_pool);
}

static inline void blur_destroy_nodes(surface_blur_t *b) {
	if (b)
		blur_pool_destroy(&b->blur_pool);
}

void surface_blur_region_clip(pixman_region32_t *dst, const pixman_region32_t *region, int surface_w,
	int surface_h);

typedef struct surface_rounded_t surface_rounded_t;
typedef struct surface_round_watch surface_round_watch_t;
typedef struct surface_round_hidden surface_round_hidden_t;

struct surface_rounded_t {
	struct wlr_scene_buffer *border_shader_node;
	struct wlr_buffer *border_shader_buf;
	uint64_t border_shader_native[2];
	int border_shader_buf_w;
	int border_shader_buf_h;
	int border_shader_origin_x;
	int border_shader_origin_y;
	bool border_dirty;
	bool round_dirty;
	float border_color[4];

	float gradient_colors[BORDER_GRADIENT_MAX_STOPS * 4];
	int gradient_count;
	float gradient_angle;
	float gradient2_colors[BORDER_GRADIENT_MAX_STOPS * 4];
	int gradient2_count;
	float gradient2_angle;
	float gradient_lerp;

	view_t *view;
	struct wlr_surface *round_surface;
	struct wlr_scene_buffer *round_overlay;
	struct wlr_buffer *round_buf;
	uint64_t round_native[2];
	int round_buf_w, round_buf_h;
	struct wlr_box round_last_frame;
	bool round_last_frame_valid;
	struct wlr_scene_buffer *round_raw_buf;
	struct wl_listener round_commit;
	struct wl_listener round_raw_destroy;
	bool round_commit_registered;
	bool round_raw_destroy_registered;
	float round_saved_opacity;
	bool round_has_saved_opacity;
	pixman_region32_t round_raw_opaque;
	bool round_raw_opaque_valid;
	bool round_active;
	bool round_deco_synced;
	bool round_params_valid;
	uint64_t round_hash;
	struct wl_list round_watches;
	struct wl_list round_hidden;
	bool round_lists_init;
	float cached_radius;

	struct be_border_params cached_border_params;
	struct wlr_buffer *cached_border_buf;
	bool border_cache_valid;
};

struct surface_round_watch {
	struct wl_list link;
	surface_rounded_t *rounded;
	struct wlr_surface *surface;
	struct wl_listener commit;
	struct wl_listener new_subsurface;
	struct wl_listener destroy;
};

struct surface_round_hidden {
	struct wl_list link;
	surface_rounded_t *rounded;
	struct wlr_scene_buffer *buffer;
	float saved_opacity;
	struct wl_listener destroy;
};

typedef struct surface_shadow_t {
	struct wlr_scene_buffer *shadow_node;
	struct wlr_buffer *shadow_buf;
	uint64_t shadow_native[2];
	int shadow_buf_w;
	int shadow_buf_h;
	bool shadow_dirty;
	bool shadow_geometry_dirty;
} surface_shadow_t;

typedef struct surface_glow_t {
	struct wlr_scene_buffer *glow_node;
	struct wlr_buffer *glow_buf;
	uint64_t glow_native[2];
	int glow_buf_w, glow_buf_h;
	bool glow_dirty, glow_geometry_dirty;
	int glow_state; // 0 normal, 1 active, 2 focused
} surface_glow_t;

typedef enum {
	EFFECT_BLUR,
	EFFECT_MICA,
	EFFECT_ACRYLIC,
} surface_effect_t;

struct wlr_scene_node;

void surface_set_effect(struct wlr_scene_tree *scene_tree, const struct node_t *node,
	struct surface_blur_t **blur, surface_effect_t effect, bool enabled);
void surface_set_border_radius(struct wlr_scene_tree *scene_tree,
	struct wlr_scene_tree *content_tree, struct wlr_scene_tree *border_tree, struct node_t *node,
	struct surface_rounded_t **rounded, struct surface_shadow_t **shadow, float radius);
void surface_set_shadow(struct wlr_scene_tree *scene_tree, const struct node_t *node,
	struct surface_shadow_t **shadow, bool enabled);

void surface_update_rounded(struct surface_rounded_t **rounded, float color[4], border_theme_t *bt);

void surface_client_set_effect(const struct client_t *client, surface_effect_t effect,
	bool enabled);
void surface_client_set_border_radius(struct client_t *client, float radius);
void surface_client_set_shadow(struct client_t *client, bool enabled);
void surface_client_set_glow(struct client_t *client, bool enabled);

void surface_set_opacity(struct wlr_scene_node *node, float opacity);
void rounded_mark_border_size(struct surface_rounded_t *rounded, int content_w, int content_h,
	int border_w, float scale);
void surface_rounded_clear_buffers(view_t *view);
void surface_rounded_fini(surface_rounded_t *rounded);
void surface_rounded_damage_output(view_t *view);
void surface_rounded_watch_surface(surface_rounded_t *rounded, struct wlr_surface *surface);
surface_round_hidden_t *surface_rounded_hidden_find(surface_rounded_t *rounded,
	struct wlr_scene_buffer *buffer);
surface_round_hidden_t *surface_rounded_hide_buffer(surface_rounded_t *rounded,
	struct wlr_scene_buffer *buffer);
