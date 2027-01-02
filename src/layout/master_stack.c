#include "ipc/args.h"
#include "layout/layout.h"
#include "layout/master_stack.h"
#include "output/output.h"
#include "server.h"
#include "tree.h"
#include "view.h"
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>

// per-desktop master-stack configuration
typedef struct {
	float ratio; // master area fraction, 0 = default
	master_area_orientation_t orientation;
	stack_layout_t stack_layout;
	int count;
	double drag_initial_ratio, drag_extent;
	int drag_sign;
	uint64_t drag_divider;
	int drag_offset;
	// resuable buffers
	node_t **nodes;
	int nodes_cap;
	struct wlr_box *geoms;
	int geoms_cap;
	node_t **side_nodes;
	int side_cap;
} master_stack_state_t;

static void master_stack_state_destroy(void *data) {
	master_stack_state_t *s = data;
	if (s == NULL)
		return;
	free(s->nodes);
	free(s->geoms);
	free(s->side_nodes);
	free(s);
}

static bool ms_scratch_reserve(void **buf, int *cap, const int need, const size_t elem) {
	if (need <= 0 || *cap >= need)
		return true;

	int new_cap = *cap > 0 ? *cap * 2 : 8;
	if (new_cap < need)
		new_cap = need;
	void *p = realloc(*buf, (size_t)new_cap * elem);
	if (p == NULL)
		return false;
	*buf = p;
	*cap = new_cap;
	return true;
}

// the desktop's master-stack state, created with defaults on first use
static master_stack_state_t *ms_state(desktop_t *d) {
	if (d == NULL)
		return NULL;

	master_stack_state_t *s = layout_state_peek(d, LAYOUT_MASTER_STACK);
	if (s != NULL)
		return s;

	s = layout_state_get(d, LAYOUT_MASTER_STACK, sizeof(*s), master_stack_state_destroy);
	if (s != NULL) {
		s->ratio = 0.5f;
		s->orientation = MASTER_LEFT;
		s->stack_layout = STACK_VERTICAL;
		s->count = 1;
	}
	return s;
}

static float ms_ratio(desktop_t *d) {
	const master_stack_state_t *s = ms_state(d);
	return s != NULL && s->ratio > 0.0f ? s->ratio : 0.5f;
}

static master_area_orientation_t ms_orientation(desktop_t *d) {
	const master_stack_state_t *s = ms_state(d);
	return s != NULL ? s->orientation : MASTER_LEFT;
}

static stack_layout_t ms_stack_layout(desktop_t *d) {
	const master_stack_state_t *s = ms_state(d);
	return s != NULL ? s->stack_layout : STACK_VERTICAL;
}

// center needs two stack columns, otherwise it behaves like a left split
static master_area_orientation_t ms_effective_orientation(desktop_t *d, const int sc) {
	const master_area_orientation_t orientation = ms_orientation(d);
	return orientation == MASTER_CENTER && sc < 2 ? MASTER_LEFT : orientation;
}

static int ms_count(desktop_t *d) {
	const master_stack_state_t *s = ms_state(d);
	return s != NULL ? s->count : 0;
}

// per-client master-stack membership and stack order
typedef struct {
	uint64_t order;
	bool master;
	uint64_t above, below;
	int offset, min_offset, max_offset;
} master_stack_client_t;

static uint64_t next_client_order = 1;

// the client's master-stack state, attached when the client is created
static master_stack_client_t *ms_client(client_t *c) {
	if (c == NULL)
		return NULL;

	master_stack_client_t *s = client_layout_state_peek(c, LAYOUT_MASTER_STACK);
	if (s != NULL)
		return s;

	s = client_layout_state_get(c, LAYOUT_MASTER_STACK, sizeof(*s), NULL);
	if (s != NULL)
		s->order = next_client_order++;

	return s;
}

static uint64_t ms_client_order(const client_t *c) {
	const master_stack_client_t *s = client_layout_state_peek(c, LAYOUT_MASTER_STACK);
	return s != NULL ? s->order : 0;
}

static bool ms_client_is_master(const client_t *c) {
	const master_stack_client_t *s = client_layout_state_peek(c, LAYOUT_MASTER_STACK);
	return s != NULL && s->master;
}

static void ms_client_set_master(client_t *c, const bool master) {
	master_stack_client_t *s = ms_client(c);
	if (s != NULL)
		s->master = master;
}

static void master_stack_client_created(client_t *c) {
	(void)ms_client(c);
}

static int compare_node_order(const void *lhs, const void *rhs) {
	const node_t *a = *(node_t *const *)lhs;
	const node_t *b = *(node_t *const *)rhs;
	const uint64_t a_order = ms_client_order(a->client);
	const uint64_t b_order = ms_client_order(b->client);

	if (a_order < b_order)
		return -1;
	if (a_order > b_order)
		return 1;
	return 0;
}

static int compare_master_then_order(const void *lhs, const void *rhs) {
	const node_t *a = *(node_t *const *)lhs;
	const node_t *b = *(node_t *const *)rhs;
	const bool a_master = ms_client_is_master(a->client);
	const bool b_master = ms_client_is_master(b->client);

	if (a_master != b_master)
		return a_master ? -1 : 1;
	return compare_node_order(lhs, rhs);
}

