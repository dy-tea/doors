#include "cairo_buffer.h"
#include "client.h"
#include "dim.h"
#include "layout/tree.h"
#include "output/output.h"
#include "server.h"
#include "settings.h"
#include "tree.h"
#include "types.h"
#include <stdlib.h>
#include <string.h>
#include <wayland-util.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

#define DIM_FULL_PI 3.14159265358979323846

static void dim_get_color_strength(float out[4], const float strength) {
	float alpha = settings.dim_color[3] * strength;
	for (int i = 0; i < 3; i++)
		out[i] = settings.dim_color[i] * alpha;
	out[3] = alpha;
}

static void dim_get_color(float out[4]) {
	dim_get_color_strength(out, settings.dim_strength);
}

static void dim_track_path(cairo_t *cairo, double x, double y, double width, double height,
		double radius) {
	if (radius <= 0.0) {
		cairo_rectangle(cairo, x, y, width, height);
		return;
	}

	const double half = (width < height ? width : height) * 0.5;
	if (radius > half)
		radius = half;

	cairo_new_sub_path(cairo);
	cairo_arc(cairo, x + radius, y + radius, radius, DIM_FULL_PI, 1.5 * DIM_FULL_PI);
	cairo_arc(cairo, x + width - radius, y + radius, radius, 1.5 * DIM_FULL_PI, 2.0 * DIM_FULL_PI);
	cairo_arc(cairo, x + width - radius, y + height - radius, radius, 0.0, 0.5 * DIM_FULL_PI);
	cairo_arc(cairo, x + radius, y + height - radius, radius, 0.5 * DIM_FULL_PI, DIM_FULL_PI);
	cairo_close_path(cairo);
}

static struct wlr_buffer *dim_buffer_create(const float color[4], const int width, const int height,
		const double radius) {
	if (width <= 0 || height <= 0)
		return NULL;

	const bool rounded = (radius > 0.0);
	const int buf_w = rounded ? width : 1;
	const int buf_h = rounded ? height : 1;

	cairo_buffer_t *buffer = cairo_buffer_create_image(buf_w, buf_h);
	if (buffer == NULL)
		return NULL;

	cairo_t *cairo = cairo_buffer_cairo(buffer);
	if (cairo == NULL) {
		cairo_buffer_destroy(buffer);
		return NULL;
	}

	cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cairo, color[0], color[1], color[2], color[3]);
	if (rounded) {
		dim_track_path(cairo, 0.0, 0.0, (double)buf_w, (double)buf_h, radius);
		cairo_fill(cairo);
	} else {
		cairo_paint(cairo);
	}
	cairo_surface_flush(buffer->surface);

	return cairo_buffer_base(buffer);
}

static struct dim_scrim_t *dim_ensure(struct dim_scrim_t **slot, struct wlr_scene_tree *parent) {
	if (*slot != NULL)
		return *slot;

	struct dim_scrim_t *scrim = calloc(1, sizeof(*scrim));
	if (scrim == NULL)
		return NULL;

	scrim->node = wlr_scene_buffer_create(parent, NULL);
	if (scrim->node == NULL) {
		wlr_log(WLR_ERROR, "Failed to create dim scrim");
		free(scrim);
		return NULL;
	}
	scrim->node->point_accepts_input = scene_buffer_no_input;

	*slot = scrim;
	return scrim;
}

static int dim_px(const double value) {
	return (int)(value >= 0.0 ? value + 0.5 : value - 0.5);
}

static void dim_apply_scrim(struct dim_scrim_t *scrim, const float color[4], const int buf_w,
		const int buf_h, const float radius) {
	if (scrim->has_color && buf_w == scrim->buf_width && buf_h == scrim->buf_height &&
		radius == scrim->radius && memcmp(scrim->color, color, sizeof(scrim->color)) == 0)
		return;

	struct wlr_buffer *buffer = dim_buffer_create(color, buf_w, buf_h, (double)radius);
	if (buffer == NULL) {
		wlr_log(WLR_ERROR, "Failed to create dim buffer");
		return;
	}

	memcpy(scrim->color, color, sizeof(scrim->color));
	scrim->buf_width = buf_w;
	scrim->buf_height = buf_h;
	scrim->radius = radius;
	scrim->has_color = true;

	wlr_scene_buffer_set_buffer(scrim->node, buffer);
	wlr_buffer_drop(buffer);
}

static void dim_place_before(struct wlr_scene_node *node, struct wlr_scene_node *sibling) {
	if (node->parent != sibling->parent)
		wlr_scene_node_reparent(node, sibling->parent);

	struct wl_list *elm = &node->link;
	struct wl_list *pos = &sibling->link;

	wl_list_remove(elm);
	elm->prev = pos->prev;
	elm->next = pos;
	pos->prev->next = elm;
	pos->prev = elm;
}

