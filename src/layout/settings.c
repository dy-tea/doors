#include "ipc/args.h"
#include "layout/layout.h"
#include "settings/store.h"
#include "str.h"

const setting_t *layout_setting_find(const layout_t layout, const char *name) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return NULL;

	return settings_find(impl->settings, impl->settings_count, name);
}

const command_t *layout_command_find(const layout_t layout, const char *name) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return NULL;

	return settings_command_find(impl->commands, name);
}

bool layout_setting_format(const layout_t layout, const char *name, char *buf, const size_t bufsz) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return false;

	return settings_format(impl->settings, impl->settings_count, name, buf, bufsz);
}

bool layout_setting_set(const layout_t layout, const char *name, const char *value, char *err,
		const size_t errsz, const bool dry_run) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return settings_set(NULL, 0, name, value, err, errsz, dry_run);

	return settings_set(impl->settings, impl->settings_count, name, value, err, errsz, dry_run);
}

static setting_defaults_t layout_defaults;

void layout_defaults_init(void) {
	settings_store_init(&layout_defaults);
}

void layout_defaults_capture(const layout_t layout) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return;

	settings_store_capture(&layout_defaults, (uint32_t)layout, impl->settings, impl->settings_count);
}

bool layout_setting_default(const layout_t layout, const char *name, char *buf,
		const size_t bufsz) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return false;

	return settings_store_default_format(&layout_defaults, (uint32_t)layout, impl->settings,
		impl->settings_count, name, buf, bufsz);
}

bool layout_setting_reset(const layout_t layout, const char *name, char *err, const size_t errsz,
		const bool dry_run) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return settings_store_reset(&layout_defaults, (uint32_t)layout, NULL, 0, name, err, errsz,
			dry_run);

	return settings_store_reset(&layout_defaults, (uint32_t)layout, impl->settings,
		impl->settings_count, name, err, errsz, dry_run);
}

typedef struct {
	const char *name;
	const char *layout;
	const char *option;
} layout_legacy_t;

static const layout_legacy_t legacy_settings[] = {
	{"scroller_always_center_single_column", "scroller", "always_center_single_column"},
	{"scroller_center_focused_column", "scroller", "center_focused_column"},
	{"scroller_left_strut", "scroller", "left_strut"},
	{"scroller_right_strut", "scroller", "right_strut"},
	{"scroller_top_strut", "scroller", "top_strut"},
	{"scroller_bottom_strut", "scroller", "bottom_strut"},
	{"scroller_pan_fingers", "scroller", "pan_fingers"},
	{"scroller_snap_percent", "scroller", "snap_percent"},
	{"scroller_default_column_width", "scroller", "default_column_width"},
	{"scroller_default_proportion", "scroller", "default_column_width"},
	{"scroller_preset_column_widths", "scroller", "preset_column_widths"},
	{"scroller_proportion_preset", "scroller", "preset_column_widths"},
	{"scroller_preset_window_heights", "scroller", "preset_window_heights"},
	{"borderless_monocle", "monocle", "borderless"},
	{"gapless_monocle", "monocle", "gapless"},
	{"monocle_top_padding", "monocle", "top_padding"},
	{"monocle_right_padding", "monocle", "right_padding"},
	{"monocle_bottom_padding", "monocle", "bottom_padding"},
	{"monocle_left_padding", "monocle", "left_padding"},
};

bool layout_legacy_lookup(const char *name, const char **layout_out, const char **option) {
	if (name == NULL)
		return false;

	for (size_t i = 0; i < IPC_ARRAY_LEN(legacy_settings); i++) {
		if (!streq(name, legacy_settings[i].name))
			continue;

		if (layout_out != NULL)
			*layout_out = legacy_settings[i].layout;
		if (option != NULL)
			*option = legacy_settings[i].option;
		return true;
	}

	return false;
}
