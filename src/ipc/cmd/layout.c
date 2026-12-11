#include "ipc/args.h"
#include "ipc/registry.h"
#include "layout/layout.h"
#include "setting_cmd.h"

static bool layout_target(const uint32_t id, setting_target_t *out) {
	const layout_impl_t *impl = layout_get_impl((layout_t)id);
	if (impl == NULL)
		return false;

	*out = (setting_target_t){
		.name = impl->name,
		.settings = impl->settings,
		.settings_count = impl->settings_count,
		.commands = impl->commands,
		.reset = impl->reset,
	};
	return true;
}

static bool layout_find(const char *name, uint32_t *out) {
	layout_t id;
	if (!layout_find_by_name(name, &id))
		return false;

	*out = (uint32_t)id;
	return true;
}

static const setting_t *layout_find_setting(const uint32_t id, const char *name) {
	return layout_setting_find((layout_t)id, name);
}

static const command_t *layout_find_command(const uint32_t id, const char *name) {
	return layout_command_find((layout_t)id, name);
}

static bool layout_find_default(const uint32_t id, const char *name, char *buf, size_t bufsz) {
	return layout_setting_default((layout_t)id, name, buf, bufsz);
}

static bool layout_reset_setting(const uint32_t id, const char *name, char *err, size_t errsz,
		const bool dry_run) {
	return layout_setting_reset((layout_t)id, name, err, errsz, dry_run);
}

static const ipc_setting_ops_t layout_ops = {
	.cmd = "layout",
	.count = layout_count,
	.target = layout_target,
	.find_by_name = layout_find,
	.setting_find = layout_find_setting,
	.command_find = layout_find_command,
	.setting_default = layout_find_default,
	.setting_reset = layout_reset_setting,
};


#define LAYOUT_LEGACY_ARGS 32

// TODO: remove
bool ipc_cmd_layout_legacy(ipc_args_t *a, const char *name) {
	const char *layout_name, *option;
	if (!layout_legacy_lookup(name, &layout_name, &option))
		return false;

	char *argv[LAYOUT_LEGACY_ARGS];
	int count = 0;
	argv[count++] = (char *)option;

	ipc_args_t sub = *a;
	while (ipc_peek(&sub) != NULL) {
		if (count == LAYOUT_LEGACY_ARGS) {
			ipc_fail(a, "Too many arguments for \"%s\"\n", name);
			return true;
		}
		argv[count++] = (char *)ipc_take(&sub);
	}

	sub.v = argv;
	sub.n = count;
	ipc_setting_run(&sub, &layout_ops, layout_name);
	return true;
}

void ipc_cmd_layout(ipc_args_t *a) {
	ipc_setting_cmd(a, &layout_ops);
}
