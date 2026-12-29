#include "animation.h"
#include "client.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "layout/tree.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/workspace.h"
#include "server.h"
#include "settings/settings.h"
#include "tiling_drag.h"
#include "tree.h"
#include "tree_focus.h"
#include "types.h"
#include "view.h"
#include <math.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>

// edge workspace switch state
static struct wl_event_source *edge_switch_timer = NULL;
static desktop_t *edge_switch_target = NULL;
static output_t *edge_switch_output = NULL;
static bool edge_switch_latched = false;
static bool edge_switch_pending = false;

static struct wlr_box get_leaf_rect(const node_t *node) {
	if (node) {
		if (node->client)
			return node->client->tiled_rectangle;
		return node->rectangle;
	}
	return (struct wlr_box){0};
}

// rectangle drop on `edge` of `rect` occupies
static struct wlr_box split_rect_from_box(const struct wlr_box rect, const enum wlr_edges edge,
		double ratio) {
	if (rect.width <= 0 || rect.height <= 0)
		return (struct wlr_box){0};
	if (ratio <= 0.0 || ratio >= 1.0)
		ratio = 0.5;

	struct wlr_box out = rect;
	switch (edge) {
	case WLR_EDGE_LEFT:
		out.width = (int)lround((double)rect.width * ratio);
		break;
	case WLR_EDGE_RIGHT:
		out.width = (int)lround((double)rect.width * ratio);
		out.x = rect.x + rect.width - out.width;
		break;
	case WLR_EDGE_TOP:
		out.height = (int)lround((double)rect.height * ratio);
		break;
	case WLR_EDGE_BOTTOM:
		out.height = (int)lround((double)rect.height * ratio);
		out.y = rect.y + rect.height - out.height;
		break;
	default:
		break;
	}
	out.width = MAX(1, out.width);
	out.height = MAX(1, out.height);
	return out;
}

static enum wlr_edges determine_split_edge(const node_t *target, const double lx, const double ly) {
	const struct wlr_box rect = get_leaf_rect(target);
	if (rect.width <= 0 || rect.height <= 0)
		return WLR_EDGE_RIGHT;

	const double dx = lx - ((double)rect.x + (double)rect.width / 2.0);
	const double dy = ly - ((double)rect.y + (double)rect.height / 2.0);
	const double aspect = (double)rect.height / (double)rect.width;

	if (fabs(dy) < fabs(dx) * aspect)
		return dx >= 0.0 ? WLR_EDGE_RIGHT : WLR_EDGE_LEFT;
	return dy >= 0.0 ? WLR_EDGE_BOTTOM : WLR_EDGE_TOP;
}

static direction_t edge_to_dir(const enum wlr_edges edge) {
	switch (edge) {
	case WLR_EDGE_LEFT:
		return DIR_WEST;
	case WLR_EDGE_RIGHT:
		return DIR_EAST;
	case WLR_EDGE_TOP:
		return DIR_NORTH;
	case WLR_EDGE_BOTTOM:
		return DIR_SOUTH;
	default:
		return DIR_EAST;
	}
}

enum wlr_edges tiling_drag_drop_edge(const node_t *target, const double lx, const double ly) {
	return determine_split_edge(target, lx, ly);
}

struct wlr_box tiling_drag_split_rect(const node_t *target, const enum wlr_edges edge) {
	return split_rect_from_box(get_leaf_rect(target), edge, settings.split_ratio);
}

static node_t *find_leaf_at(node_t *node, double lx, double ly, node_t *exclude);
static node_t *find_closest_leaf(node_t *node, const double lx, const double ly, node_t *exclude);

