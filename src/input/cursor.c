#include "animation.h"
#include "config.h"
#include "decoration.h"
#include "effects/effects.h"
#include "input/cursor.h"
#include "input/input.h"
#include "input/keyboard.h"
#include "input/pointer.h"
#include "input/tablet.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "macros.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/global_shortcuts.h"
#include "protocol/idle_power.h"
#include "protocol/layer.h"
#include "protocol/xwayland.h"
#include "server.h"
#include "snap.h"
#include "tabs.h"
#include "tiling_drag.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <libinput.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wayland-util.h>
#include <wlr/backend.h>
#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/util/region.h>
#include <wlr/xwayland.h>

#define RESIZE_RATIO_MIN 0.1
#define RESIZE_RATIO_MAX 0.9

// most windows a floating drag considers for snapping
#define SNAP_TARGET_MAX 64

static uint32_t hotcorner_last_trigger = 0;
static int hotcorner_current_x = 0;
static int hotcorner_current_y = 0;

// decoration that took the last button press, for the release
static bool decoration_grab_active = false;
static uint32_t decoration_grab_button = 0;
static decoration_hit_t decoration_grab;

// get current time in milliseconds
static uint32_t get_time_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void tiled_resize_clear(void) {
	memset(&server.tiled_resize, 0, sizeof(server.tiled_resize));
}

static void reset_cursor_mode(void) {
	if (server.cursor_mode == CURSOR_RESIZE && server.grabbed_view != NULL)
		view_drag_resize_release(server.grabbed_view);

	const node_t *resized = server.tiled_resize.node;
	output_t *m = resized ? resized->output : NULL;
	desktop_t *d = resized ? resized->desktop : NULL;

	tiled_resize_clear();
	if (m && d)
		arrange(m, d, true);

	server.cursor_mode = CURSOR_PASSTHROUGH;
	server.grabbed_view = NULL;
}

void cursor_cancel_interaction(void) {
	if (server.cursor_mode == CURSOR_TILING_DRAG)
		tiling_drag_abort();
	else
		reset_cursor_mode();
}

void *desktop_type_at(const double lx, const double ly, struct wlr_surface **surface, double *sx,
		double *sy) {
	struct wlr_scene_node *node = wlr_scene_node_at(&server.scene->tree.node, lx, ly, sx, sy);
	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER)
		return NULL;

	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
	if (!scene_surface)
		return NULL;

	*surface = scene_surface->surface;

	const view_t *hit = view_from_wlr_surface(*surface);
	if (hit != NULL && hit->node != NULL && hit->node->desktop != NULL) {
		const output_t *hit_out = hit->node->output;
		if (hit_out != NULL && hit->node->desktop == hit_out->desk_under) {
			*surface = NULL;
			return NULL;
		}
	}

	struct wlr_scene_tree *tree = node->parent;
	for (; tree != NULL && tree->node.data == NULL; tree = tree->node.parent)
		;

	if (tree == NULL)
		return NULL;

	const output_t *overview_out = output_at(lx, ly);
	if (overview_out != NULL && overview_is_active_on(overview_out)) {
		if (wlr_layer_surface_v1_try_from_wlr_surface(*surface) == NULL) {
			*surface = NULL;
			return NULL;
		}
		const layer_surface_t *layer = tree->node.data;
		if (layer == NULL || layer->layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
			*surface = NULL;
			return NULL;
		}
	}

	return tree->node.data;
}

// true when cursor is over layer surface drawn above overview
static bool cursor_over_layer_above_overview(const double lx, const double ly) {
	output_t *out = output_at(lx, ly);
	if (out == NULL || !overview_is_active_on(out) || overview_has_pointer_grab())
		return false;

	double sx, sy;
	struct wlr_surface *surface = NULL;
	void *type = desktop_type_at(lx, ly, &surface, &sx, &sy);
	return surface != NULL && type != NULL &&
		wlr_layer_surface_v1_try_from_wlr_surface(surface) != NULL;
}

static node_t *find_split_ancestor(node_t *node, const split_type_t split_type) {
	if (!node || !node->parent)
		return NULL;
	node_t *p = node->parent;
	while (p && p->split_type != split_type)
		p = p->parent;
	return p;
}

// child of `ancestor` that contains `node`, or NULL when it is not below it
static node_t *split_child(node_t *node, const node_t *ancestor) {
	node_t *child = node;
	while (child && child->parent != ancestor)
		child = child->parent;
	return child;
}

static void tiled_ratio_bounds(const node_t *parent, const double total, double *lo, double *hi) {
	double min_ratio = RESIZE_RATIO_MIN;
	double max_ratio = RESIZE_RATIO_MAX;

	if (parent != NULL && total > 0.0) {
		const bool horiz = parent->split_type == TYPE_HORIZONTAL;
		const double first_min = settings.respect_tiled_min_size &&
			parent->first_child ? (double)(horiz ? parent->first_child->constraints.min_height :
			parent->first_child->constraints.min_width) : 0.0;
		const double second_min = settings.respect_tiled_min_size &&
			parent->second_child ? (double)(horiz ? parent->second_child->constraints.min_height :
			parent->second_child->constraints.min_width) : 0.0;

		if (first_min + second_min <= total) {
			const double first_ratio = first_min / total;
			const double second_ratio = 1.0 - second_min / total;
			if (first_ratio > min_ratio)
				min_ratio = first_ratio;
			if (second_ratio < max_ratio)
				max_ratio = second_ratio;
		} else {
			min_ratio = 0.5;
			max_ratio = 0.5;
		}
	}

	if (min_ratio > max_ratio) {
		min_ratio = 0.5;
		max_ratio = 0.5;
	}

	*lo = min_ratio;
	*hi = max_ratio;
}

// keep ratio in the range allowed by min sizes
static double tiled_clamp_ratio(const node_t *parent, const double total, double ratio) {
	double lo, hi;
	tiled_ratio_bounds(parent, total, &lo, &hi);
	if (ratio < lo)
		ratio = lo;
	if (ratio > hi)
		ratio = hi;
	return ratio;
}

static tiled_resize_axis_t tiled_begin_axis(node_t *parent, const node_t *node) {
	tiled_resize_axis_t axis = {
		.initial_ratio = 0.5,
		.extent = 1.0,
	};
	if (parent == NULL)
		return axis;

	const bool horiz = parent->split_type == TYPE_HORIZONTAL;
	const output_t *m = node != NULL ? node->output : NULL;

	double extent = horiz ? (double)parent->rectangle.height : (double)parent->rectangle.width;
	if (extent <= 0.0 && m != NULL)
		extent = horiz ? (double)m->usable_area.height : (double)m->usable_area.width;
	if (extent <= 0.0)
		extent = 1.0;

	axis.parent = parent;
	axis.initial_ratio = tiled_clamp_ratio(parent, extent, parent->split_ratio);
	axis.extent = extent;
	axis.fence = (int)(axis.initial_ratio * extent);
	return axis;
}

static uint32_t get_tiled_resizable_edges(node_t *node) {
	uint32_t edges = 0;

	if (!node || !node->parent)
		return 0;

	node_t *v_ancestor = find_split_ancestor(node, TYPE_VERTICAL);
	if (v_ancestor) {
		node_t *child = split_child(node, v_ancestor);
		edges |= child == v_ancestor->first_child ? WLR_EDGE_RIGHT : WLR_EDGE_LEFT;
	}

	node_t *h_ancestor = find_split_ancestor(node, TYPE_HORIZONTAL);
	if (h_ancestor) {
		node_t *child = split_child(node, h_ancestor);
		edges |= child == h_ancestor->first_child ? WLR_EDGE_BOTTOM : WLR_EDGE_TOP;
	}

	return edges;
}

