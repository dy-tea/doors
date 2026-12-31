#pragma once

#include "types.h"

// true if the node still has a live surface behind it and can take focus
bool node_focusable(const node_t *n);

// the node to focus when the current one goes away: the topmost floating
// toplevel on this desktop, else the first leaf in the tree
node_t *desktop_fallback_focus(desktop_t *d, const node_t *skip);

typedef bool (*focus_history_pred_t)(const node_t *n, void *data);

node_t *focus_history_first(focus_history_pred_t pred, void *data, const node_t *skip);
node_t *focus_history_last(focus_history_pred_t pred, void *data, const node_t *skip);

bool focus_node(output_t *m, desktop_t *d, node_t *n);

// focus depending on settings.focus_on_activate, may not hand over the keyboard
bool activate_node(output_t *m, desktop_t *d, node_t *n);

// mark node urgent and refresh its active visuals
void node_request_urgent(node_t *n);

// node on other side of first split in `dir` between n and root
node_t *find_fence_from(node_t *n, direction_t dir);
