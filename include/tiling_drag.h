#pragma once

#include "fwd.h"

#include <stdbool.h>

#define TILING_DRAG_THRESHOLD 5

void tiling_drag_begin(node_t *node);
void tiling_drag_motion(void);
void tiling_drag_finish(void);
void tiling_drag_abort(void);

// drop tiled node at layout point on desktop
bool tiling_drag_drop_at(node_t *dragged, output_t *target_out, desktop_t *target_desk, double lx,
	double ly);