// move fence of one axis, return true if it moved
static bool tiled_move_split(node_t *parent, const double initial_ratio, const double extent,
		const double delta, int *fence) {
	if (parent == NULL || extent <= 0.0)
		return false;

	const double ratio = tiled_clamp_ratio(parent, extent, initial_ratio + delta / extent);
	const int new_fence = (int)(ratio * extent);
	if (new_fence == *fence)
		return false;

	*fence = new_fence;
	node_set_split_ratio(parent, ratio);
	return true;
}

// process cursor motion for tiled window resizing
static void process_cursor_tiled_resize(void) {
	node_t *node = server.tiled_resize.node;
	if (!node || !node->client)
		return;

	desktop_t *d = node->desktop;
	if (!d)
		return;

	const bool horiz = (server.resize_edges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) != 0;
	const bool vert = (server.resize_edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) != 0;
	const double dx = server.cursor->x - server.grab_x;
	const double dy = server.cursor->y - server.grab_y;

	const double layout_delta = horiz ? dx : dy;
	if (layout_pointer_resize_update(node->output, d, node, layout_delta)) {
		arrange(node->output, d, true);
		return;
	}

	bool moved = false;
	if (horiz && tiled_move_split(server.tiled_resize.x.parent, server.tiled_resize.x.initial_ratio,
		server.tiled_resize.x.extent, dx, &server.tiled_resize.x.fence))
		moved = true;
	if (vert && tiled_move_split(server.tiled_resize.y.parent, server.tiled_resize.y.initial_ratio,
		server.tiled_resize.y.extent, dy, &server.tiled_resize.y.fence))
		moved = true;

	if (!moved)
		return;

	arrange(node->output, d, true);
}

static size_t collect_snap_targets(const node_t *skip, struct wlr_box *out, size_t cap) {
	const desktop_t *d = skip != NULL ? skip->desktop : NULL;
	if (d == NULL)
		return 0;

	node_t **toplevels = NULL;
	const int total = desktop_toplevels(d, &toplevels);

	size_t count = 0;
	for (int i = 0; i < total && count < cap; i++) {
		const node_t *leaf = toplevels[i];
		if (leaf == NULL || leaf == skip || leaf->client == NULL || node_is_invisible(leaf))
			continue;

		const struct wlr_box box = node_current_rect(leaf);
		if (box.width <= 0 || box.height <= 0)
			continue;
		out[count++] = box;
	}

	free(toplevels);
	return count;
}

static const struct wlr_box *snap_work_area(const node_t *node) {
	output_t *m = output_at(server.cursor->x, server.cursor->y);
	if (m == NULL)
		m = node->output;
	return m != NULL ? &m->usable_area : NULL;
}

static void snap_floating_move(node_t *node, struct wlr_box *frame) {
	struct wlr_box targets[SNAP_TARGET_MAX];
	const size_t count = collect_snap_targets(node, targets, SNAP_TARGET_MAX);

	snap_move(frame, snap_work_area(node), node_border_width(node), targets, count);
}

static void snap_floating_resize(node_t *node, struct wlr_box *frame, uint32_t edges) {
	struct wlr_box targets[SNAP_TARGET_MAX];
	const size_t count = collect_snap_targets(node, targets, SNAP_TARGET_MAX);

	snap_resize(frame, snap_work_area(node), node_border_width(node), targets, count, edges);
}

static void process_cursor_move(void) {
	view_t *view = server.grabbed_view;

	if (!view || !view->node || !view->node->client || view->node->client->state != STATE_FLOATING)
		return;

	double x = server.cursor->x - server.grab_x;
	double y = server.cursor->y - server.grab_y;

	if (settings.snap_enabled) {
		struct wlr_box frame = view->node->client->floating_rectangle;
		frame.x = (int)x;
		frame.y = (int)y;
		snap_floating_move(view->node, &frame);
		x = frame.x;
		y = frame.y;
	}

	view->node->client->floating_rectangle.x = (int)x;
	view->node->client->floating_rectangle.y = (int)y;

	// the toplevel changes owner while the drag crosses an output edge
	const struct wlr_box *rect = &view->node->client->floating_rectangle;
	float_node_follow_point(view->node, (double)rect->x + (double)rect->width / 2.0,
		(double)rect->y + (double)rect->height / 2.0);

	if (view->scene_tree) {
		struct wlr_scene_node *stn = &view->scene_tree->node;
		if (stn->x != x || stn->y != y) {
			wlr_scene_node_set_position(stn, x, y);
			effects_dirty_rounded_view(view);
		}
	}

	xwayland_toplevel_t *xv = view_to_xwayland(view);
	if (xv && xv->xwayland_surface) {
		view_configure(view, (struct wlr_box){
			.x = (int)x,
			.y = (int)y,
			.width = xv->xwayland_surface->width,
			.height = xv->xwayland_surface->height,
		});
	}
}

// draw a floating window and everything around it at the given frame
static void apply_floating_frame(view_t *view, const struct wlr_box frame) {
	client_t *c = view->node->client;
	c->floating_rectangle = frame;

	if (view->scene_tree) {
		struct wlr_scene_node *stn = &view->scene_tree->node;
		if (stn->x != frame.x || stn->y != frame.y) {
			wlr_scene_node_set_position(stn, frame.x, frame.y);
			effects_dirty_rounded_view(view);
		}
	}

	// borders, surface position and clip follow new floating frame
	view_center_and_clip_surface(view);
}

void view_drag_resize_cancel(view_t *view) {
	if (view == NULL)
		return;

	memset(&view->drag_resize, 0, sizeof(view->drag_resize));
}

static bool drag_resize_reached_target(const view_t *view, const decoration_insets_t insets) {
	const struct wlr_box target = view->drag_resize.target;
	const int width = target.width - insets.left - insets.right;
	const int height = target.height - insets.top - insets.bottom;
	return width > 0 && height > 0 && view->geometry.width == width && view->geometry.height == height;
}

void view_drag_resize_release(view_t *view) {
	if (view == NULL || !view->drag_resize.active)
		return;

	view->drag_resize.active = false;
	client_t *c = view->node ? view->node->client : NULL;
	if (!c || c->state != STATE_FLOATING || !wlr_box_equal(&c->floating_rectangle,
			&view->drag_resize.applied)) {
		view_drag_resize_cancel(view);
		return;
	}

	const decoration_insets_t insets = decoration_insets_for(view);
	if (drag_resize_reached_target(view, insets)) {
		view_drag_resize_cancel(view);
		return;
	}

	view->drag_resize.settling = true;
}

bool view_drag_resize_commit(view_t *view) {
	if (view == NULL)
		return false;

	const bool pointer_drag = server.cursor_mode == CURSOR_RESIZE && server.grabbed_view == view;
	if (!view->drag_resize.active && !view->drag_resize.settling)
		return pointer_drag;

	client_t *c = view->node ? view->node->client : NULL;
	const struct wlr_box applied = view->drag_resize.applied;

	if (!c || c->state != STATE_FLOATING || !wlr_box_equal(&c->floating_rectangle, &applied)) {
		view_drag_resize_cancel(view);
		return false;
	}

	const decoration_insets_t insets = decoration_insets_for(view);
	const struct wlr_box target = view->drag_resize.target;
	struct wlr_box frame = {
		.x = target.x,
		.y = target.y,
		.width = view->geometry.width + insets.left + insets.right,
		.height = view->geometry.height + insets.top + insets.bottom,
	};
	// the edge opposite the dragged one stays where it is
	if (view->drag_resize.edges & WLR_EDGE_LEFT)
		frame.x = target.x + target.width - frame.width;
	if (view->drag_resize.edges & WLR_EDGE_TOP)
		frame.y = target.y + target.height - frame.height;

	if (!wlr_box_equal(&frame, &applied))
		apply_floating_frame(view, frame);
	view->drag_resize.applied = frame;

	if (view->drag_resize.settling && drag_resize_reached_target(view, insets))
		view_drag_resize_cancel(view);

	return true;
}

