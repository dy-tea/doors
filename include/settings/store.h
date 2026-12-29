#pragma once

#include "settings.h"
#include "defaults.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

const setting_t *settings_find(const setting_t *settings, size_t count, const char *name);
const command_t *settings_command_find(const command_t *commands, const char *name);

bool settings_format(const setting_t *settings, size_t count, const char *name, char *buf,
	size_t bufsz);
bool settings_set(const setting_t *settings, size_t count, const char *name, const char *value,
	char *err, size_t errsz, bool dry_run);

void settings_store_init(setting_defaults_t *store);
void settings_store_capture(setting_defaults_t *store, uint32_t id, const setting_t *settings,
	size_t count);
bool settings_store_default_format(setting_defaults_t *store, uint32_t id, const setting_t *settings,
	size_t count, const char *name, char *buf, size_t bufsz);
bool settings_store_reset(setting_defaults_t *store, uint32_t id, const setting_t *settings,
	size_t count, const char *name, char *err, size_t errsz, bool dry_run);
