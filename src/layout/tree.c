#include "layout/layout.h"
#include "layout/tree.h"
#include "settings/settings.h"
#include "tabs.h"
#include "tree.h"
#include "types.h"
#include <wlr/util/log.h>

struct wlr_box desktop_usable_area(const output_t *m, const desktop_t *d) {
	if (m == NULL || d == NULL)
		return (struct wlr_box){0};

	return m->usable_area;
}

// a rule minimum always applies, a minimum from the client only with the setting on
static int node_limit(const node_t *n, const bool horizontal, const bool is_min) {
	if (n == NULL || n->client == NULL)
		return 0;

	if (!is_min && n->client->flags.no_max_size)
		return 0;

	int value = horizontal ? (is_min ? n->client->rule_min_width : n->client->rule_max_width) : (is_min
		? n->client->rule_min_height : n->client->rule_max_height);
	if (is_min && settings.respect_tiled_min_size) {
		const int client_min = horizontal ? n->constraints.min_width : n->constraints.min_height;
		if (client_min > value)
			value = client_min;
	}

	return value;
}

struct wlr_box node_apply_size_limits(const node_t *n, const struct wlr_box r,
		const struct wlr_box slot) {
	struct wlr_box out = r;

	const int min_w = node_limit(n, true, true), max_w = node_limit(n, true, false);
	const int min_h = node_limit(n, false, true), max_h = node_limit(n, false, false);

	if (min_w > 0 && out.width < min_w)
		out.width = min_w;
	if (min_h > 0 && out.height < min_h)
		out.height = min_h;
	if (max_w > 0 && out.width > max_w)
		out.width = max_w;
	if (max_h > 0 && out.height > max_h)
		out.height = max_h;

	// centre the box in its slot when a limit changed its size
	if (out.width != r.width && slot.width > 0)
		out.x = slot.x + (slot.width - out.width) / 2;
	if (out.height != r.height && slot.height > 0)
		out.y = slot.y + (slot.height - out.height) / 2;

	return out;
}

void render_leaf(const output_t *m, desktop_t *d, const node_t *n, const struct wlr_box rect,
		const struct wlr_box root_rect, const bool omit_window_gap) {
	if (n == NULL || n->client == NULL)
		return;

	const unsigned int bw = (unsigned int)node_border_width(n);

	struct wlr_box r;
	struct wlr_box slot = {0};
	bool use_centering = false;

	if (rect.width < 1 || rect.height < 1) {
		n->client->arranged_rectangle = (struct wlr_box){0};
		return;
	}

	if (IS_FLOATING(n->client)) {
		r = n->client->floating_rectangle;
	} else if (n->client->state == STATE_FULLSCREEN) {
		r = m->rectangle;
	} else if (client_is_maximized(n->client)) {
		r = root_rect;
		slot = root_rect;
		use_centering = true;
		r = apply_bleed(r, bw, omit_window_gap ? 0 : compute_window_gap(d));
	} else {
		r = rect;
		slot = rect;
		use_centering = true;
		r = apply_bleed(r, bw, omit_window_gap ? 0 : layout_window_gap(d));
	}

	// pseudo tile
	if (n->client->state == STATE_PSEUDO_TILED) {
		if (r.width > n->client->floating_rectangle.width)
			r.width = n->client->floating_rectangle.width;
		if (r.height > n->client->floating_rectangle.height)
			r.height = n->client->floating_rectangle.height;
	}

	// clamp to the size limits and centre within the tile slot
	if (use_centering)
		r = node_apply_size_limits(n, r, slot);

	if (r.width < MIN_RENDER_WIDTH)
		r.width = MIN_RENDER_WIDTH;
	if (r.height < MIN_RENDER_HEIGHT)
		r.height = MIN_RENDER_HEIGHT;

	n->client->arranged_rectangle = r;
}

static void validate_split_children(node_t *n) {
	const bool first_valid = n->first_child != NULL && !n->first_child->freed &&
		!n->first_child->destroying;
	const bool second_valid = n->second_child != NULL && !n->second_child->freed &&
		!n->second_child->destroying;

	if (n->first_child != NULL && !first_valid) {
		wlr_log(WLR_ERROR, "Node %u has invalid/destroying/freed first_child pointer %p "
			"(destroying=%d), nulling", n->id, (void *)n->first_child,
				n->first_child && !n->first_child->freed ? n->first_child->destroying : -1);
		n->first_child = NULL;
	}

	if (n->second_child != NULL && !second_valid) {
		wlr_log(WLR_ERROR, "Node %u has invalid/destroying/freed second_child pointer %p "
			"(destroying=%d), nulling", n->id, (void *)n->second_child,
				n->second_child && !n->second_child->freed ? n->second_child->destroying : -1);
		n->second_child = NULL;
	}
}

static bool repair_split_node(node_t *n, desktop_t *d, output_t *m, const struct wlr_box rect,
		struct wlr_box root_rect) {
	const bool first_ok = n->first_child != NULL;
	const bool second_ok = n->second_child != NULL;

	if ((first_ok && !second_ok) || (!first_ok && second_ok)) {
		node_t *valid = first_ok ? n->first_child : n->second_child;
		wlr_log(WLR_ERROR, "Node %u has only one valid child - "
			"promoting child %u; this indicates a tree inconsistency that "
			"should have been resolved by remove_node", n->id, valid->id);

		node_replace_child(d, n, valid, n->parent);

		n->first_child = NULL;
		n->second_child = NULL;
		n->parent = NULL;

		apply_layout(m, d, valid, rect, root_rect);
		return true;
	}
	return false;
}