bool view_drag_resize_keep_target(view_t *view) {
	if (view == NULL || server.cursor_mode != CURSOR_RESIZE || server.grabbed_view != view)
		return false;

	client_t *c = view->node ? view->node->client : NULL;
	if (c == NULL)
		return true;

	struct wlr_box frame = view->drag_resize.active ? view->drag_resize.target : c->floating_rectangle;
	if (frame.width <= 0 || frame.height <= 0)
		return true;

	struct wlr_box content = view_content_rectangle(view, frame);
	content.x = frame.x;
	content.y = frame.y;
	view_configure(view, content);
	return true;
}

static void process_cursor_resize(void) {
	// handle tiled mode resize
	if (server.tiled_resize.node) {
		process_cursor_tiled_resize();
		return;
	}

	view_t *view = server.grabbed_view;

	const int border_x = (int)(server.cursor->x - server.grab_x);
	const int border_y = (int)(server.cursor->y - server.grab_y);

	int new_left = server.grab_geobox.x;
	int new_right = server.grab_geobox.x + server.grab_geobox.width;
	int new_top = server.grab_geobox.y;
	int new_bottom = server.grab_geobox.y + server.grab_geobox.height;

	if (server.resize_edges & WLR_EDGE_TOP) {
		new_top = border_y;
		if (new_top >= new_bottom)
			new_top = new_bottom - 1;
	} else if (server.resize_edges & WLR_EDGE_BOTTOM) {
		new_bottom = border_y;
		if (new_bottom <= new_top)
			new_bottom = new_top + 1;
	}
	if (server.resize_edges & WLR_EDGE_LEFT) {
		new_left = border_x;
		if (new_left >= new_right)
			new_left = new_right - 1;
	} else if (server.resize_edges & WLR_EDGE_RIGHT) {
		new_right = border_x;
		if (new_right <= new_left)
			new_right = new_left + 1;
	}

	int new_width = new_right - new_left;
	int new_height = new_bottom - new_top;

	if (new_width < MIN_RENDER_WIDTH)
		new_width = MIN_RENDER_WIDTH;
	if (new_height < MIN_RENDER_HEIGHT)
		new_height = MIN_RENDER_HEIGHT;

	if (!view || !view->node || !view->node->client)
		return;

	client_t *c = view->node->client;

	struct wlr_box frame = {
		.x = new_left,
		.y = new_top,
		.width = new_width,
		.height = new_height,
	};
	if (settings.snap_enabled)
		snap_floating_resize(view->node, &frame, server.resize_edges);

	const struct wlr_box limited = float_frame_apply_limits(view->node, frame);
	if (limited.width != frame.width && (server.resize_edges & WLR_EDGE_LEFT))
		frame.x = new_right - limited.width;
	if (limited.height != frame.height && (server.resize_edges & WLR_EDGE_TOP))
		frame.y = new_bottom - limited.height;
	frame.width = limited.width;
	frame.height = limited.height;

	// frame, shadow and blur must not run ahead of client draw
	if (view->impl->resize_on_commit) {
		if (!view->drag_resize.active) {
			view->drag_resize.applied = c->floating_rectangle;
			view->drag_resize.settling = false;
		}
		view->drag_resize.active = true;
		view->drag_resize.edges = server.resize_edges;
		view->drag_resize.target = frame;

		struct wlr_box content = view_content_rectangle(view, frame);
		content.x = frame.x;
		content.y = frame.y;
		view_configure(view, content);
		return;
	}

	apply_floating_frame(view, frame);
	struct wlr_box content = c->content_rectangle;
	content.x = frame.x;
	content.y = frame.y;
	view_configure(view, content);
}

static void process_cursor_motion(uint32_t time);

static void pointer_motion(const uint32_t time, struct wlr_input_device *device, double dx,
		double dy, double dx_unaccel, double dy_unaccel) {
	if (time)
		wlr_relative_pointer_manager_v1_send_relative_motion(server.relative_pointer_manager, server.seat,
			time * 1000, dx, dy, dx_unaccel, dy_unaccel);

	// interactive moves and tiled drags ignore pointer constraints
	const struct wlr_pointer_constraint_v1 *pc = server.active_pointer_constraint;
	const bool interactive = server.cursor_mode == CURSOR_RESIZE || server.cursor_mode == CURSOR_MOVE ||
		server.cursor_mode == CURSOR_TILING_DRAG;
	if (pc != NULL && !interactive && device->type == WLR_INPUT_DEVICE_POINTER) {
		struct wlr_surface *surface = NULL;
		double sx, sy;
		desktop_type_at(server.cursor->x, server.cursor->y, &surface, &sx, &sy);
		if (pc->surface != surface)
			return;

		double sx_confined, sy_confined;
		if (!wlr_region_confine(&server.pointer_confine, sx, sy, sx + dx, sy + dy, &sx_confined,
			&sy_confined))
			return;

		dx = sx_confined - sx;
		dy = sy_confined - sy;
	}

	wlr_cursor_move(server.cursor, device, dx, dy);
	process_cursor_motion(time);
}