static void dim_scrim_reset(const struct dim_scrim_t *scrim) {
	if (scrim != NULL)
		wlr_scene_node_set_enabled(&scrim->node->node, false);
}

static bool dim_can_dim(const view_t *view) {
	if (view == NULL || view->client == NULL || view->scene_tree == NULL)
		return false;
	if (!view->mapped || view->client->flags.freed)
		return false;

	return !view->client->flags.no_dim;
}

static bool view_occupied_box(view_t *view, struct wlr_box *out) {
	const client_t *client = view->client;

	if (client->state == STATE_FULLSCREEN) {
		output_t *m = view->node ? view->node->output : NULL;
		if (m == NULL)
			return false;
		*out = m->rectangle;
		return out->width > 0 && out->height > 0;
	}

	// floating and minimized toplevels keep their own rectangle
	*out = IS_FLOATING(client) ||
		client->flags.minimized ? client->floating_rectangle : client->tiled_rectangle;

	return out->width > 0 && out->height > 0;
}

static bool view_dim_box(view_t *view, struct wlr_box *out) {
	if (!view_occupied_box(view, out))
		return false;

	int off_x = 0, off_y = 0;
	if (view->geometry.width > 0 && view->geometry.height > 0) {
		const int geo_w = (int)view->geometry.width;
		const int geo_h = (int)view->geometry.height;

		if (geo_w < out->width) {
			off_x = (out->width - geo_w) / 2;
			out->width = geo_w;
		}
		if (geo_h < out->height) {
			off_y = (out->height - geo_h) / 2;
			out->height = geo_h;
		}
	}

	out->x = off_x;
	out->y = off_y;
	return out->width > 0 && out->height > 0;
}

static float dim_view_radius(view_t *view) {
	client_t *c = view->client;
	if (c == NULL || c->state == STATE_FULLSCREEN || view->node == NULL)
		return 0.0f;

	int bw = node_border_width(view->node);
	if (c->border_radius <= (float)bw)
		return 0.0f;

	return c->border_radius - (float)bw;
}

void dim_update_view(view_t *view) {
	if (view == NULL || view->scene_tree == NULL)
		return;

	struct dim_scrim_t *scrim = view->dim_node;

	if (!settings.dim_below || !dim_can_dim(view)) {
		dim_scrim_reset(scrim);
		return;
	}

	struct wlr_box box;
	if (!view_dim_box(view, &box)) {
		dim_scrim_reset(scrim);
		return;
	}

	scrim = dim_ensure(&view->dim_node, view->scene_tree);
	if (scrim == NULL)
		return;

	float color[4];
	dim_get_color(color);

	float scale = view->node && view->node->output ? view->node->output->wlr_output->scale : 1.0f;
	float radius = dim_view_radius(view);

	dim_apply_scrim(scrim, color, dim_px((double)box.width * scale), dim_px((double)box.height * scale),
		radius * scale);

	wlr_scene_node_set_position(&scrim->node->node, box.x, box.y);
	wlr_scene_buffer_set_dest_size(scrim->node, box.width, box.height);
	dim_place_before(&scrim->node->node, &view->content_tree->node);
	wlr_scene_node_set_enabled(&scrim->node->node, true);
}

void dim_destroy_view(view_t *view) {
	if (view == NULL || view->dim_node == NULL)
		return;

	wlr_scene_node_destroy(&view->dim_node->node->node);
	free(view->dim_node);
	view->dim_node = NULL;
}

// the scratchpad overlay has its own strength, every other special uses dim_special
static float dim_special_strength(const output_t *output) {
	if (output != NULL && output->desk != NULL && strcmp(output->desk->name, "special:scratch") == 0)
		return settings.dim_scratchpad;

	return settings.dim_special;
}