static int master_count_clamped(desktop_t *d, int total_nodes) {
	if (!d || total_nodes <= 0)
		return 0;
	if (ms_count(d) < 0)
		return 0;
	if (ms_count(d) > total_nodes)
		return total_nodes;
	return ms_count(d);
}

static void reconcile_master_membership(desktop_t *d, node_t **nodes, int count) {
	int target = master_count_clamped(d, count);
	int actual = 0;

	// count number of actual masters
	for (int i = 0; i < count; ++i)
		actual += ms_client_is_master(nodes[i]->client);

	if (actual > target) {
		for (int i = count - 1; i >= 0 && actual > target; --i) {
			client_t *client = nodes[i]->client;

			if (ms_client_is_master(client)) {
				ms_client_set_master(client, false);
				--actual;
			}
		}
	} else if (actual < target) {
		for (int i = 0; i < count && actual < target; ++i) {
			client_t *client = nodes[i]->client;

			if (!ms_client_is_master(client)) {
				ms_client_set_master(client, true);
				++actual;
			}
		}
	}
}

static int ms_collect_nodes(desktop_t *d, node_t ***out_nodes) {
	if (out_nodes != NULL)
		*out_nodes = NULL;
	master_stack_state_t *s = d != NULL ? ms_state(d) : NULL;
	if (s == NULL || d->root == NULL || out_nodes == NULL)
		return 0;

	int count = 0;
	FOR_EACH_LEAF(n, d->root)
		if (node_is_visible_tiled(n))
			count++;
	if (count == 0)
		return 0;

	if (!ms_scratch_reserve((void **)&s->nodes, &s->nodes_cap, count, sizeof(*s->nodes))) {
		wlr_log(WLR_ERROR, "Master-stack node allocation failed");
		return 0;
	}

	int index = 0;
	FOR_EACH_LEAF(n, d->root)
		if (node_is_visible_tiled(n))
			s->nodes[index++] = n;

	*out_nodes = s->nodes;
	return count;
}

static int collect_tiled_nodes(desktop_t *d, node_t ***out_nodes) {
	const int count = ms_collect_nodes(d, out_nodes);
	if (count == 0)
		return 0;

	node_t **nodes = *out_nodes;
	// every tiled client needs its stack order before the sort
	for (int i = 0; i < count; i++)
		ms_client(nodes[i]->client);

	qsort(nodes, (size_t)count, sizeof(*nodes), compare_node_order);
	reconcile_master_membership(d, nodes, count);
	qsort(nodes, (size_t)count, sizeof(*nodes), compare_master_then_order);

	return count;
}

static void set_node_geom(node_t *n, struct wlr_box geom, output_t *m, desktop_t *d) {
	if (!n || !n->client)
		return;

	if (geom.width < 1 || geom.height < 1) {
		n->client->tiled_rectangle = (struct wlr_box){0};
		n->client->arranged_rectangle = (struct wlr_box){0};
		n->output = m;
		node_set_pending_rectangle(n, geom);
		node_set_dirty(n);
		return;
	}

	const unsigned int bw = effective_border_width(d);
	struct wlr_box r = geom;
	r.x += bw;
	r.y += bw;
	r.width = (r.width > (int)(2 * bw)) ? r.width - 2 * bw : 0;
	r.height = (r.height > (int)(2 * bw)) ? r.height - 2 * bw : 0;

	if (r.width < MIN_RENDER_WIDTH)
		r.width = MIN_RENDER_WIDTH;
	if (r.height < MIN_RENDER_HEIGHT)
		r.height = MIN_RENDER_HEIGHT;

	if (n->client->state == STATE_PSEUDO_TILED) {
		if (r.width > n->client->floating_rectangle.width)
			r.width = n->client->floating_rectangle.width;
		if (r.height > n->client->floating_rectangle.height)
			r.height = n->client->floating_rectangle.height;

		if (r.width < MIN_RENDER_WIDTH)
			r.width = MIN_RENDER_WIDTH;
		if (r.height < MIN_RENDER_HEIGHT)
			r.height = MIN_RENDER_HEIGHT;
	}

	r = node_apply_size_limits(n, r, geom);

	n->client->tiled_rectangle = r;
	n->client->arranged_rectangle = r;
	node_set_pending_rectangle(n, geom);
	n->output = m;
	node_set_dirty(n);
}

static void distribute_area(const struct wlr_box area, struct wlr_box *out, const int count,
		const int gap, const bool vertical) {
	if (count <= 0)
		return;

	const int span = vertical ? area.height : area.width;
	int actual_gap = gap > 0 ? gap : 0;
	if (count > 1 && (long long)actual_gap * (count - 1) >= span) {
		const int room_for_gaps = span - count;
		actual_gap = room_for_gaps > 0 ? room_for_gaps / (count - 1) : 0;
	}

	int usable = span - actual_gap * (count - 1);
	if (usable < 0)
		usable = 0;
	const int base = usable / count;
	const int remainder = usable % count;
	int cursor = vertical ? area.y : area.x;

	for (int i = 0; i < count; i++) {
		const int size = base + (i < remainder ? 1 : 0);
		out[i] = area;
		if (vertical) {
			out[i].y = cursor;
			out[i].height = size;
		} else {
			out[i].x = cursor;
			out[i].width = size;
		}
		cursor += size + actual_gap;
	}
}

