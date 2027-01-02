#include "layout/layout.h"
#include "layout/scroller.h"
#include "layout/scroller_internal.h"
#include "layout/scroller_view.h"
#include "rule.h"
#include "tree.h"
#include "view.h"
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>

typedef struct scroller_tile_t {
	client_t *client;
	scroller_window_height_t height;
	struct wlr_box rect;
} scroller_tile_t;

typedef struct scroller_column_t {
	scroller_tile_t *tiles;
	int tile_count, capacity, active_tile_idx;
	scroller_size_t width;
	scroller_size_t saved_width;
	double resolved_width;
} scroller_column_t;

typedef struct scroller_state_t {
	scroller_column_t *columns;
	int column_count, capacity, active_column_idx;
	double view_offset;
	double applied_view_pos;
	bool applied_view_valid;
	struct wlr_box working_area;
	double gap;
	bool activate_prev_column_on_removal;
	scroller_size_t default_column_width;
	int drag_col;
	double drag_initial_width;
	// reusable buffers
	double *view_widths, *view_xs, *layout_widths, *col_xs, *tile_heights;
	int view_widths_cap, view_xs_cap, layout_widths_cap, col_xs_cap, tile_heights_cap;
} scroller_state_t;

// the desktop's scroller state
static scroller_state_t *scroller_state(const desktop_t *d) {
	if (d == NULL)
		return NULL;
	return layout_state_peek(d, LAYOUT_SCROLLER);
}

static void scroller_state_destroy(void *data) {
	scroller_state_t *s = data;
	if (s == NULL)
		return;
	for (int i = 0; i < s->column_count; i++)
		free(s->columns[i].tiles);
	free(s->columns);
	free(s->view_widths);
	free(s->view_xs);
	free(s->layout_widths);
	free(s->col_xs);
	free(s->tile_heights);
	free(s);
}

static bool scroller_scratch_reserve(double **buf, int *cap, const int need) {
	if (need <= 0 || *cap >= need)
		return true;

	int new_cap = *cap > 0 ? *cap * 2 : 8;
	if (new_cap < need)
		new_cap = need;
	double *p = realloc(*buf, (size_t)new_cap * sizeof(*p));
	if (p == NULL)
		return false;
	*buf = p;
	*cap = new_cap;
	return true;
}

// creates the desktop's scroller state with defaults
static scroller_state_t *scroller_state_create(desktop_t *d) {
	scroller_state_t *s = layout_state_get(d, LAYOUT_SCROLLER, sizeof(*s), scroller_state_destroy);
	if (s != NULL) {
		s->default_column_width = scroller_config.default_column_width;
		s->drag_col = -1;
	}
	return s;
}

// the desktop's scroller state, created with defaults when it does not exist
static scroller_state_t *scroller_state_ensure(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	return s != NULL ? s : scroller_state_create(d);
}

// per-client column width requested by a rule
typedef struct {
	float proportion;
	float proportion_single;
} scroller_client_rules_t;

static bool scroller_client_in_tree(const desktop_t *d, const client_t *c) {
	if (d == NULL || d->root == NULL || c == NULL)
		return false;

	FOR_EACH_LEAF(n, d->root)
		if (n->client == c)
			return true;

	return false;
}

// the width a rule asks this client's column to start at, 0 when it sets none
static double scroller_client_rule_width(const client_t *c) {
	const scroller_client_rules_t *rules = client_layout_state_peek(c, LAYOUT_SCROLLER);
	if (rules == NULL)
		return 0.0;

	// a client that gets a column to itself is alone in it
	const float proportion = rules->proportion_single > 0.0f ? rules->proportion_single :
		rules->proportion;
	return proportion > 0.0f ? CLAMP((double)proportion, 0.1, 1.0) : 0.0;
}

static void scroller_apply_rules(client_t *c, const rule_consequence_t *rule) {
	if (c == NULL || rule == NULL)
		return;
	if (!(rule->has & (RULE_TYPE_SCROLLER_PROPORTION | RULE_TYPE_SCROLLER_PROPORTION_SINGLE)))
		return;

	scroller_client_rules_t *rules = client_layout_state_get(c, LAYOUT_SCROLLER, sizeof(*rules), NULL);
	if (rules == NULL)
		return;

	if (rule->has & RULE_TYPE_SCROLLER_PROPORTION)
		rules->proportion = rule->scroller_proportion;
	if (rule->has & RULE_TYPE_SCROLLER_PROPORTION_SINGLE)
		rules->proportion_single = rule->scroller_proportion_single;
}

static scroller_tile_t *tile_grow(scroller_column_t *col) {
	if (col->tile_count >= col->capacity) {
		const int new_cap = col->capacity ? col->capacity * 2 : 4;
		scroller_tile_t *t = realloc(col->tiles, (size_t)new_cap * sizeof(*t));
		if (!t)
			return NULL;
		col->tiles = t;
		col->capacity = new_cap;
	}
	return &col->tiles[col->tile_count];
}

static scroller_column_t *column_grow(scroller_state_t *s) {
	if (s->column_count >= s->capacity) {
		const int new_cap = s->capacity ? s->capacity * 2 : 4;
		scroller_column_t *c = realloc(s->columns, (size_t)new_cap * sizeof(*c));
		if (!c)
			return NULL;
		s->columns = c;
		s->capacity = new_cap;
	}
	return &s->columns[s->column_count];
}

void scroller_leave(output_t *m, desktop_t *d) {
	(void)m;
	if (d == NULL)
		return;

	layout_state_drop(d, LAYOUT_SCROLLER);
}

static bool scroller_tile_shown(const scroller_tile_t *t) {
	if (t == NULL || t->client == NULL)
		return false;

	if (t->client->flags.minimized)
		return false;

	node_t *n = client_get_node(t->client);
	if (n != NULL && (n->hidden || node_is_detached(n)))
		return false;

	return true;
}

static bool scroller_column_shown(const scroller_column_t *col) {
	for (int j = 0; j < col->tile_count; j++)
		if (scroller_tile_shown(&col->tiles[j]))
			return true;

	return false;
}

static double resolve_size(scroller_size_t size, double gap, double area) {
	switch (size.type) {
	case SCROLLER_SIZE_FIXED:
		return MAX(1.0, size.value);
	case SCROLLER_SIZE_PROPORTION:
		return MAX(1.0, (area - gap) * size.value - gap);
	}
	return 1.0;
}

static struct wlr_box scroller_working_area(struct wlr_box available) {
	const int left = MAX(0, scroller_config.strut_left);
	const int right = MAX(0, scroller_config.strut_right);
	const int top = MAX(0, scroller_config.strut_top);
	const int bottom = MAX(0, scroller_config.strut_bottom);

	return (struct wlr_box){
		.x = available.x + left,
		.y = available.y + top,
		.width = MAX(1, available.width - left - right),
		.height = MAX(1, available.height - top - bottom),
	};
}

static void scroller_resolve_widths(scroller_state_t *s, double gap, double area_w) {
	for (int i = 0; i < s->column_count; i++) {
		if (!scroller_column_shown(&s->columns[i])) {
			s->columns[i].resolved_width = 0.0;
			continue;
		}

		s->columns[i].resolved_width = resolve_size(s->columns[i].width, gap, area_w);
	}
}

static int scroller_camera_column(scroller_state_t *s) {
	if (s->active_column_idx >= 0 && s->active_column_idx < s->column_count &&
		scroller_column_shown(&s->columns[s->active_column_idx]))
		return s->active_column_idx;

	for (int dist = 1; dist < s->column_count; dist++) {
		const int right = s->active_column_idx + dist;
		if (right < s->column_count && scroller_column_shown(&s->columns[right]))
			return right;

		const int left = s->active_column_idx - dist;
		if (left >= 0 && scroller_column_shown(&s->columns[left]))
			return left;
	}

	return s->active_column_idx;
}

static bool scroller_view_setup(scroller_state_t *s, scroller_view_t *v) {
	if (s == NULL || s->column_count <= 0)
		return false;

	scroller_resolve_widths(s, s->gap, s->working_area.width);

	if (!scroller_scratch_reserve(&s->view_widths, &s->view_widths_cap,
		s->column_count) || !scroller_scratch_reserve(&s->view_xs, &s->view_xs_cap, s->column_count + 1))
		return false;

	v->column_count = s->column_count;
	v->gap = s->gap;
	v->view_width = (double)s->working_area.width;
	if (v->view_width <= 1.0)
		v->view_width = 1.0;
	v->widths = s->view_widths;
	v->xs = s->view_xs;

	for (int i = 0; i < s->column_count; i++)
		v->widths[i] = s->columns[i].resolved_width;

	scroller_view_layout(v->widths, s->column_count, s->gap, v->xs, v->widths);
	return true;
}

static bool scroller_is_centering(const scroller_state_t *s) {
	return scroller_config.center_focused_column == SCROLLER_CENTER_ALWAYS ||
		(scroller_config.always_center_single_column && s->column_count <= 1);
}

