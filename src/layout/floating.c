#include "animation.h"
#include "client.h"
#include "decoration.h"
#include "effects/effects.h"
#include "ipc/ipc.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "protocol/xdg_toplevel.h"
#include "protocol/xwayland.h"
#include "server.h"
#include "settings.h"
#include "transaction.h"
#include "tree.h"
#include "tree_focus.h"
#include "types.h"
#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

void desktop_clear_output(const desktop_t *d, output_t *m) {
	if (d == NULL)
		return;

	node_t **toplevels = NULL;
	const int count = desktop_toplevels(d, &toplevels);
	if (toplevels == NULL)
		return;

	for (int i = 0; i < count; i++) {
		if (toplevels[i] != NULL)
			toplevels[i]->output = m;
	}

	free(toplevels);
}

struct wlr_box node_current_rect(const node_t *n) {
	if (n == NULL || n->client == NULL)
		return (struct wlr_box){0};

	if (n->client->state == STATE_FLOATING)
		return n->client->floating_rectangle;
	if (n->client->state == STATE_FULLSCREEN && n->output != NULL)
		return n->output->rectangle;
	return n->client->tiled_rectangle;
}

// size the client asked for, falling back to a fraction of the desktop
static struct wlr_box client_requested_size(const client_t *c, const struct wlr_box area) {
	struct wlr_box size = {0};

	xdg_toplevel_t *xdg = view_to_xdg(c->view);
	if (xdg != NULL && xdg->xdg_toplevel != NULL)
		size = xdg->xdg_toplevel->base->geometry;
	else if (c->view != NULL)
		size = c->view->geometry;

	if (size.width > MIN_RENDER_WIDTH && size.height > MIN_RENDER_HEIGHT)
		return size;

	// the client has nothing usable to offer, fall back to the configured size
	struct wlr_box fallback = {
		.width = area.width * settings.floating_default_width / 100,
		.height = area.height * settings.floating_default_height / 100,
	};

	if (fallback.width < MIN_RENDER_WIDTH)
		fallback.width = MIN_RENDER_WIDTH;
	if (fallback.height < MIN_RENDER_HEIGHT)
		fallback.height = MIN_RENDER_HEIGHT;
	if (fallback.width > area.width)
		fallback.width = area.width;
	if (fallback.height > area.height)
		fallback.height = area.height;

	if (size.width <= MIN_RENDER_WIDTH)
		size.width = fallback.width;
	if (size.height <= MIN_RENDER_HEIGHT)
		size.height = fallback.height;

	return size;
}

// floating rectangles are frames, so a size that belongs to the client's surface
// has to be enlarged by the decoration it is wrapped in
struct wlr_box float_frame_add_decoration(const client_t *c, struct wlr_box size) {
	if (c->view != NULL) {
		const decoration_insets_t insets = decoration_insets_for(c->view);
		size.width += insets.left + insets.right;
		size.height += insets.top + insets.bottom;
	}

	return size;
}

static struct wlr_box client_requested_frame(const client_t *c, const struct wlr_box area) {
	return float_frame_add_decoration(c, client_requested_size(c, area));
}

static struct wlr_box apply_aspect_ratio(const node_t *n, struct wlr_box frame) {
	if (n == NULL || n->client == NULL || !n->client->flags.keep_aspect_ratio)
		return frame;

	const struct wlr_box border = float_frame_add_decoration(n->client, (struct wlr_box){0});
	const int content_w = frame.width - border.width;
	const int content_h = frame.height - border.height;
	if (content_w < 1 || content_h < 1)
		return frame;

	const struct wlr_box want = client_requested_size(n->client, frame);
	if (want.width < 1 || want.height < 1)
		return frame;

	const double ratio = (double)want.width / (double)want.height;
	int w = content_w;
	int h = (int)((double)content_w / ratio + 0.5);
	if (h > content_h) {
		h = content_h;
		w = (int)((double)content_h * ratio + 0.5);
	}
	if (w < 1 || h < 1)
		return frame;

	frame.width = w + border.width;
	frame.height = h + border.height;
	return frame;
}

struct wlr_box float_frame_apply_limits(const node_t *n, struct wlr_box frame) {
	if (n == NULL || n->client == NULL)
		return frame;

