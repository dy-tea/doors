// frame - an example doors decoration plugin
//
// Draws a solid border around every window and reserves room for it, so the
// content shrinks by the border width.
//
//   doorsctl plugin load /path/to/frame.so
//   doorsctl config decoration frame
//   doorsctl decoration frame width 3
//   doorsctl decoration frame color "0.2 0.5 0.9 1.0"
//
// Build (from the doors repository root):
//   cc -shared -fPIC -o frame.so frame.c -DWLR_USE_UNSTABLE -I../../include
// $(pkg-config --cflags wayland-server wlroots-0.21)

#include "decoration.h"
#include "plugin.h"
#include "types.h"
#include "view.h"
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>

typedef struct {
	int width;
	float color[4];
	float color_focused[4];
} frame_config_t;

static frame_config_t frame_config = {
	.width = 2,
	.color = {0.25f, 0.25f, 0.25f, 1.0f},
	.color_focused = {0.35f, 0.55f, 0.85f, 1.0f},
};

typedef struct {
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *sides[4]; // top, right, bottom, left
} frame_t;

static bool frame_focused(const view_t *view) {
	const node_t *node = view != NULL ? view->node : NULL;
	if (node == NULL || node->desktop == NULL || node->desktop->focus == NULL)
		return false;

	return node->desktop->focus->client == view->client;
}

static float *frame_color(const view_t *view) {
	return frame_focused(view) ? frame_config.color_focused : frame_config.color;
}

static decoration_insets_t frame_insets(const view_t *view) {
	(void)view;
	const int w = frame_config.width > 0 ? frame_config.width : 0;
	return (decoration_insets_t){
		.top = w,
		.right = w,
		.bottom = w,
		.left = w
	};
}

static bool frame_create(view_t *view) {
	if (view == NULL || view->decoration_tree == NULL)
		return false;

	frame_t *f = calloc(1, sizeof(*f));
	if (f == NULL)
		return false;

	f->tree = wlr_scene_tree_create(view->decoration_tree);
	if (f->tree == NULL) {
		free(f);
		return false;
	}

	for (int i = 0; i < 4; i++)
		f->sides[i] = wlr_scene_rect_create(f->tree, 1, 1, frame_config.color);

	view->decoration_state = f;
	return true;
}

static void frame_destroy(view_t *view) {
	frame_t *f = view != NULL ? view->decoration_state : NULL;
	if (f == NULL)
		return;

	if (f->tree != NULL)
		wlr_scene_node_destroy(&f->tree->node);

	free(f);
	view->decoration_state = NULL;
}

// the frame is drawn in the tile's local coordinates
static void frame_arrange(view_t *view, const struct wlr_box frame) {
	frame_t *f = view != NULL ? view->decoration_state : NULL;
	if (f == NULL || f->tree == NULL)
		return;

	const int w = frame_config.width;
	const bool show = w > 0 && frame.width > 2 * w && frame.height > 2 * w;
	wlr_scene_node_set_enabled(&f->tree->node, show);
	if (!show)
		return;

	wlr_scene_node_set_position(&f->tree->node, frame.x, frame.y);

	const struct wlr_box sides[4] = {
		{
			.x = 0,
			.y = 0,
			.width = frame.width,
			.height = w
		},
		{
			.x = frame.width - w,
			.y = w,
			.width = w,
			.height = frame.height - 2 * w
		},
		{
			.x = 0,
			.y = frame.height - w,
			.width = frame.width,
			.height = w
		},
		{
			.x = 0,
			.y = w,
			.width = w,
			.height = frame.height - 2 * w
		},
	};

	float *color = frame_color(view);
	for (int i = 0; i < 4; i++) {
		if (f->sides[i] == NULL)
			continue;

		wlr_scene_node_set_position(&f->sides[i]->node, sides[i].x, sides[i].y);
		wlr_scene_rect_set_size(f->sides[i], sides[i].width, sides[i].height);
		wlr_scene_rect_set_color(f->sides[i], color);
	}
}

static void frame_update(view_t *view) {
	frame_t *f = view != NULL ? view->decoration_state : NULL;
	if (f == NULL)
		return;

	float *color = frame_color(view);
	for (int i = 0; i < 4; i++)
		if (f->sides[i] != NULL)
			wlr_scene_rect_set_color(f->sides[i], color);
}

static void frame_width_changed(void) {
	decoration_reflow_all();
}

static void frame_color_changed(void) {
	decoration_update_all();
}

static const setting_t frame_settings[] = {
	{
		.name = "width",
		.type = SETTING_INT,
		.ptr = &frame_config.width,
		.min = 0,
		.max = 64,
		.fmt = "%d",
		.flags = SETTING_COMMIT,
		.on_set = frame_width_changed,
	},
	{
		.name = "color",
		.type = SETTING_RGBA,
		.ptr = frame_config.color,
		.flags = SETTING_COMMIT,
		.on_set = frame_color_changed,
	},
	{
		.name = "color_focused",
		.type = SETTING_RGBA,
		.ptr = frame_config.color_focused,
		.flags = SETTING_COMMIT,
		.on_set = frame_color_changed,
	},
};

static const decoration_impl_t frame_impl = {
	.name = "frame",
	.insets = frame_insets,
	.create = frame_create,
	.destroy = frame_destroy,
	.arrange = frame_arrange,
	.update = frame_update,
	.settings = frame_settings,
	.settings_count = sizeof(frame_settings) / sizeof(frame_settings[0]),
};

const doors_plugin_t doors_plugin = {
	.api_version = DOORS_PLUGIN_API_VERSION,
	.name = "frame",
	.layouts = NULL,
	.decorations = (const decoration_impl_t *const[]){
		&frame_impl,
		NULL
	},
};