static void process_cursor_motion(const uint32_t time) {
	switch (server.cursor_mode) {
	case CURSOR_MOVE:
		process_cursor_move();
		return;
	case CURSOR_RESIZE:
		process_cursor_resize();
		return;
	case CURSOR_TILING_DRAG:
		if (overview_is_drag_active())
			break;
		tiling_drag_motion();
		return;
	default:
		break;
	}

	// overview takes per output pointer motion, unless a top/overlay layer above it is hovered
	output_t *overview_out = output_at(server.cursor->x, server.cursor->y);
	if (overview_out != NULL && overview_is_active_on(overview_out) &&
			!cursor_over_layer_above_overview(server.cursor->x, server.cursor->y)) {
		wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
		idle_power_notify_activity();
		if (server.seat->drag && server.seat->drag->icon && server.seat->drag->icon->data) {
			struct wlr_scene_node *node = server.seat->drag->icon->data;
			wlr_scene_node_set_position(node, server.cursor->x, server.cursor->y);
		}
		overview_pointer_motion(overview_out, server.cursor->x - overview_out->lx,
			server.cursor->y - overview_out->ly);
		wlr_seat_pointer_clear_focus(server.seat);
		output_schedule_frame(overview_out);
		return;
	}

	// hot corner detection
	if (server.focused_output && num_hotcornerbinds > 0) {
		struct wlr_box output_box;
		wlr_output_layout_get_box(server.output_layout, server.focused_output->wlr_output, &output_box);

		int corner_x = 0;
		int corner_y = 0;

		double cx = server.cursor->x;
		double cy = server.cursor->y;

		if (cx <= output_box.x + settings.hotcorner_threshold)
			corner_x = -1;
		else if (cx >= output_box.x + output_box.width - settings.hotcorner_threshold)
			corner_x = 1;

		if (cy <= output_box.y + settings.hotcorner_threshold)
			corner_y = -1;
		else if (cy >= output_box.y + output_box.height - settings.hotcorner_threshold)
			corner_y = 1;

		if (corner_x != hotcorner_current_x || corner_y != hotcorner_current_y) {
			hotcorner_current_x = corner_x;
			hotcorner_current_y = corner_y;

			if (corner_x != 0 && corner_y != 0) {
				const uint32_t now = get_time_ms();
				if (now - hotcorner_last_trigger > (uint32_t)settings.hotcorner_cooldown_ms) {
					const hotcornerbind_t *hc = hotcorner_bind_match(corner_x, corner_y);
					if (hc) {
						hotcorner_last_trigger = now;
						wlr_log(WLR_DEBUG, "Hot corner triggered: (%d,%d)", corner_x, corner_y);
						execute_hotcornerbind(hc);
					}
				}
			}
		}
	}

	if (server.seat->drag && server.seat->drag->icon && server.seat->drag->icon->data) {
		struct wlr_scene_node *node = server.seat->drag->icon->data;
		wlr_scene_node_set_position(node, server.cursor->x, server.cursor->y);
	}

	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
	idle_power_notify_activity();

	struct wlr_seat *seat = server.seat;
	output_t *m = output_at(server.cursor->x, server.cursor->y);

	// decoration parts take pointer input before client surface does
	decoration_hit_t dhit;
	if (!seat->drag && decoration_hit_at(server.cursor->x, server.cursor->y, &dhit)) {
		wlr_cursor_set_xcursor(server.cursor, server.cursor_mgr, decoration_pointer_cursor(&dhit));
		wlr_seat_pointer_clear_focus(seat);
		if (m && m != server.focused_output)
			output_set_focused(m);
		if (m)
			output_schedule_frame(m);
		return;
	}

	double sx, sy;
	struct wlr_surface *surface = NULL;
	const void *type = desktop_type_at(server.cursor->x, server.cursor->y, &surface, &sx, &sy);
	if (type == NULL && !seat->drag)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_mgr, "default");

	if (m && m != server.focused_output)
		output_set_focused(m);

	if (surface) {
		wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(seat, time, sx, sy);

		// focus follows mouse
		if (settings.focus_follows_mouse != FOLLOWS_NO && type != NULL) {
			node_t *node = NULL;

			const struct wlr_xdg_surface *xdg_surface = wlr_xdg_surface_try_from_wlr_surface(surface);
			const bool is_popup = xdg_surface != NULL && xdg_surface->role == WLR_XDG_SURFACE_ROLE_POPUP;
			view_t *hover = type ? view_from_wlr_surface(surface) : NULL;
			if (!is_popup && hover && hover->node)
				node = hover->node;

			// skip only when this node already has node, output and keyboard focus
			if (node && node->output && node->desktop && node->desktop == node->output->desk &&
					seat->keyboard_state.focused_surface != view_wlr_surface(hover)) {
				const double max_scroll = (double)settings.focus_follows_mouse_max_scroll / 100.0;
				if (layout_focus_scroll_distance(node->desktop, node) <= max_scroll)
					focus_node(node->output, node->desktop, node);
			}
		} else if (settings.focus_follows_mouse == FOLLOWS_ALWAYS) {
			wlr_seat_keyboard_notify_clear_focus(seat);
		}
	} else {
		wlr_seat_pointer_clear_focus(seat);
		if (settings.focus_follows_mouse == FOLLOWS_ALWAYS)
			wlr_seat_keyboard_notify_clear_focus(seat);
	}

	if (m)
		output_schedule_frame(m);
}

void cursor_view_unmapped(view_t *view) {
	if (view == NULL)
		return;

	if (decoration_grab_active && decoration_grab.view == view)
		decoration_grab_active = false;

	overview_pointer_cancel();

	node_t *node = view->node;

	if (server.grabbed_view == view) {
		view_drag_resize_cancel(view);
		server.grabbed_view = NULL;
		if (server.cursor_mode == CURSOR_MOVE || server.cursor_mode == CURSOR_RESIZE)
			server.cursor_mode = CURSOR_PASSTHROUGH;
	}

	if (node == NULL)
		return;

	const node_t *parent = node->parent;
	if (server.tiled_resize.node == node || server.tiled_resize.x.parent == node ||
			server.tiled_resize.y.parent == node || (parent != NULL &&
			(server.tiled_resize.x.parent == parent || server.tiled_resize.y.parent == parent))) {
		tiled_resize_clear();
		if (server.cursor_mode == CURSOR_RESIZE)
			server.cursor_mode = CURSOR_PASSTHROUGH;
	}

	if (server.tiling_drag.node == node || server.tiling_drag.target_node == node)
		tiling_drag_abort();
}

void view_begin_interactive(view_t *view, enum cursor_mode mode, uint32_t edges) {
	if (view == NULL)
		return;

	// overview blocks window move and resize
	if (view->node != NULL && overview_is_active_on(view->node->output)) {
		wlr_log(WLR_DEBUG, "drag: view_begin_interactive blocked by overview mode=%d", mode);
		return;
	}

	wlr_log(WLR_DEBUG, "drag: view_begin_interactive mode=%d edges=%u cursor=(%.1f,%.1f)", mode, edges,
		server.cursor->x, server.cursor->y);
	server.grabbed_view = view;
	server.cursor_mode = mode;
	view_drag_resize_cancel(view);

	tiled_resize_clear();

	if (mode == CURSOR_MOVE) {
		if (view->node && view->node->client) {
			server.grab_x = server.cursor->x - view->node->client->floating_rectangle.x;
			server.grab_y = server.cursor->y - view->node->client->floating_rectangle.y;
		}
	} else if (mode == CURSOR_RESIZE) {
		if (view->node && view->node->client && IS_TILED(view->node->client)) {
			server.tiled_resize.node = view->node;
			server.tiled_resize.x = tiled_begin_axis(find_split_ancestor(view->node, TYPE_VERTICAL),
				view->node);
			server.tiled_resize.y = tiled_begin_axis(find_split_ancestor(view->node, TYPE_HORIZONTAL),
				view->node);

			desktop_t *d = view->node->desktop;
			if (d != NULL)
				layout_pointer_resize_begin(view->node->output, d, view->node, edges);

			server.grab_x = server.cursor->x;
			server.grab_y = server.cursor->y;
			server.resize_edges = edges;
		} else if (view->node && view->node->client) {
			// floating resize
			const struct wlr_box *rect = &view->node->client->floating_rectangle;
			double border_x = server.cursor->x;
			double border_y = server.cursor->y;
			if (edges & WLR_EDGE_LEFT)
				border_x = rect->x;
			else if (edges & WLR_EDGE_RIGHT)
				border_x = rect->x + rect->width;
			if (edges & WLR_EDGE_TOP)
				border_y = rect->y;
			else if (edges & WLR_EDGE_BOTTOM)
				border_y = rect->y + rect->height;

			server.grab_x = server.cursor->x - border_x;
			server.grab_y = server.cursor->y - border_y;

			server.grab_geobox = *rect;
			server.resize_edges = edges;
		}
	}
}

void cursor_motion(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_motion_event *event = data;
	pointer_motion(event->time_msec, &event->pointer->base, event->delta_x, event->delta_y,
		event->unaccel_dx, event->unaccel_dy);
}

void cursor_motion_absolute(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_motion_absolute_event *event = data;

	double lx, ly;
	wlr_cursor_absolute_to_layout_coords(server.cursor, &event->pointer->base, event->x, event->y, &lx,
		&ly);
	const double dx = lx - server.cursor->x;
	const double dy = ly - server.cursor->y;
	pointer_motion(event->time_msec, &event->pointer->base, dx, dy, dx, dy);
}