static double scroller_view_offset_for_column(const scroller_state_t *s, const scroller_view_t *v,
		const double cur_x, const int idx, const int prev_idx) {
	const double col_x = v->xs[idx], col_w = v->widths[idx];

	if (scroller_is_centering(s))
		return scroller_view_offset_centered(v, cur_x, col_x, col_w);

	if (scroller_config.center_focused_column == SCROLLER_CENTER_ON_OVERFLOW && prev_idx >= 0 &&
			prev_idx != idx) {
		const int src_idx = prev_idx > idx ? MIN(idx + 1, s->column_count - 1) : MAX(idx - 1, 0);
		const double src_x = v->xs[src_idx], src_w = v->widths[src_idx];

		double span = src_x < col_x ? col_x - src_x + col_w : src_x - col_x + src_w;
		span += v->gap * 2.0;

		if (span > v->view_width)
			return scroller_view_offset_centered(v, cur_x, col_x, col_w);
	}

	return scroller_view_offset_fit(v, cur_x, col_x, col_w);
}

static void scroller_recenter_view(scroller_state_t *s, int prev_idx) {
	scroller_view_t v;
	if (!scroller_view_setup(s, &v))
		return;

	const int idx = scroller_camera_column(s);
	if (idx >= 0 && idx < s->column_count) {
		if (prev_idx < 0 || prev_idx >= s->column_count || prev_idx == idx)
			prev_idx = idx;

		double cur_x = v.xs[prev_idx] + s->view_offset;
		s->view_offset = scroller_view_offset_for_column(s, &v, cur_x, idx, prev_idx);
	}
}

// keep active column in view after width changes
static void scroller_recenter_active_column(scroller_state_t *s) {
	if (s == NULL || s->column_count <= 0)
		return;

	scroller_recenter_view(s, scroller_camera_column(s));
}

static bool find_tile(scroller_state_t *s, const client_t *c, int *out_col_idx, int *out_tile_idx) {
	for (int i = 0; i < s->column_count; i++) {
		for (int j = 0; j < s->columns[i].tile_count; j++) {
			if (s->columns[i].tiles[j].client == c) {
				if (out_col_idx)
					*out_col_idx = i;
				if (out_tile_idx)
					*out_tile_idx = j;
				return true;
			}
		}
	}
	return false;
}

bool scroller_is_active(const desktop_t *d) {
	return d != NULL && d->layout == LAYOUT_SCROLLER && scroller_state(d) != NULL;
}

bool scroller_has_tile(const desktop_t *d, const client_t *c) {
	scroller_state_t *s = scroller_state(d);
	return s != NULL && c != NULL && find_tile(s, c, NULL, NULL);
}

double scroller_column_width(const desktop_t *d, const client_t *c) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || c == NULL)
		return 0.0;

	int col;
	if (!find_tile(s, c, &col, NULL))
		return 0.0;
	return s->columns[col].width.value;
}

static bool scroller_drag_column(scroller_state_t *s, const int col, const double delta_x,
		const double initial_width_hint) {
	if (s == NULL || col < 0 || col >= s->column_count)
		return false;

	const double area_w = MAX(1.0, (double)s->working_area.width);
	const double gap = s->gap > 0.0 ? s->gap : 0.0;

	// resolve against width of drag started from
	double initial_width = initial_width_hint;
	if (!(initial_width > 0.0))
		initial_width = resolve_size(s->columns[col].width, gap, area_w);

	const double usable = MAX(1.0, area_w - gap);
	double prop = (initial_width + delta_x + gap) / usable;
	prop = CLAMP(prop, 0.1, 1.0);

	s->columns[col].width.type = SCROLLER_SIZE_PROPORTION;
	s->columns[col].width.value = prop;
	scroller_recenter_active_column(s);
	return true;
}

bool scroller_resize_column_drag(desktop_t *d, const client_t *c, const double delta_x,
		const double initial_width_hint) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || s->column_count == 0 || c == NULL)
		return false;

	int col;
	if (!find_tile(s, c, &col, NULL))
		return false;

	return scroller_drag_column(s, col, delta_x, initial_width_hint);
}

void scroller_set_default_column_width(const desktop_t *d, const scroller_size_t size) {
	scroller_state_t *s = scroller_state(d);
	if (s != NULL)
		s->default_column_width = size;
}

double scroller_scroll_amount_to_activate(const desktop_t *d, const client_t *c) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || c == NULL)
		return 0.0;

	if (s->column_count == 0)
		return 0.0;

	int col_idx;
	if (!find_tile(s, c, &col_idx, NULL))
		return 0.0;

	if (col_idx == s->active_column_idx)
		return 0.0;

	scroller_view_t v;
	if (!scroller_view_setup(s, &v))
		return 0.0;

	const int prev_idx = CLAMP(s->active_column_idx, 0, s->column_count - 1);
	const double cur_x = v.xs[prev_idx] + s->view_offset;
	const double new_offset = scroller_view_offset_for_column(s, &v, cur_x, col_idx, prev_idx);
	return fabs((cur_x - v.xs[col_idx]) - new_offset) / v.view_width;
}

static int create_column(scroller_state_t *s, client_t *client, bool activate) {
	scroller_column_t *col = column_grow(s);
	if (!col)
		return -1;

	memset(col, 0, sizeof(*col));
	col->width = s->default_column_width;
	col->active_tile_idx = 0;

	const double rule_width = scroller_client_rule_width(client);
	if (rule_width > 0.0)
		col->width = (scroller_size_t){
			SCROLLER_SIZE_PROPORTION,
			rule_width
		};

	scroller_tile_t *t = tile_grow(col);
	if (!t)
		return -1;
	memset(t, 0, sizeof(*t));
	t->client = client;
	t->height.type = SCROLLER_HEIGHT_AUTO;
	t->height.value = 1.0;

	col->tile_count = 1;

	const int idx = s->column_count;
	s->column_count = idx + 1;

	if (activate) {
		s->active_column_idx = idx;
	}

	return idx;
}

bool scroller_add_tile(desktop_t *d, client_t *client, const bool activate) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || client == NULL || !IS_TILED(client))
		return false;

	// if client is already tracked, do nothing
	if (find_tile(s, client, NULL, NULL))
		return true;

	int num_tiled = 0;
	for (int i = 0; i < s->column_count; i++)
		num_tiled += s->columns[i].tile_count;

	// create first column
	if (num_tiled == 0)
		return create_column(s, client, activate) >= 0;

	int insert_col = s->active_column_idx + 1;
	if (insert_col > s->column_count)
		insert_col = s->column_count;

	// shift columns right to make room at insert_col
	if (!column_grow(s))
		return false;

	memmove(&s->columns[insert_col + 1], &s->columns[insert_col],
		(size_t)(s->column_count - insert_col) * sizeof(scroller_column_t));
	s->column_count++;

	scroller_column_t *new_col = &s->columns[insert_col];
	memset(new_col, 0, sizeof(*new_col));
	new_col->width = s->default_column_width;
	new_col->active_tile_idx = 0;
	new_col->tiles = NULL;
	new_col->tile_count = 0;
	new_col->capacity = 0;

	scroller_tile_t *t = tile_grow(new_col);
	if (!t) {
		// roll back empty column
		memmove(&s->columns[insert_col], &s->columns[insert_col + 1],
			(size_t)(s->column_count - insert_col - 1) * sizeof(scroller_column_t));
		s->column_count--;
		return false;
	}
	memset(t, 0, sizeof(*t));
	t->client = client;
	t->height.type = SCROLLER_HEIGHT_AUTO;
	t->height.value = 1.0;
	new_col->tile_count = 1;

	// adjust active_column_idx
	if (activate) {
		const int prev = s->active_column_idx;
		s->active_column_idx = insert_col;
		s->activate_prev_column_on_removal = true;
		if (prev != insert_col && s->working_area.width > 0)
			scroller_recenter_view(s, prev);
	} else if (s->active_column_idx >= insert_col)
		s->active_column_idx++;

	const double rule_width = scroller_client_rule_width(client);
	if (rule_width > 0.0)
		new_col->width = (scroller_size_t){
			SCROLLER_SIZE_PROPORTION,
			rule_width
		};

	return true;
}

static bool scroller_insert_tile(scroller_column_t *col, const int idx, client_t *client) {
	if (col == NULL || client == NULL || idx < 0 || idx > col->tile_count)
		return false;

	if (!tile_grow(col))
		return false;

	scroller_tile_t tile = {0};
	tile.client = client;
	tile.height.type = SCROLLER_HEIGHT_AUTO;
	tile.height.value = 1.0;

	memmove(&col->tiles[idx + 1], &col->tiles[idx],
		(size_t)(col->tile_count - idx) * sizeof(scroller_tile_t));
	col->tiles[idx] = tile;
	col->tile_count++;
	return true;
}

static int scroller_insert_column(scroller_state_t *s, const int pos, client_t *client,
		scroller_size_t width) {
	if (s == NULL || client == NULL)
		return -1;

	scroller_column_t col = {0};
	col.width = width;
	if (!tile_grow(&col))
		return -1;

	col.tiles[0].client = client;
	col.tiles[0].height.type = SCROLLER_HEIGHT_AUTO;
	col.tiles[0].height.value = 1.0;
	col.tile_count = 1;
	col.active_tile_idx = 0;

	if (!column_grow(s)) {
		free(col.tiles);
		return -1;
	}

	const int insert = CLAMP(pos, 0, s->column_count);
	memmove(&s->columns[insert + 1], &s->columns[insert],
		(size_t)(s->column_count - insert) * sizeof(scroller_column_t));
	s->columns[insert] = col;
	s->column_count++;
	return insert;
}

