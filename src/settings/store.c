#include "settings/store.h"
#include "str.h"

const setting_t *settings_find(const setting_t *settings, const size_t count, const char *name) {
	if (name == NULL || settings == NULL)
		return NULL;

	for (size_t i = 0; i < count; i++) {
		const setting_t *s = &settings[i];
		if (streq(name, s->name) || (s->alias != NULL && streq(name, s->alias)))
			return s;
	}
	return NULL;
}

const command_t *settings_command_find(const command_t *commands, const char *name) {
	if (name == NULL || commands == NULL)
		return NULL;

	for (const command_t *c = commands; c->name != NULL; c++) {
		if (streq(name, c->name))
			return c;
	}
	return NULL;
}

bool settings_format(const setting_t *settings, const size_t count, const char *name, char *buf,
		const size_t bufsz) {
	const setting_t *s = settings_find(settings, count, name);
	if (s == NULL)
		return false;

	setting_format(s, buf, bufsz);
	return true;
}

bool settings_set(const setting_t *settings, const size_t count, const char *name, const char *value,
		char *err, const size_t errsz, const bool dry_run) {
	const setting_t *s = settings_find(settings, count, name);
	if (s == NULL) {
		setting_err(err, errsz, "unknown setting \"%s\"\n", name);
		return false;
	}

	return setting_apply(s, value, err, errsz, dry_run);
}

void settings_store_init(setting_defaults_t *store) {
	setting_defaults_init(store);
}

void settings_store_capture(setting_defaults_t *store, const uint32_t id, const setting_t *settings,
		const size_t count) {
	setting_defaults_capture(store, id, settings, count);
}

bool settings_store_default_format(setting_defaults_t *store, const uint32_t id,
		const setting_t *settings, const size_t count, const char *name, char *buf, const size_t bufsz) {
	const setting_t *s = settings_find(settings, count, name);
	if (s == NULL)
		return false;

	const void *value = setting_defaults_get(store, id, settings, count, s);
	if (value == NULL)
		return false;

	setting_format_value(s, value, buf, bufsz);
	return true;
}

bool settings_store_reset(setting_defaults_t *store, const uint32_t id, const setting_t *settings,
		const size_t count, const char *name, char *err, const size_t errsz, const bool dry_run) {
	const setting_t *s = settings_find(settings, count, name);
	if (s == NULL) {
		setting_err(err, errsz, "unknown setting \"%s\"\n", name);
		return false;
	}

	char dflt[512];
	if (!settings_store_default_format(store, id, settings, count, s->name, dflt, sizeof(dflt))) {
		setting_err(err, errsz, "%s: no recorded default\n", s->name);
		return false;
	}

	str_rtrim(dflt);
	return setting_apply(s, dflt, err, errsz, dry_run);
}