static int master_span_size(desktop_t *d, int span, int gap_count, int gap) {
	int usable = span - gap_count * (gap > 0 ? gap : 0);
	if (usable < 1)
		usable = 1;

	int size = (int)(usable * ms_ratio(d));
	if (size < 1)
		size = 1;
	if (size > usable)
		size = usable;
	return size;
}

static void apply_group(output_t *m, desktop_t *d, node_t **nodes, const int count,
		const struct wlr_box area, const int gap, const bool vertical, struct wlr_box *geoms) {
	distribute_area(area, geoms, count, gap, vertical);
	const int min_height = vertical && count ? MIN(32, geoms[count - 1].height) : 0;
	int room = 0;
	for (int i = 0; vertical && i < count; i++)
		room += geoms[i].height - min_height;
	int previous = 0;
	// Each internal divider belongs to the upper slot, relative to its equal share.
	for (int i = 0; i < count; i++) {
		master_stack_client_t *slot = ms_client(nodes[i]->client);
		if (!slot)
			continue;
		slot->above = vertical && i > 0 ? ms_client_order(nodes[i - 1]->client) : 0;
		const uint64_t below = vertical && i + 1 < count ? ms_client_order(nodes[i + 1]->client) : 0;
		if (slot->below != below)
			slot->offset = 0;
		slot->below = below;
		if (!below)
			continue;

		room -= geoms[i].height + previous - min_height;
		slot->offset = CLAMP(slot->offset, min_height - geoms[i].height, room);
		previous = slot->offset;
		geoms[i].height += slot->offset;
		geoms[i + 1].y += slot->offset;
		geoms[i + 1].height -= slot->offset;
	}
	for (int i = 0; i < count; i++) {
		master_stack_client_t *slot = ms_client(nodes[i]->client);
		if (slot && slot->below) {
			slot->min_offset = slot->offset - geoms[i].height + min_height;
			slot->max_offset = slot->offset + geoms[i + 1].height - min_height;
		}
		set_node_geom(nodes[i], geoms[i], m, d);
	}
}

static bool arrange_center(master_stack_state_t *s, output_t *m, desktop_t *d, node_t **nodes,
		const int mc, const int sc, const struct wlr_box rect, const int gap, struct wlr_box *geoms) {
	if (sc == 0) {
		apply_group(m, d, nodes, mc, rect, gap, true, geoms);
		return true;
	}

	const int master_width = master_span_size(d, rect.width, 2, gap);
	const int master_x = rect.x + (rect.width - master_width) / 2;
	const struct wlr_box master_area = {
		.x = master_x,
		.y = rect.y,
		.width = master_width,
		.height = rect.height,
	};
	struct wlr_box left_area = {
		.x = rect.x,
		.y = rect.y,
		.width = master_x - rect.x - gap,
		.height = rect.height,
	};
	struct wlr_box right_area = {
		.x = master_x + master_width + gap,
		.y = rect.y,
		.width = rect.x + rect.width - (master_x + master_width + gap),
		.height = rect.height,
	};

	if (left_area.width < 1)
		left_area.width = 1;
	if (right_area.width < 1)
		right_area.width = 1;

	apply_group(m, d, nodes, mc, master_area, gap, true, geoms);

	const int left_count = (sc + 1) / 2;
	const int right_count = sc / 2;
	const int side_capacity = left_count > right_count ? left_count : right_count;
	if (s == NULL || !ms_scratch_reserve((void **)&s->side_nodes, &s->side_cap, side_capacity,
			sizeof(*s->side_nodes))) {
		wlr_log(WLR_ERROR, "Master-stack side allocation failed");
		return false;
	}
	node_t **side_nodes = s->side_nodes;

	int left_index = 0;
	for (int i = 0; i < sc; i += 2)
		side_nodes[left_index++] = nodes[mc + i];
	apply_group(m, d, side_nodes, left_count, left_area, gap, true, geoms);

	int right_index = 0;
	for (int i = 1; i < sc; i += 2)
		side_nodes[right_index++] = nodes[mc + i];
	apply_group(m, d, side_nodes, right_count, right_area, gap, true, geoms);

	return true;
}

// keep edge of each slot that stays fixed while the master ratio changes
static void master_stack_set_anchors(node_t **nodes, const int count, const int mc,
		const master_area_orientation_t orientation) {
	for (int i = 0; i < count; i++) {
		client_t *c = nodes[i] != NULL ? nodes[i]->client : NULL;
		if (c == NULL || c->view == NULL || !IS_TILED(c))
			continue;

		const bool pin = c->state != STATE_PSEUDO_TILED;
		int ax = 0, ay = 0;

		if (pin) {
			const bool master = i < mc;

			if (mc <= 0 || mc >= count) {
				ax = -1;
				ay = -1;
			} else {
				switch (orientation) {
				case MASTER_LEFT:
					ax = master ? -1 : 1;
					ay = -1;
					break;
				case MASTER_RIGHT:
					ax = master ? 1 : -1;
					ay = -1;
					break;
				case MASTER_TOP:
					ax = -1;
					ay = master ? -1 : 1;
					break;
				case MASTER_BOTTOM:
					ax = -1;
					ay = master ? 1 : -1;
					break;
				case MASTER_CENTER:
					if (master) {
						ax = 0;
						ay = -1;
					} else {
						ax = ((i - mc) % 2) == 0 ? -1 : 1;
						ay = -1;
					}
					break;
				}
			}
		}

		c->view->content_anchor_x = ax;
		c->view->content_anchor_y = ay;
	}
}

