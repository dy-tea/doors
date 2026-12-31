#include "animation.h"
#include "client.h"
#include "layout/tree.h"
#include "overview.h"
#include "protocol/xwayland.h"
#include "server.h"
#include "tabs.h"
#include "text.h"
#include "tree.h"
#include "types.h"
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

int tab_bar_height(node_t *n) {
	if (settings.hide_lone_tab && n && tabbed_leaf_count(n) <= 1)
		return 0;
	return TAB_BAR_HEIGHT;
}

node_t *tabbed_ancestor(const node_t *n) {
	for (node_t *p = n ? n->parent : NULL; p != NULL; p = p->parent)
		if (p->split_type == TYPE_TABBED)
			return p;

	return NULL;
}

static size_t collect_leaves(node_t *n, node_t **out, const size_t cap) {
	if (n == NULL)
		return 0;

	if (is_leaf(n)) {
		if (n->client == NULL || n->client->state == STATE_FLOATING)
			return 0;

		if (out && cap > 0)
			out[0] = n;

		return 1;
	}

	size_t used = 0;
	used += collect_leaves(n->first_child, out ? out + used : NULL, cap > used ? cap - used : 0);
	used += collect_leaves(n->second_child, out ? out + used : NULL, cap > used ? cap - used : 0);
	return used;
}

size_t tabbed_leaf_count(node_t *n) {
	return collect_leaves(n, NULL, 0);
}

node_t *tab_focus_leaf(node_t *tabbed_node, node_t *focus) {
	if (tabbed_node == NULL)
		return NULL;

	// prefer focus if inside this group
	if (focus != NULL) {
		for (node_t *p = focus; p != NULL; p = p->parent)
			if (p == tabbed_node)
				return focus;
	}

	// keep the tab the group showed last
	if (tabbed_node->tab_bar != NULL && tabbed_node->tab_bar->active_id != 0) {
		FOR_EACH_LEAF(leaf, tabbed_node) {
			if (leaf->id == tabbed_node->tab_bar->active_id)
				return leaf;
		}
	}

	// pick first leaf in group
	node_t *first = NULL;
	collect_leaves(tabbed_node, &first, 1);
	return first;
}

static node_t *tab_step_leaf(node_t *tabbed_node, node_t *focus, const int step) {
	if (tabbed_node == NULL)
		return NULL;
	size_t n = tabbed_leaf_count(tabbed_node);
	if (n == 0)
		return NULL;
	node_t **arr = calloc(n, sizeof(node_t *));
	if (!arr)
		return NULL;
	collect_leaves(tabbed_node, arr, n);
	const node_t *cur = tab_focus_leaf(tabbed_node, focus);
	size_t idx = 0;
	for (size_t i = 0; i < n; i++)
		if (arr[i] == cur) {
			idx = i;
		break;
	}
	const size_t next = step > 0 ? (idx + 1) % n : (idx + n - 1) % n;
	node_t *res = arr[next];
	free(arr);
	return res;
}

node_t *tab_next_leaf(node_t *tabbed_node, node_t *focus) {
	return tab_step_leaf(tabbed_node, focus, 1);
}

node_t *tab_prev_leaf(node_t *tabbed_node, node_t *focus) {
	return tab_step_leaf(tabbed_node, focus, -1);
}

static const char *leaf_label(const node_t *leaf) {
	if (leaf == NULL || leaf->client == NULL)
		return "?";
	if (leaf->client->title[0] != '\0')
		return leaf->client->title;
	if (leaf->client->app_id[0] != '\0')
		return leaf->client->app_id;
	return "(untitled)";
}

static void destroy_entries(tab_bar_t *bar) {
	if (bar == NULL || bar->entries == NULL)
		return;
	for (size_t i = 0; i < bar->entry_count; i++)
		if (bar->entries[i].tree)
			wlr_scene_node_destroy(&bar->entries[i].tree->node);
	free(bar->entries);
	bar->entries = NULL;
	bar->entry_count = 0;
}

static void build_entries(tab_bar_t *bar) {
	destroy_entries(bar);

	size_t count = tabbed_leaf_count(bar->owner);
	if (count == 0)
		return;

	bar->entries = calloc(count, sizeof(tab_entry_t));
	if (!bar->entries)
		return;

	node_t **leaves = calloc(count, sizeof(node_t *));
	if (!leaves)
		return;
	collect_leaves(bar->owner, leaves, count);

	for (size_t i = 0; i < count; i++) {
		tab_entry_t *e = &bar->entries[i];
		e->leaf = leaves[i];

		e->tree = wlr_scene_tree_create(bar->tree);
		if (!e->tree)
			continue;

		e->bg = wlr_scene_rect_create(e->tree, 1, 1, settings.color_tab_bg);
		e->border = wlr_scene_rect_create(e->tree, 1, TAB_BAR_BORDER, settings.color_tab_sep);

		float text_color[4];
		memcpy(text_color, settings.color_tab_text, sizeof(text_color));
		e->label = text_node_create(e->tree, leaf_label(leaves[i]), text_color, false);
	}

	free(leaves);
	bar->entry_count = count;
}

