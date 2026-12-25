#include "animation.h"
#include "layout/layout.h"
#include "layout/tree.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "server.h"
#include "settings.h"
#include "tiling_drag.h"
#include "tree.h"
#include "tree_focus.h"
#include "types.h"
#include <math.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>

static struct wlr_box get_leaf_rect(const node_t *node) {
	if (node) {
		if (node->client)
			return node->client->tiled_rectangle;
		return node->rectangle;
	}
	return (struct wlr_box){0};
}

static enum wlr_edges determine_drop_edge(const node_t *target, const double lx, const double ly) {
	const struct wlr_box rect = get_leaf_rect(target);

	const double dw = rect.width > 0 ? (double)rect.width : 1.0;
	const double dh = rect.height > 0 ? (double)rect.height : 1.0;
	const double min_dim = fmin(dw, dh);
	const double threshold = min_dim * settings.tiling_drag_edge_threshold;

	const double dist_left = lx - rect.x;
	const double dist_right = (rect.x + rect.width) - lx;
	const double dist_top = ly - rect.y;
	const double dist_bottom = (rect.y + rect.height) - ly;

	if (dist_left < threshold && dist_left <= dist_right && dist_left <= dist_top &&
		dist_left <= dist_bottom)
		return WLR_EDGE_LEFT;
	if (dist_right < threshold && dist_right <= dist_left && dist_right <= dist_top &&
		dist_right <= dist_bottom)
		return WLR_EDGE_RIGHT;
	if (dist_top < threshold && dist_top <= dist_bottom && dist_top <= dist_left &&
		dist_top <= dist_right)
		return WLR_EDGE_TOP;
	if (dist_bottom < threshold && dist_bottom <= dist_top && dist_bottom <= dist_left &&
		dist_bottom <= dist_right)
		return WLR_EDGE_BOTTOM;

	return WLR_EDGE_NONE;
}

static void update_indicator(enum wlr_edges edge, node_t *target) {
	if (!server.tiling_drag.indicator || !target) {
		if (server.tiling_drag.indicator)
			wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, false);
		return;
	}

	const struct wlr_box rect = get_leaf_rect(target);
	if (rect.width == 0 || rect.height == 0) {
		wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, false);
		return;
	}

	int iw, ih;
	switch (edge) {
	case WLR_EDGE_LEFT:
		iw = 4;
		ih = rect.height;
		wlr_scene_rect_set_size(server.tiling_drag.indicator, iw, ih);
		wlr_scene_node_set_position(&server.tiling_drag.indicator->node, rect.x, rect.y);
		break;
	case WLR_EDGE_RIGHT:
		iw = 4;
		ih = rect.height;
		wlr_scene_rect_set_size(server.tiling_drag.indicator, iw, ih);
		wlr_scene_node_set_position(&server.tiling_drag.indicator->node, rect.x + rect.width - iw,
			rect.y);
		break;
	case WLR_EDGE_TOP:
		iw = rect.width;
		ih = 4;
		wlr_scene_rect_set_size(server.tiling_drag.indicator, iw, ih);
		wlr_scene_node_set_position(&server.tiling_drag.indicator->node, rect.x, rect.y);
		break;
	case WLR_EDGE_BOTTOM:
		iw = rect.width;
		ih = 4;
		wlr_scene_rect_set_size(server.tiling_drag.indicator, iw, ih);
		wlr_scene_node_set_position(&server.tiling_drag.indicator->node, rect.x,
			rect.y + rect.height - ih);
		break;
	default:
		iw = rect.width;
		ih = rect.height;
		wlr_scene_rect_set_size(server.tiling_drag.indicator, iw, ih);
		wlr_scene_node_set_position(&server.tiling_drag.indicator->node, rect.x, rect.y);
		break;
	}

	wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, true);
}

// drop box of a desktop is the whole usable area of its output
static void update_indicator_area(const struct wlr_box *rect) {
	if (!server.tiling_drag.indicator || !rect || rect->width <= 0 || rect->height <= 0) {
		if (server.tiling_drag.indicator)
			wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, false);
		return;
	}

	wlr_scene_rect_set_size(server.tiling_drag.indicator, rect->width, rect->height);
	wlr_scene_node_set_position(&server.tiling_drag.indicator->node, rect->x, rect->y);
	wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, true);
}