static struct wlr_box master_stack_inner_rect(struct wlr_box available, const int gap) {
	available.x += gap;
	available.y += gap;
	available.width -= 2 * gap;
	available.height -= 2 * gap;
	if (available.width < 1)
		available.width = 1;
	if (available.height < 1)
		available.height = 1;
	return available;
}

void master_stack_arrange(output_t *m, desktop_t *d, struct wlr_box available) {
	if (!d || !d->root)
		return;

	node_t **nodes = NULL;
	const int count = collect_tiled_nodes(d, &nodes);
	if (count == 0)
		return;

	const int gap = compute_window_gap(d);
	struct wlr_box rect = master_stack_inner_rect(available, gap);

	master_stack_state_t *s = ms_state(d);
	if (s == NULL || !ms_scratch_reserve((void **)&s->geoms, &s->geoms_cap, count,
			sizeof(*s->geoms))) {
		wlr_log(WLR_ERROR, "Master-stack geometry allocation failed");
		return;
	}
	struct wlr_box *geoms = s->geoms;

	int maximized_index = -1;
	for (int i = 0; i < count; i++) {
		if (client_is_maximized(nodes[i]->client)) {
			maximized_index = i;
			break;
		}
	}

	if (maximized_index >= 0) {
		for (int i = 0; i < count; i++)
			geoms[i] = i == maximized_index ? rect : (struct wlr_box){0};
		for (int i = 0; i < count; i++)
			set_node_geom(nodes[i], geoms[i], m, d);
		return;
	}

	int mc = master_count_clamped(d, count);
	int sc = count - mc;

	master_area_orientation_t orientation = ms_effective_orientation(d, sc);
	master_stack_set_anchors(nodes, count, mc, orientation);

	if (mc == 0) {
		apply_group(m, d, nodes, count, rect, gap, ms_stack_layout(d) == STACK_VERTICAL, geoms);
		return;
	}

	if (orientation == MASTER_CENTER) {
		arrange_center(s, m, d, nodes, mc, sc, rect, gap, geoms);
		return;
	}

	const bool horizontal_split = orientation == MASTER_LEFT || orientation == MASTER_RIGHT;
	const bool master_first = orientation == MASTER_LEFT || orientation == MASTER_TOP;

	if (sc == 0) {
		apply_group(m, d, nodes, mc, rect, gap, horizontal_split, geoms);
		return;
	}

	const int span = horizontal_split ? rect.width : rect.height;
	const int master_size = master_span_size(d, span, 1, gap);
	struct wlr_box master_area = rect;
	struct wlr_box stack_area = rect;

	if (horizontal_split) {
		master_area.width = master_size;
		stack_area.width = rect.width - master_size - gap;
		if (master_first) {
			stack_area.x = rect.x + master_size + gap;
		} else {
			master_area.x = rect.x + rect.width - master_size;
		}
	} else {
		master_area.height = master_size;
		stack_area.height = rect.height - master_size - gap;
		if (master_first) {
			stack_area.y = rect.y + master_size + gap;
		} else {
			master_area.y = rect.y + rect.height - master_size;
		}
	}

	if (stack_area.width < 1)
		stack_area.width = 1;
	if (stack_area.height < 1)
		stack_area.height = 1;

	apply_group(m, d, nodes, mc, master_area, gap, horizontal_split, geoms);
	apply_group(m, d, nodes + mc, sc, stack_area, gap, ms_stack_layout(d) == STACK_VERTICAL, geoms);
}

static int find_node_index(node_t **nodes, int count, const node_t *node) {
	for (int i = 0; i < count; i++)
		if (nodes[i] == node)
			return i;
	return -1;
}

bool master_stack_increment(desktop_t *d) {
	node_t **nodes = NULL;
	const int count = collect_tiled_nodes(d, &nodes);
	const int mc = master_count_clamped(d, count);
	if (count == 0 || mc >= count)
		return false;

	const node_t *target = d->focus && d->focus->client && !ms_client_is_master(d->focus->client) &&
		IS_TILED(d->focus->client) ? d->focus : nodes[mc];
	ms_client_set_master(target->client, true);

	master_stack_state_t *s = ms_state(d);
	if (s != NULL)
		s->count = mc + 1;

	return true;
}

bool master_stack_decrement(desktop_t *d) {
	node_t **nodes = NULL;
	const int count = collect_tiled_nodes(d, &nodes);
	const int mc = master_count_clamped(d, count);
	if (mc == 0)
		return false;

	const node_t *target = d->focus && d->focus->client && ms_client_is_master(d->focus->client) &&
		IS_TILED(d->focus->client) ? d->focus : nodes[mc - 1];
	ms_client_set_master(target->client, false);

	master_stack_state_t *s = ms_state(d);
	if (s != NULL)
		s->count = mc - 1;

	return true;
}

