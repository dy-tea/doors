#include "decoration.h"
#include "decoration/registry.h"
#include "str.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>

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

typedef struct decoration_defaults_t {
	decoration_t decoration;
	unsigned char *data;
	size_t *offset;
	size_t *size;
	size_t count;
	struct wl_list link;
} decoration_defaults_t;

static struct wl_list decoration_defaults;
static bool decoration_defaults_ready;

static size_t setting_storage_align(const setting_t *s) {
	switch (s->type) {
	case SETTING_BOOL:
		return _Alignof(bool);
	case SETTING_INT:
	case SETTING_ENUM:
		return _Alignof(int);
	case SETTING_FLOAT:
	case SETTING_RGBA:
		return _Alignof(float);
	case SETTING_DOUBLE:
		return _Alignof(double);
	case SETTING_STR:
		return 1;
	}
	return 1;
}

static void defaults_entry_free(decoration_defaults_t *entry) {
	free(entry->data);
	free(entry->offset);
	free(entry->size);
	free(entry);
}

void decoration_defaults_init(void) {
	if (decoration_defaults_ready) {
		decoration_defaults_t *entry, *tmp;
		wl_list_for_each_safe(entry, tmp, &decoration_defaults, link) {
			wl_list_remove(&entry->link);
			defaults_entry_free(entry);
		}
	}

	wl_list_init(&decoration_defaults);
	decoration_defaults_ready = true;
}

static decoration_defaults_t *defaults_for(const decoration_t id) {
	if (!decoration_defaults_ready)
		return NULL;

	decoration_defaults_t *entry;
	wl_list_for_each(entry, &decoration_defaults, link) {
		if (entry->decoration == id)
			return entry;
	}
	return NULL;
}

void decoration_defaults_capture(const decoration_t id) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL || impl->settings == NULL || impl->settings_count == 0)
		return;
	if (defaults_for(id) != NULL)
		return;

	decoration_defaults_t *entry = calloc(1, sizeof(*entry));
	if (entry == NULL)
		return;

	entry->count = impl->settings_count;
	entry->offset = calloc(entry->count, sizeof(*entry->offset));
	entry->size = calloc(entry->count, sizeof(*entry->size));
	if (entry->offset == NULL || entry->size == NULL) {
		defaults_entry_free(entry);
		return;
	}

	size_t total = 0;
	for (size_t i = 0; i < entry->count; i++) {
		const size_t align = setting_storage_align(&impl->settings[i]);
		total = (total + align - 1) & ~(align - 1);

		entry->offset[i] = total;
		entry->size[i] = setting_storage_size(&impl->settings[i]);
		total += entry->size[i];
	}

	entry->data = malloc(total > 0 ? total : 1);
	if (entry->data == NULL) {
		defaults_entry_free(entry);
		return;
	}

	for (size_t i = 0; i < entry->count; i++)
		memcpy(entry->data + entry->offset[i], impl->settings[i].ptr, entry->size[i]);

	entry->decoration = id;
	wl_list_insert(decoration_defaults.prev, &entry->link);
}

static const void *setting_default(const decoration_t id, const setting_t *s) {
	const decoration_impl_t *impl = decoration_get_impl(id);
	if (impl == NULL || impl->settings == NULL)
		return NULL;

	size_t index = SIZE_MAX;
	for (size_t i = 0; i < impl->settings_count; i++) {
		if (&impl->settings[i] == s) {
			index = i;
			break;
		}
	}
	if (index == SIZE_MAX)
		return NULL;

	const decoration_defaults_t *entry = defaults_for(id);
	if (entry == NULL || index >= entry->count)
		return NULL;

	return entry->data + entry->offset[index];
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
