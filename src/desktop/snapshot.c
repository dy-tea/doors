#include "desktop/snapshot.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "server.h"
#include "surface.h"
#include "tabs.h"
#include "view.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wlr/backend.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

static const struct wlr_backend_impl capture_backend_impl = {0};

static bool capture_output_test(struct wlr_output *output, const struct wlr_output_state *state) {
	(void)output;
	uint32_t supported = WLR_OUTPUT_STATE_BACKEND_OPTIONAL | WLR_OUTPUT_STATE_BUFFER |
		WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE;
	return (state->committed & ~supported) == 0;
}

static bool capture_output_commit(struct wlr_output *output, const struct wlr_output_state *state) {
	(void)output;
	(void)state;
	return true;
}

static const struct wlr_output_impl capture_output_impl = {
	.test = capture_output_test,
	.commit = capture_output_commit,
};

typedef struct capture_output_t {
	struct wlr_backend *backend;
	struct wlr_output *output;
	struct wlr_scene_output *scene_output;
	struct capture_output_t *next;
} capture_output_t;

static size_t capture_output_num = 0;
static capture_output_t *capture_pool = NULL;

static void capture_output_destroy(capture_output_t *capture) {
	if (capture == NULL)
		return;
	if (capture->scene_output != NULL)
		wlr_scene_output_destroy(capture->scene_output);
	if (capture->output != NULL) {
		wlr_output_finish(capture->output);
		free(capture->output);
	}
	if (capture->backend != NULL) {
		wlr_backend_finish(capture->backend);
		free(capture->backend);
	}
	free(capture);
}

static capture_output_t *capture_output_create(void) {
	capture_output_t *capture = calloc(1, sizeof(*capture));
	if (capture == NULL)
		return NULL;

	capture->backend = calloc(1, sizeof(struct wlr_backend));
	if (capture->backend == NULL) {
		capture_output_destroy(capture);
		return NULL;
	}
	wlr_backend_init(capture->backend, &capture_backend_impl);
	capture->backend->buffer_caps = WLR_BUFFER_CAP_DMABUF | WLR_BUFFER_CAP_SHM;

	capture->output = calloc(1, sizeof(struct wlr_output));
	if (capture->output == NULL) {
		capture_output_destroy(capture);
		return NULL;
	}

	struct wl_event_loop *loop = wl_display_get_event_loop(server.wl_display);
	wlr_output_init(capture->output, capture->backend, &capture_output_impl, loop, NULL);

	char name[64];
	snprintf(name, sizeof(name), "SNAPSHOT-%zu", ++capture_output_num);
	wlr_output_set_name(capture->output, name);
	wlr_output_init_render(capture->output, server.allocator, server.renderer);

	capture->scene_output = wlr_scene_output_create(server.scene, capture->output);
	if (capture->scene_output == NULL) {
		capture_output_destroy(capture);
		return NULL;
	}

	wlr_scene_output_set_position(capture->scene_output, -0x7fff, -0x7fff);
	return capture;
}

static capture_output_t *capture_output_acquire(void) {
	if (capture_pool != NULL) {
		capture_output_t *capture = capture_pool;
		capture_pool = capture->next;
		capture->next = NULL;
		return capture;
	}
	return capture_output_create();
}

static void capture_output_release(capture_output_t *capture) {
	if (capture == NULL)
		return;
	capture->next = capture_pool;
	capture_pool = capture;
}

typedef struct saved_node_t {
	struct wlr_scene_node *node;
	bool enabled;
} saved_node_t;

typedef struct saved_nodes_t {
	saved_node_t *items;
	size_t len;
	size_t cap;
	bool failed;
} saved_nodes_t;