bool master_stack_promote(desktop_t *d) {
	node_t **nodes = NULL;
	const int count = collect_tiled_nodes(d, &nodes);
	const int mc = master_count_clamped(d, count);
	const int focus_index = find_node_index(nodes, count, d ? d->focus : NULL);
	if (focus_index < 0 || ms_client_is_master(nodes[focus_index]->client))
		return false;

	ms_client_set_master(nodes[focus_index]->client, true);

	master_stack_state_t *s = ms_state(d);
	if (s != NULL)
		s->count = mc + 1;

	return true;
}

bool master_stack_demote(desktop_t *d) {
	if (!d || !d->focus || !d->focus->client || !IS_TILED(d->focus->client) ||
		!ms_client_is_master(d->focus->client))
		return false;

	node_t **nodes = NULL;
	const int count = collect_tiled_nodes(d, &nodes);
	const int mc = master_count_clamped(d, count);
	if (mc == 0)
		return false;

	ms_client_set_master(d->focus->client, false);

	master_stack_state_t *s = ms_state(d);
	if (s != NULL)
		s->count = mc - 1;

	return true;
}

void master_stack_set_count(desktop_t *d, const int count) {
	master_stack_state_t *s = ms_state(d);
	if (s != NULL)
		s->count = count < 0 ? 0 : count;
}

bool master_stack_adjust_ratio(desktop_t *d, const float delta) {
	master_stack_state_t *s = ms_state(d);
	if (s == NULL)
		return false;

	float ratio = (s->ratio > 0.0f ? s->ratio : 0.5f) + delta;
	if (ratio < 0.1f)
		ratio = 0.1f;
	if (ratio > 0.9f)
		ratio = 0.9f;
	if (ratio == s->ratio)
		return false;

	s->ratio = ratio;
	return true;
}

void master_stack_set_ratio(desktop_t *d, const float ratio) {
	master_stack_state_t *s = ms_state(d);
	if (s == NULL)
		return;

	s->ratio = ratio < 0.1f ? 0.1f : (ratio > 0.9f ? 0.9f : ratio);
}

master_area_orientation_t master_stack_orientation(desktop_t *d) {
	return ms_orientation(d);
}

void master_stack_set_orientation(desktop_t *d, const master_area_orientation_t orientation) {
	if (d == NULL || orientation < MASTER_LEFT || orientation > MASTER_CENTER)
		return;

	master_stack_state_t *s = ms_state(d);
	if (s == NULL)
		return;

	s->orientation = orientation;
	s->stack_layout = orientation == MASTER_TOP ||
		orientation == MASTER_BOTTOM ? STACK_HORIZONTAL : STACK_VERTICAL;
}

void master_stack_flip_orientation(desktop_t *d) {
	master_stack_state_t *s = ms_state(d);
	if (s == NULL)
		return;

	const master_area_orientation_t orient = s->orientation;
	s->orientation = orient == MASTER_CENTER ? orient : (master_area_orientation_t)((orient + 2) %
		MASTER_CENTER);
}

void master_stack_cycle_orientation(desktop_t *d) {
	if (d == NULL)
		return;
	master_stack_set_orientation(d, (master_area_orientation_t)((ms_orientation(d) + 1) % 5));
}

void master_stack_cycle_stack_layout(desktop_t *d) {
	master_stack_state_t *s = ms_state(d);
	if (s != NULL)
		s->stack_layout = (ms_stack_layout(d) + 1) % 2;
}

static node_t **gather_focused(desktop_t *d, int *out_total, int *out_index) {
	node_t **nodes = NULL;
	const int count = collect_tiled_nodes(d, &nodes);

	int visible = 0;
	for (int i = 0; i < count; i++) {
		if (node_is_invisible(nodes[i]))
			continue;

		if (visible != i)
			nodes[visible] = nodes[i];

		visible++;
	}

	const int index = visible > 0 ? find_node_index(nodes, visible, d ? d->focus : NULL) : -1;
	if (index < 0)
		return NULL;

	*out_total = visible;
	*out_index = index;
	return nodes;
}

static struct wlr_box node_layout_box(const node_t *node) {
	if (node->pending.rectangle.width > 0 && node->pending.rectangle.height > 0)
		return node->pending.rectangle;
	return node->rectangle;
}

static bool aligned_with(const struct wlr_box *source, const struct wlr_box *candidate,
		const direction_t direction) {
	if (direction == DIR_NORTH || direction == DIR_SOUTH)
		return source->x < candidate->x + candidate->width && candidate->x < source->x + source->width;
	return source->y < candidate->y + candidate->height && candidate->y < source->y + source->height;
}

