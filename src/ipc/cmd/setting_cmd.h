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

// one setting a reset restores
typedef struct setting_reset_target_t {
	const setting_t *setting;
	const char *name;
} setting_reset_target_t;

typedef struct setting_reset_ops_t {
	void *ctx;
	// 1 on default written, 0 on not recorded, -1 on error
	int (*default_value)(void *ctx, const setting_reset_target_t *t, char *buf, size_t bufsz, char *err,
		size_t errsz);
	// print current value of setting
	void (*format_value)(void *ctx, const setting_reset_target_t *t, char *buf, size_t bufsz);
	// value passed to apply, NULL to use the default text
	const char *(*reset_value)(void *ctx, const setting_reset_target_t *t, const char *dflt, char *buf,
		size_t bufsz);
	bool (*apply_value)(void *ctx, const setting_reset_target_t *t, const char *value, bool dry_run,
		char *err, size_t errsz);
	// reset command state after unnamed reset, true on reset
	bool (*reset_state)(void *ctx);
	const char *state_label;
} setting_reset_ops_t;

void ipc_setting_reset_targets(ipc_args_t *a, const setting_reset_target_t *targets, size_t total,
	bool named, const setting_reset_ops_t *ops);

void ipc_setting_cmd(ipc_args_t *a, const ipc_setting_ops_t *ops);
void ipc_setting_run(ipc_args_t *a, const ipc_setting_ops_t *ops, const char *name);
