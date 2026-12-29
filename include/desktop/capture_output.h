#pragma once

#include <stdbool.h>

struct wlr_backend;
struct wlr_output;
struct wlr_scene_output;

// create hidden backend, output, and scene output for offscreen capture
struct wlr_scene_output *offscreen_output_create(struct wlr_backend **backend,
	struct wlr_output **output, const char *prefix);

void offscreen_output_destroy(struct wlr_backend *backend, struct wlr_output *output,
	struct wlr_scene_output *scene_output);