// keeps scroller columns in sync with tiled leaves of desktop
static void scroller_reconcile_tiles(scroller_state_t *s, desktop_t *d) {
	if (s == NULL || d == NULL)
		return;

	for (int i = s->column_count - 1; i >= 0; i--) {
		for (int j = s->columns[i].tile_count - 1; j >= 0; j--) {
			client_t *c = s->columns[i].tiles[j].client;
			if (c != NULL && c->view != NULL && c->view->node != NULL && scroller_client_in_tree(d, c))
				continue;

			if (c != NULL)
				scroller_remove_tile(d, c, NULL);
		}
	}

	if (d->root != NULL) {
		FOR_EACH_LEAF(n, d->root) {
			client_t *c = n->client;
			if (c == NULL || !scroller_is_tiled(c))
				continue;
			if (!find_tile(s, c, NULL, NULL))
				scroller_add_tile(d, c, false);
		}
	}

	if (s->column_count == 0) {
		s->active_column_idx = 0;
		s->activate_prev_column_on_removal = false;
	} else if (s->active_column_idx >= s->column_count) {
		s->active_column_idx = s->column_count - 1;
	} else if (s->active_column_idx < 0) {
		s->active_column_idx = 0;
	}
}

bool scroller_add_tile_to_column(desktop_t *d, client_t *client, const int col_idx,
		const bool activate) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || client == NULL)
		return false;
	if (col_idx < 0 || col_idx >= s->column_count)
		return false;

	if (find_tile(s, client, NULL, NULL))
		return true;

	scroller_column_t *col = &s->columns[col_idx];

	scroller_tile_t *t = tile_grow(col);
	if (!t)
		return false;
	memset(t, 0, sizeof(*t));
	t->client = client;
	t->height.type = SCROLLER_HEIGHT_AUTO;
	t->height.value = 1.0;

	col->tile_count++;
	if (activate) {
		col->active_tile_idx = col->tile_count - 1;
		const int prev = s->active_column_idx;
		s->active_column_idx = col_idx;
		if (prev != col_idx && s->working_area.width > 0)
			scroller_recenter_view(s, prev);
	}

	return true;
}

void scroller_remove_tile(desktop_t *d, client_t *client, const output_t *m) {
	(void)m;
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || client == NULL)
		return;

	int col_idx, tile_idx;
	if (!find_tile(s, client, &col_idx, &tile_idx))
		return;

	// keep last arranged view position
	const bool have_old_view = s->applied_view_valid;
	const double old_view_pos = s->applied_view_pos;

	scroller_column_t *col = &s->columns[col_idx];

	// shift tiles left
	memmove(&col->tiles[tile_idx], &col->tiles[tile_idx + 1],
		(size_t)(col->tile_count - tile_idx - 1) * sizeof(scroller_tile_t));
	col->tile_count--;

	// fix active_tile_idx
	if (col->tile_count == 0) {
		free(col->tiles);
		col->tiles = NULL;
		col->capacity = 0;

		memmove(&s->columns[col_idx], &s->columns[col_idx + 1],
			(size_t)(s->column_count - col_idx - 1) * sizeof(scroller_column_t));
		s->column_count--;

		// fix active_column_idx
		if (s->column_count == 0) {
			s->active_column_idx = 0;
			s->activate_prev_column_on_removal = false;
			s->applied_view_valid = false;
			return;
		}
		if (col_idx == s->active_column_idx) {
			// active column was removed
			if (s->activate_prev_column_on_removal && s->active_column_idx > 0) {
				// activate previous column
				s->active_column_idx--;
			} else {
				// activate next column
				if (s->active_column_idx >= s->column_count)
					s->active_column_idx = s->column_count - 1;
			}
			s->activate_prev_column_on_removal = false;
		} else if (col_idx < s->active_column_idx) {
			s->active_column_idx--;
		}

		if (have_old_view && s->column_count > 0) {
			scroller_view_t newv;
			if (scroller_view_setup(s, &newv)) {
				const int new_cam = CLAMP(scroller_camera_column(s), 0, s->column_count - 1);
				s->view_offset = scroller_view_offset_for_column(s, &newv, old_view_pos, new_cam, new_cam);
				scroller_view_offset_clamp(&newv, newv.xs[new_cam], &s->view_offset);
			}
		}
	} else {
		if (tile_idx < col->active_tile_idx)
			col->active_tile_idx--;
		else if (tile_idx == col->active_tile_idx && col->active_tile_idx >= col->tile_count)
			col->active_tile_idx = col->tile_count - 1;
	}
}

static void populate_from_tree(scroller_state_t *s, desktop_t *d) {
	if (!d->root)
		return;

	int num_tiled = 0;
	FOR_EACH_LEAF(n, d->root)
		if (n->client && scroller_is_tiled(n->client))
			num_tiled++;

	if (num_tiled == 0)
		return;

	FOR_EACH_LEAF(n, d->root) {
		if (!n->client || !scroller_is_tiled(n->client))
			continue;
		scroller_add_tile(d, n->client, false);
	}

	// activate the currently focused window
	if (d->focus && d->focus->client) {
		int col, tile;
		if (find_tile(s, d->focus->client, &col, &tile)) {
			s->active_column_idx = col;
			s->columns[col].active_tile_idx = tile;
		}
	}
}

// resolves the height and local y of every tile in the column
static bool scroller_layout_column(scroller_state_t *s, scroller_column_t *col, const int gap,
		const double area_h) {
	if (col->tile_count == 0)
		return true;

	int shown_count = 0;
	double total_weight = 0.0;
	double fixed_h = 0.0;

	for (int j = 0; j < col->tile_count; j++) {
		if (!scroller_tile_shown(&col->tiles[j]))
			continue;

		shown_count++;
		if (col->tiles[j].height.type == SCROLLER_HEIGHT_FIXED) {
			fixed_h += MAX(1.0, col->tiles[j].height.value);
		} else if (col->tiles[j].height.type == SCROLLER_HEIGHT_PROPORTION) {
			// proportions are absolute, so they are not part of the leftover pool
			fixed_h += resolve_size((scroller_size_t){
				SCROLLER_SIZE_PROPORTION,
				col->tiles[j].height.value
			}, (double)gap, area_h);
		} else {
			total_weight += col->tiles[j].height.value;
		}
	}

	if (shown_count == 0)
		return true;

	const double gaps_total = (double)gap * (shown_count + 1);
	// height left for tiles after the gaps
	const double avail_h = MAX(0.0, area_h - gaps_total);

	// distribute auto height
	if (!scroller_scratch_reserve(&s->tile_heights, &s->tile_heights_cap, col->tile_count))
		return false;
	double *tile_heights = s->tile_heights;

	// fixed and proportion heights shrink together when they do not fit
	const double fixed_scale = fixed_h > avail_h && fixed_h > 0.0 ? avail_h / fixed_h : 1.0;
	const double auto_avail = MAX(0.0, avail_h - MIN(fixed_h, avail_h));
	const double total_weight_safe = total_weight > 0.0 ? total_weight : 1.0;
	for (int j = 0; j < col->tile_count; j++) {
		if (!scroller_tile_shown(&col->tiles[j]))
			continue;

		if (col->tiles[j].height.type == SCROLLER_HEIGHT_FIXED) {
			tile_heights[j] = MAX(1.0, col->tiles[j].height.value) * fixed_scale;
		} else if (col->tiles[j].height.type == SCROLLER_HEIGHT_PROPORTION) {
			tile_heights[j] = resolve_size((scroller_size_t){
				SCROLLER_SIZE_PROPORTION,
				col->tiles[j].height.value
			}, gap, area_h) * fixed_scale;
		} else {
			const double weight = col->tiles[j].height.value;
			tile_heights[j] = auto_avail * (weight / total_weight_safe);
		}
	}

	// compute y positions
	double y = gap;
	for (int j = 0; j < col->tile_count; j++) {
		if (!scroller_tile_shown(&col->tiles[j])) {
			col->tiles[j].rect = (struct wlr_box){0};
			continue;
		}

		col->tiles[j].rect.x = 0; // local X within column (centering not yet)
		col->tiles[j].rect.y = (int)y;
		col->tiles[j].rect.width = (int)col->resolved_width;
		const int tile_h = MAX(1, (int)tile_heights[j]);
		const int room_h = MAX(1, (int)(area_h - (double)gap - y));
		col->tiles[j].rect.height = MIN(tile_h, room_h);
		y += tile_heights[j] + (double)gap;
	}

	return true;
}

// keep edge of every tile that stays fixed while its column or slot resizes
static void scroller_set_anchors(desktop_t *d) {
	if (d == NULL || d->root == NULL)
		return;

	FOR_EACH_LEAF(n, d->root) {
		client_t *c = n->client;
		if (c == NULL || c->view == NULL || !IS_TILED(c))
			continue;

		// pseudo tiles keep their own size and stay centered
		const bool pin = c->state != STATE_PSEUDO_TILED;
		c->view->content_anchor_x = pin ? -1 : 0;
		c->view->content_anchor_y = pin ? -1 : 0;
	}
}

// world-space x of every column, plus the trailing edge
static bool scroller_layout_columns(scroller_state_t *s, const int gap, double *col_xs) {
	if (!scroller_scratch_reserve(&s->layout_widths, &s->layout_widths_cap, s->column_count))
		return false;
	double *layout_widths = s->layout_widths;

	for (int i = 0; i < s->column_count; i++)
		layout_widths[i] = s->columns[i].resolved_width;
	scroller_view_layout(layout_widths, s->column_count, (double)gap, col_xs, layout_widths);
	return true;
}