// the shown desktop of the output under the cursor
static desktop_t *desktop_at_point(output_t **out) {
	output_t *m = output_at(server.cursor->x, server.cursor->y);
	if (out != NULL)
		*out = m;
	if (m == NULL)
		return NULL;

	desktop_t *d = m->desk;
	if (d == NULL && !wl_list_empty(&m->desk_list))
		d = wl_container_of(m->desk_list.next, d, link);

	return d;
}

static node_t *find_leaf_at(node_t *node, double lx, double ly, node_t *exclude) {
	if (!node || node->hidden || node_is_detached(node) || node_is_minimized(node))
		return NULL;

	if (is_leaf(node)) {
		if (node == exclude)
			return NULL;
		if (wlr_box_contains_point(&node->rectangle, lx, ly))
			return node;
		return NULL;
	}

	node_t *found = find_leaf_at(node->first_child, lx, ly, exclude);
	if (found)
		return found;
	return find_leaf_at(node->second_child, lx, ly, exclude);
}

void tiling_drag_begin(node_t *node) {
	if (!node || !node->client || !IS_TILED(node->client))
		return;

	wlr_log(WLR_DEBUG, "Node=%u app_id=%s", node->id, node->client->app_id);

	server.cursor_mode = CURSOR_TILING_DRAG;
	server.tiling_drag.node = node;
	server.tiling_drag.grab_x = server.cursor->x;
	server.tiling_drag.grab_y = server.cursor->y;
	server.tiling_drag.target_node = NULL;
	server.tiling_drag.target_desktop = NULL;
	server.tiling_drag.target_edge = WLR_EDGE_NONE;
	server.tiling_drag.threshold_reached = false;

	if (!server.tiling_drag.indicator) {
		server.tiling_drag.indicator = wlr_scene_rect_create(server.drag_tree, 0, 0,
			settings.tiling_drag_indicator_color_rgba);
	}
	wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, false);
}

void tiling_drag_motion(void) {
	if (!server.tiling_drag.node)
		return;

	double dx = server.cursor->x - server.tiling_drag.grab_x;
	double dy = server.cursor->y - server.tiling_drag.grab_y;
	double dist = sqrt(dx * dx + dy * dy);

	if (!server.tiling_drag.threshold_reached) {
		if (dist >= TILING_DRAG_THRESHOLD)
			server.tiling_drag.threshold_reached = true;
		return;
	}

	node_t *target = NULL;
	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		desktop_t *d = m->desk;
		if (!d || !d->root)
			continue;
		target = find_leaf_at(d->root, server.cursor->x, server.cursor->y, server.tiling_drag.node);
		if (target)
			break;
	}

	server.tiling_drag.target_node = NULL;
	server.tiling_drag.target_desktop = NULL;
	server.tiling_drag.target_edge = WLR_EDGE_NONE;

	if (target && target->client) {
		server.tiling_drag.target_node = target;
		server.tiling_drag.target_edge = determine_drop_edge(target, server.cursor->x, server.cursor->y);
		update_indicator(server.tiling_drag.target_edge, target);
		return;
	}

	output_t *drop_out = NULL;
	desktop_t *drop_desk = desktop_at_point(&drop_out);
	if (drop_desk == NULL || drop_desk == server.tiling_drag.node->desktop) {
		update_indicator_area(NULL);
		return;
	}

	server.tiling_drag.target_desktop = drop_desk;
	const struct wlr_box area = desktop_usable_area(drop_out, drop_desk);
	update_indicator_area(&area);
}

// window leaves its tree and joins the target desktop
static void drop_on_desktop(node_t *dragged, desktop_t *target_desk) {
	output_t *target_out = target_desk->output;
	desktop_t *src_desk = dragged->desktop;
	output_t *src_out = dragged->output;

	if (target_out == NULL)
		return;

	animation_cancel_node(dragged);
	remove_node(src_desk, dragged);

	if (src_desk != NULL)
		src_desk->focus = src_desk->root != NULL ? first_extrema(src_desk->root) : NULL;

	// an empty desktop gets the window as its only tile
	insert_node(target_desk, dragged, find_public(target_desk));
	dragged->output = target_out;
	target_desk->focus = dragged;

	if (src_desk != NULL)
		arrange(src_out, src_desk, src_desk->root != NULL);
	arrange(target_out, target_desk, true);

	server.focus_from_click = true;
	focus_node(target_out, target_desk, dragged);

	node_set_dirty(dragged);
	workspace_update_visibility(target_out, target_desk);

	wlr_log(WLR_DEBUG, "Dropped node %u on desktop %s", dragged->id, target_desk->name);
}

