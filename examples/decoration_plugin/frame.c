// frame - an example doors decoration plugin
//
// Draws a solid border around every window. With a nonzero `bar` setting it
// also draws a title bar that drags the window, and a close button. The frame
// follows the window's border radius.
//
//   doorsctl plugin load /path/to/frame.so
//   doorsctl config decoration frame
//   doorsctl decoration frame width 3
//   doorsctl decoration frame bar 28
//   doorsctl decoration frame color "0.2 0.5 0.9 1.0"
//
// Build (from the doors repository root):
//   cc -shared -fPIC -o frame.so examples/decoration_plugin/frame.c -DWLR_USE_UNSTABLE
//     -Iinclude -I/usr/include/pixman-1 -I/usr/include/wlroots-0.21
//     $(pkg-config --cflags wayland-server glib-2.0 cairo)

#include "cairo_buffer.h"
#include "decoration.h"
#include "layout/tree.h"
#include "plugin.h"
#include "view.h"
#include <math.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#define FRAME_BUTTON_SIZE 14
#define FRAME_BUTTON_MARGIN 6

typedef struct {
	int width;
	int bar;
	float color[4];
	float color_focused[4];
	float button_color[4];
} frame_config_t;

static frame_config_t frame_config = {
	.width = 2,
	.bar = 0,
	.color = {0.25f, 0.25f, 0.25f, 1.0f},
	.color_focused = {0.35f, 0.55f, 0.85f, 1.0f},
	.button_color = {0.85f, 0.25f, 0.25f, 1.0f},
};

typedef struct {
	struct wlr_scene_tree *tree;
	struct wlr_scene_buffer *buffer;
	view_t *view;
	struct wl_listener outputs_update;
	double scale;
	struct wlr_box box; // last arranged frame, in local coordinates
} frame_t;

static int frame_width(void) {
	return frame_config.width > 0 ? frame_config.width : 0;
}

static int frame_bar(void) {
	return frame_config.bar > 0 ? frame_config.bar : 0;
}

static decoration_insets_t frame_insets(const view_t *view) {
	(void)view;
	const int w = frame_width();
	return (decoration_insets_t){
		.top = w + frame_bar(),
		.right = w,
		.bottom = w,
		.left = w,
	};
}

static struct wlr_box frame_close_box(const frame_t *f) {
	const int w = frame_width();
	return (struct wlr_box){
		.x = f->box.x + f->box.width - w - FRAME_BUTTON_MARGIN - FRAME_BUTTON_SIZE,
		.y = f->box.y + w + (frame_bar() - FRAME_BUTTON_SIZE) / 2,
		.width = FRAME_BUTTON_SIZE,
		.height = FRAME_BUTTON_SIZE,
	};
}

static bool frame_show_button(const frame_t *f) {
	if (f == NULL || f->box.width <= 0 || f->box.height <= 0)
		return false;
	const int w = frame_width();
	const struct wlr_box b = frame_close_box(f);
	return frame_bar() >= FRAME_BUTTON_SIZE && b.x >= f->box.x + w &&
		b.x + b.width <= f->box.x + f->box.width - w;
}

// the buffer covers the whole frame, so let pointer input through in the content area
static bool frame_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy) {
	frame_t *f = wl_container_of(buffer, f, buffer);
	const decoration_insets_t insets = frame_insets(NULL);
	if (*sx < insets.left || *sx >= f->box.width - insets.right)
		return true;
	return *sy < insets.top || *sy >= f->box.height - insets.bottom;
}