// the maximized tile of the camera column, -1 in both outputs when there is none
static void scroller_find_maximized(const scroller_state_t *s, const int camera_col, int *out_col,
		int *out_tile) {
	*out_col = -1;
	*out_tile = -1;

	for (int j = 0; j < s->columns[camera_col].tile_count; j++) {
		if (!scroller_tile_shown(&s->columns[camera_col].tiles[j]))
			continue;

		if (client_is_maximized(s->columns[camera_col].tiles[j].client)) {
			*out_col = camera_col;
			*out_tile = j;
			return;
		}
	}
}

// writes the computed rectangles to the tree nodes
static void scroller_apply_rects(scroller_state_t *s, output_t *m, const struct wlr_box *area,
		const double *col_xs, const int gap, const unsigned int bw, const int maximized_col,
		const int maximized_tile, const double view_pos) {
	for (int i = 0; i < s->column_count; i++) {
		scroller_column_t *col = &s->columns[i];
		const double screen_x = (double)area->x + col_xs[i] - view_pos;

		for (int j = 0; j < col->tile_count; j++) {
			client_t *c = col->tiles[j].client;
			if (!c || !c->view || !c->view->node)
				continue;

			node_t *node = c->view->node;

			if (!scroller_tile_shown(&col->tiles[j])) {
				col->tiles[j].rect = (struct wlr_box){0};
				c->tiled_rectangle = (struct wlr_box){0};
				c->arranged_rectangle = (struct wlr_box){0};
				node_set_pending_rectangle(node, (struct wlr_box){0});
				node->output = m;
				node_set_dirty(node);
				continue;
			}

			bool is_maximized = (i == maximized_col && j == maximized_tile);
			if (maximized_col >= 0 && !is_maximized) {
				c->tiled_rectangle = (struct wlr_box){0};
				c->arranged_rectangle = (struct wlr_box){0};
				node_set_pending_rectangle(node, (struct wlr_box){0});
				node->output = m;
				node_set_dirty(node);
				continue;
			}

			struct wlr_box outer;
			if (is_maximized) {
				outer = (struct wlr_box){
					.x = area->x + gap,
					.y = area->y + gap,
					.width = MAX(1, area->width - (int)gap * 2),
					.height = MAX(1, area->height - (int)gap * 2),
				};
			} else {
				outer = (struct wlr_box){
					.x = (int)(screen_x + 0.5),
					.y = (int)((double)area->y + col->tiles[j].rect.y + 0.5),
					.width = MAX(1, (int)(col->resolved_width + 0.5)),
					.height = MAX(1, col->tiles[j].rect.height),
				};
			}

			struct wlr_box inner = apply_bleed(outer, (int)bw, 0);
			if (inner.width < SCROLLER_MIN_WIDTH)
				inner.width = SCROLLER_MIN_WIDTH;
			if (inner.width > outer.width)
				inner.width = outer.width;
			if (inner.height < SCROLLER_MIN_HEIGHT)
				inner.height = SCROLLER_MIN_HEIGHT;
			if (inner.height > outer.height)
				inner.height = outer.height;

			inner = node_apply_size_limits(node, inner, outer);

			c->tiled_rectangle = inner;
			c->arranged_rectangle = inner;
			node_set_pending_rectangle(node, outer);
			node->output = m;
			node_set_dirty(node);
		}
	}
}

void scroller_arrange(struct output_t *m, desktop_t *d, struct wlr_box available) {
	if (!d)
		return;

	scroller_set_anchors(d);

	// lazily create scroller state
	scroller_state_t *s = scroller_state_ensure(d);
	if (!s)
		return;

	struct wlr_box area = scroller_working_area(available);
	s->working_area = area;

	if (s->column_count == 0 && d->root)
		populate_from_tree(s, d);

	scroller_reconcile_tiles(s, d);

	if (s->column_count == 0)
		return;

	int gap = compute_window_gap(d);
	if (gap < 0)
		gap = 0;
	s->gap = (double)gap;

	// first column of fresh scroller state starts centered in view
	if (!s->applied_view_valid) {
		s->view_offset = 0.0;
		scroller_recenter_view(s, -1);
	}

	const double area_w = MAX(1.0, (double)area.width);
	const double area_h = MAX(1.0, (double)area.height);

	scroller_resolve_widths(s, gap, area_w);

	// tile heights and positions, relative to the area origin
	for (int i = 0; i < s->column_count; i++)
		if (!scroller_layout_column(s, &s->columns[i], gap, area_h))
			return;

	// world-space column positions
	if (!scroller_scratch_reserve(&s->col_xs, &s->col_xs_cap,
		s->column_count + 1) || !scroller_layout_columns(s, gap, s->col_xs))
		return;
	double *col_xs = s->col_xs;

	// view position (camera in world space)
	const int camera_col = CLAMP(scroller_camera_column(s), 0, s->column_count - 1);
	const double view_pos = col_xs[camera_col] + s->view_offset;
	s->applied_view_pos = view_pos;
	s->applied_view_valid = true;

	int maximized_col = -1, maximized_tile = -1;
	scroller_find_maximized(s, camera_col, &maximized_col, &maximized_tile);

	scroller_apply_rects(s, m, &area, col_xs, gap, (unsigned int)effective_border_width(d),
		maximized_col, maximized_tile, view_pos);
}

// promote a tile into the camera and make it its own view while it is maximized
void scroller_set_maximized(const desktop_t *d, const node_t *n, const bool value) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || n == NULL || n->client == NULL)
		return;

	int col_idx, tile_idx;
	if (!find_tile(s, n->client, &col_idx, &tile_idx))
		return;

	if (!value)
		return;

	s->columns[col_idx].active_tile_idx = tile_idx;

	if (col_idx == s->active_column_idx)
		return;

	const int prev = s->active_column_idx;
	s->active_column_idx = col_idx;
	s->view_offset = 0.0;
	scroller_recenter_view(s, prev);
}

void scroller_sync_focus(desktop_t *d, client_t *c) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL || c == NULL)
		return;

	int col_idx, tile_idx;
	if (!find_tile(s, c, &col_idx, &tile_idx))
		return;

	if (col_idx == s->active_column_idx) {
		s->columns[col_idx].active_tile_idx = tile_idx;
		return;
	}

	int prev = s->active_column_idx;
	s->active_column_idx = col_idx;
	s->columns[col_idx].active_tile_idx = tile_idx;
	scroller_recenter_view(s, prev);
}

void scroller_apply_active_focus(desktop_t *d, struct output_t *m) {
	scroller_state_t *s = scroller_state(d);
	if (s == NULL)
		return;
	if (s->column_count == 0) {
		d->focus = NULL;
		return;
	}

	scroller_column_t *col = &s->columns[CLAMP(s->active_column_idx, 0, s->column_count - 1)];
	if (col->tile_count == 0) {
		d->focus = NULL;
		return;
	}

	int tile_idx = CLAMP(col->active_tile_idx, 0, col->tile_count - 1);
	client_t *c = col->tiles[tile_idx].client;
	if (c && c->view && c->view->node) {
		node_t *target = c->view->node;
		d->focus = target;
		output_t *out = d->output ? d->output : m;
		if (out)
			focus_node(out, d, target);
	}
}


#define VIEW_GESTURE_WORKING_AREA_MOVEMENT 300.

void scroller_view_offset_gesture_begin(desktop_t *d, bool is_touchpad) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return;
	(void)is_touchpad;
}

void scroller_view_offset_gesture_update(desktop_t *d, double delta_x) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return;

	double area_w = (double)s->working_area.width;
	if (area_w <= 1.0)
		area_w = 1.0;

	double norm_factor = area_w / VIEW_GESTURE_WORKING_AREA_MOVEMENT;
	if (norm_factor < 5.0)
		norm_factor = 5.0;

	scroller_view_t v;
	if (!scroller_view_setup(s, &v))
		return;

	s->view_offset += delta_x * norm_factor;

	const int cam = CLAMP(scroller_camera_column(s), 0, s->column_count - 1);
	scroller_view_offset_clamp(&v, v.xs[cam], &s->view_offset);
}

bool scroller_view_offset_gesture_end(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	scroller_view_t v;
	if (!scroller_view_setup(s, &v))
		return false;

	const int cam = CLAMP(scroller_camera_column(s), 0, s->column_count - 1);
	const double view_pos = v.xs[cam] + s->view_offset;

	int nearest = cam;
	double nearest_dist = fabs(view_pos - v.xs[cam]);
	double best_snap = v.xs[cam];

	const bool centering = scroller_is_centering(s);

	for (int i = 0; i < s->column_count; i++) {
		if (v.widths[i] <= 0.0)
			continue;

		const double snap = centering ? v.xs[i] + scroller_view_offset_centered(&v, view_pos, v.xs[i],
			v.widths[i]) : v.xs[i] + scroller_view_offset_edge(&v, view_pos, v.xs[i], v.widths[i]);

		const double dist = fabs(view_pos - snap);
		if (dist < nearest_dist) {
			nearest_dist = dist;
			nearest = i;
			best_snap = snap;
		}
	}

	if (nearest != cam) {
		const double cam_snap = centering ? v.xs[cam] + scroller_view_offset_centered(&v, view_pos,
			v.xs[cam], v.widths[cam]) : v.xs[cam] + scroller_view_offset_edge(&v, view_pos, v.xs[cam],
			v.widths[cam]);
		const double span = fabs(best_snap - cam_snap);
		const double travelled = fabs(view_pos - cam_snap);
		if (span > 1.0 && travelled < span * ((double)scroller_config.snap_percent / 100.0)) {
			nearest = cam;
			best_snap = cam_snap;
		}
	}

	nearest = CLAMP(nearest, 0, s->column_count - 1);

	if (nearest != s->active_column_idx) {
		s->active_column_idx = nearest;
		s->activate_prev_column_on_removal = false;
	}

	s->view_offset = best_snap - v.xs[nearest];

	scroller_view_offset_clamp(&v, v.xs[nearest], &s->view_offset);

	return true;
}

