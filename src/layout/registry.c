#include "layout/layout.h"
#include "layout/registry.h"
#include "registry.h"
#include "str.h"
#include "types.h"
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

#define REGISTRY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

static const struct {
	layout_t id;
	char status_char;
	const layout_impl_t *impl;
} builtin_layouts[] = {
	{LAYOUT_TILED, 'T', &tiled_impl},
	{LAYOUT_MONOCLE, 'M', &monocle_impl},
	{LAYOUT_SCROLLER, 'S', &scroller_impl},
	{LAYOUT_MASTER_STACK, 'K', &master_stack_impl},
	{LAYOUT_FLOATING, 'F', &floating_impl},
};

static registry_t layouts;
static bool layouts_ready;
static bool defaults_ready;

static void layouts_ensure(void) {
	if (layouts_ready)
		return;

	layouts_ready = true;
	registry_init(&layouts);

	for (size_t i = 0; i < REGISTRY_LEN(builtin_layouts); i++) {
		const layout_impl_t *impl = builtin_layouts[i].impl;
		if (registry_entry_add(&layouts, "layout", (uint32_t)builtin_layouts[i].id, impl, impl->name,
			builtin_layouts[i].status_char) == NULL)
			wlr_log(WLR_ERROR, "failed to register built-in layout \"%s\"", impl->name);
	}
}

void layout_init(void) {
	layouts_ensure();
	layout_defaults_init();
	defaults_ready = true;

	const registry_entry_t *entry;
	wl_list_for_each(entry, &layouts.entries, link)
		layout_defaults_capture((layout_t)entry->id);
}

layout_t layout_register(const layout_impl_t *impl) {
	layouts_ensure();

	if (impl == NULL || impl->name == NULL || impl->name[0] == '\0')
		return (layout_t)-1;

	if (layout_find_by_name(impl->name, NULL))
		return (layout_t)-1;

	registry_entry_t *entry = registry_entry_add(&layouts, "layout", registry_next_id(&layouts), impl,
		impl->name, registry_next_status_char(&layouts));
	if (entry == NULL) {
		wlr_log(WLR_ERROR, "failed to allocate registry entry for layout \"%s\"", impl->name);
		return (layout_t)-1;
	}

	if (defaults_ready)
		layout_defaults_capture((layout_t)entry->id);

	if (!registry_rebuild_ipc_values(&layouts))
		wlr_log(WLR_ERROR, "failed to rebuild layout IPC table");

	wlr_log(WLR_INFO, "registered layout \"%s\" (id %d)", impl->name, (int)entry->id);
	return (layout_t)entry->id;
}

size_t layout_count(void) {
	layouts_ensure();
	return layouts.count;
}

const char *layout_name(const layout_t layout) {
	layouts_ensure();
	return registry_name(&layouts, (uint32_t)layout);
}

char layout_to_char(const layout_t layout) {
	layouts_ensure();
	const registry_entry_t *entry = registry_entry_for(&layouts, (uint32_t)layout);
	return entry != NULL ? entry->status_char : '?';
}

bool layout_find_by_name(const char *name, layout_t *out) {
	layouts_ensure();
	uint32_t id;
	if (!registry_find_by_name(&layouts, name, &id))
		return false;

	if (out != NULL)
		*out = (layout_t)id;
	return true;
}

layout_t layout_id_for(const layout_impl_t *impl) {
	layouts_ensure();
	if (impl == NULL)
		return (layout_t)-1;

	uint32_t id = registry_id_for_impl(&layouts, impl);
	return id == UINT32_MAX ? (layout_t)-1 : (layout_t)id;
}

const str_pair_t *layout_ipc_values(void) {
	layouts_ensure();
	return registry_ipc_values(&layouts);
}

const layout_impl_t *layout_get_impl(const layout_t layout) {
	layouts_ensure();
	return registry_get_impl(&layouts, (uint32_t)layout);
}
