#pragma once

#include "fwd.h"

#include <stdbool.h>
#include <stddef.h>
#include <wlr/types/wlr_ext_workspace_v1.h>

void workspace_init(void);
void workspace_fini(void);
void workspace_sync(void);
void workspace_handle_destroy(desktop_t *desk);
void workspace_create_desktop(const char *name);
bool workspace_delete_desktop(desktop_t *desk);
void workspace_switch_to_desktop(const char *name);
void workspace_switch_to_desktop_by_index(int index);
void workspace_switch_to_last_desktop(void);
struct wlr_ext_workspace_handle_v1 *workspace_get_active(void);

void workspace_update_visibility(output_t *m, desktop_t *d);

// true when given node is shown on given desktop in an active layout and tab group
bool workspace_node_visible_in_desktop(const node_t *node, const desktop_t *d);

desktop_t *find_desktop_by_name(const char *name);
desktop_t *find_desktop_by_name_in_monitor(output_t *mon, const char *name);

void desktop_init(desktop_t *d, output_t *output, const char *name);

bool desktop_special_name(const char *name, char *out, size_t size);
desktop_t *desktop_special_get(output_t *m, const char *name);
bool desktop_special_toggle(output_t *m, const char *name);
desktop_t *desktop_next_normal(desktop_t *d, bool forward);
void desktop_special_close_if_empty(desktop_t *desk);

// move desktop to another output, false if move would empty its output
bool desktop_move_to_output(desktop_t *desk, output_t *target);