static bool scroller_tile_focusable(const scroller_tile_t *t) {
	return scroller_tile_shown(t) && t->client->view != NULL;
}

static bool scroller_column_focusable(const scroller_column_t *col) {
	for (int j = 0; j < col->tile_count; j++)
		if (scroller_tile_focusable(&col->tiles[j]))
			return true;

	return false;
}

static bool scroller_activate_column(desktop_t *d, int idx) {
	scroller_state_t *s = scroller_state(d);
	if (!s || idx < 0 || idx >= s->column_count)
		return false;

	const int prev = s->active_column_idx;
	s->active_column_idx = idx;
	s->activate_prev_column_on_removal = false;
	scroller_recenter_view(s, prev);
	return true;
}

static int scroller_search_column(scroller_state_t *s, int from, int step) {
	for (int i = 0; i < s->column_count; i++) {
		int idx = from + step * (i + 1);
		if (!settings.focus_wrapping) {
			if (idx < 0 || idx >= s->column_count)
				return -1;
		} else {
			idx = (idx % s->column_count + s->column_count) % s->column_count;
		}
		if (scroller_column_focusable(&s->columns[idx]))
			return idx == from ? -1 : idx;
	}

	return -1;
}

bool scroller_focus_next(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const int idx = scroller_search_column(s, s->active_column_idx, 1);
	if (idx < 0)
		return false;

	if (!scroller_activate_column(d, idx))
		return false;

	scroller_apply_active_focus(d, NULL);
	return true;
}

bool scroller_focus_prev(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const int idx = scroller_search_column(s, s->active_column_idx, -1);
	if (idx < 0)
		return false;

	if (!scroller_activate_column(d, idx))
		return false;

	scroller_apply_active_focus(d, NULL);
	return true;
}

static bool scroller_focus_column_edge(desktop_t *d, const bool first) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	int idx = -1;
	if (first) {
		for (int i = 0; i < s->column_count; i++) {
			if (scroller_column_focusable(&s->columns[i])) {
				idx = i;
				break;
			}
		}
	} else {
		for (int i = s->column_count - 1; i >= 0; i--) {
			if (scroller_column_focusable(&s->columns[i])) {
				idx = i;
				break;
			}
		}
	}

	if (idx < 0 || idx == s->active_column_idx)
		return false;

	if (!scroller_activate_column(d, idx))
		return false;

	scroller_apply_active_focus(d, NULL);
	return true;
}

bool scroller_focus_column_first(desktop_t *d) {
	return scroller_focus_column_edge(d, true);
}

bool scroller_focus_column_last(desktop_t *d) {
	return scroller_focus_column_edge(d, false);
}

static bool scroller_focus_or_sideways(desktop_t *d, bool try_down, bool side_right) {
	if (try_down ? scroller_focus_down(d) : scroller_focus_up(d))
		return true;

	return side_right ? scroller_focus_next(d) : scroller_focus_prev(d);
}

bool scroller_focus_down_or_left(desktop_t *d) {
	return scroller_focus_or_sideways(d, true, false);
}

bool scroller_focus_down_or_right(desktop_t *d) {
	return scroller_focus_or_sideways(d, true, true);
}

bool scroller_focus_up_or_left(desktop_t *d) {
	return scroller_focus_or_sideways(d, false, false);
}

bool scroller_focus_up_or_right(desktop_t *d) {
	return scroller_focus_or_sideways(d, false, true);
}

bool scroller_focus_down(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	scroller_column_t *col = &s->columns[CLAMP(s->active_column_idx, 0, s->column_count - 1)];
	if (col->tile_count == 0)
		return false;
	if (col->active_tile_idx >= col->tile_count - 1)
		return false;

	int idx = col->active_tile_idx;
	for (int step = 0; step < col->tile_count; step++) {
		idx++;
		if (idx >= col->tile_count)
			return false;
		if (scroller_tile_focusable(&col->tiles[idx]))
			break;
	}

	col->active_tile_idx = idx;
	scroller_apply_active_focus(d, NULL);
	return true;
}

bool scroller_swap(output_t *m, desktop_t *d, direction_t dir) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;
	if (!d->focus || !d->focus->client)
		return false;

	int src_col, src_tile;
	if (!find_tile(s, d->focus->client, &src_col, &src_tile))
		return false;

	int dst_col = src_col;
	int dst_tile = src_tile;

	switch (dir) {
	case DIR_WEST:
		for (dst_col = src_col - 1; dst_col >= 0; dst_col--) {
			if (!scroller_column_focusable(&s->columns[dst_col]))
				continue;
			for (dst_tile = s->columns[dst_col].tile_count - 1; dst_tile >= 0; dst_tile--)
				if (scroller_tile_focusable(&s->columns[dst_col].tiles[dst_tile]))
					break;
			break;
		}
		if (dst_col < 0)
			return false;
		break;
	case DIR_EAST:
		for (dst_col = src_col + 1; dst_col < s->column_count; dst_col++) {
			if (!scroller_column_focusable(&s->columns[dst_col]))
				continue;
			for (dst_tile = 0; dst_tile < s->columns[dst_col].tile_count; dst_tile++)
				if (scroller_tile_focusable(&s->columns[dst_col].tiles[dst_tile]))
					break;
			break;
		}
		if (dst_col >= s->column_count)
			return false;
		break;
	case DIR_NORTH:
		for (dst_tile = src_tile - 1; dst_tile >= 0; dst_tile--)
			if (scroller_tile_focusable(&s->columns[src_col].tiles[dst_tile]))
				break;
		if (dst_tile < 0)
			return false;
		break;
	case DIR_SOUTH:
		for (dst_tile = src_tile + 1; dst_tile < s->columns[src_col].tile_count; dst_tile++)
			if (scroller_tile_focusable(&s->columns[src_col].tiles[dst_tile]))
				break;
		if (dst_tile >= s->columns[src_col].tile_count)
			return false;
		break;
	default:
		return false;
	}

	const scroller_column_t *src = &s->columns[src_col], *dst = &s->columns[dst_col];
	if (dst_tile < 0 || dst_tile >= dst->tile_count)
		return false;

	const scroller_tile_t tmp = src->tiles[src_tile];
	src->tiles[src_tile] = dst->tiles[dst_tile];
	dst->tiles[dst_tile] = tmp;

	// keep focus on the window that was swapped
	const int prev = s->active_column_idx;
	s->active_column_idx = dst_col;
	s->columns[dst_col].active_tile_idx = dst_tile;
	s->activate_prev_column_on_removal = false;
	scroller_recenter_view(s, prev);

	if (m)
		arrange(m, d, true);
	return true;
}

bool scroller_focus_up(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	scroller_column_t *col = &s->columns[CLAMP(s->active_column_idx, 0, s->column_count - 1)];
	if (col->tile_count == 0)
		return false;
	if (col->active_tile_idx == 0)
		return false;

	int idx = col->active_tile_idx;
	for (int step = 0; step < col->tile_count; step++) {
		idx--;
		if (idx < 0)
			return false;
		if (scroller_tile_focusable(&col->tiles[idx]))
			break;
	}

	col->active_tile_idx = idx;
	scroller_apply_active_focus(d, NULL);
	return true;
}

void scroller_center_window(desktop_t *d, client_t *client) {
	scroller_state_t *s = scroller_state(d);
	if (!s || !client)
		return;

	int col_idx, tile_idx;
	if (!find_tile(s, client, &col_idx, &tile_idx))
		return;

	int prev = s->active_column_idx;
	s->active_column_idx = col_idx;
	s->columns[col_idx].active_tile_idx = tile_idx;
	s->activate_prev_column_on_removal = false;
	scroller_recenter_view(s, prev);
	scroller_apply_active_focus(d, NULL);
}

void scroller_center_visible_columns(const desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return;

	const double area_w = s->working_area.width;
	if (area_w <= 1.0)
		return;

	scroller_view_t v;
	if (!scroller_view_setup(s, &v))
		return;

	const int cam = CLAMP(scroller_camera_column(s), 0, s->column_count - 1);
	const double view_pos = v.xs[cam] + s->view_offset;

	double left = view_pos;
	double right = view_pos + v.view_width;
	for (int i = 0; i < s->column_count; i++) {
		const double w = v.widths[i];
		if (w <= 0.0)
			continue;

		const double col_left = v.xs[i], col_right = col_left + w;
		if (col_right < view_pos || col_left > right)
			continue;

		left = MIN(left, col_left);
		right = MAX(right, col_right);
	}

	const double span = right - left;
	s->view_offset = span >= v.view_width ? scroller_view_offset_for_column(s, &v, view_pos, cam,
		cam) : left - (v.view_width - span) / 2.0 - v.xs[cam];
}

