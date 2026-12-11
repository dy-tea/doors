#include "decoration.h"
#include "ipc/args.h"
#include "ipc/registry.h"
#include "setting_cmd.h"

static bool decoration_target(const uint32_t id, setting_target_t *out) {
	const decoration_impl_t *impl = decoration_get_impl((decoration_t)id);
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

static bool decoration_find(const char *name, uint32_t *out) {
	decoration_t id;
	if (!decoration_find_by_name(name, &id))
		return false;

	*out = (uint32_t)id;
	return true;
}

static const setting_t *decoration_find_setting(const uint32_t id, const char *name) {
	return decoration_setting_find((decoration_t)id, name);
}

static const command_t *decoration_find_command(const uint32_t id, const char *name) {
	return decoration_command_find((decoration_t)id, name);
}

static bool decoration_find_default(const uint32_t id, const char *name, char *buf, size_t bufsz) {
	return decoration_setting_default((decoration_t)id, name, buf, bufsz);
}

static bool decoration_reset_setting(const uint32_t id, const char *name, char *err, size_t errsz,
		const bool dry_run) {
	return decoration_setting_reset((decoration_t)id, name, err, errsz, dry_run);
}

static const ipc_setting_ops_t decoration_ops = {
	.cmd = "decoration",
	.count = decoration_count,
	.target = decoration_target,
	.find_by_name = decoration_find,
	.setting_find = decoration_find_setting,
	.command_find = decoration_find_command,
	.setting_default = decoration_find_default,
	.setting_reset = decoration_reset_setting,
};

void ipc_cmd_decoration(ipc_args_t *a) {
	ipc_setting_cmd(a, &decoration_ops);
}