static int directional_target(node_t **nodes, const int count, const int source_index,
		const direction_t direction, const bool wrap) {
	const struct wlr_box source = node_layout_box(nodes[source_index]);
	const int64_t source_x = (int64_t)source.x * 2 + source.width;
	const int64_t source_y = (int64_t)source.y * 2 + source.height;
	int aligned_target = -1;
	int64_t aligned_primary = INT64_MAX, aligned_secondary = INT64_MAX;
	int target = -1;
	int64_t best_primary = INT64_MAX, best_secondary = INT64_MAX;

	for (int i = 0; i < count; i++) {
		if (i == source_index)
			continue;
		struct wlr_box candidate = node_layout_box(nodes[i]);
		const int64_t x = (int64_t)candidate.x * 2 + candidate.width;
		const int64_t y = (int64_t)candidate.y * 2 + candidate.height;
		const int64_t dx = x - source_x;
		const int64_t dy = y - source_y;
		int64_t primary = 0, secondary = 0;
		bool eligible = false;

		switch (direction) {
		case DIR_WEST:
			eligible = dx < 0;
			primary = -dx;
			secondary = llabs(dy);
			break;
		case DIR_SOUTH:
			eligible = dy > 0;
			primary = dy;
			secondary = llabs(dx);
			break;
		case DIR_NORTH:
			eligible = dy < 0;
			primary = -dy;
			secondary = llabs(dx);
			break;
		case DIR_EAST:
			eligible = dx > 0;
			primary = dx;
			secondary = llabs(dy);
			break;
		}

		if (!eligible)
			continue;

		if (primary < best_primary || (primary == best_primary && secondary < best_secondary)) {
			target = i;
			best_primary = primary;
			best_secondary = secondary;
		}

		if (!aligned_with(&source, &candidate, direction))
			continue;
		if (primary < aligned_primary || (primary == aligned_primary && secondary < aligned_secondary)) {
			aligned_target = i;
			aligned_primary = primary;
			aligned_secondary = secondary;
		}
	}

	if (aligned_target >= 0)
		target = aligned_target;

	if (target >= 0 || !wrap)
		return target;

	best_primary = INT64_MAX;
	best_secondary = INT64_MAX;
	for (int i = 0; i < count; i++) {
		if (i == source_index)
			continue;
		const struct wlr_box candidate = node_layout_box(nodes[i]);
		const int64_t x = (int64_t)candidate.x * 2 + candidate.width;
		const int64_t y = (int64_t)candidate.y * 2 + candidate.height;
		int64_t primary, secondary;

		if (direction == DIR_WEST || direction == DIR_EAST) {
			primary = direction == DIR_WEST ? -x : x;
			secondary = llabs(y - source_y);
		} else {
			primary = direction == DIR_NORTH ? -y : y;
			secondary = llabs(x - source_x);
		}

		if (primary < best_primary || (primary == best_primary && secondary < best_secondary)) {
			target = i;
			best_primary = primary;
			best_secondary = secondary;
		}
	}
	return target;
}

bool master_stack_focus(desktop_t *d, const direction_t direction) {
	node_t **nodes = NULL;
	int count = 0;
	int index = -1;
	nodes = gather_focused(d, &count, &index);
	if (!nodes)
		return false;

	const int target = directional_target(nodes, count, index, direction, settings.focus_wrapping);
	node_t *target_node = target >= 0 ? nodes[target] : NULL;
	if (target_node != NULL) {
		d->focus = target_node;
		if (d->output)
			focus_node(d->output, d, target_node);
	}
	return target_node != NULL;
}

bool master_stack_swap(output_t *m, desktop_t *d, const direction_t direction) {
	node_t **nodes = NULL;
	int count = 0;
	int index = -1;
	nodes = gather_focused(d, &count, &index);
	if (!nodes)
		return false;

	const int target = directional_target(nodes, count, index, direction, settings.focus_wrapping);
	if (target < 0)
		return false;

	client_t *focused = nodes[index]->client;
	client_t *other = nodes[target]->client;
	master_stack_client_t *focused_state = ms_client(focused);
	master_stack_client_t *other_state = ms_client(other);
	if (focused_state == NULL || other_state == NULL)
		return false;

	const uint64_t order = focused_state->order;
	const bool is_master = focused_state->master;
	focused_state->order = other_state->order;
	focused_state->master = other_state->master;
	other_state->order = order;
	other_state->master = is_master;

	arrange(m, d, true);
	return true;
}

static master_stack_client_t *column_divider(desktop_t *d, node_t *n, bool top) {
	master_stack_client_t *slot = n ? ms_client(n->client) : NULL;
	if (!slot || !top)
		return slot && slot->below ? slot : NULL;
	if (!slot->above)
		return NULL;

	node_t **nodes = NULL;
	const int count = ms_collect_nodes(d, &nodes);
	master_stack_client_t *upper = NULL;
	for (int i = 0; i < count; i++) {
		if (ms_client_order(nodes[i]->client) == slot->above) {
			upper = ms_client(nodes[i]->client);
			break;
		}
	}
	return upper && upper->below == slot->order ? upper : NULL;
}

