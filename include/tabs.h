#pragma once

#include "fwd.h"
#include "types.h"

#include <stdbool.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>

#define TAB_BAR_HEIGHT 22
#define TAB_BAR_BORDER 1

typedef struct tab_entry_t {
	node_t *leaf;
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *bg;
	struct wlr_scene_rect *border;
	struct text_node_t *label;
	struct wlr_box hit_box;
} tab_entry_t;

struct tab_bar_t {
	node_t *owner;
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *bg;
	tab_entry_t *entries;
	size_t entry_count;
	struct wlr_box rect;
	uint32_t active_id;
};

size_t tabbed_leaf_count(node_t *n);
int tab_bar_height(node_t *n);

void tabs_create(node_t *n);
void tabs_destroy(node_t *n);

void tabs_rebuild(node_t *n);
void tabs_arrange(const node_t *n, struct wlr_box rect);
void tabs_update_focus(node_t *n, node_t *focus);
void tabs_update_label_for_leaf(const node_t *leaf);

node_t *tabbed_ancestor(const node_t *n);
node_t *tab_focus_leaf(node_t *tabbed_node, node_t *focus);
node_t *tab_next_leaf(node_t *tabbed_node, node_t *focus);
node_t *tab_prev_leaf(node_t *tabbed_node, node_t *focus);

node_t *tabs_hit_test(const node_t *n, double lx, double ly);
node_t *tabs_hit_test_desktop(const desktop_t *d, double lx, double ly);

void tabs_show(const node_t *n, bool show);

// show or hide every tab bar of a desktop
void tabs_update_desktop_visibility(const desktop_t *d, bool visible);

// moves n into the tab group that holds `anchor`, or starts a group of the
// two when the anchor has none. Returns the group node, or NULL.
node_t *tab_group_join(desktop_t *d, node_t *n, node_t *anchor);

// moves n out of its tab group, as a sibling of the group on side `dir`.
// Returns the new split node, or NULL when n is not in a group.
node_t *tab_group_leave(desktop_t *d, node_t *n, direction_t dir);

void tabs_set_active_leaf(node_t *tabbed, const node_t *active);
void tabs_arrange_group(output_t *m, desktop_t *d, node_t *tabbed, struct wlr_box rect,
	struct wlr_box root_rect);