bool tiling_drag_resolve_drop(desktop_t *desk, output_t *out, const double lx, const double ly,
		node_t *exclude, const bool keep_floating, tiling_drag_drop_plan_t *plan) {
	if (plan != NULL)
		*plan = (tiling_drag_drop_plan_t){0};
	if (desk == NULL || out == NULL || plan == NULL || out->width <= 0 || out->height <= 0)
		return false;

	plan->desktop = desk;
	plan->edge = WLR_EDGE_NONE;

	if (keep_floating) {
		plan->kind = TILING_DRAG_DROP_FLOAT;
		if (exclude == NULL || exclude->client == NULL)
			return false;
		plan->hint = server.tiling_drag.start_rect.width > 0 &&
			server.tiling_drag.start_rect.height > 0 ? server.tiling_drag.start_rect :
			exclude->client->floating_rectangle;
		return plan->hint.width > 0 && plan->hint.height > 0;
	}

	if (desk->root == NULL) {
		plan->kind = TILING_DRAG_DROP_DESKTOP;
		plan->hint = desktop_usable_area(out, desk);
		return plan->hint.width > 0 && plan->hint.height > 0;
	}

	node_t *target = find_leaf_at(desk->root, lx, ly, exclude);
	if (target == NULL || target->client == NULL)
		target = find_closest_leaf(desk->root, lx, ly, exclude);

	if (target == NULL || target->client == NULL) {
		plan->kind = TILING_DRAG_DROP_DESKTOP;
		plan->hint = desktop_usable_area(out, desk);
		return plan->hint.width > 0 && plan->hint.height > 0;
	}

	plan->kind = TILING_DRAG_DROP_SPLIT;
	plan->target = target;
	plan->edge = determine_split_edge(target, lx, ly);
	plan->hint = split_rect_from_box(get_leaf_rect(target), plan->edge, settings.split_ratio);

	if (exclude != NULL && exclude->client != NULL && server.tiling_drag.node == exclude &&
			server.tiling_drag.pick_desktop == desk) {
		struct wlr_box layout_hint = {0};
		if (layout_drag_hint(desk, exclude, target, (uint32_t)plan->edge,
			&layout_hint) && layout_hint.width > 0 && layout_hint.height > 0)
			plan->hint = layout_hint;
	}

	return plan->hint.width > 0 && plan->hint.height > 0;
}

static void indicator_hide(void) {
	if (server.tiling_drag.indicator)
		wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, false);
}

static void indicator_show_rect(const struct wlr_box *rect) {
	if (!server.tiling_drag.indicator || !rect || rect->width <= 0 || rect->height <= 0) {
		indicator_hide();
		return;
	}

	wlr_scene_rect_set_size(server.tiling_drag.indicator, rect->width, rect->height);
	wlr_scene_node_set_position(&server.tiling_drag.indicator->node, rect->x, rect->y);
	wlr_scene_node_set_enabled(&server.tiling_drag.indicator->node, true);
}

// shown desktop of output under cursor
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

static node_t *find_closest_leaf(node_t *node, const double lx, const double ly, node_t *exclude) {
	if (!node || node->hidden || node_is_detached(node) || node_is_minimized(node))
		return NULL;

	if (is_leaf(node)) {
		if (node == exclude)
			return NULL;
		const struct wlr_box rect = node->client ? get_leaf_rect(node) : node->rectangle;
		if (rect.width <= 0 || rect.height <= 0)
			return NULL;
		return node;
	}

	node_t *first = find_closest_leaf(node->first_child, lx, ly, exclude);
	node_t *second = find_closest_leaf(node->second_child, lx, ly, exclude);
	if (!first)
		return second;
	if (!second)
		return first;

	const struct wlr_box a = first->client ? get_leaf_rect(first) : first->rectangle;
	const struct wlr_box b = second->client ? get_leaf_rect(second) : second->rectangle;
	const double ax = lx - CLAMP(lx, (double)a.x, (double)(a.x + a.width));
	const double ay = ly - CLAMP(ly, (double)a.y, (double)(a.y + a.height));
	const double bx = lx - CLAMP(lx, (double)b.x, (double)(b.x + b.width));
	const double by = ly - CLAMP(ly, (double)b.y, (double)(b.y + b.height));
	return (ax * ax + ay * ay) <= (bx * bx + by * by) ? first : second;
}

