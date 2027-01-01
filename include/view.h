#pragma once

#include "decoration.h"
#include "surface.h"

#include <wayland-server-core.h>
#include <wayland-server.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/util/box.h>

struct dim_scrim_t;

typedef enum {
	VIEW_XDG,
	VIEW_XWAYLAND,
} view_type_t;

typedef struct saved_surface_buffer_t {
	struct wlr_scene_buffer *buffer;
	int x, y;
	int dst_width, dst_height;
	struct wlr_fbox src_box;
} saved_surface_buffer_t;

struct view_t {
	view_type_t type;
	const struct view_impl_t *impl;

	struct wl_list link; // server.views

	struct wlr_scene_tree *scene_tree; // Parent container
	struct wlr_scene_tree *content_tree; // Client content
	struct wlr_scene_tree *saved_surface_tree; // Saved buffer snapshot
	saved_surface_buffer_t *saved_buffers;
	size_t saved_buffer_count;
	struct wlr_box saved_content; // window geometry inside the saved snapshot
	struct wlr_scene_buffer *output_handler; // For tracking output enter/leave events

	surface_blur_t *blur;
	surface_rounded_t *rounded;
	surface_shadow_t *shadow;
	surface_glow_t *glow;

	// scrim behind this window's own content, see dim.h
	struct dim_scrim_t *dim_node;

	struct wlr_ext_foreign_toplevel_handle_v1 *ext_foreign_toplevel;
	struct wlr_foreign_toplevel_handle_v1 *foreign_toplevel;
	char *foreign_identifier;

	struct wlr_ext_image_capture_source_v1 *image_capture_source;
	struct wlr_scene_surface *image_capture_surface;
	struct wlr_scene *image_capture;
	struct wlr_scene_tree *image_capture_tree;
	struct wlr_scene_rect *image_capture_rect;

	struct wlr_scene_tree *border_tree;
	struct wlr_scene_rect *border_rects[4];

	node_t *node;
	client_t *client;

	struct wlr_box geometry;
	struct wlr_box last_requested;
	struct wlr_box effects_last_rect;
	bool effects_last_rect_valid;

	// -1 = start, 0 = center, 1 = end
	int content_anchor_x, content_anchor_y;

	// interactive resize of floating window
	struct {
		bool active, settling;
		uint32_t edges;
		struct wlr_box target, applied;
	} drag_resize;

	bool mapped, configured, wants_fade, activated;
	int max_render_time;

	enum wp_tearing_control_v1_presentation_hint tearing_hint;

	struct wl_listener outputs_update;

	// server-side decorations
	struct wlr_scene_tree *decoration_tree;
	void *decoration_state;
	decoration_t decoration;
	decoration_insets_t decoration_insets;
};

typedef struct view_impl_t {
	void (*set_activated)(view_t *view, bool activated);
	void (*set_suspended)(view_t *view, bool suspended);
	void (*close)(view_t *view);
	void (*set_decorations)(view_t *view);
	void (*configure)(view_t *view, struct wlr_box rect);
	bool resize_on_commit;
} view_impl_t;

xdg_toplevel_t *view_to_xdg(view_t *view);
xwayland_toplevel_t *view_to_xwayland(view_t *view);

bool view_uses_csd(const view_t *view);

bool view_is_focused(const view_t *view);

double view_output_scale(const view_t *view);

struct wlr_surface *view_wlr_surface(view_t *view);
bool view_is_ready(view_t *view);

view_t *view_from_wlr_surface(struct wlr_surface *surface);

void view_resolve_content_layout(const view_t *view, struct wlr_box container,
	struct wlr_box *content_offset, struct wlr_box *border_size);

void view_resolve_tiled_layout(const view_t *view, struct wlr_box container,
	struct wlr_box *content_offset, struct wlr_box *border_size, struct wlr_box *border_offset);

int view_anchor_offset(int anchor, int container, int content);
struct wlr_box view_tiled_content_clip(const view_t *view, struct wlr_box content_rect,
	struct wlr_box raw_offset, struct wlr_box surface_size);

typedef struct {
	struct wlr_box content; // surface box, relative to the tile
	struct wlr_box frame; // box the decoration and the border wrap
} view_layout_t;

void view_resolve_layout(const view_t *view, struct wlr_box container, decoration_insets_t insets,
	view_layout_t *out);

void view_center_and_clip_surface(view_t *view);
bool view_get_surface_offset(view_t *view, int *ox, int *oy);

void view_update_image_capture_block_out(view_t *view);

void view_set_activated(view_t *view, bool activated);

// deactivate every view that is still marked active
void view_deactivate_focused(void);
void view_set_suspended(view_t *view, bool suspended);
void view_sync_tiled_state(view_t *view);
void view_close(view_t *view);
void view_configure(view_t *view, struct wlr_box rect);

void view_set_title(const view_t *view, const char *title);
void view_set_app_id(const view_t *view, const char *app_id);

node_t *view_attach_client(view_t *view, output_t *output, pid_t pid, const char *app_id,
	const char *title, int min_width, int min_height);
void view_discard_client(view_t *view);
void view_unmap_node(view_t *view, output_t *output, desktop_t *desktop);
void view_notify_scale(const view_t *view, const output_t *output);
void view_update_image_capture(view_t *view);
void view_notify_node_add(const node_t *node);
void view_notify_node_remove(const node_t *node);

void view_create_foreign_toplevels(view_t *view, const char *app_id, const char *title);
void view_destroy_foreign_toplevels(view_t *view);

void view_save_buffer(view_t *view);
void view_crop_saved_buffer(view_t *view, struct wlr_box box, struct wlr_box *visible);
void view_scale_saved_buffer_cover(view_t *view, int width, int height);
void view_set_resize_content(view_t *view, bool live);
void view_remove_saved_buffer(view_t *view);
void view_send_frame_done(view_t *view);
void view_send_frame_done_iterator(struct wlr_scene_buffer *scene_buffer, int x, int y, void *data);
void view_freeze_sibling_buffers(desktop_t *d, node_t *n);

void view_handle_outputs_update(struct wl_listener *listener, void *data);

bool view_init(view_t *view, view_type_t type);
void view_destroy(view_t *view);
void view_free_effects(view_t *view);
