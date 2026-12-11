#pragma once

#include "fwd.h"

#include <stdbool.h>

void scratchpad_init(void);
void scratchpad_fini(void);

void scratchpad_add(node_t *n);
void scratchpad_remove(node_t *n);
bool scratchpad_has(const node_t *n);

void scratchpad_show(node_t *n);
void scratchpad_hide(node_t *n);
void scratchpad_toggle(node_t *n);

void scratchpad_toggle_auto(void);

// park the shown scratchpad windows of the desktop being left
void scratchpad_hide_on_desktop_change(output_t *m);

node_t *scratchpad_find_by_app_id(const char *app_id);
node_t *scratchpad_find_by_title(const char *title);

// entry currently parked in the scratchpad, or NULL
node_t *scratchpad_find(const char *app_id, const char *title);

const char *scratchpad_origin_name(const node_t *n);

// number of parked entries, and the nth one in registration order
int scratchpad_count(void);
node_t *scratchpad_nth(int index);
