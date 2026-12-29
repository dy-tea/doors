#include "registry.h"
#include <stdlib.h>
#include <wlr/util/log.h>

void registry_init(registry_t *reg) {
	if (reg == NULL)
		return;
	wl_list_init(&reg->entries);
	reg->count = 0;
	reg->ipc_table = NULL;
}

registry_entry_t *registry_entry_for(registry_t *reg, const uint32_t id) {
	if (reg == NULL)
		return NULL;

	registry_entry_t *entry;
	wl_list_for_each(entry, &reg->entries, link) {
		if (entry->id == id)
			return entry;
	}
	return NULL;
}

registry_entry_t *registry_entry_add(registry_t *reg, const char *kind, const uint32_t id,
		const void *impl, const char *name, const char status_char) {
	if (reg == NULL)
		return NULL;

	if (registry_entry_for(reg, id) != NULL) {
		wlr_log(WLR_ERROR, "%s id %d is already registered", kind, (int)id);
		return NULL;
	}

	registry_entry_t *entry = malloc(sizeof(*entry));
	if (entry == NULL)
		return NULL;

	entry->id = id;
	entry->status_char = status_char;
	entry->name = name;
	entry->impl = impl;
	wl_list_insert(reg->entries.prev, &entry->link);
	reg->count++;
	return entry;
}

uint32_t registry_next_id(const registry_t *reg) {
	uint32_t id = 0;
	if (reg == NULL)
		return id;

	const registry_entry_t *entry;
	wl_list_for_each(entry, &reg->entries, link) {
		if (entry->id >= id)
			id = entry->id + 1;
	}
	return id;
}

char registry_next_status_char(const registry_t *reg) {
	for (char c = 'A'; c <= 'Z'; c++) {
		bool taken = false;
		const registry_entry_t *entry;
		wl_list_for_each(entry, &reg->entries, link) {
			if (entry->status_char == c) {
				taken = true;
				break;
			}
		}
		if (!taken)
			return c;
	}
	return '?';
}

bool registry_find_by_name(registry_t *reg, const char *name, uint32_t *out) {
	if (reg == NULL || name == NULL)
		return false;

	const registry_entry_t *entry;
	wl_list_for_each(entry, &reg->entries, link) {
		if (streq(entry->name, name)) {
			if (out != NULL)
				*out = entry->id;
			return true;
		}
	}
	return false;
}

uint32_t registry_id_for_impl(const registry_t *reg, const void *impl) {
	if (reg == NULL || impl == NULL)
		return UINT32_MAX;

	const registry_entry_t *entry;
	wl_list_for_each(entry, &reg->entries, link) {
		if (entry->impl == impl)
			return entry->id;
	}
	return UINT32_MAX;
}

const void *registry_get_impl(registry_t *reg, const uint32_t id) {
	const registry_entry_t *entry = registry_entry_for(reg, id);
	return entry != NULL ? entry->impl : NULL;
}

const char *registry_name(registry_t *reg, const uint32_t id) {
	const registry_entry_t *entry = registry_entry_for(reg, id);
	return entry != NULL ? entry->name : NULL;
}

bool registry_rebuild_ipc_values(registry_t *reg) {
	if (reg == NULL)
		return false;

	str_pair_t *values = malloc((reg->count + 1) * sizeof(str_pair_t));
	if (values == NULL)
		return false;

	size_t n = 0;
	const registry_entry_t *entry;
	wl_list_for_each(entry, &reg->entries, link) {
		values[n++] = (str_pair_t){
			entry->name,
			(long)entry->id
		};
	}
	values[n] = (str_pair_t){
		NULL,
		0
	};

	free(reg->ipc_table);
	reg->ipc_table = values;
	return true;
}

const str_pair_t *registry_ipc_values(registry_t *reg) {
	if (reg == NULL)
		return NULL;
	if (reg->ipc_table == NULL)
		registry_rebuild_ipc_values(reg);
	return reg->ipc_table;
}
