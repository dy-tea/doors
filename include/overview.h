#pragma once

#include "fwd.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wlr/util/box.h>

struct wlr_buffer;

void overview_init(void);
void overview_fini(void);

bool overview_open(void);
bool overview_close(void);
void overview_toggle(void);

// capture fresh snapshots and update row positions
void overview_refresh(void);
void overview_settings_changed(void);
void overview_update_output(output_t *output);
void overview_output_removed(output_t *output);
void overview_focus_changed(output_t *focused);

bool overview_is_open(void);
bool overview_is_active_on(const output_t *output);
bool overview_has_pointer_grab(void);

struct wlr_scene_tree *overview_get_scene_tree(void);
double overview_get_progress(void);

// used by the overview_open_close animation
void overview_set_progress(double progress);
void overview_animation_finished(bool opened);
double overview_get_zoom(void);
const char *overview_get_output_name(void);
size_t overview_get_row_count(void);

// row box relative to overview output
bool overview_get_row(size_t index, desktop_t **desktop, struct wlr_box *box, bool *active);

// current snapshot buffer of row
bool overview_get_row_buffer(size_t index, struct wlr_buffer **buffer, int *width, int *height);

// drop hint rectangle in overview-output-local coordinates
bool overview_get_highlight(struct wlr_box *box);

// true while live window drag is active in overview
bool overview_is_drag_active(void);

// refresh changed rows after layout animation frame
void overview_update_animation_rows(output_t *output);

typedef struct overview_hit_t {
	desktop_t *desktop; // desktop row under the point
	size_t row;
	struct wlr_box box; // row box relative to the output
	double x, y; // point scaled to output-local desktop coordinates
} overview_hit_t;

// map point in output-local coordinates to desktop row and local point
bool overview_map_point(output_t *output, double x, double y, overview_hit_t *hit);

// pointer input for the overview in output-local coords
bool overview_pointer_motion(output_t *output, double x, double y);
bool overview_pointer_button(output_t *output, bool pressed, double x, double y);
bool overview_pointer_axis(output_t *output, uint32_t orientation, uint32_t source, double delta);
void overview_pointer_cancel(void);
