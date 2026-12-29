#include "decoration.h"
#include "decoration/registry.h"
#include "settings/store.h"

const setting_t *decoration_setting_find(const decoration_t id, const char *name) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return NULL;

	return settings_find(impl->settings, impl->settings_count, name);
}

const command_t *decoration_command_find(const decoration_t id, const char *name) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return NULL;

	return settings_command_find(impl->commands, name);
}

bool decoration_setting_format(const decoration_t id, const char *name, char *buf,
		const size_t bufsz) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return false;

	return settings_format(impl->settings, impl->settings_count, name, buf, bufsz);
}

bool decoration_setting_set(const decoration_t id, const char *name, const char *value, char *err,
		const size_t errsz, const bool dry_run) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return settings_set(NULL, 0, name, value, err, errsz, dry_run);

	return settings_set(impl->settings, impl->settings_count, name, value, err, errsz, dry_run);
}

static setting_defaults_t decoration_defaults;

void decoration_defaults_init(void) {
	settings_store_init(&decoration_defaults);
}

void decoration_defaults_capture(const decoration_t id) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return;

	settings_store_capture(&decoration_defaults, id, impl->settings, impl->settings_count);
}

bool decoration_setting_default(const decoration_t id, const char *name, char *buf,
		const size_t bufsz) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return false;

	return settings_store_default_format(&decoration_defaults, id, impl->settings, impl->settings_count,
		name, buf, bufsz);
}

bool decoration_setting_reset(const decoration_t id, const char *name, char *err, const size_t errsz,
		const bool dry_run) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return settings_store_reset(&decoration_defaults, id, NULL, 0, name, err, errsz, dry_run);

	return settings_store_reset(&decoration_defaults, id, impl->settings, impl->settings_count, name,
		err, errsz, dry_run);
}
