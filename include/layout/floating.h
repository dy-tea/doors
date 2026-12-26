#pragma once

#include "types.h"
#include "output/output.h"
#include <wlr/util/box.h>

// distance between two toplevels of the same cascade, in logical pixels
#define FLOATING_CASCADE_STEP 32

// layout impl
void floating_enter(output_t *m, desktop_t *d);
bool floating_init_client(output_t *m, desktop_t *d, client_t *c);
void floating_arrange(output_t *m, desktop_t *d, struct wlr_box available);
void floating_on_focus(output_t *m, desktop_t *d, node_t *n);
bool floating_focus(desktop_t *d, direction_t dir);
bool floating_places_floating(desktop_t *d, client_t *c);

// toplevel state transitions
void float_node(output_t *m, desktop_t *d, node_t *n, const struct wlr_box *rect);
void tile_node(output_t *m, desktop_t *d, node_t *n);

// moves or resizes a floating toplevel
void float_node_set_rect(node_t *n, struct wlr_box r);

// move floating toplevel while dragged, without transaction
void float_node_move_drag(node_t *n, double x, double y);

// adds current decoration insets to client surface size
struct wlr_box float_frame_add_decoration(const client_t *c, struct wlr_box size);

// holds a floating frame, which keeps its position, to the rule size limits
struct wlr_box float_frame_apply_limits(const node_t *n, struct wlr_box frame);

// pulls a floating toplevel back into view when it is left outside of its output
void float_node_clamp(output_t *m, desktop_t *d, node_t *n);
void float_node_sync_decoration(node_t *n);

// gives floating toplevel to active desktop of output that holds given point
// false when output and desktop do not change
bool float_node_follow_point(node_t *n, double x, double y);

// gives floating toplevel to output and desktop
bool float_node_follow_desktop(node_t *n, output_t *m, desktop_t *d);

// clears the output of every toplevel of a desktop
void desktop_clear_output(const desktop_t *d, output_t *m);

struct wlr_box node_current_rect(const node_t *n);
