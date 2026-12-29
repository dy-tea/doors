#pragma once

#include "str.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server-core.h>

typedef struct registry_entry_t {
	uint32_t id;
	char status_char;
	const char *name;
	const void *impl;
	struct wl_list link;
} registry_entry_t;

typedef struct {
	struct wl_list entries;
	size_t count;
	str_pair_t *ipc_table;
} registry_t;

void registry_init(registry_t *reg);

registry_entry_t *registry_entry_for(registry_t *reg, uint32_t id);
registry_entry_t *registry_entry_add(registry_t *reg, const char *kind, uint32_t id,
	const void *impl, const char *name, char status_char);

uint32_t registry_next_id(const registry_t *reg);
char registry_next_status_char(const registry_t *reg);

bool registry_find_by_name(registry_t *reg, const char *name, uint32_t *out);
uint32_t registry_id_for_impl(const registry_t *reg, const void *impl);
const void *registry_get_impl(registry_t *reg, uint32_t id);
const char *registry_name(registry_t *reg, uint32_t id);

bool registry_rebuild_ipc_values(registry_t *reg);
const str_pair_t *registry_ipc_values(registry_t *reg);