static uint32_t edges_from_cursor(const struct wlr_box *rect, uint32_t allowed_edges) {
	const double cx = server.cursor->x, cy = server.cursor->y;
	const double wx = rect->x, wy = rect->y, ww = rect->width, wh = rect->height;

	const double third_w = ww / 3.0;
	const double third_h = wh / 3.0;

	uint32_t edges = 0;
	if (cx < wx + third_w)
		edges |= WLR_EDGE_LEFT;
	if (cx > wx + ww - third_w)
		edges |= WLR_EDGE_RIGHT;
	if (cy < wy + third_h)
		edges |= WLR_EDGE_TOP;
	if (cy > wy + wh - third_h)
		edges |= WLR_EDGE_BOTTOM;

	if (edges != 0) {
		edges &= allowed_edges;
		if (edges != 0)
			return edges;
		return 0;
	}

	double min_dist = INFINITY;
	uint32_t nearest = 0;
	const struct {
		uint32_t edge;
		double dist;
	} candidates[] = {
		{WLR_EDGE_LEFT, cx - wx},
		{WLR_EDGE_RIGHT, (wx + ww) - cx},
		{WLR_EDGE_TOP, cy - wy},
		{WLR_EDGE_BOTTOM, (wy + wh) - cy},
	};

	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		if ((candidates[i].edge & allowed_edges) && candidates[i].dist < min_dist) {
			min_dist = candidates[i].dist;
			nearest = candidates[i].edge;
		}
	}

	return nearest;
}

static view_t *view_under_cursor(void) {
	double sx, sy;
	struct wlr_surface *surface = NULL;
	if (desktop_type_at(server.cursor->x, server.cursor->y, &surface, &sx, &sy) == NULL)
		return NULL;

	view_t *view = view_from_wlr_surface(surface);
	if (view == NULL || view->node == NULL || view->node->client == NULL)
		return NULL;

	return view;
}

bool cursor_interactive_move(void) {
	view_t *view = view_under_cursor();
	if (view == NULL) {
		wlr_log(WLR_DEBUG, "drag: interactive move rejected no view cursor=(%.1f,%.1f)", server.cursor->x,
			server.cursor->y);
		return false;
	}

	if (view->node->client->state == STATE_FLOATING)
		view_begin_interactive(view, CURSOR_MOVE, 0);
	else if (IS_TILED(view->node->client))
		tiling_drag_begin(view->node);
	else
		return false;

	return true;
}

bool cursor_interactive_resize(void) {
	view_t *view = view_under_cursor();
	if (view == NULL)
		return false;

	const client_t *c = view->node->client;
	const desktop_t *d = view->node->desktop;
	uint32_t edges = 0;

	if (c->state == STATE_FLOATING) {
		// floating resize
		const struct wlr_box rect = c->floating_rectangle;
		edges = edges_from_cursor(&rect, WLR_EDGE_LEFT | WLR_EDGE_RIGHT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM);
	} else if (IS_TILED(c)) {
		const struct wlr_box rect = c->tiled_rectangle;
		uint32_t allowed = 0;
		if (!layout_resize_edges(d, view->node, &allowed))
			allowed = get_tiled_resizable_edges(view->node);

		edges = edges_from_cursor(&rect, allowed);
	}

	if (edges == 0)
		return false;

	view_begin_interactive(view, CURSOR_RESIZE, edges);
	return true;
}

bool cursor_tiling_drag(void) {
	view_t *view = view_under_cursor();
	if (view == NULL || !IS_TILED(view->node->client)) {
		wlr_log(WLR_DEBUG, "drag: tiling trigger rejected view=%p tiled=%d cursor=(%.1f,%.1f)",
			(void *)view, view != NULL && IS_TILED(view->node->client), server.cursor->x, server.cursor->y);
		return false;
	}

	tiling_drag_begin(view->node);
	return true;
}

static uint32_t cursor_modifiers(void) {
	struct wlr_keyboard *kbd = wlr_seat_get_keyboard(server.seat);
	return kbd ? wlr_keyboard_get_modifiers(kbd) : 0;
}

static void cursor_button_mask(const uint32_t button, const bool pressed) {
	const int index = (int)button - MOUSE_BUTTON_KEYCODE_OFFSET;
	if (index < 0 || index >= 32)
		return;

	const uint32_t mask = 1u << index;
	if (pressed)
		server.cursor_buttons |= mask;
	else
		server.cursor_buttons &= ~mask;
}

void cursor_button(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_button_event *event = data;

	const uint32_t modifiers = cursor_modifiers();

	// super+click or super+drag is not a tap of super
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED)
		bind_press_interrupt(mouse_button_to_keycode((int)event->button - MOUSE_BUTTON_KEYCODE_OFFSET));

	if (global_shortcuts_handle_button(server.seat, modifiers, event->button, event->state,
			event->time_msec)) {
		wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
		idle_power_notify_activity();
		if (event->state == WL_POINTER_BUTTON_STATE_RELEASED)
			reset_cursor_mode();
		return;
	}

	// overview takes per output pointer buttons, unless a top/overlay layer above it is hovered
	output_t *overview_out = output_at(server.cursor->x, server.cursor->y);
	if (overview_out != NULL && overview_is_active_on(overview_out) &&
			!cursor_over_layer_above_overview(server.cursor->x, server.cursor->y)) {
		wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
		idle_power_notify_activity();
		if (event->button == BTN_LEFT)
			overview_pointer_button(overview_out, event->state == WL_POINTER_BUTTON_STATE_PRESSED,
				server.cursor->x - overview_out->lx, server.cursor->y - overview_out->ly);
		return;
	}

	bind_event_result_t bind_result = {0};
	bool claimed = false;
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		if (decoration_grab_active && decoration_grab_button == event->button) {
			const decoration_hit_t grab = decoration_grab;
			decoration_grab_active = false;
			decoration_pointer_button(grab.view, &grab, event->button, false);
			if (server.cursor_mode == CURSOR_TILING_DRAG)
				tiling_drag_finish();
			else
				reset_cursor_mode();
			cursor_button_mask(event->button, false);
			return;
		}

		const int button_index = (int)event->button - MOUSE_BUTTON_KEYCODE_OFFSET;
		if (button_index >= 0 && button_index < 5) {
			bind_result = handle_keybind_raw(modifiers, mouse_button_to_keycode(button_index), false,
				XKB_KEY_NoSymbol);
			claimed = bind_result.consumed;
		}

		if (server.cursor_mode == CURSOR_TILING_DRAG) {
			tiling_drag_finish();
			cursor_button_mask(event->button, false);
			return;
		}
		reset_cursor_mode();
		cursor_button_mask(event->button, false);

		if (claimed)
			return;
	} else {
		// tab bar click
		if (event->button == BTN_LEFT) {
			output_t *m;
			wl_list_for_each(m, &mon_list, link) {
				desktop_t *d = m->desk;
				if (d == NULL)
					continue;

				node_t *tab_leaf = tabs_hit_test_desktop(d, server.cursor->x, server.cursor->y);
				if (tab_leaf != NULL) {
					server.focus_from_click = true;
					focus_node(m, d, tab_leaf);
					arrange(m, d, true);
					cursor_button_mask(event->button, true);
					return;
				}
			}
		}

		// middle-click on tab bar closes the tab
		if (event->button == BTN_MIDDLE) {
			output_t *m;
			wl_list_for_each(m, &mon_list, link) {
				desktop_t *d = m->desk;
				if (d == NULL)
					continue;

				node_t *tab_leaf = tabs_hit_test_desktop(d, server.cursor->x, server.cursor->y);
				if (tab_leaf != NULL) {
					kill_node(d, tab_leaf);
					cursor_button_mask(event->button, true);
					return;
				}
			}
		}

		// decoration click (buttons, title drag, resize)
		decoration_hit_t dhit;
		if (decoration_hit_at(server.cursor->x, server.cursor->y, &dhit)) {
			view_t *view = dhit.view;
			if (view->node != NULL && view->node->client != NULL) {
				if (view->node->desktop != NULL) {
					server.focus_from_click = true;
					focus_node(view->node->output, view->node->desktop, view->node);
				}
				decoration_grab = dhit;
				decoration_grab_button = event->button;
				decoration_grab_active = true;
				decoration_pointer_button(view, &dhit, event->button, true);
			}
			cursor_button_mask(event->button, true);
			wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
			idle_power_notify_activity();
			return;
		}

		double sx, sy;
		struct wlr_surface *surface = NULL;
		void *type = desktop_type_at(server.cursor->x, server.cursor->y, &surface, &sx, &sy);
		const view_t *hover = type ? view_from_wlr_surface(surface) : NULL;

		if (surface == NULL) {
			output_t *m = output_at(server.cursor->x, server.cursor->y);
			if (m) {
				output_set_focused(m);
				if (!m->desk && !wl_list_empty(&m->desk_list))
					m->desk = wl_container_of(m->desk_list.next, m->desk, link);
				if (m->desk && !node_focusable(m->desk->focus))
					m->desk->focus = NULL;
				if (server.seat)
					wlr_seat_keyboard_notify_clear_focus(server.seat);
				layer_focus_clear();
			}
			return;
		}

		const struct wlr_xdg_surface *xdg_surface = wlr_xdg_surface_try_from_wlr_surface(surface);
		const bool popup = xdg_surface != NULL && xdg_surface->role == WLR_XDG_SURFACE_ROLE_POPUP;
		if (!popup && type != NULL) {
			if (wlr_layer_surface_v1_try_from_wlr_surface(surface)) {
				layer_surface_t *layer = type;
				if (layer) {
					if (layer->output && layer->output->enabled)
						output_set_focused(layer->output);
					focus_layer_surface(layer);
				}
			} else if (hover && hover->node) {
				output_t *m = hover->node->output;
				desktop_t *d = hover->node->desktop;
				if (hover->type == VIEW_XWAYLAND) {
					if (d && d != (m ? m->desk : NULL))
						d->focus = hover->node;
					server.focus_from_click = true;
				} else if (!d) {
					d = m ? m->desk : NULL;
				}
				focus_node(m, d, hover->node);
			}
		}

		// add to cursor buttons
		const int button_index = (int)event->button - MOUSE_BUTTON_KEYCODE_OFFSET;
		cursor_button_mask(event->button, true);

		if (button_index >= 0 && button_index < 5) {
			bind_result = handle_keybind_raw(modifiers, mouse_button_to_keycode(button_index), true,
				XKB_KEY_NoSymbol);
			claimed = bind_result.consumed;

			if (claimed)
				return;
		}
	}

	wlr_seat_pointer_notify_button(server.seat, event->time_msec, event->button, event->state);
	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
	idle_power_notify_activity();
}