static void set_node_enabled_saved(saved_nodes_t *saved, struct wlr_scene_node *node,
		const bool enabled) {
	if (node == NULL || node->enabled == enabled)
		return;

	if (saved->len == saved->cap) {
		const size_t cap = saved->cap == 0 ? 16 : saved->cap * 2;
		saved_node_t *items = realloc(saved->items, cap * sizeof(*items));
		if (items == NULL) {
			saved->failed = true;
			return;
		}
		saved->items = items;
		saved->cap = cap;
	}

	saved->items[saved->len++] = (saved_node_t){
		.node = node,
		.enabled = node->enabled,
	};
	wlr_scene_node_set_enabled(node, enabled);
}

static void restore_nodes(saved_nodes_t *saved) {
	for (size_t i = saved->len; i > 0; i--) {
		const saved_node_t *entry = &saved->items[i - 1];
		wlr_scene_node_set_enabled(entry->node, entry->enabled);
	}
	free(saved->items);
	saved->items = NULL;
	saved->len = 0;
	saved->cap = 0;
}

static void collect_stack_trees(struct wlr_scene_tree *trees[10]) {
	trees[0] = server.bg_tree;
	trees[1] = server.bot_tree;
	trees[2] = server.tile_tree;
	trees[3] = server.float_tree;
	trees[4] = server.top_tree;
	trees[5] = server.full_tree;
	trees[6] = server.over_tree;
	trees[7] = server.shader_tree;
	trees[8] = server.drag_tree;
	trees[9] = server.lock_tree;
}

static struct wlr_scene_tree *target_tree_for_stack(const desktop_t *desktop, const size_t index) {
	if (desktop == NULL)
		return NULL;

	switch (index) {
	case 1:
		return desktop->scene.bottom;
	case 2:
		return desktop->scene.tile;
	case 3:
		return desktop->scene.floating;
	case 4:
		return desktop->scene.top;
	case 5:
		return desktop->scene.fullscreen;
	default:
		return NULL;
	}
}

static void hide_tree_children(struct wlr_scene_tree *tree, const struct wlr_scene_tree *keep,
		saved_nodes_t *saved) {
	if (tree == NULL)
		return;

	struct wlr_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		const bool show = keep != NULL && child == &keep->node;
		set_node_enabled_saved(saved, child, show);
	}
}

