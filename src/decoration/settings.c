#include "decoration.h"
#include "decoration/registry.h"
#include "settings_defaults.h"
#include "str.h"

const setting_t *decoration_setting_find(const decoration_t id, const char *name) {
	if (name == NULL)
		return NULL;

	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL || impl->settings == NULL)
		return NULL;

	for (size_t i = 0; i < impl->settings_count; i++) {
		const setting_t *s = &impl->settings[i];
		if (streq(name, s->name) || (s->alias != NULL && streq(name, s->alias)))
			return s;
	}
	return NULL;
}

const command_t *decoration_command_find(const decoration_t id, const char *name) {
	if (name == NULL)
		return NULL;

	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL || impl->commands == NULL)
		return NULL;

	for (const command_t *c = impl->commands; c->name != NULL; c++) {
		if (streq(name, c->name))
			return c;
	}
	return NULL;
}

bool decoration_setting_format(const decoration_t id, const char *name, char *buf,
		const size_t bufsz) {
	const setting_t *s = decoration_setting_find(id, name);
	if (s == NULL)
		return false;

	setting_format(s, buf, bufsz);
	return true;
}

bool decoration_setting_set(const decoration_t id, const char *name, const char *value, char *err,
		const size_t errsz, const bool dry_run) {
	const setting_t *s = decoration_setting_find(id, name);
	if (s == NULL) {
		setting_err(err, errsz, "unknown setting \"%s\"\n", name);
		return false;
	}

	return setting_apply(s, value, err, errsz, dry_run);
}

static setting_defaults_t decoration_defaults;

void decoration_defaults_init(void) {
	setting_defaults_init(&decoration_defaults);
}

void decoration_defaults_capture(const decoration_t id) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return;

	setting_defaults_capture(&decoration_defaults, id, impl->settings, impl->settings_count);
}

static const void *setting_default(const decoration_t id, const setting_t *s) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL)
		return NULL;

	return setting_defaults_get(&decoration_defaults, id, impl->settings, impl->settings_count, s);
}

bool decoration_setting_default(const decoration_t id, const char *name, char *buf,
		const size_t bufsz) {
	const setting_t *s = decoration_setting_find(id, name);
	if (s == NULL)
		return false;

	const void *value = setting_default(id, s);
	if (value == NULL)
		return false;

	setting_format_value(s, value, buf, bufsz);
	return true;
}

bool decoration_setting_reset(const decoration_t id, const char *name, char *err, const size_t errsz,
		const bool dry_run) {
	const setting_t *s = decoration_setting_find(id, name);
	if (s == NULL) {
		setting_err(err, errsz, "unknown setting \"%s\"\n", name);
		return false;
	}

	char dflt[512];
	if (!decoration_setting_default(id, s->name, dflt, sizeof(dflt))) {
		setting_err(err, errsz, "%s: no recorded default\n", s->name);
		return false;
	}

	str_rtrim(dflt);
	return setting_apply(s, dflt, err, errsz, dry_run);
}
