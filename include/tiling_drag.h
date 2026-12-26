#pragma once

#include "fwd.h"

#include <stdbool.h>
#include <wlr/util/box.h>
#include <wlr/util/edges.h>

#define TILING_DRAG_THRESHOLD 5
#define TILING_DRAG_PICKUP_SCALE 0.8489
#define TILING_DRAG_EDGE_WORKSPACE_MARGIN 32
#define TILING_DRAG_EDGE_WORKSPACE_HOLD_MS 250

void tiling_drag_begin(node_t *node);
void tiling_drag_motion(void);
void tiling_drag_finish(void);
void tiling_drag_abort(void);

void tiling_drag_overview_begin(node_t *node, double lx, double ly, double ratio_x, double ratio_y);
void tiling_drag_overview_move(double lx, double ly);
void tiling_drag_overview_finish(desktop_t *desk, node_t *target, enum wlr_edges edge, double lx,
	double ly);
bool tiling_drag_overview_active(void);

void tiling_drag_edge_motion(double lx, double ly);

// drop hint helpers shared with the overview
enum wlr_edges tiling_drag_drop_edge(const node_t *target, double lx, double ly);
struct wlr_box tiling_drag_split_rect(const node_t *target, enum wlr_edges edge);