	// the limits belong to the client surface, so take the frame apart first
	const struct wlr_box border = float_frame_add_decoration(n->client, (struct wlr_box){0});
	const struct wlr_box content = node_apply_size_limits(n, (struct wlr_box){
		.x = frame.x,
		.y = frame.y,
		.width = frame.width - border.width,
		.height = frame.height - border.height,
	}, (struct wlr_box){0});

	frame.width = content.width + border.width;
	frame.height = content.height + border.height;
	return apply_aspect_ratio(n, frame);
}

static struct wlr_box cascade_rect(const struct wlr_box area, struct wlr_box size, int index) {
	if (size.width > area.width)
		size.width = area.width;
	if (size.height > area.height)
		size.height = area.height;
	if (size.width < MIN_RENDER_WIDTH)
		size.width = MIN_RENDER_WIDTH;
	if (size.height < MIN_RENDER_HEIGHT)
		size.height = MIN_RENDER_HEIGHT;
	if (index < 0)
		index = 0;

	const int max_steps_x = size.width >= area.width ? 0 : (area.width - size.width) /
		FLOATING_CASCADE_STEP;
	const int max_steps_y = size.height >= area.height ? 0 : (area.height - size.height) /
		FLOATING_CASCADE_STEP;

	return (struct wlr_box){
		.x = area.x + (area.width - size.width) / 2 + (index % (max_steps_x + 1)) * FLOATING_CASCADE_STEP,
		.y = area.y + (area.height - size.height) / 2 + (index % (max_steps_y + 1)) *
			FLOATING_CASCADE_STEP,
		.width = size.width,
		.height = size.height,
	};
}

static struct wlr_box float_area(output_t *m, desktop_t *d) {
	if (m == NULL)
		m = d ? d->output : output_focused();
	if (m == NULL)
		return (struct wlr_box){0};

	return desktop_usable_area(m, d);
}

// moves a toplevel to a floating geometry
static void apply_float_rect(node_t *n, struct wlr_box r) {
	client_t *c = n->client;

	// keep the position, but hold the size to the rule limits
	r = float_frame_apply_limits(n, r);
	const struct wlr_scene_tree *st = client_get_scene_tree(c);
	if (st != NULL && (st->node.x != r.x || st->node.y != r.y)) {
		if (n->output)
			effects_dirty_rounded_view(n->client->view);
	}

	c->floating_rectangle = r;
	c->arranged_rectangle = r;
	n->pending.rectangle = r;

	node_set_dirty(n);
}

// keep floating frame sized to client plus current decoration
void float_node_sync_decoration(node_t *n) {
	if (n == NULL || n->client == NULL || n->client->view == NULL)
		return;

	client_t *c = n->client;
	if (c->state != STATE_FLOATING || client_is_maximized(c))
		return;

	const struct wlr_box frame = float_frame_add_decoration(c, c->view->geometry);
	if (frame.width < 1 || frame.height < 1)
		return;

	struct wlr_box rect = c->floating_rectangle;
	rect.x += (rect.width - frame.width) / 2;
	rect.y += (rect.height - frame.height) / 2;
	rect.width = frame.width;
	rect.height = frame.height;
	apply_float_rect(n, rect);
}

void float_node_move_drag(node_t *n, const double x, const double y) {
	if (n == NULL || n->client == NULL || n->client->state != STATE_FLOATING)
		return;

	client_t *c = n->client;
	const int nx = (int)lround(x);
	const int ny = (int)lround(y);
	if (c->floating_rectangle.x == nx && c->floating_rectangle.y == ny)
		return;

	struct wlr_box r = c->floating_rectangle;
	r.x = nx;
	r.y = ny;
	c->floating_rectangle = r;
	c->arranged_rectangle = r;
	n->pending.rectangle = r;

	struct wlr_scene_tree *st = client_get_scene_tree(c);
	if (st != NULL && (st->node.x != nx || st->node.y != ny)) {
		wlr_scene_node_set_position(&st->node, nx, ny);
		if (n->output)
			effects_dirty_rounded_view(n->client->view);
	}

	node_set_dirty(n);
}