static bool node_is_attached(const node_t *n) {
	return n != NULL && (n->parent != NULL || (n->desktop != NULL && n->desktop->root == n));
}

// floating dragged window becomes tiled before joining tree
static void ground_dragged(node_t *n) {
	if (!n || !n->client || n->client->state != STATE_FLOATING)
		return;

	client_t *c = n->client;
	const client_state_t old = c->state;
	const struct wlr_box from = c->floating_rectangle;
	animation_cancel_node(n);

	// start drop resize animation from floating position
	if (from.width > 0 && from.height > 0)
		c->committed_tiled_rectangle = from;
	c->last_state = old;
	c->state = STATE_TILED;
	if (c->view)
		view_sync_tiled_state(c->view);
	node_set_hidden(n, false);
	node_set_dirty(n);
	layout_client_state_changed(n->output, n->desktop, n, old);
}

static bool pick_up_node_ratio(node_t *node, const double place_x, const double place_y,
		const double ratio_x, const double ratio_y, const double cursor_x, const double cursor_y) {
	if (!node || !node->client || !IS_TILED(node->client) || server.tiling_drag.picked)
		return false;

	output_t *m = node->output;
	desktop_t *d = node->desktop;
	if (m == NULL || d == NULL)
		return false;

	struct wlr_box rect = node->client->tiled_rectangle;
	if (rect.width <= 0 || rect.height <= 0)
		rect = node->rectangle;
	if (rect.width <= 0 || rect.height <= 0)
		return false;

	int width = (int)lround((double)rect.width * TILING_DRAG_PICKUP_SCALE);
	int height = (int)lround((double)rect.height * TILING_DRAG_PICKUP_SCALE);
	if (width < 1)
		width = 1;
	if (height < 1)
		height = 1;

	const double rx = CLAMP(ratio_x, 0.0, 1.0);
	const double ry = CLAMP(ratio_y, 0.0, 1.0);
	struct wlr_box target = {
		.x = (int)lround(place_x - rx * (double)width),
		.y = (int)lround(place_y - ry * (double)height),
		.width = width,
		.height = height,
	};

	float_node(m, d, node, &target);
	server.tiling_drag.picked = true;
	server.tiling_drag.offset_x = cursor_x - (double)node->client->floating_rectangle.x;
	server.tiling_drag.offset_y = cursor_y - (double)node->client->floating_rectangle.y;
	wlr_log(WLR_DEBUG, "Picked up node %u as a floating window", node->id);
	return true;
}

// pick up tiled window and convert into floating window under cursor
static void pick_up_node(node_t *node) {
	if (!node || !node->client || !IS_TILED(node->client) || server.tiling_drag.picked)
		return;
	struct wlr_box rect = node->client->tiled_rectangle;
	if (rect.width <= 0 || rect.height <= 0)
		rect = node->rectangle;
	if (rect.width <= 0 || rect.height <= 0)
		return;
	const double rx = CLAMP(server.tiling_drag.grab_x - rect.x, 0.0, (double)rect.width);
	const double ry = CLAMP(server.tiling_drag.grab_y - rect.y, 0.0, (double)rect.height);
	const double ratio_x = (double)rx / (double)rect.width;
	const double ratio_y = (double)ry / (double)rect.height;
	pick_up_node_ratio(node, server.tiling_drag.grab_x, server.tiling_drag.grab_y, ratio_x, ratio_y,
		server.cursor->x, server.cursor->y);
}