void tabs_create(node_t *n) {
	if (n == NULL)
		return;
	if (n->tab_bar != NULL)
		return;

	tab_bar_t *bar = calloc(1, sizeof(*bar));
	if (!bar)
		return;

	bar->owner = n;

	bar->tree = wlr_scene_tree_create(server.trees[STACK_TILED]);
	if (!bar->tree) {
		free(bar);
		return;
	}
	bar->bg = wlr_scene_rect_create(bar->tree, 1, 1, settings.color_bar_bg);

	n->tab_bar = bar;
	build_entries(bar);
}

void tabs_destroy(node_t *n) {
	if (n == NULL || n->tab_bar == NULL)
		return;

	tab_bar_t *bar = n->tab_bar;
	destroy_entries(bar);
	if (bar->tree) {
		animation_cancel_scene_tree(bar->tree);
		wlr_scene_node_destroy(&bar->tree->node);
	}

	free(bar);
	n->tab_bar = NULL;
}

void tabs_rebuild(node_t *n) {
	if (n == NULL || n->tab_bar == NULL)
		return;

	build_entries(n->tab_bar);
	tabs_arrange(n, n->tab_bar->rect);
	tabs_update_focus(n, NULL);
}

// keep bar above tabs of its own desktop only
static void tab_bar_set_desktop(node_t *n, const desktop_t *d) {
	if (n == NULL || n->tab_bar == NULL || n->tab_bar->tree == NULL)
		return;

	struct wlr_scene_tree *parent = desktop_scene_tree(d, STACK_TILED);
	if (parent == NULL)
		parent = server.trees[STACK_TILED];
	if (n->tab_bar->tree->node.parent != parent) {
		animation_cancel_scene_tree(n->tab_bar->tree);
		wlr_scene_node_reparent(&n->tab_bar->tree->node, parent);
	}
}

void tabs_arrange(const node_t *n, const struct wlr_box rect) {
	if (n == NULL || n->tab_bar == NULL)
		return;

	tab_bar_t *bar = n->tab_bar;
	bar->rect = rect;

	if (bar->tree == NULL)
		return;

	wlr_scene_node_set_position(&bar->tree->node, rect.x, rect.y);

	if (bar->bg)
		wlr_scene_rect_set_size(bar->bg, rect.width, TAB_BAR_HEIGHT);

	if (bar->entry_count == 0)
		return;

	const int total_w = rect.width;
	const int n_entries = (int)bar->entry_count;
	int per = total_w / n_entries;
	if (per < 1)
		per = 1;
	const int remainder = total_w - per * n_entries;

	int x = 0;
	for (int i = 0; i < n_entries; i++) {
		tab_entry_t *e = &bar->entries[i];
		const int w = per + (i < remainder ? 1 : 0);

		if (e->tree)
			wlr_scene_node_set_position(&e->tree->node, x, 0);
		if (e->bg)
			wlr_scene_rect_set_size(e->bg, w - 1, TAB_BAR_HEIGHT - TAB_BAR_BORDER);
		if (e->border) {
			wlr_scene_node_set_position(&e->border->node, 0, TAB_BAR_HEIGHT - TAB_BAR_BORDER);
			wlr_scene_rect_set_size(e->border, w - 1, TAB_BAR_BORDER);
		}
		if (e->label) {
			int label_max = w - 8;
			if (label_max < 0)
				label_max = 0;
			text_node_set_max_width(e->label, label_max);
			int label_y = (TAB_BAR_HEIGHT - TAB_BAR_BORDER - text_node_default_height()) / 2;
			if (label_y < 0)
				label_y = 0;
			wlr_scene_node_set_position(e->label->node, 4, label_y);
		}

		e->hit_box = (struct wlr_box){
			.x = rect.x + x,
			.y = rect.y,
			.width = w,
			.height = TAB_BAR_HEIGHT,
		};

		x += w;
	}
}

void tabs_show(const node_t *n, const bool show) {
	if (n == NULL || n->tab_bar == NULL || n->tab_bar->tree == NULL)
		return;

	wlr_scene_node_set_enabled(&n->tab_bar->tree->node, show);
}

static bool tabs_deco_enabled(void) {
	return settings.decoration_mode == DECORATION_ALWAYS ||
		settings.decoration_mode == DECORATION_TABS;
}