// pushes a new floating geometry
void float_node_set_rect(node_t *n, struct wlr_box r) {
	if (n == NULL || n->client == NULL)
		return;

	if (client_is_maximized(n->client)) {
		wlr_log(WLR_DEBUG, "Ignoring, node %u is maximized", n->id);
		return;
	}

	apply_float_rect(n, r);

	transaction_commit_dirty();
}

// brings a floating toplevel back into view when it is left outside of its output, for
// instance after it was sent to a desktop on another monitor
void float_node_clamp(output_t *m, desktop_t *d, node_t *n) {
	if (n == NULL || n->client == NULL || !IS_FLOATING(n->client))
		return;

	if (m == NULL)
		m = d != NULL ? d->output : n->output;
	if (m == NULL)
		return;

	if (wlr_box_intersects(&m->rectangle, &n->client->floating_rectangle))
		return;

	const struct wlr_box available = desktop_usable_area(m, d);
	struct wlr_box size = n->client->floating_rectangle;
	if (size.width > available.width)
		size.width = available.width;
	if (size.height > available.height)
		size.height = available.height;

	float_node_set_rect(n, cascade_rect(available, size, 0));
}

static bool float_node_follow(node_t *n, output_t *m, desktop_t *d) {
	if (n == NULL || n->client == NULL || !IS_FLOATING(n->client) || m == NULL || d == NULL)
		return false;

	const output_t *old_out = n->output;
	desktop_t *old_desk = n->desktop;
	if (old_out == m && old_desk == d)
		return false;

	animation_cancel_node(n);

	n->output = m;
	n->desktop = d;
	client_apply_layer(n->client);

	if (old_desk != NULL && old_desk != d && old_desk->focus == n)
		old_desk->focus = old_desk->root != NULL ? first_extrema(old_desk->root) : NULL;

	server.focus_from_click = true;
	focus_node(m, d, n);

	struct wlr_scene_tree *scene_tree = client_get_scene_tree(n->client);
	if (scene_tree != NULL)
		wlr_scene_node_set_position(&scene_tree->node, n->client->floating_rectangle.x,
			n->client->floating_rectangle.y);

	if (m->desk == d) {
		if (n->client->view != NULL && !n->client->view->configured)
			n->client->flags.shown = true;
		else
			client_set_visible(n->client, true);
	} else {
		client_set_visible(n->client, false);
	}

	node_set_dirty(n);
	wlr_log(WLR_DEBUG, "Node %u belongs to output %s and desktop %s", n->id, m->name, d->name);
	return true;
}

bool float_node_follow_point(node_t *n, const double x, const double y) {
	if (n == NULL || n->client == NULL || !IS_FLOATING(n->client))
		return false;

	output_t *m = output_at(x, y);
	if (m == NULL)
		return false;

	desktop_t *d = m->desk;
	if (d == NULL && !wl_list_empty(&m->desk_list))
		d = wl_container_of(m->desk_list.next, d, link);
	if (d == NULL)
		return false;

	if (!float_node_follow(n, m, d))
		return false;

	workspace_update_visibility(m, d);
	return true;
}

bool float_node_follow_desktop(node_t *n, output_t *m, desktop_t *d) {
	return float_node_follow(n, m, d);
}