static void drop_on_desktop(node_t *dragged, desktop_t *target_desk, const double lx,
		const double ly) {
	if (dragged == NULL || target_desk == NULL)
		return;
	output_t *target_out = target_desk->output != NULL ? target_desk->output : dragged->output;
	if (target_out == NULL)
		return;

	desktop_t *src_desk = dragged->desktop;
	output_t *src_out = dragged->output;
	const bool was_floating = dragged->client != NULL && dragged->client->state == STATE_FLOATING;

	animation_cancel_node(dragged);
	ground_dragged(dragged);

	if (!was_floating && node_is_attached(dragged) && src_desk != NULL)
		remove_node(src_desk, dragged);
	if (src_desk != NULL && src_desk != target_desk)
		src_desk->focus = src_desk->root != NULL ? first_extrema(src_desk->root) : NULL;

	// an empty desktop gets the window as its only tile
	if (target_desk->root == NULL) {
		insert_node(target_desk, dragged, NULL);
	} else {
		tiling_drag_drop_plan_t plan = {0};
		node_t *target = NULL;
		enum wlr_edges edge = WLR_EDGE_NONE;
		if (tiling_drag_resolve_drop(target_desk, target_out, lx, ly, dragged, false,
				&plan) && plan.target != NULL) {
			target = plan.target;
			edge = plan.edge;
		}
		if (target != NULL && target->client != NULL) {
			presel_dir(target, edge_to_dir(edge));
			insert_node(target_desk, dragged, target);
			presel_cancel(target);
		} else {
			insert_node(target_desk, dragged, find_public(target_desk));
		}
	}

	dragged->output = target_out;
	target_desk->focus = dragged;

	if (src_desk != NULL && src_out != NULL && (src_desk != target_desk || src_out != target_out))
		arrange(src_out, src_desk, true);
	arrange(target_out, target_desk, true);

	server.focus_from_click = true;
	focus_node(target_out, target_desk, dragged);

	node_set_dirty(dragged);
	workspace_update_visibility(target_out, target_desk);
	if (src_out != NULL && (src_out != target_out || src_desk != target_desk))
		workspace_update_visibility(src_out, src_out->desk);

	wlr_log(WLR_DEBUG, "Dropped node %u on desktop %s", dragged->id, target_desk->name);
}

static void drop_on_target(node_t *dragged, node_t *target, enum wlr_edges edge, const double lx,
		const double ly) {
	wlr_log(WLR_DEBUG, "Dragged=%u target=%u edge=%d", dragged->id, target->id, edge);

	desktop_t *src_desk = dragged->desktop;
	output_t *src_out = dragged->output;
	desktop_t *target_desk = target->desktop;
	output_t *target_out = target->output;
	const bool was_floating = dragged->client != NULL && dragged->client->state == STATE_FLOATING;

	if (target_desk == NULL || target_out == NULL) {
		drop_on_desktop(dragged, src_desk, lx, ly);
		return;
	}

	if (was_floating && edge == WLR_EDGE_NONE)
		edge = determine_split_edge(target, lx, ly);

	if (edge == WLR_EDGE_NONE) {
		if (was_floating) {
			drop_on_desktop(dragged, target_desk, lx, ly);
			return;
		}
		swap_nodes(dragged->output, dragged->desktop, dragged, target->output, target->desktop, target);
		if (target->output != NULL)
			workspace_update_visibility(target->output, target->output->desk);
		if (dragged->output != NULL && dragged->output != target->output)
			workspace_update_visibility(dragged->output, dragged->output->desk);
		return;
	}

	ground_dragged(dragged);
	animation_cancel_node(dragged);
	if (!was_floating && node_is_attached(dragged) && src_desk != NULL)
		remove_node(src_desk, dragged);
	if (src_desk != NULL && src_desk != target_desk)
		src_desk->focus = src_desk->root != NULL ? first_extrema(src_desk->root) : NULL;

	presel_dir(target, edge_to_dir(edge));
	insert_node(target_desk, dragged, target);
	presel_cancel(target);
	dragged->output = target_out;

	if (!server.tiling_drag.keep_floating && server.tiling_drag.pick_desktop == target_desk)
		layout_drag_drop(target_desk, dragged, target, (uint32_t)edge);

	arrange(target_out, target_desk, true);
	if (src_desk != NULL && src_out != NULL && (src_desk != target_desk || src_out != target_out))
		arrange(src_out, src_desk, true);

	target_desk->focus = dragged;
	server.focus_from_click = true;
	focus_node(target_out, target_desk, dragged);
	node_set_dirty(dragged);
	workspace_update_visibility(target_out, target_desk);
	if (src_out != NULL && (src_out != target_out || src_desk != target_desk))
		workspace_update_visibility(src_out, src_out->desk);
}

