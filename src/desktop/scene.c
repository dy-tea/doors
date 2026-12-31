#include "animation.h"
#include "desktop/scene.h"
#include "dim.h"
#include "server.h"
#include "tree.h"
#include <wlr/types/wlr_scene.h>

static struct wlr_scene_tree *desktop_scene_subtree(struct wlr_scene_tree *parent) {
	if (parent == NULL)
		return NULL;

	return wlr_scene_tree_create(parent);
}

void desktop_scene_init(desktop_t *d) {
	if (d == NULL)
		return;

	d->scene.bottom = desktop_scene_subtree(server.trees[STACK_BOTTOM]);
	d->scene.tile = desktop_scene_subtree(server.trees[STACK_TILED]);
	d->scene.floating = desktop_scene_subtree(server.trees[STACK_FLOATING]);
	d->scene.top = desktop_scene_subtree(server.trees[STACK_TOP]);
	d->scene.fullscreen = desktop_scene_subtree(server.trees[STACK_FULLSCREEN]);
}

static void desktop_scene_destroy_tree(struct wlr_scene_tree **tree) {
	if (*tree == NULL)
		return;

	struct wlr_scene_tree *subtree = *tree;
	struct wlr_scene_tree *parent = subtree->node.parent;

	struct wlr_scene_node *child, *tmp;
	wl_list_for_each_safe(child, tmp, &subtree->children, link) {
		if (parent != NULL)
			wlr_scene_node_reparent(child, parent);
		else
			wlr_scene_node_destroy(child);
	}

	wlr_scene_node_destroy(&subtree->node);
	*tree = NULL;
}

void desktop_scene_fini(desktop_t *d) {
	if (d == NULL)
		return;

	animation_cancel_desktop(d);
	dim_desktop_removed(d);
	desktop_scene_destroy_tree(&d->scene.bottom);
	desktop_scene_destroy_tree(&d->scene.tile);
	desktop_scene_destroy_tree(&d->scene.floating);
	desktop_scene_destroy_tree(&d->scene.top);
	desktop_scene_destroy_tree(&d->scene.fullscreen);
}

struct wlr_scene_tree *desktop_scene_tree(const desktop_t *d, const int stack) {
	if (d == NULL)
		return NULL;

	switch (stack) {
	case STACK_BOTTOM:
		return d->scene.bottom;
	case STACK_TILED:
		return d->scene.tile;
	case STACK_FLOATING:
		return d->scene.floating;
	case STACK_TOP:
		return d->scene.top;
	case STACK_FULLSCREEN:
		return d->scene.fullscreen;
	case STACK_BG:
	case STACK_OVERLAY:
	case STACK_COUNT:
		break;
	}

	return NULL;
}

static void desktop_scene_trees(const desktop_t *d, struct wlr_scene_tree *trees[5]) {
	trees[0] = d != NULL ? d->scene.bottom : NULL;
	trees[1] = d != NULL ? d->scene.tile : NULL;
	trees[2] = d != NULL ? d->scene.floating : NULL;
	trees[3] = d != NULL ? d->scene.top : NULL;
	trees[4] = d != NULL ? d->scene.fullscreen : NULL;
}

void desktop_scene_raise(desktop_t *d) {
	if (d == NULL)
		return;

	struct wlr_scene_tree *trees[] = {
		d->scene.tile,
		d->scene.floating,
		d->scene.fullscreen,
	};

	for (size_t i = 0; i < sizeof(trees) / sizeof(trees[0]); i++)
		if (trees[i] != NULL)
			wlr_scene_node_raise_to_top(&trees[i]->node);
}

void desktop_scene_set_visible(const desktop_t *d, const bool visible) {
	struct wlr_scene_tree *trees[5];
	desktop_scene_trees(d, trees);

	for (size_t i = 0; i < 5; i++)
		if (trees[i] != NULL)
			wlr_scene_node_set_enabled(&trees[i]->node, visible);
}

void desktop_scene_get_position(const desktop_t *d, int *x, int *y) {
	struct wlr_scene_tree *trees[5];
	desktop_scene_trees(d, trees);

	for (size_t i = 0; i < 5; i++) {
		if (trees[i] == NULL)
			continue;
		if (x != NULL)
			*x = trees[i]->node.x;
		if (y != NULL)
			*y = trees[i]->node.y;
		return;
	}

	if (x != NULL)
		*x = 0;
	if (y != NULL)
		*y = 0;
}

void desktop_scene_set_position(desktop_t *d, const int x, const int y) {
	if (d == NULL)
		return;

	int cur_x = 0, cur_y = 0;
	desktop_scene_get_position(d, &cur_x, &cur_y);
	const int dx = x - cur_x;
	const int dy = y - cur_y;

	struct wlr_scene_tree *trees[5];
	desktop_scene_trees(d, trees);
	for (size_t i = 0; i < 5; i++)
		if (trees[i] != NULL)
			wlr_scene_node_set_position(&trees[i]->node, x, y);

	if (dx == 0 && dy == 0)
		return;

	// cancel the root move for pinned windows
	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (view->scene_tree == NULL || view->node == NULL || view->node->desktop != d)
			continue;
		if (!node_is_pinned(view->node))
			continue;
		wlr_scene_node_set_position(&view->scene_tree->node, view->scene_tree->node.x - dx,
			view->scene_tree->node.y - dy);
	}
}

void desktop_scene_reset_position(desktop_t *d) {
	desktop_scene_set_position(d, 0, 0);
}