// `announce` is false for windows that were never announced to ipc subscribers yet
static void float_node_impl(output_t *m, desktop_t *d, node_t *n, const struct wlr_box *rect,
		const bool announce) {
	if (n == NULL || n->client == NULL)
		return;

	client_t *c = n->client;
	struct wlr_scene_tree *scene_tree = client_get_scene_tree(c);
	if (scene_tree == NULL) {
		wlr_log(WLR_ERROR, "Node %u has no scene tree", n->id);
		return;
	}

	struct wlr_box target;
	if (rect != NULL) {
		target = *rect;
	} else if (IS_TILED(c) && c->tiled_rectangle.width > 0 && c->tiled_rectangle.height > 0) {
		// keep the place the toplevel had in the tree, sized to its own geometry
		target = c->tiled_rectangle;
		if (c->view != NULL && c->view->geometry.width > 0 && c->view->geometry.height > 0) {
			const struct wlr_box frame = float_frame_add_decoration(c, c->view->geometry);
			const int off_x = (target.width - frame.width) / 2;
			const int off_y = (target.height - frame.height) / 2;
			target.width = frame.width;
			target.height = frame.height;
			target.x += off_x > 0 ? off_x : 0;
			target.y += off_y > 0 ? off_y : 0;
		}
	} else {
		node_t **toplevels = NULL;
		const int index = d != NULL ? desktop_toplevels(d, &toplevels) : 0;
		free(toplevels);
		const struct wlr_box area = float_area(m, d);
		target = cascade_rect(area, client_requested_frame(c, area), index);
	}

	if (d != NULL && (n->parent != NULL || d->root == n)) {
		const bool keep_focus = d->focus == n;
		remove_node(d, n);
		n->parent = NULL;

		if (keep_focus) {
			d->focus = n;
			focus_node(m, d, n);
		}
	}

	if (m != NULL)
		n->output = m;
	if (d != NULL)
		n->desktop = d;

	node_set_hidden(n, false);

	wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
	apply_float_rect(n, target);

	const bool desktop_visible = m == NULL || d == NULL || d == m->desk || d == m->desk_under;
	client_set_visible(c, desktop_visible || n->sticky);

	if (announce) {
		set_state(m, d, n, STATE_FLOATING);
	} else {
		c->last_state = c->state;
		c->state = STATE_FLOATING;
		view_sync_tiled_state(c->view);
		node_set_dirty(n);
	}

	client_apply_layer(c);

	if (c->view != NULL) {
		// keep old content for resize animation before new container clips
		// content tree to target size
		if (settings.enable_animations && !c->flags.anim_disabled && c->view->geometry.width > 0 &&
			c->view->geometry.height > 0 && (c->view->geometry.width != target.width ||
			c->view->geometry.height != target.height))
			view_save_buffer(c->view);
		view_center_and_clip_surface(c->view);
	}

	node_set_dirty(n);
	if (announce)
		transaction_commit_dirty();

	wlr_log(WLR_DEBUG, "Node %u now floating at (%d,%d %dx%d)", n->id, target.x, target.y, target.width,
		target.height);
}

void float_node(output_t *m, desktop_t *d, node_t *n, const struct wlr_box *rect) {
	float_node_impl(m, d, n, rect, true);
}

void tile_node(output_t *m, desktop_t *d, node_t *n) {
	if (n == NULL || n->client == NULL || d == NULL)
		return;

	client_t *c = n->client;
	struct wlr_scene_tree *scene_tree = client_get_scene_tree(c);
	if (scene_tree == NULL) {
		wlr_log(WLR_ERROR, "Node %u has no scene tree", n->id);
		return;
	}

	if (c->state == STATE_FLOATING) {
		node_set_hidden(n, false);

		c->last_state = c->state;
		c->state = STATE_TILED;
		view_sync_tiled_state(c->view);
		client_apply_layer(c);

		node_t *ref = d->focus != n ? d->focus : NULL;
		insert_node(d, n, ref);

		arrange(m, d, true);

		ipc_put_status(SUB_MASK_NODE_STATE, "node_state[%s,%s,%u,%c]\n", c->app_id[0] ? c->app_id : "?",
			c->title[0] ? c->title : "?", n->id, 'T');
	} else if (c->state == STATE_TILED) {
		if (c->view != NULL) {
			const view_t *tl = c->view;
			const int off_x = (c->tiled_rectangle.width - tl->geometry.width) / 2;
			const int off_y = (c->tiled_rectangle.height - tl->geometry.height) / 2;
			c->floating_rectangle = (struct wlr_box){
				.x = c->tiled_rectangle.x + (off_x > 0 ? off_x : 0),
				.y = c->tiled_rectangle.y + (off_y > 0 ? off_y : 0),
				.width = tl->geometry.width,
				.height = tl->geometry.height
			};
		} else
			c->floating_rectangle = c->tiled_rectangle;

		c->floating_rectangle = float_frame_apply_limits(n, c->floating_rectangle);

		remove_node(d, n);
		node_set_hidden(n, false);

		wlr_scene_node_set_position(&scene_tree->node, c->floating_rectangle.x, c->floating_rectangle.y);

		// restore focus
		focus_node(m, d, n);

		set_state(m, d, n, STATE_FLOATING);
		client_apply_layer(c);

		if (c->view != NULL)
			view_center_and_clip_surface(c->view);

		node_set_dirty(n);
		transaction_commit_dirty();
	}
}

