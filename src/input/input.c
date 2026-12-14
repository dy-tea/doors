#include "input/input.h"
#include "input/keyboard.h"
#include "input/pointer.h"
#include "input/seat.h"
#include "input/touch.h"
#include "macros.h"
#include "output/output.h"
#include "parse.h"
#include "server.h"
#include "str.h"
#include <float.h>
#include <libinput.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_seat.h>

input_config_t *input_configs[MAX_INPUT_CONFIGS];
size_t num_input_configs = 0;

static int input_parse_bool(const char *value, int default_val);
static int parse_scancode(const char *value);

static enum input_config_type device_type_to_input_type(struct wlr_input_device *device) {
	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		return INPUT_CONFIG_TYPE_KEYBOARD;
	case WLR_INPUT_DEVICE_POINTER: {
		if (wlr_input_device_is_libinput(device)) {
			struct libinput_device *libinput_dev = wlr_libinput_get_device_handle(device);
			if (libinput_dev && libinput_device_config_tap_get_finger_count(libinput_dev) > 0)
				return INPUT_CONFIG_TYPE_TOUCHPAD;
		}
		return INPUT_CONFIG_TYPE_POINTER;
	}
	case WLR_INPUT_DEVICE_TOUCH:
		return INPUT_CONFIG_TYPE_TOUCH;
	case WLR_INPUT_DEVICE_TABLET:
		return INPUT_CONFIG_TYPE_TABLET;
	case WLR_INPUT_DEVICE_TABLET_PAD:
		return INPUT_CONFIG_TYPE_TABLET_PAD;
	case WLR_INPUT_DEVICE_SWITCH:
		return INPUT_CONFIG_TYPE_SWITCH;
	default:
		return INPUT_CONFIG_TYPE_ANY;
	}
}

bool device_is_touchpad(struct wlr_input_device *device) {
	if (device->type != WLR_INPUT_DEVICE_POINTER)
		return false;

	struct libinput_device *libinput_dev = wlr_libinput_get_device_handle(device);
	if (!libinput_dev)
		return false;

	return libinput_device_config_tap_get_finger_count(libinput_dev) > 0;
}

input_config_t *input_config_create(const char *identifier) {
	input_config_t *config = calloc(1, sizeof(input_config_t));
	if (!config)
		return NULL;

	if (identifier)
		config->identifier = strdup(identifier);

	config->repeat_rate = -1;
	config->repeat_delay = -1;
	config->xkb_numlock = -1;
	config->xkb_capslock = -1;
	config->pointer_accel = FLT_MIN;
	config->accel_profile = -1;
	config->tap_button_map = -1;
	config->drag_lock = -1;
	config->scroll_factor = FLT_MIN;
	config->scroll_button = -1;
	config->scroll_button_lock = -1;
	config->rotation_angle = FLT_MIN;
	config->calibration_matrix_set = false;
	config->tap = -1;
	config->drag = -1;
	config->natural_scroll = -1;
	config->left_handed = -1;
	config->dwt = -1;
	config->dwtp = -1;
	config->click_method = -1;
	config->middle_emulation = -1;
	config->scroll_method = -1;

	return config;
}

void input_config_destroy(input_config_t *config) {
	if (!config)
		return;

	free(config->identifier);
	free(config->xkb_layout);
	free(config->xkb_model);
	free(config->xkb_options);
	free(config->xkb_rules);
	free(config->xkb_variant);
	free(config->xkb_file);
	free(config->map_to_output);
	free(config);
}

input_config_t *input_config_get(const char *identifier) {
	if (!identifier)
		return NULL;
	for (size_t i = 0; i < num_input_configs; i++) {
		if (input_configs[i] && input_configs[i]->identifier && streq(input_configs[i]->identifier,
				identifier)) {
			return input_configs[i];
		}
	}
	return NULL;
}

