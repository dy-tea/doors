#pragma once

#include "fwd.h"
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <wayland-util.h>
#include <wlr/util/box.h>

typedef enum {
	ANIM_KIND_NONE = 0,
	ANIM_KIND_RESIZE,
	ANIM_KIND_GEOMETRY,
	ANIM_KIND_WORKSPACE_SLIDE,
	ANIM_KIND_DESKTOP_SLIDE,
	ANIM_KIND_FADE_IN,
	ANIM_KIND_FADE_OUT,
	ANIM_KIND_OVERVIEW,
} animation_kind_t;

typedef struct {
	struct wl_list link;
	animation_kind_t kind;
	bool slide_out;
	node_t *node;
	desktop_t *desktop;
	view_t *view;
	struct wlr_scene_tree *scene_tree;
	struct wlr_scene_tree *saved_tree;
	struct wlr_box from;
	struct wlr_box to;
	struct wlr_box border_offset, border_size;
	struct timespec start;
	uint32_t duration_ms;
	output_t *output;
	float from_opacity, to_opacity;
	bool use_spring;
	double spring_velocity, spring_initial_velocity;
	struct timespec spring_start;
	bool spring_done;
	bool spring_clamped;
	char curve_name[64];
	double eased;
	double progress;
	bool resize_grow_phase;
	bool resize_target_snapshot_ready;
	bool overview_open_target;
	double from_progress, to_progress;
} animation_entry_t;

enum animation_type {
	ANIM_TYPE_GEOMETRY = 0,
	ANIM_TYPE_RESIZE,
	ANIM_TYPE_FADE_IN,
	ANIM_TYPE_FADE_OUT,
	ANIM_TYPE_FADE_IN_LAYER,
	ANIM_TYPE_FADE_OUT_LAYER,
	ANIM_TYPE_WORKSPACE_SLIDE,
	ANIM_TYPE_OVERVIEW_OPEN_CLOSE,
	ANIM_TYPE_COUNT,
};

typedef struct {
	char bezier_name[64];
	uint32_t duration_ms;
	char spring_name[64];
	bool enabled;
} animation_type_config_t;

struct wl_list *animation_list(void);
bool animation_type_enabled(enum animation_type type);

animation_entry_t *animation_entry_create(void);
animation_entry_t *animation_entry_find(const node_t *node);
void animation_entry_tick(animation_entry_t *entry, const struct timespec now);
bool animation_node_has_fade(const node_t *node);
void animation_entry_apply_config(animation_entry_t *entry, enum animation_type type);
void animation_schedule_output(output_t *output);

// slide and workspace transition animations
void animation_cancel_workspace_slides(void);
void animation_finish_workspace_slide(animation_entry_t *entry);
void animation_finish_desktop_slide(animation_entry_t *entry);
void animation_apply_slide_position(const animation_entry_t *entry);
void animation_apply_desktop_slide_position(const animation_entry_t *entry);
void animation_update_blur_slide(output_t *output, animation_entry_t *entry);
void animation_update_blur_desktop_slide(output_t *output, const animation_entry_t *entry);

// resize and geometry animations
void animation_resize_release_view(view_t *view);
bool animation_entry_box(const animation_entry_t *entry, struct wlr_box *out);
void animation_update_resize_entry(animation_entry_t *entry);
