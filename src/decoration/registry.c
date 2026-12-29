#include "decoration.h"
#include "decoration/registry.h"
#include "registry.h"
#include "str.h"
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#define REGISTRY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

static const decoration_impl_t *const builtin_decorations[] = {
	&decoration_none_impl,
	&decoration_titlebar_impl,
};

static registry_t decorations;
static bool decorations_ready;
static bool defaults_ready;
static decoration_t active_decoration = DECORATION_NONE_ID;

static void decorations_ensure(void) {
	if (decorations_ready)
		return;

	decorations_ready = true;
	registry_init(&decorations);

	for (size_t i = 0; i < REGISTRY_LEN(builtin_decorations); i++) {
		const decoration_impl_t *impl = builtin_decorations[i];
		if (registry_entry_add(&decorations, "decoration", (uint32_t)i, impl, impl->name, '?') == NULL)
			wlr_log(WLR_ERROR, "failed to register built-in decoration \"%s\"", impl->name);
	}
}

void decoration_init(void) {
	decorations_ensure();
	decoration_defaults_init();
	defaults_ready = true;

	active_decoration = DECORATION_NONE_ID;

	const registry_entry_t *entry;
	wl_list_for_each(entry, &decorations.entries, link)
		decoration_defaults_capture((decoration_t)entry->id);
}

decoration_t decoration_register(const decoration_impl_t *impl) {
	decorations_ensure();

	if (impl == NULL || impl->name == NULL || impl->name[0] == '\0')
		return DECORATION_INVALID;

	if (decoration_find_by_name(impl->name, NULL))
		return DECORATION_INVALID;

	registry_entry_t *entry = registry_entry_add(&decorations, "decoration",
		registry_next_id(&decorations), impl, impl->name, '?');
	if (entry == NULL) {
		wlr_log(WLR_ERROR, "failed to allocate registry entry for decoration \"%s\"", impl->name);
		return DECORATION_INVALID;
	}

	if (defaults_ready)
		decoration_defaults_capture((decoration_t)entry->id);

	if (!registry_rebuild_ipc_values(&decorations))
		wlr_log(WLR_ERROR, "failed to rebuild decoration IPC table");

	wlr_log(WLR_INFO, "registered decoration \"%s\" (id %d)", impl->name, (int)entry->id);
	return (decoration_t)entry->id;
}

size_t decoration_count(void) {
	decorations_ensure();
	return decorations.count;
}

const char *decoration_name(const decoration_t id) {
	decorations_ensure();
	return registry_name(&decorations, id);
}

const decoration_impl_t *decoration_get_impl(const decoration_t id) {
	decorations_ensure();
	return registry_get_impl(&decorations, id);
}

bool decoration_find_by_name(const char *name, decoration_t *out) {
	decorations_ensure();
	uint32_t id;
	if (!registry_find_by_name(&decorations, name, &id))
		return false;

	if (out != NULL)
		*out = (decoration_t)id;
	return true;
}

const str_pair_t *decoration_ipc_values(void) {
	decorations_ensure();
	return registry_ipc_values(&decorations);
}

decoration_t decoration_active_id(void) {
	decorations_ensure();
	return active_decoration;
}

void decoration_set_active_id(const decoration_t id) {
	decorations_ensure();
	if (registry_entry_for(&decorations, id) != NULL)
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
