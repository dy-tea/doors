#pragma once

#include "fwd.h"

#include "layer_rule.h"
#include "surface.h"

#include <pixman.h>
#include <stdint.h>
#include <wayland-server.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_scene.h>

typedef struct layer_surface_t {
	struct wl_list link;
	struct wl_list focus_link;
	bool focus_tracked;
	struct wlr_layer_surface_v1 *layer_surface;
	struct wlr_scene_tree *scene_tree;
	struct wlr_scene_layer_surface_v1 *scene_layer;
	struct wlr_scene_tree *saved_tree;
	output_t *output;
	bool mapped;

	enum zwlr_layer_shell_v1_layer layer;
	float opacity;
	bool anim_disabled, blur_from_rule;
	layer_rule_consequence_t rule;

	blur_node_pool_t blur_pool;
	region_blur_cache_t region_cache;
	bool blur_scene_hidden, blur_region_dirty;
	pixman_region32_t blur_region;

	// scrim drawn under the surface for dim_around rules
	struct wlr_scene_rect *dim_scrim;

	struct wl_listener new_popup;
	struct wl_listener destroy;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener surface_commit;
} layer_surface_t;

void arrange_layers(output_t *output);
void focus_layer_surface(layer_surface_t *layer_surface);
void layer_focus_clear(void);
void layer_surface_set_blur(layer_surface_t *ls, bool enabled);

void layer_init(void);
void layer_fini(void);