static bool master_stack_resize(output_t *m, desktop_t *d, const direction_t dir,
		const double delta) {
	if (d == NULL)
		return false;

	const bool horizontal = dir == DIR_WEST || dir == DIR_EAST;
	const master_area_orientation_t orientation = ms_orientation(d);
	const bool horizontal_split = orientation == MASTER_LEFT || orientation == MASTER_RIGHT ||
		orientation == MASTER_CENTER;

	if (!horizontal && m && d->focus && d->focus->client && IS_TILED(d->focus->client)) {
		master_stack_client_t *slot = column_divider(d, d->focus, false);
		if (!slot)
			slot = column_divider(d, d->focus, true);
		if (slot) {
			const int offset = slot->offset + (int)(delta * m->usable_area.height);
			slot->offset = CLAMP(offset, slot->min_offset, slot->max_offset);
			arrange(m, d, true);
			return true;
		}
	}
	if (horizontal != horizontal_split)
		return true;

	const double amount = orientation == MASTER_RIGHT || orientation == MASTER_BOTTOM ? -delta : delta;
	if (master_stack_adjust_ratio(d, (float)amount))
		arrange(m, d, true);

	return true;
}

static int master_stack_node_index(desktop_t *d, const node_t *n, int *out_count, int *out_mc) {
	node_t **nodes = NULL;
	const int count = collect_tiled_nodes(d, &nodes);
	const int index = find_node_index(nodes, count, n);

	if (out_count != NULL)
		*out_count = count;
	if (out_mc != NULL)
		*out_mc = master_count_clamped(d, count);
	return index;
}

static bool master_stack_resize_edges(const desktop_t *d, const node_t *n, uint32_t *edges) {
	if (edges == NULL)
		return false;

	*edges = 0;
	if (d == NULL || n == NULL || n->client == NULL || !IS_TILED(n->client))
		return true;

	int count = 0, mc = 0;
	const int index = master_stack_node_index((desktop_t *)d, n, &count, &mc);
	const int sc = count - mc;
	if (index < 0)
		return true;

	const master_area_orientation_t orientation = ms_effective_orientation((desktop_t *)d, sc);
	const bool master = index < mc;
	if (mc > 0 && sc > 0)
		switch (orientation) {
		case MASTER_LEFT:
			*edges = master ? WLR_EDGE_RIGHT : WLR_EDGE_LEFT;
		break;
	case MASTER_RIGHT:
		*edges = master ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT;
		break;
	case MASTER_TOP:
		*edges = master ? WLR_EDGE_BOTTOM : WLR_EDGE_TOP;
		break;
	case MASTER_BOTTOM:
		*edges = master ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM;
		break;
	case MASTER_CENTER:
		if (master) {
			*edges = WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
		} else {
			*edges = ((index - mc) % 2) == 0 ? WLR_EDGE_RIGHT : WLR_EDGE_LEFT;
		}
		break;
	}

	const master_stack_client_t *slot = ms_client(n->client);
	if (slot && slot->above)
		*edges |= WLR_EDGE_TOP;
	if (slot && slot->below)
		*edges |= WLR_EDGE_BOTTOM;
	return true;
}

static bool master_stack_pointer_resize_begin(output_t *m, desktop_t *d, node_t *n,
		const uint32_t edges) {
	if (d == NULL || n == NULL || n->client == NULL || !IS_TILED(n->client) || edges == 0)
		return false;

	master_stack_state_t *s = ms_state(d);
	if (s == NULL)
		return false;

	s->drag_extent = 0.0;
	s->drag_divider = 0;
	if (edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
		master_stack_client_t *slot = column_divider(d, n, edges & WLR_EDGE_TOP);
		if (slot) {
			s->drag_divider = slot->order;
			s->drag_offset = slot->offset;
			if (!(edges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)))
				return true;
		}
	}

	int count = 0, mc = 0;
	const int index = master_stack_node_index(d, n, &count, &mc);
	const int sc = count - mc;
	if (index < 0 || mc <= 0 || sc <= 0)
		return false;

	const master_area_orientation_t orientation = ms_effective_orientation(d, sc);
	const bool master = index < mc;
	int sign = (orientation == MASTER_RIGHT || orientation == MASTER_BOTTOM) ? -1 : 1;
	if (orientation == MASTER_CENTER) {
		if (master)
			sign = (edges & WLR_EDGE_RIGHT) != 0 ? 2 : -2;
		else
			sign = ((index - mc) % 2) == 0 ? -2 : 2;
	}

	const int gap = compute_window_gap(d);
	const output_t *out = n->output != NULL ? n->output : m;
	const struct wlr_box rect = master_stack_inner_rect(out != NULL ? out->usable_area : (struct
		wlr_box){0}, gap);
	const int gap_count = orientation == MASTER_CENTER ? 2 : 1;
	const double span = (orientation != MASTER_TOP &&
		orientation != MASTER_BOTTOM) ? (double)rect.width : (double)rect.height;
	double extent = span - (double)gap * gap_count;
	if (extent < 1.0)
		extent = 1.0;

	s->drag_initial_ratio = ms_ratio(d);
	s->drag_extent = extent;
	s->drag_sign = sign;
	return true;
}

