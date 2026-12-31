#include "settings/defaults.h"
#include "settings/settings.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void defaults_entry_free(setting_defaults_entry_t *entry) {
	free(entry->data);
	free(entry);
}

static size_t defaults_offset(const setting_t *settings, const size_t index) {
	size_t total = 0;
	for (size_t i = 0; i <= index; i++) {
		const size_t align = setting_storage_align(&settings[i]);
		total = (total + align - 1) & ~(align - 1);
		if (i < index)
			total += setting_storage_size(&settings[i]);
	}
	return total;
}

void setting_defaults_init(setting_defaults_t *store) {
	if (store == NULL)
		return;

	if (store->ready) {
		setting_defaults_entry_t *entry, *tmp;
		wl_list_for_each_safe(entry, tmp, &store->entries, link) {
			wl_list_remove(&entry->link);
			defaults_entry_free(entry);
		}
	}

	wl_list_init(&store->entries);
	store->ready = true;
}

static setting_defaults_entry_t *defaults_for(const setting_defaults_t *store, const uint32_t id) {
	if (!store->ready)
		return NULL;

	setting_defaults_entry_t *entry;
	wl_list_for_each(entry, &store->entries, link) {
		if (entry->id == id)
			return entry;
	}
	return NULL;
}

void setting_defaults_capture(setting_defaults_t *store, const uint32_t id,
		const setting_t *settings, const size_t count) {
	if (store == NULL || settings == NULL || count == 0)
		return;
	if (defaults_for(store, id) != NULL)
		return;

	setting_defaults_entry_t *entry = calloc(1, sizeof(*entry));
	if (entry == NULL)
		return;

	entry->count = count;

	size_t total = 0;
	for (size_t i = 0; i < entry->count; i++) {
		const size_t align = setting_storage_align(&settings[i]);
		total = (total + align - 1) & ~(align - 1);
		total += setting_storage_size(&settings[i]);
	}

	entry->data = malloc(total > 0 ? total : 1);
	if (entry->data == NULL) {
		defaults_entry_free(entry);
		return;
	}

	for (size_t i = 0; i < entry->count; i++) {
		const size_t offset = defaults_offset(settings, i);
		memcpy(entry->data + offset, settings[i].ptr, setting_storage_size(&settings[i]));
	}

	entry->id = id;
	wl_list_insert(store->entries.prev, &entry->link);
}

const void *setting_defaults_get(setting_defaults_t *store, const uint32_t id,
		const setting_t *settings, const size_t count, const setting_t *s) {
	if (store == NULL || !store->ready || settings == NULL || s == NULL)
		return NULL;

	size_t index = SIZE_MAX;
	for (size_t i = 0; i < count; i++) {
		if (&settings[i] == s) {
			index = i;
			break;
		}
	}
	if (index == SIZE_MAX)
		return NULL;

	const setting_defaults_entry_t *entry = defaults_for(store, id);
	if (entry == NULL || index >= entry->count)
		return NULL;

	return entry->data + defaults_offset(settings, index);
}
