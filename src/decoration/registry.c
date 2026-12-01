#include "decoration.h"
#include "decoration/registry.h"
#include "str.h"
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#define REGISTRY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

static const decoration_impl_t *const builtin_decorations[] = {
	&decoration_none_impl,
	&decoration_titlebar_impl,
};

typedef struct decoration_entry_t {
	decoration_t id;
	const decoration_impl_t *impl;
	struct wl_list link;
} decoration_entry_t;

static struct wl_list decorations;
static size_t decoration_total;
static bool decorations_ready;
static bool defaults_ready;
static str_pair_t *decoration_ipc_table;
static decoration_t active_decoration = DECORATION_NONE_ID;

static bool build_ipc_values(void);

static decoration_entry_t *entry_for(const decoration_t id) {
	decoration_entry_t *entry;
	wl_list_for_each(entry, &decorations, link) {
		if (entry->id == id)
			return entry;
	}
	return NULL;
}

static decoration_t next_decoration_id(void) {
	decoration_t id = 0;
	const decoration_entry_t *entry;
	wl_list_for_each(entry, &decorations, link) {
		if (entry->id >= id)
			id = entry->id + 1;
	}
	return id;
}

static decoration_entry_t *entry_add(const decoration_impl_t *impl, const decoration_t id) {
	if (entry_for(id) != NULL) {
		wlr_log(WLR_ERROR, "decoration id %d is already registered", (int)id);
		return NULL;
	}

	decoration_entry_t *entry = malloc(sizeof(*entry));
	if (entry == NULL)
		return NULL;

	entry->impl = impl;
	entry->id = id;
	wl_list_insert(decorations.prev, &entry->link);
	decoration_total++;
	return entry;
}

static void decorations_ensure(void) {
	if (decorations_ready)
		return;

	decorations_ready = true;
	wl_list_init(&decorations);

	for (size_t i = 0; i < REGISTRY_LEN(builtin_decorations); i++) {
		const decoration_impl_t *impl = builtin_decorations[i];
		if (entry_add(impl, (decoration_t)i) == NULL)
			wlr_log(WLR_ERROR, "failed to register built-in decoration \"%s\"", impl->name);
	}
}

void decoration_init(void) {
	decorations_ensure();
	decoration_defaults_init();
	defaults_ready = true;

	active_decoration = DECORATION_NONE_ID;

	const decoration_entry_t *entry;
	wl_list_for_each(entry, &decorations, link)
		decoration_defaults_capture(entry->id);
}

decoration_t decoration_register(const decoration_impl_t *impl) {
	decorations_ensure();

	if (impl == NULL || impl->name == NULL || impl->name[0] == '\0')
		return DECORATION_INVALID;

	if (decoration_find_by_name(impl->name, NULL))
		return DECORATION_INVALID;

	decoration_entry_t *entry = entry_add(impl, next_decoration_id());
	if (entry == NULL) {
		wlr_log(WLR_ERROR, "failed to allocate registry entry for decoration \"%s\"", impl->name);
		return DECORATION_INVALID;
	}

	if (defaults_ready)
		decoration_defaults_capture(entry->id);

	if (!build_ipc_values())
		wlr_log(WLR_ERROR, "failed to rebuild decoration IPC table");

	wlr_log(WLR_INFO, "registered decoration \"%s\" (id %d)", impl->name, (int)entry->id);
	return entry->id;
}

size_t decoration_count(void) {
	decorations_ensure();
	return decoration_total;
}

const char *decoration_name(const decoration_t id) {
	decorations_ensure();
	const decoration_entry_t *entry = entry_for(id);
	return entry != NULL ? entry->impl->name : NULL;
}

const decoration_impl_t *decoration_get_impl(const decoration_t id) {
	decorations_ensure();
	const decoration_entry_t *entry = entry_for(id);
	return entry != NULL ? entry->impl : NULL;
}

bool decoration_find_by_name(const char *name, decoration_t *out) {
	decorations_ensure();
	if (name == NULL)
		return false;

	const decoration_entry_t *entry;
	wl_list_for_each(entry, &decorations, link) {
		if (streq(entry->impl->name, name)) {
			if (out != NULL)
				*out = entry->id;
			return true;
		}
	}

	return false;
}

const str_pair_t *decoration_ipc_values(void) {
	decorations_ensure();
	if (decoration_ipc_table == NULL)
		build_ipc_values();
	return decoration_ipc_table;
}

decoration_t decoration_active_id(void) {
	decorations_ensure();
	return active_decoration;
}

void decoration_set_active_id(const decoration_t id) {
	decorations_ensure();
	if (entry_for(id) != NULL)
		active_decoration = id;
}

const char *decoration_active_name(void) {
	const char *name = decoration_name(decoration_active_id());
	return name != NULL ? name : "none";
}

bool decoration_set_active_name(const char *name, char *err, const size_t errsz) {
	decoration_t id;
	if (!decoration_find_by_name(name, &id)) {
		setting_err(err, errsz, "Unknown decoration \"%s\"\n", name != NULL ? name : "");
		return false;
	}

	active_decoration = id;
	return true;
}

const decoration_impl_t *decoration_active(void) {
	const decoration_impl_t *impl = decoration_get_impl(decoration_active_id());
	return impl != NULL ? impl : &decoration_none_impl;
}

static bool build_ipc_values(void) {
	decorations_ensure();

	str_pair_t *values = malloc((decoration_total + 1) * sizeof(str_pair_t));
	if (values == NULL)
		return false;

	size_t n = 0;
	const decoration_entry_t *entry;
	wl_list_for_each(entry, &decorations, link)
		values[n++] = (str_pair_t){
			entry->impl->name,
			(long)entry->id
		};
	values[n] = (str_pair_t){
		NULL,
		0
	};

	free(decoration_ipc_table);
	decoration_ipc_table = values;
	return true;
}