static void edge_switch_clear_pending(void) {
	edge_switch_pending = false;
	edge_switch_target = NULL;
	edge_switch_output = NULL;
	if (edge_switch_timer != NULL)
		wl_event_source_timer_update(edge_switch_timer, 0);
}

static void tiling_drag_edge_reset(void) {
	if (edge_switch_pending || edge_switch_latched || edge_switch_timer != NULL)
		wlr_log(WLR_DEBUG, "edge-drag: reset mode=%d pending=%d latch=%d timer=%d", server.cursor_mode,
			edge_switch_pending, edge_switch_latched, edge_switch_timer != NULL);
	edge_switch_clear_pending();
	edge_switch_latched = false;
	if (edge_switch_timer != NULL) {
		wl_event_source_remove(edge_switch_timer);
		edge_switch_timer = NULL;
	}
}

static desktop_t *edge_desktop_step(desktop_t *desk, const bool forward) {
	desktop_t *next = desktop_next_normal(desk, forward);
	if (next != NULL || desk == NULL || desk->output == NULL)
		return next;

	// wrap at ends of desktop list
	desktop_t *first = NULL;
	desktop_t *d;
	wl_list_for_each(d, &desk->output->desk_list, link) {
		if (d == desk || d->special)
			continue;
		if (forward) {
			first = d;
			break;
		}
		first = d;
	}
	return first;
}

static desktop_t *desktop_in_edge_dir(output_t *out, const double lx, const double ly) {
	if (out == NULL || out->desk == NULL)
		return NULL;

	const double margin = (double)TILING_DRAG_EDGE_WORKSPACE_MARGIN;
	const double left = lx - (double)out->lx;
	const double right = (double)(out->lx + out->width) - lx;
	const double top = ly - (double)out->ly;
	const double bottom = (double)(out->ly + out->height) - ly;
	const bool vertical = settings.workspace_anim_direction == WORKSPACE_ANIM_VERTICAL;

	int dir = 0;
	double best = margin + 1.0;
	if (vertical && top <= margin && top < best) {
		best = top;
		dir = -1;
	}
	if (vertical && bottom <= margin && bottom < best) {
		best = bottom;
		dir = 1;
	}
	if (!vertical && left <= margin && left < best) {
		best = left;
		dir = -1;
	}
	if (!vertical && right <= margin && right < best) {
		best = right;
		dir = 1;
	}
	if (dir == 0)
		return NULL;

	return edge_desktop_step(out->desk, dir > 0);
}

static int edge_switch_timer_handler(void *data) {
	(void)data;
	if (server.cursor_mode != CURSOR_TILING_DRAG || !overview_is_drag_active()) {
		wlr_log(WLR_DEBUG, "edge-drag: timer rejected mode=%d cursor=(%.1f,%.1f)", server.cursor_mode,
			server.cursor->x, server.cursor->y);
		edge_switch_clear_pending();
		return 0;
	}

	desktop_t *target = edge_switch_target;
	output_t *out = edge_switch_output;
	edge_switch_clear_pending();

	// stay latched until  pointer leaves edge zone
	edge_switch_latched = true;
	wlr_log(WLR_DEBUG, "edge-drag: timer fire mode=%d cursor=(%.1f,%.1f) out=%s desk=%s target=%s",
		server.cursor_mode, server.cursor->x, server.cursor->y, out != NULL ? out->name : "?",
		out != NULL && out->desk != NULL ? out->desk->name : "?", target != NULL ? target->name : "?");
	if (target == NULL || out == NULL)
		return 0;

	if (server.focused_output != out)
		output_set_focused(out);
	if (out->desk != target)
		workspace_switch_to_desktop(target->name);
	if (overview_is_open() && overview_is_active_on(out))
		overview_update_output(out);

	return 0;
}

