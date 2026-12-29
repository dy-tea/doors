#pragma once

#include "settings.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server-core.h>

typedef struct setting_defaults_entry_t {
	uint32_t id;
	unsigned char *data;
	size_t *offset;
	size_t *size;
	size_t count;
	struct wl_list link;
} setting_defaults_entry_t;

typedef struct {
	struct wl_list entries;
	bool ready;
} setting_defaults_t;

void setting_defaults_init(setting_defaults_t *store);
void setting_defaults_capture(setting_defaults_t *store, uint32_t id, const setting_t *settings,
	size_t count);
const void *setting_defaults_get(setting_defaults_t *store, uint32_t id, const setting_t *settings,
	size_t count, const setting_t *s);
