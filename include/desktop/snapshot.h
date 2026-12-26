#pragma once

#include "fwd.h"

#include <stdbool.h>

struct wlr_buffer;
struct wlr_scene_buffer;
struct wlr_scene_tree;
struct node_t;
struct capture_output_t;

typedef struct desktop_snapshot_t {
	struct wlr_buffer *buffer; // locked buffer at output size
	int width;
	int height;
	struct capture_output_t *capture;
} desktop_snapshot_t;

// render given desktop into offscreen buffer at output size
bool desktop_snapshot_capture(output_t *output, desktop_t *desktop, desktop_snapshot_t *snapshot);

// same, but leave out one toplevel (for an overview drag preview)
bool desktop_snapshot_capture_excluding(output_t *output, desktop_t *desktop,
	desktop_snapshot_t *snapshot, const struct node_t *exclude);

// release snapshot buffer
void desktop_snapshot_destroy(desktop_snapshot_t *snapshot);

// create scene node for snapshot, scaled to width x height
struct wlr_scene_buffer *desktop_snapshot_create_node(struct wlr_scene_tree *parent,
	const desktop_snapshot_t *snapshot, int width, int height);

// destroy offscreen capture output
void desktop_snapshot_fini(void);