// nearest enabled output when pointer sits outside layout
static output_t *edge_output_at(const double lx, const double ly) {
	output_t *out = output_at(lx, ly);
	if (out != NULL)
		return out;

	output_t *best = NULL;
	double best_dist = 0.0;
	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		if (!m->enabled || !m->wlr_output || !m->wlr_output->enabled)
			continue;
		const double dx = lx - CLAMP(lx, (double)m->lx, (double)(m->lx + m->width));
		const double dy = ly - CLAMP(ly, (double)m->ly, (double)(m->ly + m->height));
		const double dist = dx * dx + dy * dy;
		if (best == NULL || dist < best_dist) {
			best_dist = dist;
			best = m;
		}
	}
	return best;
}

void tiling_drag_edge_motion(const double lx, const double ly) {
	if (server.cursor_mode != CURSOR_TILING_DRAG || !overview_is_drag_active()) {
		if (edge_switch_pending || edge_switch_latched)
			wlr_log(WLR_DEBUG, "edge-drag: ignored mode=%d cursor=(%.1f,%.1f)", server.cursor_mode, lx, ly);
		edge_switch_clear_pending();
		return;
	}

	output_t *out = edge_output_at(lx, ly);
	desktop_t *target = desktop_in_edge_dir(out, lx, ly);
	if (target == NULL) {
		if (edge_switch_pending || edge_switch_latched)
			wlr_log(WLR_DEBUG, "edge-drag: clear mode=%d cursor=(%.1f,%.1f) out=%s desk=%s latch=%d",
				server.cursor_mode, lx, ly, out != NULL ? out->name : "?",
				out != NULL && out->desk != NULL ? out->desk->name : "?", edge_switch_latched);
		edge_switch_clear_pending();
		edge_switch_latched = false;
		return;
	}

	if (edge_switch_latched)
		return;

	if (edge_switch_pending && edge_switch_target == target && edge_switch_output == out)
		return;

	edge_switch_pending = true;
	edge_switch_target = target;
	edge_switch_output = out;

	if (edge_switch_timer == NULL && server.wl_display != NULL) {
		edge_switch_timer = wl_event_loop_add_timer(wl_display_get_event_loop(server.wl_display),
			edge_switch_timer_handler, NULL);
	}
	if (edge_switch_timer != NULL) {
		wlr_log(WLR_DEBUG, "edge-drag: arm mode=%d cursor=(%.1f,%.1f) out=%s desk=%s target=%s hold=%dms",
			server.cursor_mode, lx, ly, out->name, out->desk != NULL ? out->desk->name : "?", target->name,
			TILING_DRAG_EDGE_WORKSPACE_HOLD_MS);
		wl_event_source_timer_update(edge_switch_timer, TILING_DRAG_EDGE_WORKSPACE_HOLD_MS);
	} else {
		wlr_log(WLR_DEBUG, "edge-drag: no timer loop=%d", server.wl_display != NULL);
	}
}

static void drag_state_init(node_t *node, double grab_x, double grab_y);

void tiling_drag_begin(node_t *node) {
	if (!node || !node->client || !IS_TILED(node->client)) {
		wlr_log(WLR_DEBUG, "drag: begin rejected node=%p cursor=(%.1f,%.1f)", (void *)node,
			server.cursor->x, server.cursor->y);
		return;
	}

	wlr_log(WLR_DEBUG, "drag: begin node=%u app_id=%s cursor=(%.1f,%.1f) out=%s desk=%s", node->id,
		node->client->app_id, server.cursor->x, server.cursor->y,
		node->output != NULL ? node->output->name : "?",
		node->desktop != NULL ? node->desktop->name : "?");
	drag_state_init(node, server.cursor->x, server.cursor->y);
}

