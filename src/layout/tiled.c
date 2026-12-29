#include "layout/layout.h"
#include "layout/tiled.h"
#include "layout/tree.h"
#include "output/output.h"
#include "settings/settings.h"
#include "tree.h"
#include "tree_focus.h"
#include "types.h"
#include "view.h"

// side of slot kept by leaf when split tree changes
static int leaf_split_side(const node_t *leaf, const split_type_t type) {
	const node_t *child = leaf;

	for (const node_t *p = leaf->parent; p != NULL; child = p, p = p->parent) {
		if (p->split_type == type)
			return p->first_child == child ? -1 : 1;
	}

	return 0;
}

static void tiled_set_anchors(desktop_t *d) {
	if (d == NULL || d->root == NULL)
		return;

	FOR_EACH_LEAF(n, d->root) {
		if (n->client == NULL || n->client->view == NULL || !IS_TILED(n->client))
			continue;

		// pseudo tile keeps its own size and stays centered in the slot
		const bool pin = n->client->state != STATE_PSEUDO_TILED;

		n->client->view->content_anchor_x = pin ? leaf_split_side(n, TYPE_VERTICAL) : 0;
		n->client->view->content_anchor_y = pin ? leaf_split_side(n, TYPE_HORIZONTAL) : 0;
	}
}

static void tiled_arrange(output_t *m, desktop_t *d, struct wlr_box available) {
	tiled_set_anchors(d);

	const int wg = compute_window_gap(d);
	available.x += wg;
	available.y += wg;
	available.width -= wg;
	available.height -= wg;
	apply_layout(m, d, d->root, available, available);
}

// pick the leaf of `sub` that is adjacent to `from` in direction `dir`
static node_t *closest_leaf(node_t *sub, node_t *from, direction_t dir) {
	const bool horiz = dir == DIR_WEST || dir == DIR_EAST;
	struct wlr_box f = from->rectangle;
	node_t *best = NULL;
	bool best_shown = false;
	long best_overlap = -1, best_dist = 0;

	FOR_EACH_LEAF(leaf, sub) {
		if (node_is_invisible(leaf))
			continue;

		// tab members share one rectangle, so only the tab on screen counts
		const bool shown = leaf->client != NULL && leaf->client->flags.shown;

		const struct wlr_box r = leaf->rectangle;
		long lo, hi, dist;
		if (horiz) {
			lo = r.y > f.y ? r.y : f.y;
			hi = r.y + r.height < f.y + f.height ? r.y + r.height : f.y + f.height;
			dist = dir == DIR_EAST ? r.x : -(r.x + r.width);
		} else {
			lo = r.x > f.x ? r.x : f.x;
			hi = r.x + r.width < f.x + f.width ? r.x + r.width : f.x + f.width;
			dist = dir == DIR_SOUTH ? r.y : -(r.y + r.height);
		}
		const long overlap = hi - lo;
		const bool tie = best != NULL && overlap == best_overlap && dist == best_dist;
		if (best == NULL || overlap > best_overlap || (overlap == best_overlap && dist < best_dist) ||
				(tie && shown && !best_shown)) {
			best = leaf;
			best_shown = shown;
			best_overlap = overlap;
			best_dist = dist;
		}
	}
	return best;
}

static node_t *focus_fence_leaf(node_t *from, const direction_t dir) {
	node_t *cursor = from;

	while (cursor != NULL) {
		node_t *sub = find_fence_from(cursor, dir);
		if (sub == NULL)
			return NULL;

		node_t *leaf = closest_leaf(sub, from, dir);
		if (leaf != NULL)
			return leaf;

		cursor = sub;
	}

	return NULL;
}

static node_t *wrapped_focus_leaf(const desktop_t *d, const direction_t dir) {
	if (!settings.focus_wrapping || d->root == NULL)
		return NULL;

	node_t *first = NULL, *last = NULL;
	FOR_EACH_LEAF(leaf, d->root) {
		if (node_is_invisible(leaf))
			continue;

		if (first == NULL)
			first = leaf;
		last = leaf;
	}

	node_t *w = dir == DIR_EAST || dir == DIR_SOUTH ? first : last;
	return w != NULL && w != d->focus ? w : NULL;
}

bool tiled_focus(desktop_t *d, const direction_t dir) {
	if (d->focus == NULL)
		return false;

	node_t *n = focus_fence_leaf(d->focus, dir);
	if (n != NULL)
		return focus_node(output_focused(), d, n);

	n = wrapped_focus_leaf(d, dir);
	if (n != NULL)
		return focus_node(output_focused(), d, n);

	return false;
}

static bool tiled_swap(output_t *m, desktop_t *d, direction_t dir) {
	if (d->focus == NULL)
		return false;

	node_t *n = focus_fence_leaf(d->focus, dir);
	if (n != NULL) {
		swap_nodes(m, d, d->focus, m, d, n);
		return true;
	}
	return false;
}

const layout_impl_t tiled_impl = {
	.name = "tiled",
	.arrange = tiled_arrange,
	.on_focus = NULL,
	.focus = tiled_focus,
	.swap = tiled_swap,
	.enter = NULL,
	.leave = NULL,
	.client_created = NULL,
	.init_client = NULL,
	.client_mapped = NULL,
	.client_unmapped = NULL,
	.focus_after_unmap = NULL,
	.on_client_state = NULL,
	.apply_rules = NULL,
	.resize = NULL,
	.places_floating = NULL,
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