static void dim_update_special(output_t *output) {
	const float strength = dim_special_strength(output);

	if (strength <= 0.0f || output->desk == NULL || !output->desk->special ||
			output->desk_under == NULL) {
		dim_scrim_reset(output->dim_node);
		return;
	}

	const struct wlr_box *rect = &output->rectangle;
	if (rect->width <= 0 || rect->height <= 0) {
		dim_scrim_reset(output->dim_node);
		return;
	}

	struct wlr_scene_tree *tiles = desktop_scene_tree(output->desk_under, STACK_TILED);
	if (tiles == NULL)
		tiles = server.tile_tree;

	struct wlr_scene_node *topmost = NULL;
	struct wlr_scene_node *child;
	wl_list_for_each(child, &tiles->children, link) {
		if (child->type != WLR_SCENE_NODE_TREE)
			continue;

		view_t *view;
		wl_list_for_each(view, &server.views, link) {
			if (view->scene_tree != (struct wlr_scene_tree *)child)
				continue;
			if (view->node != NULL && view->node->desktop == output->desk_under && view->mapped &&
				child->enabled && dim_can_dim(view))
				topmost = child;
			break;
		}

		if (topmost != NULL)
			break;
	}

	if (topmost == NULL) {
		dim_scrim_reset(output->dim_node);
		return;
	}

	struct dim_scrim_t *scrim = dim_ensure(&output->dim_node, topmost->parent);
	if (scrim == NULL)
		return;

	float color[4];
	dim_get_color_strength(color, strength);

	dim_apply_scrim(scrim, color, 1, 1, 0.0f);

	wlr_scene_node_set_position(&scrim->node->node, rect->x, rect->y);
	wlr_scene_buffer_set_dest_size(scrim->node, rect->width, rect->height);
	if (scrim->node->node.parent != topmost->parent)
		wlr_scene_node_reparent(&scrim->node->node, topmost->parent);
	wlr_scene_node_place_above(&scrim->node->node, topmost);
	wlr_scene_node_set_enabled(&scrim->node->node, true);
}

void dim_update_output(output_t *output) {
	if (output == NULL)
		return;

	// while an overlay shows, the special scrim replaces dim_inactive and dim_below
	if (output->desk != NULL && output->desk->special) {
		dim_update_special(output);
		return;
	}

	struct dim_scrim_t *scrim = output->dim_node;

	view_t *focused = NULL;
	if (output->desk != NULL && output->desk->focus != NULL && output->desk->focus->client != NULL)
		focused = output->desk->focus->client->view;

	if (!settings.dim_inactive || !dim_can_dim(focused)) {
		dim_scrim_reset(scrim);
		return;
	}

	struct wlr_scene_tree *parent = focused->scene_tree->node.parent;
	if (parent == NULL) {
		dim_scrim_reset(scrim);
		return;
	}

	const struct wlr_box *rect = &output->rectangle;
	if (rect->width <= 0 || rect->height <= 0) {
		dim_scrim_reset(scrim);
		return;
	}

	scrim = dim_ensure(&output->dim_node, parent);
	if (scrim == NULL)
		return;

	float color[4];
	dim_get_color(color);

	dim_apply_scrim(scrim, color, 1, 1, 0.0f);

	wlr_scene_node_set_position(&scrim->node->node, rect->x, rect->y);
	wlr_scene_buffer_set_dest_size(scrim->node, rect->width, rect->height);
	dim_place_before(&scrim->node->node, &focused->scene_tree->node);
	wlr_scene_node_set_enabled(&scrim->node->node, true);
}

bool dim_scrim_below_view(const view_t *view, const output_t *output) {
	if (view == NULL || output == NULL || !settings.dim_inactive)
		return false;

	const desktop_t *desk = output->desk;
	if (desk == NULL || desk->focus == NULL || desk->focus->client == NULL)
		return false;

	if (desk->focus->client->view != view)
		return false;

	return dim_can_dim((view_t *)view);
}

void dim_desktop_removed(const desktop_t *desk) {
	if (desk == NULL)
		return;

	struct wlr_scene_tree *trees[] = {
		desk->scene.bottom,
		desk->scene.tile,
		desk->scene.floating,
		desk->scene.top,
		desk->scene.fullscreen,
	};

	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		if (m->dim_node == NULL || m->dim_node->node == NULL)
			continue;
		struct wlr_scene_tree *parent = m->dim_node->node->node.parent;
		if (parent == NULL)
			continue;

		bool own = false;
		for (size_t i = 0; i < sizeof(trees) / sizeof(trees[0]); i++) {
			if (trees[i] != NULL && parent == trees[i]) {
				own = true;
				break;
			}
		}
		if (!own)
			continue;

		wlr_scene_node_destroy(&m->dim_node->node->node);
		free(m->dim_node);
		m->dim_node = NULL;
	}
}

void dim_destroy_output(output_t *output) {
	if (output == NULL || output->dim_node == NULL)
		return;

	wlr_scene_node_destroy(&output->dim_node->node->node);
	free(output->dim_node);
	output->dim_node = NULL;
}

void dim_update(void) {
	output_t *m;
	wl_list_for_each(m, &mon_list, link)
		dim_update_output(m);

	view_t *view;
	wl_list_for_each(view, &server.views, link)
		dim_update_view(view);
}

bool dim_output_visible(const output_t *output) {
	return output != NULL && output->dim_node != NULL && output->dim_node->node->node.enabled;
}
