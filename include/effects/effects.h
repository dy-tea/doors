#pragma once

#include "fwd.h"

#include "effects/backend.h"
#include <pixman.h>
#include <stdbool.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>

struct wlr_scene_output;
struct wlr_buffer;
struct wlr_backend;
struct wlr_output;
struct wlr_scene_buffer;

typedef struct effects_output_t {
	int width, height;
	int blur_w, blur_h;

	be_output_state_t be_state;

	be_effect_resource_t frame_capture, combined_frame_capture;

	struct wlr_buffer *mica_buf;
	uint64_t mica_native[2];
	bool mica_dirty;

	// shared blurred background, reused by every window blur
	struct wlr_buffer *blur_buf;
	uint64_t blur_native[2];
	int blur_buf_w, blur_buf_h;

	// shared blurred layer background, reused by every layer surface blur
	struct wlr_buffer *layer_blur_buf;
	uint64_t layer_blur_native[2];
	int layer_blur_buf_w, layer_blur_buf_h;

	struct wlr_buffer *screen_shader_buf;
	uint64_t screen_shader_native[2];
	struct wlr_scene_buffer *screen_shader_node;

	pixman_region32_t scratch_region_a, scratch_region_b, scratch_region_c;
	pixman_region32_t damage_logical;

	pixman_region32_t moving_blur_region;
	pixman_region32_t moving_content_region;
	uint32_t mica_src_gen;
	bool mica_src_valid;

	struct wlr_backend *capture_backend;
	struct wlr_output *capture_output;
	struct wlr_scene_output *capture_scene_output;
	struct wlr_output_state capture_state;

	struct wlr_swapchain *blur_swapchain;
	struct wlr_swapchain *full_swapchain;

	bool shared_bg_valid;
	bool combined_bg_valid;
	uint32_t backdrop_gen;
	uint32_t blur_gen;
	uint32_t mica_gen;
	uint32_t layer_blur_gen;
	bool applying_effect_nodes;
	bool effect_nodes_updated;
	desktop_t *desktop;
	bool workspace_buffers_invalid;
} effects_output_t;

typedef struct effects_state_t {
	bool available;
	const effects_backend_t *backend;
	int eviction_counter;
} effects_state_t;

extern effects_state_t effects_state;

bool effects_init(void);
void effects_fini(void);

effects_output_t *effects_output_init(int width, int height);
void effects_output_fini(effects_output_t *ctx);
void effects_output_resize(effects_output_t *ctx, int width, int height);

void effects_invalidate_mica(effects_output_t *ctx);

void effects_output_frame(output_t *output);

void effects_snapshot_prepare(output_t *output);
void effects_snapshot_restore(output_t *output);

void effects_dirty_rounded_view(view_t *view);
struct wlr_box effects_rounded_frame_rect(view_t *view);
void effects_update_slide_blur(output_t *output, view_t *tl);
void effects_evict_buffers(void);

enum blur_algorithm blur_algorithm_from_str(const char *str);
const char *effects_algorithm_to_str(enum blur_algorithm algo);

bool screen_shader_valid(const char *name);
bool screen_shader_set(const char *name);
bool screen_shader_load_file(const char *path);
void screen_shader_clear(void);
void screen_shader_hide_nodes(void);
const char *screen_shader_get_name(void);