static void frame_render(view_t *view, frame_t *f) {
	if (view == NULL || f == NULL || f->buffer == NULL)
		return;

	const int width = f->box.width;
	const int height = f->box.height;
	if (width <= 0 || height <= 0) {
		wlr_scene_buffer_set_buffer(f->buffer, NULL);
		return;
	}

	const double scale = f->scale > 0.0 ? f->scale : 1.0;
	cairo_buffer_t *buf = cairo_buffer_create_image((int)ceil(width * scale),
		(int)ceil(height * scale));
	if (buf == NULL)
		return;
	cairo_t *cr = cairo_buffer_cairo(buf);
	if (cr == NULL) {
		cairo_buffer_destroy(buf);
		return;
	}

	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
	cairo_scale(cr, scale, scale);

	const int w = frame_width();
	const int top = w + frame_bar();
	double radius = view->client != NULL ? view->client->border_radius : 0.0;
	const int border_w = node_border_width(view->node);
	radius = radius > border_w ? radius - border_w : 0.0;
	const float *color = view_is_focused(view) ? frame_config.color_focused : frame_config.color;

	cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
	cairo_rounded_rect(cr, 0, 0, width, height, radius, radius, radius, radius);
	const double inner_x = w;
	const double inner_y = top;
	const double inner_w = width - 2.0 * w;
	const double inner_h = height - top - w;
	if (inner_w > 0 && inner_h > 0) {
		const double top_r = radius - top > 0 ? radius - top : 0;
		const double bot_r = radius - w > 0 ? radius - w : 0;
		cairo_rounded_rect(cr, inner_x, inner_y, inner_w, inner_h, top_r, top_r, bot_r, bot_r);
	}
	cairo_set_source_rgba(cr, color[0], color[1], color[2], color[3]);
	cairo_fill(cr);

	if (frame_show_button(f)) {
		const struct wlr_box b = frame_close_box(f);
		cairo_save(cr);
		cairo_rounded_rect(cr, 0, 0, width, height, radius, radius, radius, radius);
		cairo_clip(cr);
		cairo_rectangle(cr, b.x - f->box.x, b.y - f->box.y, b.width, b.height);
		cairo_set_source_rgba(cr, frame_config.button_color[0], frame_config.button_color[1],
			frame_config.button_color[2], frame_config.button_color[3]);
		cairo_fill(cr);
		cairo_restore(cr);
	}

	cairo_surface_flush(buf->surface);
	wlr_scene_buffer_set_dest_size(f->buffer, width, height);
	wlr_scene_buffer_set_buffer(f->buffer, cairo_buffer_base(buf));
	wlr_buffer_drop(cairo_buffer_base(buf));
}

static void frame_outputs_update(struct wl_listener *listener, void *data) {
	frame_t *f = wl_container_of(listener, f, outputs_update);
	struct wlr_scene_outputs_update_event *event = data;
	double scale = 1.0;
	for (size_t i = 0; event != NULL && i < event->size; i++) {
		const double s = event->active[i]->output->scale;
		if (s > scale)
			scale = s;
	}
	if (scale != f->scale) {
		f->scale = scale;
		frame_render(f->view, f);
	}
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

	f->buffer = wlr_scene_buffer_create(f->tree, NULL);
	if (f->buffer == NULL) {
		wlr_scene_node_destroy(&f->tree->node);
		free(f);
		return false;
	}
	f->buffer->point_accepts_input = frame_accepts_input;

	f->view = view;
	f->scale = view_output_scale(view);
	f->outputs_update.notify = frame_outputs_update;
	wl_signal_add(&f->buffer->events.outputs_update, &f->outputs_update);

	view->decoration_state = f;
	return true;
}

static void frame_destroy(view_t *view) {
	frame_t *f = view != NULL ? view->decoration_state : NULL;
	if (f == NULL)
		return;

	wl_list_remove(&f->outputs_update.link);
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

	const int w = frame_width();
	const int top = w + frame_bar();
	const bool show = (w > 0 || frame_bar() > 0) && frame.width > 2 * w && frame.height > top + w;
	wlr_scene_node_set_enabled(&f->tree->node, show);
	if (!show)
		return;

	f->scale = view_output_scale(view);
	f->box = frame;
	wlr_scene_node_set_position(&f->tree->node, frame.x, frame.y);
	frame_render(view, f);
}

static void frame_update(view_t *view) {
	frame_t *f = view != NULL ? view->decoration_state : NULL;
	if (f == NULL || f->tree == NULL || !f->tree->node.enabled)
		return;

	f->scale = view_output_scale(view);
	frame_render(view, f);
}

static bool frame_hit_test(const view_t *view, const int lx, const int ly,
		decoration_region_t *region, uint32_t *edges) {
	const frame_t *f = view != NULL ? view->decoration_state : NULL;
	if (f == NULL || !f->tree->node.enabled || f->box.width <= 0 || f->box.height <= 0)
		return false;

	if (frame_show_button(f)) {
		const struct wlr_box close_box = frame_close_box(f);
		if (wlr_box_contains_point(&close_box, lx, ly)) {
			*region = DECORATION_REGION_CLOSE;
			*edges = 0;
			return true;
		}
	}

	return decoration_hit_frame(f->box, frame_insets(view), frame_width(), lx, ly, region, edges);
}

static void frame_layout_changed(void) {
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
		.on_set = frame_layout_changed,
	},
	{
		.name = "bar",
		.type = SETTING_INT,
		.ptr = &frame_config.bar,
		.min = 0,
		.max = 256,
		.fmt = "%d",
		.flags = SETTING_COMMIT,
		.on_set = frame_layout_changed,
	},
	{
		.name = "color",
		.type = SETTING_RGBA,
		.ptr = frame_config.color,
		.flags = SETTING_COMMIT,
		.on_set = frame_color_changed,
	},
	{
		.name = "button_color",
		.type = SETTING_RGBA,
		.ptr = frame_config.button_color,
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
	.hit_test = frame_hit_test,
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