static void split_dimension(const int total, const double split_ratio, const uint16_t first_min,
		const uint16_t second_min, int *first_out, int *second_out, int *offset_out) {
	int fence = (int)(split_ratio * total);

	if (first_min + second_min <= total) {
		if (fence < first_min)
			fence = first_min;
		else if (fence > total - second_min)
			fence = total - second_min;
	} else if (total >= 2) {
		fence = total / 2;
	} else if (total == 1) {
		fence = 1;
	} else {
		fence = 0;
	}

	*first_out = fence;
	*offset_out += fence;
	*second_out = total - fence;
	if (*second_out < 0)
		*second_out = 0;
}

typedef enum {
	CHILD_ACTIVE,
	CHILD_HIDDEN,
	CHILD_EXPANDED,
	CHILD_MAXIMIZED
} child_slot_t;

static child_slot_t child_slot(node_t *c) {
	if (c == NULL)
		return CHILD_HIDDEN;
	if (c->client != NULL && c->client->state == STATE_FULLSCREEN)
		return CHILD_EXPANDED;
	if (c->client != NULL && client_is_maximized(c->client))
		return CHILD_MAXIMIZED;
	if (c->hidden || node_is_detached(c))
		return CHILD_HIDDEN;
	return CHILD_ACTIVE;
}

static void compute_split_rects(node_t *n, desktop_t *d, struct wlr_box rect,
		struct wlr_box *first_rect, struct wlr_box *second_rect) {
	if (layout_single_visible(d)) {
		*first_rect = rect;
		*second_rect = rect;
		return;
	}

	child_slot_t a = child_slot(n->first_child);
	child_slot_t b = child_slot(n->second_child);

	if (a == CHILD_EXPANDED || b == CHILD_EXPANDED) {
		*first_rect = a == CHILD_HIDDEN ? (struct wlr_box){0} : rect;
		*second_rect = b == CHILD_HIDDEN ? (struct wlr_box){0} : rect;
		return;
	}

	if (a == CHILD_MAXIMIZED || b == CHILD_MAXIMIZED) {
		*first_rect = a == CHILD_MAXIMIZED ? rect : (struct wlr_box){0};
		*second_rect = b == CHILD_MAXIMIZED ? rect : (struct wlr_box){0};
		return;
	}

	if (a != CHILD_ACTIVE && b == CHILD_ACTIVE) {
		*first_rect = (struct wlr_box){0};
		*second_rect = rect;
		return;
	}

	if (b != CHILD_ACTIVE && a == CHILD_ACTIVE) {
		*first_rect = rect;
		*second_rect = (struct wlr_box){0};
		return;
	}

	*first_rect = rect;
	*second_rect = rect;

	const uint16_t first_min_w = settings.respect_tiled_min_size &&
		n->first_child ? n->first_child->constraints.min_width : 0;
	const uint16_t second_min_w = settings.respect_tiled_min_size &&
		n->second_child ? n->second_child->constraints.min_width : 0;
	const uint16_t first_min_h = settings.respect_tiled_min_size &&
		n->first_child ? n->first_child->constraints.min_height : 0;
	const uint16_t second_min_h = settings.respect_tiled_min_size &&
		n->second_child ? n->second_child->constraints.min_height : 0;

	if (n->split_type == TYPE_VERTICAL) {
		split_dimension(rect.width, n->split_ratio, first_min_w, second_min_w, &first_rect->width,
			&second_rect->width, &second_rect->x);
	} else {
		split_dimension(rect.height, n->split_ratio, first_min_h, second_min_h, &first_rect->height,
			&second_rect->height, &second_rect->y);
	}
}

void apply_layout(output_t *m, desktop_t *d, node_t *n, const struct wlr_box rect,
		const struct wlr_box root_rect) {
	if (n == NULL)
		return;

	if (n->hidden || node_is_detached(n))
		return;

	// set pending
	n->pending.rectangle = rect;
	n->output = m;
	node_set_dirty(n);

	if (is_leaf(n)) {
		if (n->client == NULL) {
			wlr_log(WLR_ERROR, "Node %u has NULL client, returning early", n->id);
			return;
		}

		render_leaf(m, d, n, rect, root_rect, false);
	} else if (n->split_type == TYPE_TABBED && !layout_single_visible(d)) {
		tabs_arrange_group(m, d, n, rect, root_rect);
	} else {
		struct wlr_box first_rect;
		struct wlr_box second_rect;

		validate_split_children(n);

		if (repair_split_node(n, d, m, rect, root_rect))
			return;

		compute_split_rects(n, d, rect, &first_rect, &second_rect);

		apply_layout(m, d, n->first_child, first_rect, root_rect);
		apply_layout(m, d, n->second_child, second_rect, root_rect);
	}
}

// tiles a desktop shows, optionally counting empty leaves as tiles too
int tiled_count(node_t *n, const bool include_receptacles) {
	if (n == NULL)
		return 0;

	if (is_leaf(n)) {
		if (n->client == NULL)
			return include_receptacles ? 1 : 0;

		return node_is_visible_tiled(n) ? 1 : 0;
	}

	return tiled_count(n->first_child, include_receptacles) + tiled_count(n->second_child,
		include_receptacles);
}

int visible_tiled_count(const desktop_t *d) {
	if (!d || !d->root)
		return 0;
	return tiled_count(d->root, false);
}

unsigned int node_area(const node_t *n) {
	if (n == NULL)
		return 0;

	return n->rectangle.width * n->rectangle.height;
}
