#pragma once

#include "fwd.h"

struct wlr_scene_tree;

typedef struct desktop_scene_t {
	struct wlr_scene_tree *bottom;
	struct wlr_scene_tree *tile;
	struct wlr_scene_tree *floating;
	struct wlr_scene_tree *top;
	struct wlr_scene_tree *fullscreen;
} desktop_scene_t;

// create desktop's subtrees under global stack trees
void desktop_scene_init(desktop_t *d);

// destroy desktop's subtrees
void desktop_scene_fini(desktop_t *d);

// get scene tree for given scene_stack_t value of desktop
struct wlr_scene_tree *desktop_scene_tree(const desktop_t *d, int stack);

// raise desktop's subtrees above other desktops in each stack
void desktop_scene_raise(desktop_t *d);

// show or hide all desktop's subtrees with one enable
void desktop_scene_set_visible(const desktop_t *d, bool visible);

// move all desktop's subtrees to one position excluding pinned windows
void desktop_scene_set_position(desktop_t *d, int x, int y);
void desktop_scene_reset_position(desktop_t *d);
void desktop_scene_get_position(const desktop_t *d, int *x, int *y);