bool floating_init_client(output_t *m, desktop_t *d, client_t *c) {
	if (c == NULL || d == NULL)
		return false;

	node_t *n = c->view ? c->view->node : NULL;
	if (n == NULL)
		return false;

	// float the new toplevel right away
	node_t **toplevels = NULL;
	const int index = desktop_toplevels(d, &toplevels);
	free(toplevels);

	const struct wlr_box area = float_area(m, d);
	const struct wlr_box rect = cascade_rect(area, client_requested_frame(c, area), index);
	float_node_impl(m, d, n, &rect, false);

	return true;
}

void floating_enter(output_t *m, desktop_t *d) {
	if (d == NULL)
		return;

	node_t **toplevels = NULL;
	const int count = desktop_toplevels(d, &toplevels);
	if (toplevels == NULL)
		return;

	node_t *focus = d->focus;
	node_t *first = count > 0 ? toplevels[0] : NULL;

	int index = 0;
	const struct wlr_box area = float_area(m, d);
	for (int i = 0; i < count; i++) {
		node_t *n = toplevels[i];
		if (n->client == NULL || !IS_TILED(n->client))
			continue;

		const struct wlr_box size = client_requested_frame(n->client, area);
		struct wlr_box rect = cascade_rect(area, size, index++);
		float_node(m, d, n, &rect);
	}

	free(toplevels);

	arrange(m, d, true);

	if (focus != NULL && focus->client != NULL) {
		d->focus = focus;
		focus_node(m, d, focus);
	} else if (d->focus == NULL && first != NULL && first->client != NULL) {
		// the last window of the tree left, focus the first one
		d->focus = first;
		focus_node(m, d, first);
	}
}

// true if the toplevel is on any output, used to bring back toplevels left behind by an output
// that went away
static bool rect_on_any_output(const struct wlr_box r) {
	output_t *m;
	wl_list_for_each(m, &mon_list, link)
		if (wlr_box_intersects(&m->rectangle, &r))
			return true;

	return false;
}

static struct wlr_box gapped_area(struct wlr_box area, const int wg) {
	area.x += wg;
	area.y += wg;
	area.width -= wg;
	area.height -= wg;
	return area;
}

void floating_arrange(output_t *m, desktop_t *d, struct wlr_box available) {
	if (d == NULL)
		return;

	struct wlr_box usable = available;
	if (d->root != NULL) {
		available = gapped_area(available, compute_window_gap(d));
		apply_layout(m, d, d->root, available, available);
	}

	node_t **toplevels = NULL;
	const int count = desktop_toplevels(d, &toplevels);
	if (toplevels == NULL)
		return;

	int index = 0;
	for (int i = 0; i < count; i++) {
		node_t *n = toplevels[i];
		const client_t *c = n->client;

		if (c == NULL || c->state != STATE_FLOATING)
			continue;
		if (n->output != NULL && m != NULL && n->output != m)
			continue;

		// a maximized window fills the usable area, with the gaps and border still applied
		if (client_is_maximized(c)) {
			const int wg = compute_window_gap(d);
			const struct wlr_box maxed = apply_bleed(gapped_area(usable, wg), node_border_width(n), wg);
			apply_float_rect(n, maxed);
			n->output = m;
			continue;
		}

		const struct wlr_box r = c->floating_rectangle;

		if (r.width < MIN_RENDER_WIDTH || r.height < MIN_RENDER_HEIGHT) {
			apply_float_rect(n, cascade_rect(available, client_requested_frame(c, available), index));
		} else if (!rect_on_any_output(r)) {
			struct wlr_box size = {0};
			size.width = r.width < available.width ? r.width : available.width;
			size.height = r.height < available.height ? r.height : available.height;
			apply_float_rect(n, cascade_rect(available, size, 0));
		} else {
			apply_float_rect(n, r);
			continue;
		}

		index++;
	}

	free(toplevels);
}

void floating_on_focus(output_t *m, desktop_t *d, node_t *n) {
	(void)m;
	(void)n;
	if (d == NULL)
		return;

	node_t **toplevels = NULL;
	const int count = desktop_toplevels(d, &toplevels);
	if (toplevels == NULL)
		return;

	for (int i = 0; i < count; i++) {
		const node_t *w = toplevels[i];
		if (w->client == NULL || w->client->state == STATE_FULLSCREEN)
			continue;
		if (node_is_minimized(w))
			continue;

		client_set_visible(w->client, true);
	}

	free(toplevels);
}