void tiling_drag_motion(void) {
	node_t *node = server.tiling_drag.node;
	if (!node)
		return;

	double dx = server.cursor->x - server.tiling_drag.grab_x;
	double dy = server.cursor->y - server.tiling_drag.grab_y;
	double dist = sqrt(dx * dx + dy * dy);

	if (!server.tiling_drag.threshold_reached) {
		if (dist < TILING_DRAG_THRESHOLD)
			return;
		server.tiling_drag.threshold_reached = true;
		wlr_log(WLR_DEBUG, "drag: picked node=%u cursor=(%.1f,%.1f)", node->id, server.cursor->x,
			server.cursor->y);
		pick_up_node(node);
	}

	if (server.tiling_drag.picked && node->client != NULL && node->client->state == STATE_FLOATING) {
		const double nx = server.cursor->x - server.tiling_drag.offset_x;
		const double ny = server.cursor->y - server.tiling_drag.offset_y;
		float_node_move_drag(node, nx, ny);
		float_node_follow_point(node, server.cursor->x, server.cursor->y);
	}

	server.tiling_drag.target_node = NULL;
	server.tiling_drag.target_desktop = NULL;
	server.tiling_drag.target_edge = WLR_EDGE_NONE;

	output_t *drop_out = NULL;
	desktop_t *drop_desk = desktop_at_point(&drop_out);
	tiling_drag_drop_plan_t plan = {0};
	if (drop_desk == NULL || drop_out == NULL || !tiling_drag_resolve_drop(drop_desk, drop_out,
			server.cursor->x, server.cursor->y, node, false, &plan)) {
		indicator_hide();
		return;
	}

	server.tiling_drag.target_node = plan.target;
	server.tiling_drag.target_desktop = plan.target != NULL ? NULL : plan.desktop;
	server.tiling_drag.target_edge = plan.edge;
	indicator_show_rect(&plan.hint);
}

void tiling_drag_finish(void) {
	node_t *dragged = server.tiling_drag.node;
	node_t *target = server.tiling_drag.target_node;
	desktop_t *drop_desk = server.tiling_drag.target_desktop;

	if (!dragged) {
		tiling_drag_abort();
		return;
	}

	const bool floating = dragged->client != NULL && dragged->client->state == STATE_FLOATING;
	if (target == NULL && drop_desk == NULL) {
		if (floating && dragged->desktop != NULL)
			drop_desk = dragged->desktop;
		else {
			tiling_drag_abort();
			return;
		}
	}

	if (target == NULL)
		drop_on_desktop(dragged, drop_desk, server.cursor->x, server.cursor->y);
	else
		drop_on_target(dragged, target, server.tiling_drag.target_edge, server.cursor->x,
			server.cursor->y);
	tiling_drag_abort();
}

static void drag_state_clear(void) {
	tiling_drag_edge_reset();
	server.cursor_mode = CURSOR_PASSTHROUGH;
	server.tiling_drag.node = NULL;
	server.tiling_drag.pick_desktop = NULL;
	server.tiling_drag.offset_x = 0.0;
	server.tiling_drag.offset_y = 0.0;
	server.tiling_drag.picked = false;
	server.tiling_drag.target_node = NULL;
	server.tiling_drag.target_desktop = NULL;
	server.tiling_drag.target_edge = WLR_EDGE_NONE;
	server.tiling_drag.keep_floating = false;
	server.tiling_drag.start_rect = (struct wlr_box){0};

	if (server.tiling_drag.indicator) {
		wlr_scene_node_destroy(&server.tiling_drag.indicator->node);
		server.tiling_drag.indicator = NULL;
	}
}

static void drag_state_init(node_t *node, const double grab_x, const double grab_y) {
	server.cursor_mode = CURSOR_TILING_DRAG;
	server.tiling_drag.node = node;
	server.tiling_drag.grab_x = grab_x;
	server.tiling_drag.grab_y = grab_y;
	server.tiling_drag.pick_desktop = node->desktop;
	server.tiling_drag.offset_x = 0.0;
	server.tiling_drag.offset_y = 0.0;
	server.tiling_drag.picked = false;
	server.tiling_drag.target_node = NULL;
	server.tiling_drag.target_desktop = NULL;
	server.tiling_drag.target_edge = WLR_EDGE_NONE;
	server.tiling_drag.threshold_reached = false;
	server.tiling_drag.keep_floating = false;
	server.tiling_drag.start_rect = (struct wlr_box){0};

	if (!server.tiling_drag.indicator) {
		server.tiling_drag.indicator = wlr_scene_rect_create(server.drag_tree, 0, 0,
			settings.tiling_drag_indicator_color_rgba);
	}
	indicator_hide();
}

