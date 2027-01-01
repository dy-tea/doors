#include "client.h"
#include "decoration.h"
#include "effects/effects.h"
#include "settings/settings.h"
#include "tabs.h"
#include "text.h"
#include "types.h"
#include "view.h"
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>

#define TITLEBAR_PADDING 8

typedef struct {
	int height;
	float color[4];
	float color_focused[4];
	float text_color[4];
} titlebar_settings_t;

static titlebar_settings_t titlebar_settings = {
	.height = 28,
	.color = {0.17f, 0.17f, 0.17f, 0.93f},
	.color_focused = {0.20f, 0.20f, 0.20f, 1.0f},
	.text_color = {0.87f, 0.87f, 0.87f, 1.0f},
};

typedef struct {
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *bg;
	text_node_t *title;
} titlebar_t;

static const char *titlebar_label(const view_t *view) {
	if (view == NULL || view->client == NULL)
		return "?";
	if (view->client->title[0] != '\0')
		return view->client->title;
	if (view->client->app_id[0] != '\0')
		return view->client->app_id;
	return "(untitled)";
}

static bool titlebar_focused(const view_t *view) {
	const node_t *node = view != NULL ? view->node : NULL;
	if (node == NULL || node->desktop == NULL || node->desktop->focus == NULL)
		return false;
	return node->desktop->focus->client == view->client;
}

static decoration_insets_t titlebar_insets(const view_t *view);

static bool titlebar_rounded_hidden(const view_t *view) {
	if (view == NULL || view->client == NULL || !effects_state.available)
		return false;
	if (view->client->border_radius <= 0.0f || view->client->state == STATE_FULLSCREEN)
		return false;
	return titlebar_insets(view).top > 0;
}

bool decoration_titlebar_appearance(const view_t *view, int *height, float color[4]) {
	if (view == NULL || view->client == NULL || titlebar_insets(view).top <= 0)
		return false;
	if (height != NULL)
		*height = titlebar_settings.height;
	if (color != NULL) {
		const float *src = titlebar_focused(view) ? titlebar_settings.color_focused :
			titlebar_settings.color;
		memcpy(color, src, 4 * sizeof(float));
	}
	return true;
}

static decoration_insets_t titlebar_insets(const view_t *view) {
	decoration_insets_t insets = {0};
	if (view == NULL || view->client == NULL || view->client->state == STATE_FULLSCREEN ||
		tabbed_ancestor(view->node) != NULL || titlebar_settings.height <= 0)
		return insets;
	if (decoration_get_impl(view->decoration) != &decoration_titlebar_impl)
		return insets;

	insets.top = titlebar_settings.height;
	return insets;
}

static void titlebar_update(view_t *view) {
	titlebar_t *tb = view != NULL ? view->decoration_state : NULL;
	if (tb == NULL)
		return;

	if (tb->bg != NULL) {
		if (titlebar_rounded_hidden(view))
			wlr_scene_rect_set_color(tb->bg, COLOR_TRANSPARENT);
		else
			wlr_scene_rect_set_color(tb->bg,
				titlebar_focused(view) ? titlebar_settings.color_focused : titlebar_settings.color);
	}

	if (tb->title != NULL) {
		text_node_set_text(tb->title, titlebar_label(view));
		text_node_set_color(tb->title, titlebar_settings.text_color);
	}

	if (view != NULL && view->rounded != NULL) {
		view->rounded->round_dirty = true;
		surface_rounded_damage_output(view);
	}
}

static bool titlebar_create(view_t *view) {
	if (view == NULL || view->decoration_tree == NULL)
		return false;

	titlebar_t *tb = calloc(1, sizeof(*tb));
	if (tb == NULL)
		return false;

	tb->tree = wlr_scene_tree_create(view->decoration_tree);
	if (tb->tree == NULL) {
		free(tb);
		return false;
	}

	tb->bg = wlr_scene_rect_create(tb->tree, 1, 1, titlebar_settings.color);
	tb->title = text_node_create(tb->tree, titlebar_label(view), titlebar_settings.text_color, false);

	view->decoration_state = tb;
	titlebar_update(view);
	return true;
}

static void titlebar_destroy(view_t *view) {
	titlebar_t *tb = view != NULL ? view->decoration_state : NULL;
	if (tb == NULL)
		return;

	if (tb->tree != NULL)
		wlr_scene_node_destroy(&tb->tree->node);

	free(tb);
	view->decoration_state = NULL;
}

static void titlebar_arrange(view_t *view, const struct wlr_box frame) {
	titlebar_t *tb = view != NULL ? view->decoration_state : NULL;
	if (tb == NULL || tb->tree == NULL)
		return;

	const bool show = titlebar_insets(view).top > 0 && frame.width > 0 && frame.height > 0;
	wlr_scene_node_set_enabled(&tb->tree->node, show);
	if (!show)
		return;

	int height = titlebar_settings.height;
	if (height > frame.height)
		height = frame.height;

	wlr_scene_node_set_position(&tb->tree->node, frame.x, frame.y);

	if (tb->bg != NULL) {
		wlr_scene_rect_set_size(tb->bg, frame.width, height);
		if (titlebar_rounded_hidden(view))
			wlr_scene_rect_set_color(tb->bg, COLOR_TRANSPARENT);
		else
			wlr_scene_rect_set_color(tb->bg,
				titlebar_focused(view) ? titlebar_settings.color_focused : titlebar_settings.color);
	}

	if (tb->title != NULL) {
		int max_width = frame.width - 2 * TITLEBAR_PADDING;
		if (max_width < 0)
			max_width = 0;
		text_node_set_max_width(tb->title, max_width);

		int y = (height - text_node_default_height()) / 2;
		if (y < 0)
			y = 0;
		if (tb->title->node != NULL)
			wlr_scene_node_set_position(tb->title->node, TITLEBAR_PADDING, y);
	}
}

static void titlebar_colors_changed(void) {
	decoration_update_all();
}

static void titlebar_height_changed(void) {
	decoration_reflow_all();
	decoration_update_all();
}

static const setting_t titlebar_settings_table[] = {
	{
		.name = "height",
		.type = SETTING_INT,
		.ptr = &titlebar_settings.height,
		.min = 0,
		.max = 256,
		.fmt = "%d",
		.flags = SETTING_COMMIT,
		.on_set = titlebar_height_changed,
	},
	{
		.name = "color",
		.type = SETTING_RGBA,
		.ptr = titlebar_settings.color,
		.flags = SETTING_COMMIT,
		.on_set = titlebar_colors_changed,
	},
	{
		.name = "color_focused",
		.type = SETTING_RGBA,
		.ptr = titlebar_settings.color_focused,
		.flags = SETTING_COMMIT,
		.on_set = titlebar_colors_changed,
	},
	{
		.name = "text_color",
		.type = SETTING_RGBA,
		.ptr = titlebar_settings.text_color,
		.flags = SETTING_COMMIT,
		.on_set = titlebar_colors_changed,
	},
};

const decoration_impl_t decoration_titlebar_impl = {
	.name = "titlebar",
	.insets = titlebar_insets,
	.create = titlebar_create,
	.destroy = titlebar_destroy,
	.arrange = titlebar_arrange,
	.update = titlebar_update,
	.settings = titlebar_settings_table,
	.settings_count = sizeof(titlebar_settings_table) / sizeof(titlebar_settings_table[0]),
};
