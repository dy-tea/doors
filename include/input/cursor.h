#pragma once

#include "server.h"

#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_touch.h>

struct seat_t;

// draw floating window being resized at size of committed client
bool view_drag_resize_commit(view_t *view);

// stop owning pointer drag and wait for last client size if needed
void view_drag_resize_release(view_t *view);

// clear leftover drag or settling state
void view_drag_resize_cancel(view_t *view);

// keep drag target while pointer owns interactive resize
bool view_drag_resize_keep_target(view_t *view);

// begin interactive resize
void view_begin_interactive(view_t *view, enum cursor_mode mode, uint32_t edges);

// begin interactive move, resize or tiling drag on the window under the cursor
bool cursor_interactive_move(void);
bool cursor_interactive_resize(void);
bool cursor_tiling_drag(void);

// drop pointer drag state of a given view
void cursor_view_unmapped(view_t *view);

void cursor_rebase(void);

// stop any active move, resize or tiling drag
void cursor_cancel_interaction(void);
void *desktop_type_at(double lx, double ly, struct wlr_surface **surface, double *sx, double *sy);
bool cursor_set_size(uint32_t size);

void cursor_init(void);
void cursor_fini(void);