static bool master_stack_pointer_resize_update(output_t *m, desktop_t *d, node_t *n,
		const double delta) {
	(void)m;
	if (d == NULL)
		return false;

	master_stack_state_t *s = ms_state(d);
	if (s == NULL)
		return false;

	if (s->drag_divider && n && n->client) {
		// Corner drags pass the horizontal delta to the layout callback.
		const double dy = s->drag_extent > 0 && server.cursor ? server.cursor->y - server.grab_y : delta;
		master_stack_client_t *slot = column_divider(d, n, ms_client_order(n->client) != s->drag_divider);
		if (slot && slot->order == s->drag_divider)
			slot->offset = CLAMP((int)(s->drag_offset + dy), slot->min_offset, slot->max_offset);
	}
	if (s->drag_extent <= 0.0)
		return s->drag_divider != 0;
	double ratio = s->drag_initial_ratio + (double)s->drag_sign * delta / s->drag_extent;
	ratio = CLAMP(ratio, 0.1, 0.9);
	s->ratio = (float)ratio;
	return true;
}

static const str_pair_t orientation_values[] = {
	{"left", MASTER_LEFT},
	{"right", MASTER_RIGHT},
	{"top", MASTER_TOP},
	{"bottom", MASTER_BOTTOM},
	{"down", MASTER_BOTTOM},
	{"center", MASTER_CENTER},
	IPC_ENUM_END,
};

static bool ms_target(ipc_args_t *a, output_t **mon, desktop_t **desk) {
	return layout_command_target(a, false, mon, desk);
}

static void ms_cycle_orientation(ipc_args_t *a) {
	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_cycle_orientation(d);
	layout_command_commit(a, m, d, "Orientation cycled\n");
}

static void ms_cmd_orientation(ipc_args_t *a) {
	long orientation;
	if (!ipc_enum(a, "orientation", orientation_values, &orientation))
		return;

	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_set_orientation(d, (master_area_orientation_t)orientation);
	layout_command_commit(a, m, d, "Orientation set\n");
}

static void ms_cycle_stack_layout(ipc_args_t *a) {
	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_cycle_stack_layout(d);
	layout_command_commit(a, m, d, "Stack layout cycled\n");
}

static void ms_inc(ipc_args_t *a) {
	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_increment(d);
	layout_command_commit(a, m, d, "Master added\n");
}

static void ms_dec(ipc_args_t *a) {
	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_decrement(d);
	layout_command_commit(a, m, d, "master removed\n");
}

static void ms_flip(ipc_args_t *a) {
	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_flip_orientation(d);
	layout_command_commit(a, m, d, "orientation flipped\n");
}

static void ms_promote(ipc_args_t *a) {
	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	if (!master_stack_promote(d)) {
		ipc_fail(a, "Focus a secondary tiled window\n");
		return;
	}

	layout_command_commit(a, m, d, "focused window promoted\n");
}

static void ms_demote(ipc_args_t *a) {
	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	if (!master_stack_demote(d)) {
		ipc_fail(a, "Focus a master tiled window\n");
		return;
	}

	layout_command_commit(a, m, d, "Focused window demoted\n");
}

static void ms_set_count(ipc_args_t *a) {
	int count;
	if (!ipc_int(a, "count", 0, INT_MAX, &count))
		return;

	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_set_count(d, count);
	layout_command_commit(a, m, d, "Master count set\n");
}

static void ms_set_ratio(ipc_args_t *a) {
	float ratio;
	if (!ipc_float(a, "ratio", 0.1f, 0.9f, &ratio))
		return;

	output_t *m;
	desktop_t *d;
	if (!ms_target(a, &m, &d))
		return;

	master_stack_set_ratio(d, ratio);
	layout_command_commit(a, m, d, "Ratio set\n");
}

static const command_t master_stack_commands[] = {
	{"cycle_orientation", "layout master_stack cycle_orientation", ms_cycle_orientation},
	{"orientation", "layout master_stack orientation <left|right|top|bottom|center>",
		ms_cmd_orientation},
	{"cycle_stack_layout", "layout master_stack cycle_stack_layout", ms_cycle_stack_layout},
	{"inc", "layout master_stack inc", ms_inc},
	{"dec", "layout master_stack dec", ms_dec},
	{"flip", "layout master_stack flip", ms_flip},
	{"promote", "layout master_stack promote", ms_promote},
	{"demote", "layout master_stack demote", ms_demote},
	{"set_count", "layout master_stack set_count <count>", ms_set_count},
	{"set_ratio", "layout master_stack set_ratio <0.1-0.9>", ms_set_ratio},
	{NULL, NULL, NULL},
};

const layout_impl_t master_stack_impl = {
	.name = "master_stack",
	.arrange = master_stack_arrange,
	.on_focus = NULL,
	.focus = master_stack_focus,
	.swap = master_stack_swap,
	.enter = NULL,
	.leave = NULL,
	.client_created = master_stack_client_created,
	.init_client = NULL,
	.client_mapped = NULL,
	.client_unmapped = NULL,
	.focus_after_unmap = NULL,
	.on_client_state = NULL,
	.apply_rules = NULL,
	.resize = master_stack_resize,
	.places_floating = NULL,
	.wants_visible = NULL,
	.borderless = NULL,
	.reports_maximized = NULL,
	.window_gap = NULL,
	.resize_edges = master_stack_resize_edges,
	.pointer_resize_begin = master_stack_pointer_resize_begin,
	.pointer_resize_update = master_stack_pointer_resize_update,
	.focus_scroll_distance = NULL,
	.pan_fingers = NULL,
	.pan_update = NULL,
	.pan_end = NULL,
	.commands = master_stack_commands,
	.single_visible = false,
};
