#pragma once

#include "ipc/args.h"
#include "settings/settings.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct setting_target_t {
	const char *name;
	const setting_t *settings;
	size_t settings_count;
	const command_t *commands;
	void (*reset)(void);
} setting_target_t;

typedef struct ipc_setting_ops_t {
	const char *cmd; // command name used in messages, e.g. "layout"

	size_t (*count)(void);
	bool (*target)(uint32_t id, setting_target_t *out);
	bool (*find_by_name)(const char *name, uint32_t *out);
	const setting_t * (*setting_find)(uint32_t id, const char *name);
	const command_t * (*command_find)(uint32_t id, const char *name);
	bool (*setting_default)(uint32_t id, const char *name, char *buf, size_t bufsz);
	bool (*setting_reset)(uint32_t id, const char *name, char *err, size_t errsz, bool dry_run);
} ipc_setting_ops_t;

void ipc_setting_cmd(ipc_args_t *a, const ipc_setting_ops_t *ops);
void ipc_setting_run(ipc_args_t *a, const ipc_setting_ops_t *ops, const char *name);
