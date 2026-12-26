#pragma once

#include "fwd.h"
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <wlr/util/box.h>

typedef struct layer_surface_t layer_surface_t;
struct wlr_scene_tree;

void animation_init(void);
void animation_fini(void);

void animation_set_bezier(const char *name);
const char *animation_get_bezier(void);
void animation_set_duration(uint32_t ms);
uint32_t animation_get_duration(void);

int animation_type_from_name(const char *name);
bool animation_set_type_config(const char *type_name, const char *bezier_name,
	uint32_t duration_ms);
const char *animation_type_get_bezier(const char *type_name);
uint32_t animation_type_get_duration(const char *type_name);
bool animation_set_type_spring(const char *type_name, const char *spring_name);
const char *animation_type_get_spring(const char *type_name);

bool animation_type_set_enabled(const char *type_name, bool enabled);
bool animation_type_get_enabled(const char *type_name);

bool animation_apply_geometry(node_t *node, struct wlr_scene_tree *scene_tree, struct wlr_box target,
	bool animate);

bool animation_apply_geometry_from(node_t *node, struct wlr_scene_tree *scene_tree,
	struct wlr_box from, struct wlr_box target, bool animate);

bool animation_start_workspace_slide(output_t *output, node_t *node,
	struct wlr_scene_tree *scene_tree, struct wlr_box from, struct wlr_box to, bool slide_out);

// slide all scene roots of a desktop during a workspace switch
bool animation_start_desktop_slide(output_t *output, desktop_t *desktop, struct wlr_box from,
	struct wlr_box to, bool slide_out);
void animation_cancel_desktop(const desktop_t *desktop);
void animation_finish_workspace_slides(output_t *output);

// animate overview progress on an output
bool animation_start_overview(output_t *output, bool open);
void animation_cancel_overview(output_t *output);

// slide and fade a window of a special desktop when it is shown or hidden
bool animation_start_overlay_slide(output_t *output, node_t *node, struct wlr_scene_tree *scene_tree,
	struct wlr_box from, struct wlr_box to, bool slide_out);

bool animation_start_resize(view_t *view, struct wlr_box from, struct wlr_box to);
bool animation_any_active(void);

bool animation_fade_in(view_t *view);
bool animation_fade_in_layer(layer_surface_t *layer);
bool animation_fade_out(view_t *view);
bool animation_fade_out_layer(layer_surface_t *layer);
bool animation_is_opacity_fading(view_t *view);
bool animation_is_layer_opacity_fading(layer_surface_t *layer);

bool animation_workspace_switch_active(const output_t *output);
bool animation_node_workspace_slide_out(const node_t *node);
void animation_cancel_node(const node_t *node);
void animation_cancel_output(output_t *output);
void animation_cancel_view(view_t *view);
bool animation_has_fade_out(struct wlr_scene_tree *scene_tree);
void animation_cancel_scene_tree(const struct wlr_scene_tree *scene_tree);

bool animation_update_output(output_t *output, struct timespec now);
void animation_update_slide_blur(output_t *output);

bool animation_is_resizing(node_t *node);
bool animation_get_geometry_progress(view_t *view, struct wlr_box *out);
bool animation_get_opacity_progress(view_t *view, float *out);
bool animation_get_resize_border(view_t *view, struct wlr_box *offset, struct wlr_box *size);