input_config_t *input_config_get_for_device(const char *identifier, enum input_config_type type) {
	input_config_t *effective = input_config_create(identifier);
	if (!effective)
		return NULL;

	input_config_t *global = input_config_get("*");
	if (global)
		input_config_merge(effective, global);

	for (size_t i = 0; i < num_input_configs; i++) {
		input_config_t *cfg = input_configs[i];
		if (cfg && !cfg->identifier && cfg->type == type)
			input_config_merge(effective, cfg);
	}

	for (size_t i = 0; i < num_input_configs; i++) {
		input_config_t *cfg = input_configs[i];
		if (cfg && cfg->identifier && identifier && streq(cfg->identifier, identifier))
			if (cfg->type == INPUT_CONFIG_TYPE_ANY || cfg->type == type)
				input_config_merge(effective, cfg);
	}

	return effective;
}

bool input_config_add(input_config_t *config) {
	if (num_input_configs >= MAX_INPUT_CONFIGS) {
		wlr_log(WLR_ERROR, "Maximum number of input configs reached");
		return false;
	}

	input_configs[num_input_configs++] = config;
	return true;
}

void input_config_merge(input_config_t *base, const input_config_t *overlay) {
	if (!base || !overlay)
		return;

#define MERGE_STR(f) \
	if (overlay->f) { \
		free(base->f); \
		base->f = strdup(overlay->f); \
	}
	MERGE_STR(xkb_layout);
	MERGE_STR(xkb_model);
	MERGE_STR(xkb_options);
	MERGE_STR(xkb_rules);
	MERGE_STR(xkb_variant);
	MERGE_STR(xkb_file);
	MERGE_STR(map_to_output);
#undef MERGE_STR

#define MERGE_POS_INT(f) if (overlay->f > 0) base->f = overlay->f;
	MERGE_POS_INT(repeat_rate);
	MERGE_POS_INT(repeat_delay);
#undef MERGE_POS_INT

#define MERGE_SENT_INT(f, sent) if (overlay->f != (sent)) base->f = overlay->f;
	MERGE_SENT_INT(xkb_numlock, -1);
	MERGE_SENT_INT(xkb_capslock, -1);
	MERGE_SENT_INT(natural_scroll, -1);
	MERGE_SENT_INT(left_handed, -1);
	MERGE_SENT_INT(tap, -1);
	MERGE_SENT_INT(drag, -1);
	MERGE_SENT_INT(dwt, -1);
	MERGE_SENT_INT(dwtp, -1);
	MERGE_SENT_INT(middle_emulation, -1);
	MERGE_SENT_INT(scroll_button, -1);
	MERGE_SENT_INT(scroll_button_lock, -1);
#undef MERGE_SENT_INT

#define MERGE_SENT_ENUM(f, sent) if ((int)overlay->f != (sent)) base->f = overlay->f;
	MERGE_SENT_ENUM(accel_profile, -1);
	MERGE_SENT_ENUM(tap_button_map, -1);
	MERGE_SENT_ENUM(click_method, -1);
	MERGE_SENT_ENUM(scroll_method, -1);
	MERGE_SENT_ENUM(drag_lock, -1);
#undef MERGE_SENT_ENUM

#define MERGE_SENT_FLOAT(f, sent) if (overlay->f != (sent)) base->f = overlay->f;
	MERGE_SENT_FLOAT(pointer_accel, FLT_MIN);
	MERGE_SENT_FLOAT(scroll_factor, FLT_MIN);
	MERGE_SENT_FLOAT(rotation_angle, FLT_MIN);
#undef MERGE_SENT_FLOAT

	if (overlay->calibration_matrix_set) {
		base->calibration_matrix_set = true;
		for (int i = 0; i < 6; i++)
			base->calibration_matrix[i] = overlay->calibration_matrix[i];
	}
}

static int input_parse_bool(const char *value, int default_val) {
	bool v;
	if (!value || !parse_bool(value, &v))
		return default_val;

	return v ? 1 : 0;
}

static int parse_scancode(const char *value) {
	long v;
	if (!value || !parse_long(value, &v) || v < 0 || v > INT_MAX)
		return -1;

	return (int)v;
}

static bool set_str_field(char **field, const char *value) {
	free(*field);
	*field = strdup(value);
	return true;
}