static void tabs_walk_visibility(node_t *n, const bool show) {
	if (n == NULL)
		return;

	if (n->split_type == TYPE_TABBED && n->tab_bar != NULL)
		tabs_show(n, show);

	if (is_leaf(n))
		return;

	tabs_walk_visibility(n->first_child, show);
	tabs_walk_visibility(n->second_child, show);
}

void tabs_update_desktop_visibility(const desktop_t *d, const bool visible) {
	if (d == NULL || d->root == NULL)
		return;

	tabs_walk_visibility(d->root, visible && tabs_deco_enabled());
}

void tabs_update_focus(node_t *n, node_t *focus) {
	if (n == NULL || n->tab_bar == NULL)
		return;

	const node_t *active = tab_focus_leaf(n, focus);
	for (size_t i = 0; i < n->tab_bar->entry_count; i++) {
		const tab_entry_t *e = &n->tab_bar->entries[i];
		const bool is_active = (e->leaf == active);

		if (e->bg)
			wlr_scene_rect_set_color(e->bg,
				is_active ? settings.color_tab_bg_active : settings.color_tab_bg);
		if (e->label) {
			float c[4];
			memcpy(c, is_active ? settings.color_tab_text_active : settings.color_tab_text, sizeof(c));
			text_node_set_color(e->label, c);
		}
	}
}

void tabs_update_label_for_leaf(const node_t *leaf) {
	if (leaf == NULL)
		return;

	const node_t *t = tabbed_ancestor(leaf);
	if (t == NULL || t->tab_bar == NULL)
		return;

	for (size_t i = 0; i < t->tab_bar->entry_count; i++) {
		const tab_entry_t *e = &t->tab_bar->entries[i];
		if (e->leaf == leaf && e->label)
			text_node_set_text(e->label, leaf_label(leaf));
	}
}

node_t *tabs_hit_test(const node_t *n, const double lx, const double ly) {
	if (n == NULL || n->tab_bar == NULL || n->tab_bar->tree == NULL)
		return NULL;
	if (!n->tab_bar->tree->node.enabled)
		return NULL;

	for (size_t i = 0; i < n->tab_bar->entry_count; i++) {
		tab_entry_t *e = &n->tab_bar->entries[i];

		if (e->leaf == NULL || e->leaf->destroying)
			continue;

		if (lx >= e->hit_box.x && lx < e->hit_box.x + e->hit_box.width && ly >= e->hit_box.y &&
			ly < e->hit_box.y + e->hit_box.height)
			return e->leaf;
	}

	return NULL;
}

static node_t *hit_test_subtree(node_t *n, const double lx, const double ly) {
	if (n == NULL)
		return NULL;

	if (n->split_type == TYPE_TABBED && n->tab_bar) {
		node_t *hit = tabs_hit_test(n, lx, ly);
		if (hit)
			return hit;
	}

	if (is_leaf(n))
		return NULL;

	node_t *r = hit_test_subtree(n->first_child, lx, ly);
	if (r)
		return r;

	return hit_test_subtree(n->second_child, lx, ly);
}

node_t *tabs_hit_test_desktop(const desktop_t *d, const double lx, const double ly) {
	if (d == NULL || d->root == NULL)
		return NULL;

	return hit_test_subtree(d->root, lx, ly);
}

static bool node_holds(const node_t *top, const node_t *n) {
	for (const node_t *p = n; p != NULL; p = p->parent)
		if (p == top)
			return true;

	return false;
}

node_t *tab_group_join(desktop_t *d, node_t *n, node_t *anchor) {
	if (d == NULL || n == NULL || anchor == NULL || n == anchor || n->client == NULL)
		return NULL;
	if (!is_tiled(n->client) || (n->desktop != NULL && n->desktop != d))
		return NULL;

	anchor = first_extrema(anchor);
	if (anchor == NULL || anchor == n || node_holds(n, anchor))
		return NULL;

	node_t *group = tabbed_ancestor(anchor);
	if (group != NULL) {
		remove_node(d, n);
		insert_node(d, n, anchor);
		return tabbed_ancestor(n);
	}

	if (n->parent != NULL || d->root == n)
		remove_node(d, n);
	n->parent = NULL;
	n->first_child = NULL;
	n->second_child = NULL;

	node_t *p = anchor->parent;
	node_t *g = make_node(0);
	if (g == NULL)
		return NULL;

	node_set_split_type(g, TYPE_TABBED);
	node_set_split_ratio(g, settings.split_ratio);
	node_replace_child(d, anchor, g, p);
	anchor->parent = g;
	n->parent = g;
	n->desktop = d;
	if (n->client != NULL)
		client_apply_layer(n->client);
	g->first_child = anchor;
	g->second_child = n;
	return g;
}