// the wheel bind keycode for a scroll event, 0 when the event carries no motion
static uint32_t axis_bind_keycode(const struct wlr_pointer_axis_event *event) {
	const double delta = event->delta_discrete != 0 ? (double)event->delta_discrete : event->delta;
	if (delta == 0)
		return 0;

	if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL)
		return delta > 0 ? MOUSE_AXIS_KEYCODE_DOWN : MOUSE_AXIS_KEYCODE_UP;

	return delta > 0 ? MOUSE_AXIS_KEYCODE_RIGHT : MOUSE_AXIS_KEYCODE_LEFT;
}

void cursor_axis(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_axis_event *event = data;

	if (event->source == WL_POINTER_AXIS_SOURCE_WHEEL) {
		const uint32_t keycode = axis_bind_keycode(event);
		if (keycode != 0 && handle_keybind_raw(cursor_modifiers(), keycode, true,
				XKB_KEY_NoSymbol).consumed) {
			wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
			idle_power_notify_activity();
			return;
		}
	}

	// overview scrolls desktops, unless a top/overlay layer above it is hovered
	output_t *overview_out = output_at(server.cursor->x, server.cursor->y);
	if (overview_out != NULL && overview_is_active_on(overview_out) &&
			!cursor_over_layer_above_overview(server.cursor->x, server.cursor->y)) {
		overview_pointer_axis(overview_out, event->orientation, event->source, event->delta);
		wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
		idle_power_notify_activity();
		return;
	}

	// cycle through tabs when cursor is over a tab bar
	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		desktop_t *d = m->desk;
		if (d == NULL)
			continue;

		const node_t *tab_leaf = tabs_hit_test_desktop(d, server.cursor->x, server.cursor->y);
		if (tab_leaf != NULL) {
			node_t *tab_node = tabbed_ancestor(tab_leaf);
			if (tab_node != NULL) {
				node_t *next;
				const double delta = event->delta_discrete != 0 ? (double)event->delta_discrete : event->delta;
				if (delta < 0)
					next = tab_prev_leaf(tab_node, d->focus);
				else
					next = tab_next_leaf(tab_node, d->focus);

				if (next != NULL && next != d->focus) {
					focus_node(m, d, next);
					arrange(m, d, true);
				}
			}
			return;
		}
	}

	m = server.focused_output;
	desktop_t *d = m ? m->desk : NULL;
	const bool is_touchpad = (event->source == WL_POINTER_AXIS_SOURCE_FINGER);
	const uint32_t pan_fingers = layout_pan_fingers(d);

	// cancel any ongoing touchpad scroll gesture if the layout no longer pans
	if (server.touchpad_scroll.ongoing && pan_fingers == 0)
		server.touchpad_scroll.ongoing = false;

	// a two finger touchpad pan arrives as horizontal axis events
	if (d != NULL && pan_fingers == 2 && is_touchpad &&
			event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
		if (!server.touchpad_scroll.ongoing) {
			server.touchpad_scroll.ongoing = true;
			server.touchpad_scroll.is_touchpad = is_touchpad;
		}
		if (layout_pan_update(m, d, event->delta))
			arrange(m, d, true);
		return;
	}

	// cancel any ongoing touchpad scroll gesture if this event is not a
	// horizontal touchpad scroll
	if (server.touchpad_scroll.ongoing) {
		server.touchpad_scroll.ongoing = false;
		if (layout_pan_end(m, d))
			arrange(m, d, true);
	}

	const pointer_t *pointer = event->pointer ? event->pointer->base.data : NULL;
	const double factor = pointer ? pointer->scroll_factor : 1.0;
	wlr_seat_pointer_notify_axis(server.seat, event->time_msec, event->orientation,
		event->delta * factor, (int32_t)round(event->delta_discrete * factor), event->source,
		event->relative_direction);
	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);
	idle_power_notify_activity();
}

void cursor_frame(struct wl_listener *listener, void *data) {
	(void)listener;
	(void)data;
	wlr_seat_pointer_notify_frame(server.seat);
}

static bool gesture_binding_check(const enum gesture_type type, const uint8_t fingers) {
	for (size_t i = 0; i < num_gesturebinds; i++)
		if (gesturebind_matches(&gesture_bindings[i], type, fingers))
			return true;

	return false;
}

static gesturebind_t *gesture_bind_match(const enum gesture_type type, const uint8_t fingers,
		const uint32_t directions) {
	gesturebind_t *best_match = NULL;
	int8_t best_score = -1;

	for (size_t i = 0; i < num_gesturebinds; i++) {
		gesturebind_t *gb = &gesture_bindings[i];
		if (!gesturebind_matches(gb, type, fingers))
			continue;

		if (gb->directions != GESTURE_DIRECTION_NONE)
			if ((directions & gb->directions) == 0)
				continue;

		gesture_t gest = {
			.type = type,
			.fingers = fingers,
			.directions = directions
		};
		gesture_t target = {
			.type = gb->type,
			.fingers = gb->fingers,
			.directions = gb->directions
		};
		const int8_t score = gesture_compare(&gest, &target);

		if (score > best_score) {
			best_score = score;
			best_match = gb;
		}
	}

	return best_match;
}

void handle_pointer_hold_begin(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_hold_begin_event *event = data;

	if (gesture_binding_check(GESTURE_TYPE_HOLD, event->fingers)) {
		gesture_tracker_begin(&server.gesture_tracker, GESTURE_TYPE_HOLD, event->fingers);
	} else {
		wlr_pointer_gestures_v1_send_hold_begin(server.pointer_gestures, server.seat, event->time_msec,
			event->fingers);
	}
}