void tiling_drag_overview_begin(node_t *node, const double lx, const double ly, const double ratio_x,
		const double ratio_y) {
	if (!node || !node->client || (!IS_TILED(node->client) && !IS_FLOATING(node->client)) ||
		server.tiling_drag.picked)
		return;
	drag_state_init(node, lx, ly);
	server.tiling_drag.threshold_reached = true;
	if (IS_TILED(node->client)) {
		pick_up_node_ratio(node, lx, ly, ratio_x, ratio_y, lx, ly);
		return;
	}
	const struct wlr_box rect = node->client->floating_rectangle;
	server.tiling_drag.keep_floating = true;
	server.tiling_drag.start_rect = rect;
	server.tiling_drag.offset_x = lx - (double)rect.x;
	server.tiling_drag.offset_y = ly - (double)rect.y;
	server.tiling_drag.picked = true;
}

void tiling_drag_overview_move(const double lx, const double ly) {
	node_t *node = server.tiling_drag.node;
	if (!node || !node->client || node->client->state != STATE_FLOATING)
		return;
	float_node_move_drag(node, lx - server.tiling_drag.offset_x, ly - server.tiling_drag.offset_y);
}

bool tiling_drag_overview_active(void) {
	node_t *node = server.tiling_drag.node;
	return node != NULL && node->client != NULL && server.cursor_mode == CURSOR_TILING_DRAG;
}

void tiling_drag_overview_finish(desktop_t *desk, node_t *target, enum wlr_edges edge,
		const double lx, const double ly) {
	node_t *dragged = server.tiling_drag.node;
	if (!dragged) {
		tiling_drag_abort();
		return;
	}
	if (server.tiling_drag.keep_floating && dragged->client != NULL &&
			dragged->client->state == STATE_FLOATING) {
		const struct wlr_box start = server.tiling_drag.start_rect;
		float_node_move_drag(dragged, start.x, start.y);
		desktop_t *target_desk = desk != NULL ? desk : dragged->desktop;
		output_t *target_out = target_desk != NULL &&
			target_desk->output != NULL ? target_desk->output : dragged->output;
		if (target_desk != NULL && target_desk != dragged->desktop && target_out != NULL) {
			float_node_follow_desktop(dragged, target_out, target_desk);
		} else if (dragged->client->view != NULL) {
			client_apply_layer(dragged->client);
		}
		if (target_out != NULL)
			workspace_update_visibility(target_out, target_out->desk);
		if (dragged->output != NULL && dragged->desktop != NULL)
			focus_node(dragged->output, dragged->desktop, dragged);
		drag_state_clear();
		return;
	}
	if (target == NULL && desk == NULL) {
		tiling_drag_abort();
		return;
	}
	if (target == NULL) {
		drop_on_desktop(dragged, desk, lx, ly);
	} else {
		drop_on_target(dragged, target, edge, lx, ly);
	}
	tiling_drag_abort();
}

void tiling_drag_abort(void) {
	node_t *dragged = server.tiling_drag.node;
	if (dragged != NULL && dragged->client != NULL && dragged->client->state == STATE_FLOATING) {
		if (server.tiling_drag.keep_floating) {
			const struct wlr_box start = server.tiling_drag.start_rect;
			float_node_move_drag(dragged, start.x, start.y);
			if (dragged->client->view != NULL)
				client_apply_layer(dragged->client);
			if (dragged->output != NULL)
				workspace_update_visibility(dragged->output, dragged->output->desk);
		} else if (dragged->desktop != NULL) {
			drop_on_desktop(dragged, dragged->desktop, server.cursor->x, server.cursor->y);
		}
	}
	drag_state_clear();
}
