#include "input/cursor.h"
#include "input/input.h"
#include "ipc/args.h"
#include "ipc/registry.h"
#include "parse.h"
#include "str.h"
#include <stdlib.h>
#include <string.h>

static const str_pair_t input_type_values[] = {
	{"keyboard", INPUT_CONFIG_TYPE_KEYBOARD},
	{"pointer", INPUT_CONFIG_TYPE_POINTER},
	{"touchpad", INPUT_CONFIG_TYPE_TOUCHPAD},
	{"touchscreen", INPUT_CONFIG_TYPE_TOUCH},
	{"tablet", INPUT_CONFIG_TYPE_TABLET},
	{"tablet_pad", INPUT_CONFIG_TYPE_TABLET_PAD},
	{"switch", INPUT_CONFIG_TYPE_SWITCH},
	{"any", INPUT_CONFIG_TYPE_ANY},
	IPC_ENUM_END,
};

void ipc_cmd_input(ipc_args_t *a) {
	const char *identifier = NULL;
	enum input_config_type type = INPUT_CONFIG_TYPE_ANY;

	const char *first = ipc_peek(a);
	if (first && !str_starts(first, "type:") && !streq(first, "xcursor_size")) {
		identifier = ipc_take(a);
	}

	const char *type_spec;
	if (parse_prefixed(ipc_peek(a), "type:", &type_spec)) {
		ipc_take(a);
		const char *spec = str_ltrim(type_spec);

		long value;
		if (!ipc_enum_names(a, "type", spec, input_type_values, &value))
			return;

		type = (enum input_config_type)value;
	}

	const char *property;
	if (!ipc_need(a, "property", &property))
		return;

	const char *value = ipc_peek(a) ? ipc_peek(a) : "";

	char value_buf[256];
	if (streq(property, "calibration_matrix")) {
		str_copy(value_buf, sizeof(value_buf), value);
		ipc_take(a);
		ipc_foreach(a, rest) {
			if (!str_append_sep(value_buf, sizeof(value_buf), " ", rest))
				break;
		}
		value = value_buf;

		float matrix[6];
		if (!input_parse_calibration_matrix(value, matrix)) {
			ipc_fail(a, "input calibration_matrix: expected 6 numbers\n");
			return;
		}
	}

	if (streq(property, "xcursor_size")) {
		long size;
		if (!parse_long(value, &size) || size < 1 || size > 512) {
			ipc_fail(a, "input xcursor_size: expected 1-512\n");
			return;
		}

		if (a->dry_run) {
			ipc_ok(a, "ok\n");
			return;
		}

		if (!cursor_set_size((uint32_t)size)) {
			ipc_fail(a, "input xcursor_size: failed to load cursor theme\n");
			return;
		}
		setenv("XCURSOR_SIZE", value, true);
		ipc_ok(a, "ok\n");
		return;
	}

	// the setter is the only place that knows the property names, so a dry run
	// runs it on a throwaway config instead of touching the live ones
	if (a->dry_run) {
		input_config_t *probe = input_config_create(identifier);
		if (!probe) {
			ipc_fail(a, "Failed to create config\n");
			return;
		}

		bool known = input_config_set_value(probe, property, value);
		input_config_destroy(probe);

		if (!known) {
			ipc_fail(a, "Unknown property \"%s\"\n", property);
			return;
		}
		ipc_ok(a, "ok\n");
		return;
	}

	input_config_t *config = NULL;
	for (size_t i = 0; i < num_input_configs; i++) {
		input_config_t *cfg = input_configs[i];
		if (identifier) {
			if (cfg->identifier && streq(cfg->identifier, identifier)) {
				config = cfg;
				break;
			}
		} else if (cfg->type == type && cfg->identifier == NULL) {
			config = cfg;
			break;
		}
	}

	if (!config) {
		config = input_config_create(identifier);
		if (!config) {
			ipc_fail(a, "Failed to create config\n");
			return;
		}
		config->type = type;
		input_config_add(config);
	}

	if (!input_config_set_value(config, property, value)) {
		ipc_fail(a, "Unknown property \"%s\"\n", property);
		return;
	}

	input_apply_config_all_pointers();
	input_apply_config_all_touches();
	input_apply_config_all_keyboards();
	ipc_ok(a, "ok\n");
}