bool desktop_snapshot_capture_excluding(output_t *output, desktop_t *desktop,
		desktop_snapshot_t *snapshot, const struct node_t *exclude) {
	if (snapshot == NULL)
		return false;
	*snapshot = (desktop_snapshot_t){0};

	if (output == NULL || desktop == NULL || output->width <= 0 || output->height <= 0)
		return false;
	capture_output_t *capture = capture_output_acquire();
	if (capture == NULL)
		return false;

	const int width = output->width;
	const int height = output->height;
	saved_nodes_t saved = {0};

	// undo any slide offset for the capture, and restore it after
	int saved_x = 0, saved_y = 0;
	desktop_scene_get_position(desktop, &saved_x, &saved_y);
	const bool moved = saved_x != 0 || saved_y != 0;
	if (moved)
		desktop_scene_set_position(desktop, 0, 0);

	const bool tabs_were_visible = output->desk == desktop || output->desk_under == desktop;
	tabs_update_desktop_visibility(desktop, true);

	// a hidden desktop with a pinned window can have some local trees disabled;
	// show the windows that belong in this desktop snapshot
	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (!view->mapped || view->scene_tree == NULL || view->node == NULL || view->node->client == NULL ||
			view->node->desktop != desktop)
			continue;
		const bool show = view->node != exclude && workspace_node_visible_in_desktop(view->node, desktop);
		set_node_enabled_saved(&saved, &view->scene_tree->node, show);
	}

	// hide scene root nodes outside the stack trees (for example saved layers)
	enum {
		stack_count = 10
	};
	struct wlr_scene_tree *stacks[stack_count];
	collect_stack_trees(stacks);
	struct wlr_scene_node *root_child;
	wl_list_for_each(root_child, &server.scene->tree.children, link) {
		bool is_stack = false;
		for (size_t i = 0; i < stack_count; i++) {
			if (stacks[i] != NULL && root_child == &stacks[i]->node) {
				is_stack = true;
				break;
			}
		}
		if (!is_stack)
			set_node_enabled_saved(&saved, root_child, false);
	}

	// only the target desktop roots stay enabled; other roots and all overlay
	// trees (shell layers, IME popups, shader, drag and lock) are hidden.
	// The background layer stays visible so snapshots show the wallpaper.
	for (size_t i = 1; i < stack_count; i++) {
		struct wlr_scene_tree *keep = target_tree_for_stack(desktop, i);
		hide_tree_children(stacks[i], keep, &saved);
	}

	// rounded corners and shader borders are built by the effects pass; use the
	// plain client buffers in snapshots so they never render black
	wl_list_for_each(view, &server.views, link) {
		if (!view->mapped || view->node == NULL || view->node->client == NULL ||
			view->node->desktop != desktop || view->rounded == NULL)
			continue;
		surface_rounded_clear_buffers(view);
		if (view->rounded->border_shader_node)
			set_node_enabled_saved(&saved, &view->rounded->border_shader_node->node, false);
	}

	if (!saved.failed) {
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, true);
		wlr_output_state_set_custom_mode(&state, width, height, 0);

		wlr_scene_output_set_position(capture->scene_output, output->lx, output->ly);
		wlr_damage_ring_add_whole(&capture->scene_output->damage_ring);
		const bool ok = wlr_scene_output_build_state(capture->scene_output, &state, NULL);
		wlr_scene_output_set_position(capture->scene_output, -0x7fff, -0x7fff);

		if (ok && state.buffer != NULL) {
			snapshot->buffer = wlr_buffer_lock(state.buffer);
			snapshot->width = width;
			snapshot->height = height;
			snapshot->capture = capture;
		}
		wlr_output_state_finish(&state);
	} else {
		wlr_log(WLR_ERROR, "Out of memory while preparing desktop snapshot");
	}

	restore_nodes(&saved);
	if (moved)
		desktop_scene_set_position(desktop, saved_x, saved_y);
	if (!tabs_were_visible)
		tabs_update_desktop_visibility(desktop, false);

	wl_list_for_each(view, &server.views, link) {
		if (!view->mapped || view->node == NULL || view->node->client == NULL ||
			view->node->desktop != desktop || view->rounded == NULL)
			continue;
		view->rounded->round_dirty = true;
		view->rounded->border_dirty = true;
		surface_rounded_damage_output(view);
	}

	if (snapshot->buffer == NULL) {
		wlr_log(WLR_ERROR, "Failed to capture snapshot of desktop %s", desktop->name);
		capture_output_release(capture);
		return false;
	}
	return true;
}

bool desktop_snapshot_capture(output_t *output, desktop_t *desktop, desktop_snapshot_t *snapshot) {
	return desktop_snapshot_capture_excluding(output, desktop, snapshot, NULL);
}

void desktop_snapshot_destroy(desktop_snapshot_t *snapshot) {
	if (snapshot == NULL)
		return;
	capture_output_t *capture = snapshot->capture;
	if (snapshot->buffer != NULL)
		wlr_buffer_unlock(snapshot->buffer);
	*snapshot = (desktop_snapshot_t){0};
	capture_output_release(capture);
}

struct wlr_scene_buffer *desktop_snapshot_create_node(struct wlr_scene_tree *parent,
		const desktop_snapshot_t *snapshot, int width, int height) {
	if (parent == NULL || snapshot == NULL || snapshot->buffer == NULL)
		return NULL;

	struct wlr_scene_buffer *node = wlr_scene_buffer_create(parent, snapshot->buffer);
	if (node == NULL)
		return NULL;
	if (width > 0 && height > 0)
		wlr_scene_buffer_set_dest_size(node, width, height);
	return node;
}

void desktop_snapshot_fini(void) {
	while (capture_pool != NULL) {
		capture_output_t *capture = capture_pool;
		capture_pool = capture->next;
		capture_output_destroy(capture);
	}
}