bool scroller_consume_into_column(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count < 2)
		return false;

	const int col = s->active_column_idx;
	if (col == 0)
		return false;

	const scroller_column_t *src = &s->columns[col];
	if (src->tile_count == 0)
		return false;

	client_t *cl = src->tiles[src->active_tile_idx].client;
	if (!cl)
		return false;

	scroller_remove_tile(d, cl, NULL);

	int target_col = col - 1;
	if (target_col >= s->column_count)
		return false;

	bool result = scroller_add_tile_to_column(d, cl, target_col, true);
	if (result)
		s->activate_prev_column_on_removal = true;
	return result;
}

static bool scroller_focused_tile(scroller_state_t *s, const desktop_t *d, int *out_col,
		int *out_tile) {
	if (d->focus && d->focus->client)
		return find_tile(s, d->focus->client, out_col, out_tile);

	if (s->active_column_idx < 0 || s->active_column_idx >= s->column_count)
		return false;

	const scroller_column_t *col = &s->columns[s->active_column_idx];
	if (col->active_tile_idx < 0 || col->active_tile_idx >= col->tile_count)
		return false;

	*out_col = s->active_column_idx;
	*out_tile = col->active_tile_idx;
	return true;
}

// width of new column for client
static scroller_size_t scroller_new_column_width(const scroller_state_t *s,
		const client_t *client) {
	const double rule_width = scroller_client_rule_width(client);
	if (rule_width > 0.0)
		return (scroller_size_t){
			SCROLLER_SIZE_PROPORTION,
			rule_width
		};
	return s->default_column_width;
}

// consume tile into neighbour column on one side, or expel it into new
// column when sharing its column with other tiles
static bool scroller_consume_or_expel(desktop_t *d, const bool right) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	int col_idx, tile_idx;
	if (!scroller_focused_tile(s, d, &col_idx, &tile_idx))
		return false;

	client_t *cl = s->columns[col_idx].tiles[tile_idx].client;
	if (!cl)
		return false;

	const bool was_active = col_idx == s->active_column_idx;

	if (s->columns[col_idx].tile_count == 1) {
		if (right ? col_idx + 1 >= s->column_count : col_idx == 0)
			return false;

		// after removal, left neighbour keeps its index, right
		// neighbour takes index of removed column
		const int target = right ? col_idx : col_idx - 1;
		scroller_remove_tile(d, cl, NULL);
		if (!scroller_add_tile_to_column(d, cl, target, was_active))
			return false;
		if (was_active)
			s->activate_prev_column_on_removal = !right;
		return true;
	}

	const scroller_size_t width = scroller_new_column_width(s, cl);
	scroller_remove_tile(d, cl, NULL);

	const int idx = scroller_insert_column(s, right ? col_idx + 1 : col_idx, cl, width);
	if (idx < 0)
		return false;

	if (s->active_column_idx >= idx)
		s->active_column_idx++;

	if (was_active) {
		const int prev = s->active_column_idx;
		s->active_column_idx = idx;
		s->columns[idx].active_tile_idx = 0;
		s->activate_prev_column_on_removal = right;
		if (prev != idx && s->working_area.width > 0)
			scroller_recenter_view(s, prev);
	}

	return true;
}

bool scroller_consume_or_expel_left(desktop_t *d) {
	return scroller_consume_or_expel(d, false);
}

bool scroller_consume_or_expel_right(desktop_t *d) {
	return scroller_consume_or_expel(d, true);
}

bool scroller_expel_from_column(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const int col = s->active_column_idx;
	const scroller_column_t *src = &s->columns[col];
	if (src->tile_count < 2)
		return false;

	client_t *cl = src->tiles[src->active_tile_idx].client;
	if (!cl)
		return false;

	scroller_remove_tile(d, cl, NULL);
	return scroller_add_tile(d, cl, true);
}

static bool scroller_move_column_to_index(scroller_state_t *s, int index) {
	if (s == NULL || s->column_count == 0)
		return false;

	index = CLAMP(index, 0, s->column_count - 1);
	const int from = s->active_column_idx;
	if (from < 0 || from >= s->column_count || from == index)
		return false;

	const scroller_column_t col = s->columns[from];
	if (from < index)
		memmove(&s->columns[from], &s->columns[from + 1],
			(size_t)(index - from) * sizeof(scroller_column_t));
	else
		memmove(&s->columns[index + 1], &s->columns[index],
			(size_t)(from - index) * sizeof(scroller_column_t));

	s->columns[index] = col;
	s->active_column_idx = index;
	return true;
}

static bool scroller_move_column_sideways(scroller_state_t *s, const int dir) {
	if (s == NULL || s->column_count == 0)
		return false;

	const int from = s->active_column_idx;
	const int to = from + dir;
	if (to < 0 || to >= s->column_count)
		return false;

	return scroller_move_column_to_index(s, to);
}

bool scroller_move_column_left(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	return scroller_move_column_sideways(s, -1);
}

bool scroller_move_column_right(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	return scroller_move_column_sideways(s, 1);
}

bool scroller_move_column_to_first(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	return s != NULL && scroller_move_column_to_index(s, 0);
}

bool scroller_move_column_to_last(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	return s != NULL && s->column_count > 0 && scroller_move_column_to_index(s, s->column_count - 1);
}

static bool scroller_move_tile_vertically(scroller_state_t *s, int dir) {
	if (s == NULL || s->column_count == 0)
		return false;

	scroller_column_t *col = &s->columns[CLAMP(s->active_column_idx, 0, s->column_count - 1)];
	if (col->tile_count == 0)
		return false;

	const int from = CLAMP(col->active_tile_idx, 0, col->tile_count - 1);
	const int to = from + dir;
	if (to < 0 || to >= col->tile_count)
		return false;

	const scroller_tile_t tile = col->tiles[from];
	if (to > from)
		memmove(&col->tiles[from], &col->tiles[from + 1], (size_t)(to - from) * sizeof(scroller_tile_t));
	else if (to < from)
		memmove(&col->tiles[to], &col->tiles[from], (size_t)(from - to) * sizeof(scroller_tile_t));
	col->tiles[to] = tile;
	col->active_tile_idx = to;
	return true;
}

bool scroller_move_column_up(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	return scroller_move_tile_vertically(s, -1);
}

bool scroller_move_column_down(desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	return scroller_move_tile_vertically(s, 1);
}

bool scroller_is_tiled(const client_t *c) {
	if (!c)
		return false;
	return c->state == STATE_TILED || c->state == STATE_PSEUDO_TILED;
}

bool scroller_set_column_width(const desktop_t *d, const scroller_size_t size) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const int col = CLAMP(s->active_column_idx, 0, s->column_count - 1);
	s->columns[col].width = size;
	scroller_recenter_active_column(s);
	return true;
}

bool scroller_resize_width(const desktop_t *d, const float delta) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const int col = CLAMP(s->active_column_idx, 0, s->column_count - 1);
	double current = s->columns[col].width.value;
	if (s->columns[col].width.type != SCROLLER_SIZE_PROPORTION) {
		const double area_w = MAX(1.0, (double)s->working_area.width);
		const double gap = s->gap > 0.0 ? s->gap : 0.0;
		const double resolved = resolve_size(s->columns[col].width, gap, area_w);
		current = (resolved + gap) / MAX(1.0, area_w - gap);
	}
	double prop = current + (double)delta;
	prop = CLAMP(prop, 0.1, 1.0);

	s->columns[col].width.type = SCROLLER_SIZE_PROPORTION;
	s->columns[col].width.value = prop;
	scroller_recenter_active_column(s);
	return true;
}

static int scroller_next_preset(const scroller_size_t *presets, const int count,
		const scroller_size_t current, const int step) {
	for (int i = 0; i < count; i++) {
		const bool match = presets[i].type == current.type &&
			fabs(presets[i].value - current.value) < 0.01;
		if (!match)
			continue;

		const int next = ((i + step) % count + count) % count;
		return next;
	}

	return step > 0 ? 0 : count - 1;
}

bool scroller_cycle_width_preset(const desktop_t *d, int step) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const scroller_size_t *presets = scroller_config.preset_column_widths;
	const int count = scroller_config.preset_column_widths_count;
	if (!presets || count == 0 || step == 0)
		return false;

	const int col = CLAMP(s->active_column_idx, 0, s->column_count - 1);
	const int next = scroller_next_preset(presets, count, s->columns[col].width, step);
	if (next < 0)
		return false;

	s->columns[col].width = presets[next];
	scroller_recenter_active_column(s);
	return true;
}

bool scroller_toggle_column_full_width(const desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const int col = CLAMP(s->active_column_idx, 0, s->column_count - 1);
	scroller_column_t *c = &s->columns[col];

	if (c->width.type == SCROLLER_SIZE_PROPORTION && c->width.value >= 1.0) {
		c->width = c->saved_width;
		scroller_recenter_active_column(s);
		return true;
	}

	if (c->saved_width.type == SCROLLER_SIZE_PROPORTION && c->saved_width.value <= 0.0)
		c->saved_width = c->width;

	c->width.type = SCROLLER_SIZE_PROPORTION;
	c->width.value = 1.0;
	scroller_recenter_active_column(s);
	return true;
}