node_t *tab_group_leave(desktop_t *d, node_t *n, const direction_t dir) {
	if (d == NULL || n == NULL)
		return NULL;

	node_t *g = tabbed_ancestor(n);
	if (g == NULL || tabbed_leaf_count(g) < 2)
		return NULL;

	node_t *p = g->parent;
	const bool g_first = p != NULL && p->first_child == g;
	const bool g_is_parent = n->parent == g;

	remove_node(d, n);

	node_t *rest = NULL;
	if (!g_is_parent)
		rest = g;
	else if (p == NULL)
		rest = d->root;
	else
		rest = g_first ? p->first_child : p->second_child;

	if (rest == NULL || rest == n)
		return NULL;

	node_t *c = make_node(0);
	if (c == NULL)
		return NULL;

	node_set_split_type(c, (dir == DIR_WEST || dir == DIR_EAST) ? TYPE_VERTICAL : TYPE_HORIZONTAL);
	node_set_split_ratio(c, settings.split_ratio);

	node_replace_child(d, rest, c, rest->parent);
	rest->parent = c;
	n->parent = c;

	if (dir == DIR_WEST || dir == DIR_NORTH) {
		c->first_child = n;
		c->second_child = rest;
	} else {
		c->first_child = rest;
		c->second_child = n;
	}

	return c;
}

// shows only `active` node among the leaves of a tab group on a shown desktop
void tabs_set_active_leaf(node_t *tabbed, const node_t *active) {
	if (tabbed->tab_bar != NULL)
		tabbed->tab_bar->active_id = active != NULL ? active->id : 0;

	FOR_EACH_LEAF_SANS_ROOT(leaf, tabbed) {
		if (leaf->client == NULL || IS_FLOATING(leaf->client))
			continue;

		const desktop_t *d = leaf->desktop;
		const output_t *m = d != NULL ? d->output : leaf->output;
		const bool overview = m != NULL && overview_is_active_on(m);
		const bool desktop_visible = d == NULL || m == NULL || d == m->desk || d == m->desk_under ||
			overview;
		client_set_visible(leaf->client, leaf == active && desktop_visible);
	}
}

static void arrange_tabbed_subtree(output_t *m, desktop_t *d, node_t *n,
		const struct wlr_box content_rect, const struct wlr_box root_rect) {
	if (n == NULL)
		return;
	if (n->client && n->client->state == STATE_FLOATING)
		return;

	n->pending.rectangle = content_rect;
	n->output = m;
	node_set_dirty(n);

	if (is_leaf(n)) {
		render_leaf(m, d, n, content_rect, root_rect, false);
		return;
	}

	arrange_tabbed_subtree(m, d, n->first_child, content_rect, root_rect);
	arrange_tabbed_subtree(m, d, n->second_child, content_rect, root_rect);
}

// lays out the bar of a tab group and the subtree below it, then reveals the
// active tab
void tabs_arrange_group(output_t *m, desktop_t *d, node_t *tabbed, const struct wlr_box rect,
		const struct wlr_box root_rect) {
	const bool show_deco = tabs_deco_enabled();

	int bar_h = 0;
	if (show_deco) {
		bar_h = tab_bar_height(tabbed);
		const int wg = compute_window_gap(d);
		const struct wlr_box bar_rect = {
			.x = rect.x,
			.y = rect.y,
			.width = (wg < rect.width) ? rect.width - wg : 0,
			.height = bar_h,
		};

		if (tabbed->tab_bar == NULL)
			tabs_create(tabbed);
		tab_bar_set_desktop(tabbed, d);
		tabs_arrange(tabbed, bar_rect);
		tabs_show(tabbed, m == NULL || d == m->desk || d == m->desk_under);
		tabs_update_focus(tabbed, d->focus);
	} else if (tabbed->tab_bar) {
		tabs_show(tabbed, false);
	}

	struct wlr_box content_rect = rect;
	if (show_deco) {
		content_rect.y += bar_h;
		content_rect.height = (bar_h < content_rect.height) ? content_rect.height - bar_h : 0;
	}

	arrange_tabbed_subtree(m, d, tabbed->first_child, content_rect, root_rect);
	arrange_tabbed_subtree(m, d, tabbed->second_child, content_rect, root_rect);

	node_t *active = tab_focus_leaf(tabbed, d->focus);
	tabs_set_active_leaf(tabbed, active);

	// the active tab has just been laid out, so push its new geometry out
	if (active != NULL && active->client != NULL && !IS_FLOATING(active->client) &&
			active->client->view != NULL) {
		struct wlr_scene_tree *st = client_get_scene_tree(active->client);
		animation_apply_geometry(active, st, active->client->tiled_rectangle, true);
		view_center_and_clip_surface(active->client->view);
		view_send_frame_done(active->client->view);
	}
}