bool input_parse_calibration_matrix(const char *value, float out[6]) {
	if (value == NULL || out == NULL)
		return false;

	const char *p = value;
	for (int i = 0; i < 6; i++) {
		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;

		char *end = NULL;
		const double v = strtod(p, &end);
		if (end == p || !isfinite(v))
			return false;

		out[i] = (float)v;
		p = end;
	} while (*p == ' ' || *p == '\t' || *p == ',')p++;

	return *p == '\0';
}

bool input_config_set_value(input_config_t *config, const char *name, const char *value) {
	if (!config || !name)
		return false;

	// string fields
	if (streq(name, "xkb_layout"))
		return set_str_field(&config->xkb_layout, value);
	if (streq(name, "xkb_model"))
		return set_str_field(&config->xkb_model, value);
	if (streq(name, "xkb_options"))
		return set_str_field(&config->xkb_options, value);
	if (streq(name, "xkb_rules"))
		return set_str_field(&config->xkb_rules, value);
	if (streq(name, "xkb_variant"))
		return set_str_field(&config->xkb_variant, value);
	if (streq(name, "xkb_file"))
		return set_str_field(&config->xkb_file, value);

	// integer fields
	if (streq(name, "repeat_rate")) {
		long v;
		if (parse_long(value, &v))
			config->repeat_rate = (int)v;
		return true;
	}
	if (streq(name, "repeat_delay")) {
		long v;
		if (parse_long(value, &v))
			config->repeat_delay = (int)v;
		return true;
	}
	if (streq(name, "xkb_numlock")) {
		config->xkb_numlock = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "xkb_capslock")) {
		config->xkb_capslock = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "natural_scroll")) {
		config->natural_scroll = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "left_handed")) {
		config->left_handed = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "tap")) {
		config->tap = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "drag")) {
		config->drag = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "dwt")) {
		config->dwt = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "dwtp")) {
		config->dwtp = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "middle_emulation")) {
		config->middle_emulation = input_parse_bool(value, -1);
		return true;
	}
	if (streq(name, "scroll_button")) {
		config->scroll_button = parse_scancode(value);
		return true;
	}
	if (streq(name, "scroll_button_lock")) {
		config->scroll_button_lock = input_parse_bool(value, -1);
		return true;
	}

	// floating point fields
	if (streq(name, "pointer_accel")) {
		double v;
		if (parse_double(value, &v))
			config->pointer_accel = v;
		return true;
	}
	if (streq(name, "scroll_factor")) {
		double v;
		if (parse_double(value, &v))
			config->scroll_factor = v;
		return true;
	}
	if (streq(name, "rotation_angle")) {
		double v;
		if (parse_double(value, &v))
			config->rotation_angle = v;
		return true;
	}

	// touchscreen fields
	if (streq(name, "calibration_matrix")) {
		float matrix[6];
		if (input_parse_calibration_matrix(value, matrix)) {
			memcpy(config->calibration_matrix, matrix, sizeof(matrix));
			config->calibration_matrix_set = true;
		}
		return true;
	}
	if (streq(name, "map_to_output")) {
		free(config->map_to_output);
		config->map_to_output = strdup(value != NULL ? value : "");
		return true;
	}

	// enum fields
	if (streq(name, "accel_profile")) {
		if (streq(value, "adaptive"))
			config->accel_profile = INPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE;
		else
			config->accel_profile = INPUT_CONFIG_ACCEL_PROFILE_FLAT;
		return true;
	}
	if (streq(name, "tap_button_map")) {
		if (streq(value, "lmr"))
			config->tap_button_map = INPUT_CONFIG_TAP_BUTTON_MAP_LMR;
		else
			config->tap_button_map = INPUT_CONFIG_TAP_BUTTON_MAP_LRM;
		return true;
	}
	if (streq(name, "drag_lock")) {
		const int lock = input_parse_bool(value, -1);
		if (lock != -1)
			config->drag_lock = lock ? INPUT_CONFIG_DRAG_LOCK_ENABLED : INPUT_CONFIG_DRAG_LOCK_DISABLED;
		return true;
	}
	if (streq(name, "click_method")) {
		if (streq(value, "none"))
			config->click_method = INPUT_CONFIG_CLICK_METHOD_NONE;
		else
			config->click_method = INPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
		return true;
	}
	if (streq(name, "scroll_method")) {
		if (streq(value, "edge"))
			config->scroll_method = INPUT_CONFIG_SCROLL_METHOD_EDGE;
		else if (streq(value, "button"))
			config->scroll_method = INPUT_CONFIG_SCROLL_METHOD_BUTTON;
		else if (streq(value, "none"))
			config->scroll_method = INPUT_CONFIG_SCROLL_METHOD_NONE;
		else
			config->scroll_method = INPUT_CONFIG_SCROLL_METHOD_TWOFINGER;
		return true;
	}

	return false;
}