bool scroller_expand_column_to_available_width(const desktop_t *d) {
	scroller_state_t *s = scroller_state(d);
	if (!s || s->column_count == 0)
		return false;

	const double area_w = s->working_area.width;
	if (area_w <= 1.0)
		return false;

	scroller_view_t v;
	if (!scroller_view_setup(s, &v))
		return false;

	const int col = CLAMP(s->active_column_idx, 0, s->column_count - 1);
	const double view_pos = v.xs[col] + s->view_offset;
	const double gap = v.gap;

	double right_edge = view_pos + v.view_width;
	bool any = false;
	for (int i = 0; i < s->column_count; i++) {
		const double w = v.widths[i];
		if (w <= 0.0)
			continue;

		if (v.xs[i] >= right_edge - gap)
			continue;

		if (i != col && v.xs[i] + w <= view_pos + gap)
			continue;

		any = true;
		if (i != col)
			right_edge = MAX(right_edge, v.xs[i] + w);
	}

	const double grown = right_edge - v.xs[col] + gap;

	if (!any || grown >= area_w)
		return scroller_toggle_column_full_width(d);

	if (s->columns[col].saved_width.type == SCROLLER_SIZE_PROPORTION &&
		s->columns[col].saved_width.value <= 0.0)
		s->columns[col].saved_width = s->columns[col].width;

	s->columns[col].width.type = SCROLLER_SIZE_PROPORTION;
	s->columns[col].width.value = (grown + gap) / (area_w - gap);
	scroller_recenter_active_column(s);
	return true;
}

int scroller_active_column_nodes(desktop_t *d, node_t ***out_nodes) {
	if (out_nodes != NULL)
		*out_nodes = NULL;

	scroller_state_t *s = scroller_state(d);
	if (s == NULL || s->column_count == 0)
		return 0;

	const scroller_column_t *col = &s->columns[CLAMP(s->active_column_idx, 0, s->column_count - 1)];
	int count = 0;
	for (int j = 0; j < col->tile_count; j++) {
		client_t *c = col->tiles[j].client;
		if (c != NULL && c->view != NULL && c->view->node != NULL)
			count++;
	}
	if (count == 0)
		return 0;

	node_t **nodes = calloc((size_t)count, sizeof(*nodes));
	if (nodes == NULL)
		return 0;

	int i = 0;
	for (int j = 0; j < col->tile_count; j++) {
		client_t *c = col->tiles[j].client;
		if (c != NULL && c->view != NULL && c->view->node != NULL)
			nodes[i++] = c->view->node;
	}

	if (out_nodes != NULL)
		*out_nodes = nodes;
	else
		free(nodes);
	return i;
}

bool scroller_transfer_active_column(desktop_t *src, desktop_t *dst) {
	if (src == NULL || dst == NULL || src == dst)
		return false;

	scroller_state_t *ss = scroller_state(src);
	if (ss == NULL || ss->column_count == 0)
		return false;

	scroller_state_t *ds = scroller_state_ensure(dst);
	if (ds == NULL || !column_grow(ds))
		return false;

	const int col = CLAMP(ss->active_column_idx, 0, ss->column_count - 1);
	const scroller_column_t moved = ss->columns[col];

	memmove(&ss->columns[col], &ss->columns[col + 1],
		(size_t)(ss->column_count - col - 1) * sizeof(scroller_column_t));
	ss->column_count--;
	if (ss->column_count == 0) {
		ss->active_column_idx = 0;
		ss->activate_prev_column_on_removal = false;
	} else if (col == ss->active_column_idx) {
		if (ss->activate_prev_column_on_removal && ss->active_column_idx > 0)
			ss->active_column_idx--;
		else if (ss->active_column_idx >= ss->column_count)
			ss->active_column_idx = ss->column_count - 1;
		ss->activate_prev_column_on_removal = false;
	} else if (col < ss->active_column_idx) {
		ss->active_column_idx--;
	}

	const int insert = ds->column_count;
	ds->columns[insert] = moved;
	ds->column_count++;
	ds->active_column_idx = insert;
	ds->activate_prev_column_on_removal = false;
	return true;
}

static scroller_column_t *scroller_active_column(scroller_state_t *s) {
	if (!s || s->column_count == 0)
		return NULL;

	return &s->columns[CLAMP(s->active_column_idx, 0, s->column_count - 1)];
}

bool scroller_set_window_height(const desktop_t *d, scroller_size_t size) {
	const scroller_column_t *col = scroller_active_column(scroller_state(d));
	if (col == NULL || col->tile_count == 0)
		return false;

	const int idx = CLAMP(col->active_tile_idx, 0, col->tile_count - 1);

	switch (size.type) {
	case SCROLLER_SIZE_FIXED:
		col->tiles[idx].height.type = SCROLLER_HEIGHT_FIXED;
		col->tiles[idx].height.value = MAX(1.0, size.value);
		break;
	case SCROLLER_SIZE_PROPORTION:
		col->tiles[idx].height.type = SCROLLER_HEIGHT_PROPORTION;
		col->tiles[idx].height.value = CLAMP(size.value, 0.05, 1.0);
		break;
	}

	return true;
}

bool scroller_reset_window_height(const desktop_t *d) {
	const scroller_column_t *col = scroller_active_column(scroller_state(d));
	if (col == NULL || col->tile_count == 0)
		return false;

	int idx = CLAMP(col->active_tile_idx, 0, col->tile_count - 1);
	col->tiles[idx].height.type = SCROLLER_HEIGHT_AUTO;
	col->tiles[idx].height.value = 1.0;
	return true;
}

bool scroller_resize_stack(desktop_t *d, float delta) {
	scroller_state_t *s = scroller_state(d);
	const scroller_column_t *col = scroller_active_column(s);
	if (col == NULL || col->tile_count == 0)
		return false;

	// the delta is a fraction of the working area height
	delta *= (float)s->working_area.height;

	const int tile_idx = CLAMP(col->active_tile_idx, 0, col->tile_count - 1);

	if (col->tiles[tile_idx].height.type != SCROLLER_HEIGHT_FIXED) {
		col->tiles[tile_idx].height.type = SCROLLER_HEIGHT_FIXED;
		col->tiles[tile_idx].height.value = (double)col->tiles[tile_idx].rect.height;
	}

	double h = col->tiles[tile_idx].height.value + (double)delta;
	col->tiles[tile_idx].height.value = MAX(1.0, h);
	return true;
}

bool scroller_cycle_height_preset(const desktop_t *d, int step) {
	scroller_column_t *col = scroller_active_column(scroller_state(d));
	if (col == NULL || col->tile_count == 0)
		return false;

	const scroller_size_t *presets = scroller_config.preset_window_heights;
	const int count = scroller_config.preset_window_heights_count;
	if (!presets || count == 0 || step == 0)
		return false;

	const int idx = CLAMP(col->active_tile_idx, 0, col->tile_count - 1);
	const scroller_window_height_t current = col->tiles[idx].height;

	int next = -1;
	for (int i = 0; i < count; i++) {
		const scroller_height_type_t want = presets[i].type == SCROLLER_SIZE_FIXED ? SCROLLER_HEIGHT_FIXED
			: SCROLLER_HEIGHT_PROPORTION;

		if (want != current.type || fabs(presets[i].value - current.value) >= 0.01)
			continue;

		next = ((i + step) % count + count) % count;
		break;
	}

	if (next < 0)
		next = step > 0 ? 0 : count - 1;

	return scroller_set_window_height(d, presets[next]);
}

static void scroller_on_focus(output_t *m, desktop_t *d, node_t *n) {
	if (!d)
		return;

	scroller_state_t *s = scroller_state_ensure(d);
	if (!s)
		return;

	if (n != NULL && n->client != NULL)
		scroller_sync_focus(d, n->client);

	if (s->column_count == 0 && d->root) {
		FOR_EACH_LEAF(leaf, d->root)
			if (leaf->client && !node_is_minimized(leaf))
				leaf->client->flags.shown = true;
	} else {
		for (int i = 0; i < s->column_count; i++) {
			for (int j = 0; j < s->columns[i].tile_count; j++) {
				client_t *c = s->columns[i].tiles[j].client;
				if (c && !c->flags.minimized)
					c->flags.shown = true;
			}
		}
	}

	if (n != NULL && n->client && n->client->view && n->client->view->configured) {
		wlr_log(WLR_DEBUG, "Triggering arrange");
		arrange(m, d, true);
	} else {
		wlr_log(WLR_DEBUG, "Skipping arrange (initial map)");
	}
}

static void scroller_on_client_state(output_t *m, desktop_t *d, node_t *n, client_state_t old) {
	(void)m;
	(void)old;

	if (n == NULL || n->client == NULL)
		return;

	scroller_set_maximized(d, n, client_is_maximized(n->client));
}

static bool scroller_focus(desktop_t *d, direction_t dir) {
	switch (dir) {
	case DIR_WEST:
		return scroller_focus_prev(d);
	case DIR_EAST:
		return scroller_focus_next(d);
	case DIR_NORTH:
		return scroller_focus_up(d);
	case DIR_SOUTH:
		return scroller_focus_down(d);
	}
	return false;
}

static void scroller_client_mapped(output_t *m, desktop_t *d, client_t *c, const bool focused) {
	(void)m;
	scroller_add_tile(d, c, focused);
}

static void scroller_client_unmapped(output_t *m, desktop_t *d, client_t *c) {
	scroller_remove_tile(d, c, m);
	scroller_apply_active_focus(d, m);
}