void handle_pointer_hold_end(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_hold_end_event *event = data;

	if (!gesture_tracker_check(&server.gesture_tracker, GESTURE_TYPE_HOLD)) {
		wlr_pointer_gestures_v1_send_hold_end(server.pointer_gestures, server.seat, event->time_msec,
			event->cancelled);
		return;
	}

	if (event->cancelled) {
		gesture_tracker_cancel(&server.gesture_tracker);
		return;
	}

	const gesturebind_t *binding = gesture_bind_match(GESTURE_TYPE_HOLD, server.gesture_tracker.fingers,
		0);
	if (binding)
		execute_gesturebind(binding);

	gesture_tracker_end(&server.gesture_tracker);
}

void handle_pointer_pinch_begin(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_pinch_begin_event *event = data;

	if (gesture_binding_check(GESTURE_TYPE_PINCH, event->fingers)) {
		gesture_tracker_begin(&server.gesture_tracker, GESTURE_TYPE_PINCH, event->fingers);
	} else {
		wlr_pointer_gestures_v1_send_pinch_begin(server.pointer_gestures, server.seat, event->time_msec,
			event->fingers);
	}
}

void handle_pointer_pinch_update(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_pinch_update_event *event = data;

	if (gesture_tracker_check(&server.gesture_tracker, GESTURE_TYPE_PINCH)) {
		gesture_tracker_update(&server.gesture_tracker, event->dx, event->dy, event->scale,
			event->rotation);
	} else {
		wlr_pointer_gestures_v1_send_pinch_update(server.pointer_gestures, server.seat, event->time_msec,
			event->dx, event->dy, event->scale, event->rotation);
	}
}

void handle_pointer_pinch_end(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_pinch_end_event *event = data;

	if (!gesture_tracker_check(&server.gesture_tracker, GESTURE_TYPE_PINCH)) {
		wlr_pointer_gestures_v1_send_pinch_end(server.pointer_gestures, server.seat, event->time_msec,
			event->cancelled);
		return;
	}

	if (event->cancelled) {
		gesture_tracker_cancel(&server.gesture_tracker);
		return;
	}

	uint32_t directions = GESTURE_DIRECTION_NONE;
	if (server.gesture_tracker.scale < 1.0)
		directions |= GESTURE_DIRECTION_INWARD;
	else if (server.gesture_tracker.scale > 1.0)
		directions |= GESTURE_DIRECTION_OUTWARD;

	gesturebind_t *binding = gesture_bind_match(GESTURE_TYPE_PINCH, server.gesture_tracker.fingers,
		directions);
	if (binding)
		execute_gesturebind(binding);

	gesture_tracker_end(&server.gesture_tracker);
}

static bool cursor_touchpad_natural_scroll_enabled(void) {
	pointer_t *pointer;
	wl_list_for_each(pointer, &server.pointers, link) {
		struct wlr_input_device *device = &pointer->wlr_pointer->base;
		if (!device_is_touchpad(device))
			continue;
		struct libinput_device *libinput_dev = wlr_libinput_get_device_handle(device);
		return libinput_device_config_scroll_get_natural_scroll_enabled(libinput_dev);
	}
	return false;
}

void handle_pointer_swipe_begin(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_swipe_begin_event *event = data;

	const output_t *m = server.focused_output;
	const desktop_t *d = m ? m->desk : NULL;

	if (gesture_binding_check(GESTURE_TYPE_SWIPE,
			event->fingers) || event->fingers == layout_pan_fingers(d)) {
		gesture_tracker_begin(&server.gesture_tracker, GESTURE_TYPE_SWIPE, event->fingers);
	} else {
		wlr_pointer_gestures_v1_send_swipe_begin(server.pointer_gestures, server.seat, event->time_msec,
			event->fingers);
	}
}

void handle_pointer_swipe_update(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_swipe_update_event *event = data;

	if (gesture_tracker_check(&server.gesture_tracker, GESTURE_TYPE_SWIPE)) {
		gesture_tracker_update(&server.gesture_tracker, event->dx, event->dy, NAN, NAN);
		output_t *m = server.focused_output;
		desktop_t *d = m ? m->desk : NULL;
		if (d != NULL && server.gesture_tracker.fingers == layout_pan_fingers(d)) {
			double pan = event->dx * 5.0;
			if (cursor_touchpad_natural_scroll_enabled())
				pan = -pan;
			if (layout_pan_update(m, d, pan))
				arrange(m, d, true);
		}
	} else {
		wlr_pointer_gestures_v1_send_swipe_update(server.pointer_gestures, server.seat, event->time_msec,
			event->dx, event->dy);
	}
}

void handle_pointer_swipe_end(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_pointer_swipe_end_event *event = data;

	if (!gesture_tracker_check(&server.gesture_tracker, GESTURE_TYPE_SWIPE)) {
		wlr_pointer_gestures_v1_send_swipe_end(server.pointer_gestures, server.seat, event->time_msec,
			event->cancelled);
		return;
	}

	if (event->cancelled) {
		gesture_tracker_cancel(&server.gesture_tracker);
		return;
	}

	output_t *m = server.focused_output;
	desktop_t *d = m ? m->desk : NULL;
	const bool panned = d != NULL && server.gesture_tracker.fingers == layout_pan_fingers(d);

	if (panned && layout_pan_end(m, d))
		arrange(m, d, true);

	uint32_t directions = GESTURE_DIRECTION_NONE;
	const double threshold = settings.gesture_swipe_threshold;

	if (server.gesture_tracker.dx < -threshold)
		directions |= GESTURE_DIRECTION_LEFT;
	else if (server.gesture_tracker.dx > threshold)
		directions |= GESTURE_DIRECTION_RIGHT;

	if (server.gesture_tracker.dy < -threshold)
		directions |= GESTURE_DIRECTION_UP;
	else if (server.gesture_tracker.dy > threshold)
		directions |= GESTURE_DIRECTION_DOWN;

	const gesturebind_t *binding = panned ? NULL : gesture_bind_match(GESTURE_TYPE_SWIPE,
		server.gesture_tracker.fingers, directions);
	if (binding)
		execute_gesturebind(binding);
	gesture_tracker_end(&server.gesture_tracker);
}

void cursor_rebase(void) {
	double sx, sy;
	struct wlr_surface *surface = NULL;
	desktop_type_at(server.cursor->x, server.cursor->y, &surface, &sx, &sy);

	if (surface)
		wlr_seat_pointer_notify_enter(server.seat, surface, sx, sy);
	else
		wlr_seat_pointer_clear_focus(server.seat);
}

static void handle_tablet_tool_axis(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_tablet_tool_axis_event *event = data;
	tablet_t *tablet = event->tablet->data;
	if (!tablet)
		return;

	if (event->updated_axes & WLR_TABLET_TOOL_AXIS_X || event->updated_axes & WLR_TABLET_TOOL_AXIS_Y) {
		wlr_cursor_warp(server.cursor, NULL, event->x, event->y);
	}

	// send other axis events via tablet
	const tablet_tool_t *tool = event->tool->data;
	if (tool && tool->tablet_v2_tool) {
		if (event->updated_axes & WLR_TABLET_TOOL_AXIS_PRESSURE)
			wlr_tablet_v2_tablet_tool_notify_pressure(tool->tablet_v2_tool, event->pressure);

		if (event->updated_axes & WLR_TABLET_TOOL_AXIS_DISTANCE)
			wlr_tablet_v2_tablet_tool_notify_distance(tool->tablet_v2_tool, event->distance);

		if (event->updated_axes & WLR_TABLET_TOOL_AXIS_TILT_X ||
			event->updated_axes & WLR_TABLET_TOOL_AXIS_TILT_Y)
			wlr_tablet_v2_tablet_tool_notify_tilt(tool->tablet_v2_tool, event->tilt_x, event->tilt_y);

		if (event->updated_axes & WLR_TABLET_TOOL_AXIS_ROTATION)
			wlr_tablet_v2_tablet_tool_notify_rotation(tool->tablet_v2_tool, event->rotation);

		if (event->updated_axes & WLR_TABLET_TOOL_AXIS_SLIDER)
			wlr_tablet_v2_tablet_tool_notify_slider(tool->tablet_v2_tool, event->slider);

		if (event->updated_axes & WLR_TABLET_TOOL_AXIS_WHEEL)
			wlr_tablet_v2_tablet_tool_notify_wheel(tool->tablet_v2_tool, event->wheel_delta, 0);
	}
}