static void set_device_output(struct wlr_input_device *device, const char *name) {
	if (name[0] == '\0') {
		wlr_cursor_map_input_to_output(server.cursor, device, NULL);
		return;
	}

	output_t *output = find_output_by_name(name);
	if (output == NULL || output->wlr_output == NULL) {
		wlr_log(WLR_ERROR, "input map_to_output: no output named '%s'", name);
		return;
	}

	wlr_cursor_map_input_to_output(server.cursor, device, output->wlr_output);
}

void input_config_apply(const input_config_t *config, struct wlr_input_device *device) {
	if (!config || !device)
		return;

	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD: {
		struct wlr_keyboard *keyboard = wlr_keyboard_from_input_device(device);
		if (!keyboard)
			break;

		struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
		if (!context)
			break;

		struct xkb_rule_names names = {0};
		if (config->xkb_layout)
			names.layout = config->xkb_layout;
		if (config->xkb_model)
			names.model = config->xkb_model;
		if (config->xkb_options)
			names.options = config->xkb_options;
		if (config->xkb_rules)
			names.rules = config->xkb_rules;
		if (config->xkb_variant)
			names.variant = config->xkb_variant;

		struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &names,
			XKB_KEYMAP_COMPILE_NO_FLAGS);
		if (keymap) {
			wlr_keyboard_set_keymap(keyboard, keymap);
			xkb_keymap_unref(keymap);
		}

		xkb_context_unref(context);

		int rate = config->repeat_rate > 0 ? config->repeat_rate : 25;
		int delay = config->repeat_delay > 0 ? config->repeat_delay : 600;
		wlr_keyboard_set_repeat_info(keyboard, rate, delay);

		if (config->xkb_numlock == 1 || config->xkb_capslock == 1) {
			uint32_t leds = 0;
			if (config->xkb_numlock == 1)
				leds |= WLR_LED_NUM_LOCK;
			if (config->xkb_capslock == 1)
				leds |= WLR_LED_CAPS_LOCK;
			wlr_keyboard_led_update(keyboard, leds);
		}

		wlr_log(WLR_INFO, "Applied keyboard config for device %s", device->name);
		break;
	}
	case WLR_INPUT_DEVICE_POINTER:
	case WLR_INPUT_DEVICE_TOUCH:
	case WLR_INPUT_DEVICE_TABLET:
	case WLR_INPUT_DEVICE_TABLET_PAD:
	case WLR_INPUT_DEVICE_SWITCH: {
		if (device->type == WLR_INPUT_DEVICE_POINTER && device->data) {
			pointer_t *pointer = device->data;
			pointer->scroll_factor = config->scroll_factor != FLT_MIN ? config->scroll_factor : 1.0;
		}

		// a touchscreen can be pinned to one output
		if (device->type == WLR_INPUT_DEVICE_TOUCH && config->map_to_output != NULL)
			set_device_output(device, config->map_to_output);

		if (!wlr_input_device_is_libinput(device))
			return;
		struct libinput_device *libinput_dev = wlr_libinput_get_device_handle(device);
		if (!libinput_dev)
			return;

		if (config->rotation_angle != FLT_MIN &&
				libinput_device_config_rotation_is_available(libinput_dev)) {
			double angle = fmod(config->rotation_angle, 360.0);
			if (angle < 0)
				angle += 360.0;
			libinput_device_config_rotation_set_angle(libinput_dev, (unsigned int)angle);
		}

		if (config->calibration_matrix_set &&
				libinput_device_config_calibration_has_matrix(libinput_dev)) {
			libinput_device_config_calibration_set_matrix(libinput_dev, config->calibration_matrix);
		}

		if (device_is_touchpad(device)) {
			if (config->tap != -1) {
				enum libinput_config_tap_state tap = config->tap ? LIBINPUT_CONFIG_TAP_ENABLED :
					LIBINPUT_CONFIG_TAP_DISABLED;
				libinput_device_config_tap_set_enabled(libinput_dev, tap);
			}

			if (config->drag != -1) {
				enum libinput_config_drag_state drag = config->drag ? LIBINPUT_CONFIG_DRAG_ENABLED :
					LIBINPUT_CONFIG_DRAG_DISABLED;
				libinput_device_config_tap_set_drag_enabled(libinput_dev, drag);
			}

			if ((int)config->drag_lock != -1) {
				enum libinput_config_drag_lock_state lock = config->drag_lock == INPUT_CONFIG_DRAG_LOCK_ENABLED
					? LIBINPUT_CONFIG_DRAG_LOCK_ENABLED : LIBINPUT_CONFIG_DRAG_LOCK_DISABLED;
				libinput_device_config_tap_set_drag_lock_enabled(libinput_dev, lock);
			}

			if ((int)config->tap_button_map != -1) {
				enum libinput_config_tap_button_map map = (config->tap_button_map ==
					INPUT_CONFIG_TAP_BUTTON_MAP_LMR) ? LIBINPUT_CONFIG_TAP_MAP_LMR : LIBINPUT_CONFIG_TAP_MAP_LRM;
				libinput_device_config_tap_set_button_map(libinput_dev, map);
			}
		}

		if (config->natural_scroll != -1 &&
			libinput_device_config_scroll_has_natural_scroll(libinput_dev))
			libinput_device_config_scroll_set_natural_scroll_enabled(libinput_dev, config->natural_scroll);

		if (config->dwt != -1 && libinput_device_config_dwt_is_available(libinput_dev)) {
			enum libinput_config_dwt_state dwt = config->dwt ? LIBINPUT_CONFIG_DWT_ENABLED :
				LIBINPUT_CONFIG_DWT_DISABLED;
			libinput_device_config_dwt_set_enabled(libinput_dev, dwt);
		}

		if (config->left_handed != -1 && libinput_device_config_left_handed_is_available(libinput_dev))
			libinput_device_config_left_handed_set(libinput_dev, config->left_handed);

		if (config->middle_emulation != -1 &&
				libinput_device_config_middle_emulation_is_available(libinput_dev)) {
			enum libinput_config_middle_emulation_state mid = config->middle_emulation ?
				LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED;
			libinput_device_config_middle_emulation_set_enabled(libinput_dev, mid);
		}

		if ((int)config->scroll_method != -1 &&
				libinput_device_config_scroll_get_methods(libinput_dev) != LIBINPUT_CONFIG_SCROLL_NO_SCROLL) {
			enum libinput_config_scroll_method method;
			switch (config->scroll_method) {
			case INPUT_CONFIG_SCROLL_METHOD_EDGE:
				method = LIBINPUT_CONFIG_SCROLL_EDGE;
				break;
			case INPUT_CONFIG_SCROLL_METHOD_BUTTON:
				method = LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN;
				break;
			case INPUT_CONFIG_SCROLL_METHOD_TWOFINGER:
				method = LIBINPUT_CONFIG_SCROLL_2FG;
				break;
			case INPUT_CONFIG_SCROLL_METHOD_NONE:
				method = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
				break;
			default:
				method = LIBINPUT_CONFIG_SCROLL_2FG;
			}
			libinput_device_config_scroll_set_method(libinput_dev, method);
		}

		if (config->scroll_button != -1 &&
				libinput_device_config_scroll_get_methods(libinput_dev) != LIBINPUT_CONFIG_SCROLL_NO_SCROLL) {
			libinput_device_config_scroll_set_button(libinput_dev, config->scroll_button);
		}

		if (config->scroll_button_lock != -1 &&
				libinput_device_config_scroll_get_methods(libinput_dev) != LIBINPUT_CONFIG_SCROLL_NO_SCROLL) {
			enum libinput_config_scroll_button_lock_state lock = config->scroll_button_lock ?
				LIBINPUT_CONFIG_SCROLL_BUTTON_LOCK_ENABLED : LIBINPUT_CONFIG_SCROLL_BUTTON_LOCK_DISABLED;
			libinput_device_config_scroll_set_button_lock(libinput_dev, lock);
		}

		if ((int)config->click_method != -1 &&
				libinput_device_config_click_get_methods(libinput_dev) != LIBINPUT_CONFIG_CLICK_METHOD_NONE) {
			enum libinput_config_click_method method;
			switch (config->click_method) {
			case INPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS:
				method = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
				break;
			case INPUT_CONFIG_CLICK_METHOD_CLICKFINGER:
				method = LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER;
				break;
			case INPUT_CONFIG_CLICK_METHOD_NONE:
				method = LIBINPUT_CONFIG_CLICK_METHOD_NONE;
				break;
			default:
				method = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
			}
			libinput_device_config_click_set_method(libinput_dev, method);
		}

		if (libinput_device_config_accel_is_available(libinput_dev)) {
			if (config->pointer_accel != FLT_MIN)
				libinput_device_config_accel_set_speed(libinput_dev, config->pointer_accel);

			if ((int)config->accel_profile != -1) {
				enum libinput_config_accel_profile profile = (config->accel_profile ==
					INPUT_CONFIG_ACCEL_PROFILE_FLAT) ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT :
					LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE;
				libinput_device_config_accel_set_profile(libinput_dev, profile);
			}
		}
		wlr_log(WLR_INFO, "Applied libinput config for device %s (type %d)", device->name, device->type);
		break;
	}
	default:
		break;
	}
}