static void drop_on_target(node_t *dragged, node_t *target, const enum wlr_edges edge) {
	wlr_log(WLR_DEBUG, "Dragged=%u target=%u edge=%d", dragged->id, target->id, edge);

	desktop_t *src_desk = dragged->desktop;
	output_t *src_out = dragged->output;

	if (layout_drag_drop(dragged->desktop, dragged, target, (uint32_t)edge)) {
		if (src_out != NULL)
			arrange(src_out, src_desk, true);
		server.focus_from_click = true;
		focus_node(src_out, src_desk, dragged);
		node_set_dirty(dragged);
		if (src_out != NULL)
			workspace_update_visibility(src_out, src_out->desk);
		return;
	}

	if (edge == WLR_EDGE_NONE) {
		swap_nodes(dragged->output, dragged->desktop, dragged, target->output, target->desktop, target);
		if (target->output != NULL)
			workspace_update_visibility(target->output, target->output->desk);
		if (dragged->output != NULL && dragged->output != target->output)
			workspace_update_visibility(dragged->output, dragged->output->desk);
	} else {
		desktop_t *target_desk = target->desktop;
		output_t *target_out = target->output;

		animation_cancel_node(dragged);
		remove_node(dragged->desktop, dragged);

		direction_t dir;
		switch (edge) {
		case WLR_EDGE_LEFT:
			dir = DIR_WEST;
			break;
		case WLR_EDGE_RIGHT:
			dir = DIR_EAST;
			break;
		case WLR_EDGE_TOP:
			dir = DIR_NORTH;
			break;
		case WLR_EDGE_BOTTOM:
			dir = DIR_SOUTH;
			break;
		default:
			dir = DIR_EAST;
			break;
		}

		presel_dir(target, dir);
		insert_node(target_desk, dragged, target);
		presel_cancel(target);
		dragged->output = target_out;

		arrange(target_out, target_desk, true);
		if (src_desk != target_desk)
			arrange(src_out, src_desk, true);

		target_desk->focus = dragged;
		server.focus_from_click = true;
		focus_node(target_out, target_desk, dragged);
		node_set_dirty(dragged);
		workspace_update_visibility(target_out, target_desk);
	}
}

void tiling_drag_finish(void) {
	node_t *dragged = server.tiling_drag.node;
	node_t *target = server.tiling_drag.target_node;
	desktop_t *drop_desk = server.tiling_drag.target_desktop;

	if (!dragged || (!target && !drop_desk)) {
		tiling_drag_abort();
		return;
	}

	if (target == NULL)
		drop_on_desktop(dragged, drop_desk);
	else
		drop_on_target(dragged, target, server.tiling_drag.target_edge);
	tiling_drag_abort();
}

bool tiling_drag_drop_at(node_t *dragged, output_t *target_out, desktop_t *target_desk,
		const double lx, const double ly) {
	if (dragged == NULL || dragged->client == NULL || !IS_TILED(dragged->client) || target_out == NULL ||
		target_desk == NULL || target_desk->output != target_out)
		return false;

	node_t *target = NULL;
	if (target_desk->root != NULL)
		target = find_leaf_at(target_desk->root, lx, ly, dragged);
	if (target != NULL && target->client != NULL) {
		if (dragged->desktop == target_desk)
			drop_on_target(dragged, target, determine_drop_edge(target, lx, ly));
		else
			swap_nodes(dragged->output, dragged->desktop, dragged, target->output, target->desktop, target);
		return true;
	}
	if (dragged->desktop != target_desk) {
		drop_on_desktop(dragged, target_desk);
		return true;
	}
	return false;
}

void tiling_drag_abort(void) {
	server.cursor_mode = CURSOR_PASSTHROUGH;
	server.tiling_drag.node = NULL;
	server.tiling_drag.target_node = NULL;
	server.tiling_drag.target_desktop = NULL;
	server.tiling_drag.target_edge = WLR_EDGE_NONE;

	if (server.tiling_drag.indicator) {
		wlr_scene_node_destroy(&server.tiling_drag.indicator->node);
		server.tiling_drag.indicator = NULL;
	}
}