static void handle_tablet_tool_proximity(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_tablet_tool_proximity_event *event = data;
	tablet_t *tablet = event->tablet->data;
	if (!tablet)
		return;

	if (event->state == WLR_TABLET_TOOL_PROXIMITY_IN) {
		tablet_tool_t *tool = event->tool->data;
		if (!tool) {
			tool = tablet_tool_configure(tablet, event->tool);
			if (!tool)
				return;
		}
		handle_tablet_tool_position(event->tool, tablet, false, event->x, event->y, event->time_msec);
	} else {
		const tablet_tool_t *tool = event->tool->data;
		if (tool && tool->tablet_v2_tool)
			wlr_tablet_v2_tablet_tool_notify_proximity_out(tool->tablet_v2_tool);
	}
}

static void handle_tablet_tool_tip(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_tablet_tool_tip_event *event = data;
	tablet_t *tablet = event->tablet->data;
	if (!tablet)
		return;

	tablet_tool_t *tool = event->tool->data;
	if (!tool)
		return;

	handle_tablet_tool_position(event->tool, tablet, event->state == WLR_TABLET_TOOL_TIP_DOWN, event->x,
		event->y, event->time_msec);
}

static void handle_tablet_tool_button(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_tablet_tool_button_event *event = data;
	tablet_t *tablet = event->tablet->data;
	if (!tablet)
		return;

	tablet_tool_t *tool = event->tool->data;
	if (!tool || !tool->tablet_v2_tool)
		return;

	wlr_tablet_v2_tablet_tool_notify_button(tool->tablet_v2_tool, event->button,
		(enum zwp_tablet_pad_v2_button_state)event->state);
}

bool cursor_set_size(uint32_t size) {
	struct wlr_xcursor_manager *mgr = wlr_xcursor_manager_create(getenv("XCURSOR_THEME"), size);
	if (!mgr || !wlr_xcursor_manager_load(mgr, 1)) {
		wlr_xcursor_manager_destroy(mgr);
		return false;
	}

	struct wlr_xcursor_manager *old_mgr = server.cursor_mgr;
	server.cursor_mgr = mgr;
	server.xwayland.xcursor_manager = mgr;
	wlr_cursor_set_xcursor(server.cursor, mgr, "default");
	wlr_xcursor_manager_destroy(old_mgr);
	return true;
}

void cursor_init(void) {
	ONCE();
	server.cursor = wlr_cursor_create();
	if (!server.cursor) {
		wlr_log(WLR_ERROR, "Failed to create cursor");
		exit(EXIT_FAILURE);
	}
	wlr_cursor_attach_output_layout(server.cursor, server.output_layout);

	server.cursor_mgr = wlr_xcursor_manager_create(getenv("XCURSOR_THEME"), 24);
	if (!server.cursor_mgr) {
		wlr_log(WLR_ERROR, "Failed to create cursor manager");
		exit(EXIT_FAILURE);
	}
	wlr_xcursor_manager_load(server.cursor_mgr, 1);

	server.cursor_mode = CURSOR_PASSTHROUGH;
	server.last_focused_xwayland_view = NULL;

	server.cursor_motion.notify = cursor_motion;
	wl_signal_add(&server.cursor->events.motion, &server.cursor_motion);

	server.cursor_motion_absolute.notify = cursor_motion_absolute;
	wl_signal_add(&server.cursor->events.motion_absolute, &server.cursor_motion_absolute);

	server.cursor_button.notify = cursor_button;
	wl_signal_add(&server.cursor->events.button, &server.cursor_button);

	server.cursor_axis.notify = cursor_axis;
	wl_signal_add(&server.cursor->events.axis, &server.cursor_axis);

	server.cursor_frame.notify = cursor_frame;
	wl_signal_add(&server.cursor->events.frame, &server.cursor_frame);

	server.cursor_tablet_tool_axis.notify = handle_tablet_tool_axis;
	wl_signal_add(&server.cursor->events.tablet_tool_axis, &server.cursor_tablet_tool_axis);

	server.cursor_tablet_tool_proximity.notify = handle_tablet_tool_proximity;
	wl_signal_add(&server.cursor->events.tablet_tool_proximity, &server.cursor_tablet_tool_proximity);

	server.cursor_tablet_tool_tip.notify = handle_tablet_tool_tip;
	wl_signal_add(&server.cursor->events.tablet_tool_tip, &server.cursor_tablet_tool_tip);

	server.cursor_tablet_tool_button.notify = handle_tablet_tool_button;
	wl_signal_add(&server.cursor->events.tablet_tool_button, &server.cursor_tablet_tool_button);

	server.hold_begin.notify = handle_pointer_hold_begin;
	wl_signal_add(&server.cursor->events.hold_begin, &server.hold_begin);

	server.hold_end.notify = handle_pointer_hold_end;
	wl_signal_add(&server.cursor->events.hold_end, &server.hold_end);

	server.pinch_begin.notify = handle_pointer_pinch_begin;
	wl_signal_add(&server.cursor->events.pinch_begin, &server.pinch_begin);

	server.pinch_update.notify = handle_pointer_pinch_update;
	wl_signal_add(&server.cursor->events.pinch_update, &server.pinch_update);

	server.pinch_end.notify = handle_pointer_pinch_end;
	wl_signal_add(&server.cursor->events.pinch_end, &server.pinch_end);

	server.swipe_begin.notify = handle_pointer_swipe_begin;
	wl_signal_add(&server.cursor->events.swipe_begin, &server.swipe_begin);

	server.swipe_update.notify = handle_pointer_swipe_update;
	wl_signal_add(&server.cursor->events.swipe_update, &server.swipe_update);

	server.swipe_end.notify = handle_pointer_swipe_end;
	wl_signal_add(&server.cursor->events.swipe_end, &server.swipe_end);
}

void cursor_fini(void) {
	ONCE();
	wl_list_remove(&server.cursor_motion.link);
	wl_list_remove(&server.cursor_motion_absolute.link);
	wl_list_remove(&server.cursor_button.link);
	wl_list_remove(&server.cursor_axis.link);
	wl_list_remove(&server.cursor_frame.link);

	wl_list_remove(&server.cursor_tablet_tool_axis.link);
	wl_list_remove(&server.cursor_tablet_tool_proximity.link);
	wl_list_remove(&server.cursor_tablet_tool_tip.link);
	wl_list_remove(&server.cursor_tablet_tool_button.link);

	wl_list_remove(&server.swipe_begin.link);
	wl_list_remove(&server.swipe_update.link);
	wl_list_remove(&server.swipe_end.link);

	wl_list_remove(&server.pinch_begin.link);
	wl_list_remove(&server.pinch_update.link);
	wl_list_remove(&server.pinch_end.link);

	wl_list_remove(&server.hold_begin.link);
	wl_list_remove(&server.hold_end.link);

	wlr_cursor_destroy(server.cursor);
	wlr_xcursor_manager_destroy(server.cursor_mgr);
}