void input_apply_config(struct wlr_input_device *device) {
	if (!device || !wlr_input_device_is_libinput(device))
		return;

	enum input_config_type type = device_type_to_input_type(device);
	input_config_t *config = input_config_get_for_device(device->name, type);

	if (config) {
		wlr_log(WLR_DEBUG, "Applying config for %s (tap: %d)", device->name, config->tap);
		input_config_apply(config, device);
		input_config_destroy(config);
	}
}

void input_apply_config_all_keyboards(void) {
	keyboard_t *keyboard, *tmp;
	wl_list_for_each_safe(keyboard, tmp, &server.physical_keyboards, all_link) {
		input_apply_config(&keyboard->wlr_keyboard->base);
		keyboard->repeat_rate = keyboard->wlr_keyboard->repeat_info.rate;
		keyboard->repeat_delay = keyboard->wlr_keyboard->repeat_info.delay;
		keyboard_group_remove_invalid(keyboard);
		if (!keyboard->group)
			keyboard_group_add(keyboard);
	}
}

void input_apply_config_all_pointers(void) {
	pointer_t *pointer;
	wl_list_for_each(pointer, &server.pointers, link)
		input_apply_config(&pointer->wlr_pointer->base);
}

void input_apply_config_all_touches(void) {
	touch_t *touch;
	wl_list_for_each(touch, &server.touches, link)
		input_apply_config(&touch->wlr_touch->base);
}

void input_update_seat_caps(void) {
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&server.keyboards))
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	if (server.num_touches > 0)
		caps |= WL_SEAT_CAPABILITY_TOUCH;

	seat_t *seat;
	wl_list_for_each(seat, &server.seats, link) {
		if (seat->wlr_seat != NULL)
			wlr_seat_set_capabilities(seat->wlr_seat, caps);
	}
}

void input_init(void) {
	ONCE();
	for (size_t i = 0; i < num_input_configs; i++) {
		input_config_destroy(input_configs[i]);
		input_configs[i] = NULL;
	}
	num_input_configs = 0;

	input_config_t *wildcard = input_config_create("*");
	if (wildcard)
		input_config_add(wildcard);

	wlr_log(WLR_INFO, "Input subsystem initialized");
}

void input_fini(void) {
	ONCE();
	touch_fini();

	for (size_t i = 0; i < num_input_configs; i++) {
		input_config_destroy(input_configs[i]);
		input_configs[i] = NULL;
	}
	num_input_configs = 0;

	wlr_log(WLR_INFO, "Input subsystem finalized");
}