bool floating_focus(desktop_t *d, const direction_t dir) {
	if (d == NULL || d->focus == NULL)
		return false;

	node_t **toplevels = NULL;
	const int count = desktop_toplevels(d, &toplevels);
	if (toplevels == NULL)
		return false;

	const bool horiz = dir == DIR_WEST || dir == DIR_EAST;
	const struct wlr_box from = node_current_rect(d->focus);
	node_t *best = NULL;
	long best_overlap = -1, best_dist = 0;

	// with fullscreen directions cycle through the toplevels
	if (d->focus->client != NULL && d->focus->client->state == STATE_FULLSCREEN) {
		for (int i = 0; i < count; i++) {
			node_t *n = toplevels[i];
			if (n == d->focus || node_is_invisible(n) || n->client->state == STATE_FULLSCREEN)
				continue;
			if ((dir == DIR_EAST || dir == DIR_SOUTH) || best == NULL)
				best = n;
		}

		free(toplevels);

		return best != NULL && focus_node(output_focused(), d, best);
	}

	for (int i = 0; i < count; i++) {
		node_t *n = toplevels[i];
		if (n == d->focus || node_is_invisible(n) || n->client->state == STATE_FULLSCREEN)
			continue;

		const struct wlr_box r = node_current_rect(n);
		long lo, hi, dist;
		if (horiz) {
			lo = r.y > from.y ? r.y : from.y;
			hi = (r.y + r.height) < (from.y + from.height) ? (r.y + r.height) : (from.y + from.height);
			dist = dir == DIR_EAST ? r.x - (from.x + from.width) : from.x - (r.x + r.width);
		} else {
			lo = r.x > from.x ? r.x : from.x;
			hi = (r.x + r.width) < (from.x + from.width) ? (r.x + r.width) : (from.x + from.width);
			dist = dir == DIR_SOUTH ? r.y - (from.y + from.height) : from.y - (r.y + r.height);
		}

		// only toplevels strictly in that direction, overlapping on the other axis
		if (dist < 0 || hi - lo <= 0)
			continue;

		if (best == NULL || hi - lo > best_overlap || (hi - lo == best_overlap && dist < best_dist)) {
			best = n;
			best_overlap = hi - lo;
			best_dist = dist;
		}
	}

	// wrap around to the oldest toplevel behind us, or the newest one ahead of us
	if (best == NULL && settings.focus_wrapping) {
		node_t *wrapped = NULL;
		for (int i = 0; i < count; i++) {
			node_t *n = toplevels[i];
			if (n == d->focus || node_is_invisible(n) || n->client->state == STATE_FULLSCREEN)
				continue;
			if ((dir == DIR_EAST || dir == DIR_SOUTH) || wrapped == NULL)
				wrapped = n;
		}
		best = wrapped;
	}

	free(toplevels);

	if (best == NULL)
		return false;

	return focus_node(output_focused(), d, best);
}

bool floating_places_floating(desktop_t *d, client_t *c) {
	(void)d;
	return IS_FLOATING(c);
}

const layout_impl_t floating_impl = {
	.name = "floating",
	.arrange = floating_arrange,
	.on_focus = floating_on_focus,
	.focus = floating_focus,
	.swap = NULL,
	.enter = floating_enter,
	.leave = NULL,
	.client_created = NULL,
	.init_client = floating_init_client,
	.client_mapped = NULL,
	.client_unmapped = NULL,
	.focus_after_unmap = NULL,
	.on_client_state = NULL,
	.apply_rules = NULL,
	.resize = NULL,
	.places_floating = floating_places_floating,
	.wants_visible = NULL,
	.borderless = NULL,
	.reports_maximized = NULL,
	.window_gap = NULL,
	.resize_edges = NULL,
	.pointer_resize_begin = NULL,
	.pointer_resize_update = NULL,
	.focus_scroll_distance = NULL,
	.pan_fingers = NULL,
	.pan_update = NULL,
	.pan_end = NULL,
	.single_visible = false,
};