static bool scroller_focus_after_unmap(output_t *m, desktop_t *d, node_t *removed) {
	(void)removed;

	// the camera already moved to the active column, only fall back to the tree when it is empty
	if (d->focus == NULL && d->root != NULL) {
		d->focus = first_extrema(d->root);
		if (d->focus != NULL)
			focus_node(m, d, d->focus);
	}

	return true;
}

static bool scroller_resize(output_t *m, desktop_t *d, const direction_t dir, const double delta) {
	const bool horizontal = dir == DIR_WEST || dir == DIR_EAST;
	const bool resized = horizontal ? scroller_resize_width(d, delta) : scroller_resize_stack(d,
		(float)delta);

	if (resized)
		arrange(m, d, true);

	return true;
}

static bool scroller_drag_hint(desktop_t *d, node_t *dragged, node_t *target, const uint32_t edge,
		struct wlr_box *hint) {
	if (d == NULL || dragged == NULL || dragged->client == NULL || target == NULL ||
		target->client == NULL || hint == NULL)
		return false;
	if (!scroller_is_tiled(dragged->client) && dragged->client->state != STATE_FLOATING)
		return false;
	if (!scroller_is_tiled(target->client))
		return false;

	scroller_state_t *s = scroller_state(d);
	if (s == NULL || s->column_count <= 0 || s->working_area.width <= 0 || s->working_area.height <= 0 ||
		!s->applied_view_valid)
		return false;

	int dst_col;
	if (!find_tile(s, target->client, &dst_col, NULL))
		return false;

	int gap = (int)lround(s->gap);
	if (gap < 0)
		gap = 0;

	if (!scroller_scratch_reserve(&s->col_xs, &s->col_xs_cap,
		s->column_count + 1) || !scroller_layout_columns(s, gap, s->col_xs))
		return false;

	const double area_x = (double)s->working_area.x;
	const double area_y = (double)s->working_area.y;
	const double area_h = (double)s->working_area.height;
	const double col_x = area_x + s->col_xs[dst_col] - s->applied_view_pos;
	const double col_w = MAX(1.0, s->columns[dst_col].resolved_width);

	if (edge == WLR_EDGE_LEFT || edge == WLR_EDGE_RIGHT) {
		const double x = edge == WLR_EDGE_LEFT ? col_x - (double)gap - col_w : col_x + col_w +
			(double)gap;
		*hint = (struct wlr_box){
			.x = (int)lround(x),
			.y = (int)lround(area_y + (double)gap),
			.width = MAX(1, (int)lround(col_w)),
			.height = MAX(1, (int)lround(area_h - (double)gap * 2.0)),
		};
		return true;
	}

	struct wlr_box rect = target->client->tiled_rectangle;
	if (rect.width <= 0 || rect.height <= 0)
		rect = target->rectangle;
	if (rect.width <= 0 || rect.height <= 0)
		return false;
	const int half_h = MAX(1, rect.height / 2);
	*hint = (struct wlr_box){
		.x = (int)lround(col_x),
		.y = edge == WLR_EDGE_TOP ? rect.y : rect.y + rect.height - half_h,
		.width = MAX(1, (int)lround(col_w)),
		.height = half_h,
	};
	return true;
}

static bool scroller_drag_drop(desktop_t *d, node_t *dragged, node_t *target, const uint32_t edge) {
	if (d == NULL || dragged == NULL || target == NULL || dragged->client == NULL ||
		target->client == NULL || dragged->desktop != d || target->desktop != d ||
		!scroller_is_tiled(dragged->client) || !scroller_is_tiled(target->client))
		return false;

	scroller_state_t *s = scroller_state_ensure(d);
	if (s == NULL)
		return false;

	scroller_reconcile_tiles(s, d);

	int src_col, src_tile, dst_col, dst_tile;
	if (!find_tile(s, dragged->client, &src_col, &src_tile) || !find_tile(s, target->client, &dst_col,
		&dst_tile))
		return false;

	if (edge == WLR_EDGE_NONE) {
		const scroller_tile_t tmp = s->columns[src_col].tiles[src_tile];
		s->columns[src_col].tiles[src_tile] = s->columns[dst_col].tiles[dst_tile];
		s->columns[dst_col].tiles[dst_tile] = tmp;

		const int prev = s->active_column_idx;
		s->active_column_idx = dst_col;
		s->columns[dst_col].active_tile_idx = dst_tile;
		s->activate_prev_column_on_removal = false;
		if (prev != dst_col && s->working_area.width > 0)
			scroller_recenter_view(s, prev);
		return true;
	}

	const scroller_size_t width = s->columns[src_col].width;
	scroller_remove_tile(d, dragged->client, NULL);

	if (!find_tile(s, target->client, &dst_col, &dst_tile))
		return false;

	const int prev = s->active_column_idx;

	if (edge == WLR_EDGE_LEFT || edge == WLR_EDGE_RIGHT) {
		const int pos = edge == WLR_EDGE_LEFT ? dst_col : dst_col + 1;
		const int idx = scroller_insert_column(s, pos, dragged->client, width);
		if (idx < 0)
			return false;

		s->active_column_idx = idx;
		s->columns[idx].active_tile_idx = 0;
		s->activate_prev_column_on_removal = false;
		if (prev != idx && s->working_area.width > 0)
			scroller_recenter_view(s, prev);
		return true;
	}

	const int tile_pos = edge == WLR_EDGE_BOTTOM ? dst_tile + 1 : dst_tile;
	if (!scroller_insert_tile(&s->columns[dst_col], tile_pos, dragged->client))
		return false;

	s->active_column_idx = dst_col;
	s->columns[dst_col].active_tile_idx = tile_pos;
	s->activate_prev_column_on_removal = false;
	if (prev != dst_col && s->working_area.width > 0)
		scroller_recenter_view(s, prev);
	return true;
}

static bool scroller_resize_edges(const desktop_t *d, const node_t *n, uint32_t *edges) {
	(void)d;
	(void)n;

	// a column resizes horizontally
	*edges = WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
	return true;
}

static bool scroller_pointer_resize_begin(output_t *m, desktop_t *d, node_t *n,
		const uint32_t edges) {
	(void)m;
	if (d == NULL || n == NULL || n->client == NULL)
		return false;

	scroller_state_t *s = scroller_state(d);
	if (s == NULL)
		return false;

	int col;
	if (!find_tile(s, n->client, &col, NULL))
		return false;

	s->drag_col = (edges & WLR_EDGE_LEFT) != 0 ? col - 1 : col;
	while (s->drag_col >= 0 && !scroller_column_shown(&s->columns[s->drag_col]))
		s->drag_col--;
	if (s->drag_col < 0 || s->drag_col >= s->column_count) {
		s->drag_col = -1;
		return true;
	}

	const double area_w = MAX(1.0, (double)s->working_area.width);
	const double gap = s->gap > 0.0 ? s->gap : 0.0;
	s->drag_initial_width = resolve_size(s->columns[s->drag_col].width, gap, area_w);
	return true;
}

static bool scroller_pointer_resize_update(output_t *m, desktop_t *d, node_t *n,
		const double delta) {
	(void)m;
	(void)n;
	if (d == NULL)
		return false;

	scroller_state_t *s = scroller_state(d);
	if (s == NULL)
		return false;

	if (s->drag_col >= 0)
		scroller_drag_column(s, s->drag_col, delta, s->drag_initial_width);

	return true;
}

static double scroller_focus_scroll_distance(const desktop_t *d, const node_t *n) {
	if (n == NULL || n->client == NULL)
		return 0.0;

	return scroller_scroll_amount_to_activate(d, n->client);
}

static uint32_t scroller_pan_fingers(const desktop_t *d) {
	(void)d;
	return scroller_config.pan_fingers > 0 ? (uint32_t)scroller_config.pan_fingers : 0;
}

static bool scroller_pan_update(output_t *m, desktop_t *d, const double delta) {
	(void)m;
	scroller_view_offset_gesture_update(d, delta);
	return true;
}

static bool scroller_pan_end(output_t *m, desktop_t *d) {
	(void)m;

	scroller_view_offset_gesture_end(d);
	return true;
}

const layout_impl_t scroller_impl = {
	.name = "scroller",
	.arrange = scroller_arrange,
	.on_focus = scroller_on_focus,
	.focus = scroller_focus,
	.swap = scroller_swap,
	.drag_drop = scroller_drag_drop,
	.drag_hint = scroller_drag_hint,
	.enter = NULL,
	.leave = scroller_leave,
	.client_created = NULL,
	.init_client = NULL,
	.client_mapped = scroller_client_mapped,
	.client_unmapped = scroller_client_unmapped,
	.focus_after_unmap = scroller_focus_after_unmap,
	.on_client_state = scroller_on_client_state,
	.apply_rules = scroller_apply_rules,
	.resize = scroller_resize,
	.places_floating = NULL,
	.wants_visible = NULL,
	.borderless = NULL,
	.reports_maximized = NULL,
	.window_gap = NULL,
	.resize_edges = scroller_resize_edges,
	.pointer_resize_begin = scroller_pointer_resize_begin,
	.pointer_resize_update = scroller_pointer_resize_update,
	.focus_scroll_distance = scroller_focus_scroll_distance,
	.pan_fingers = scroller_pan_fingers,
	.pan_update = scroller_pan_update,
	.pan_end = scroller_pan_end,
	.settings = scroller_settings,
	.settings_count = ARRAY_LEN(scroller_settings),
	.commands = scroller_commands,
	.reset = scroller_reset_settings,
	.single_visible = false,
};
