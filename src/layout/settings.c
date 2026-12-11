#include "ipc/args.h"
#include "layout/layout.h"
#include "settings_defaults.h"
#include "str.h"

const setting_t *layout_setting_find(const layout_t layout, const char *name) {
	if (name == NULL)
		return NULL;

	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL || impl->settings == NULL)
		return NULL;

	for (size_t i = 0; i < impl->settings_count; i++) {
		const setting_t *s = &impl->settings[i];
		if (streq(name, s->name) || (s->alias != NULL && streq(name, s->alias)))
			return s;
	}
	return NULL;
}

const command_t *layout_command_find(const layout_t layout, const char *name) {
	if (name == NULL)
		return NULL;

	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL || impl->commands == NULL)
		return NULL;

	for (const command_t *c = impl->commands; c->name != NULL; c++) {
		if (streq(name, c->name))
			return c;
	}
	return NULL;
}

bool layout_setting_format(const layout_t layout, const char *name, char *buf, const size_t bufsz) {
	const setting_t *s = layout_setting_find(layout, name);
	if (s == NULL)
		return false;

	setting_format(s, buf, bufsz);
	return true;
}

bool layout_setting_set(const layout_t layout, const char *name, const char *value, char *err,
		const size_t errsz, const bool dry_run) {
	const setting_t *s = layout_setting_find(layout, name);
	if (s == NULL) {
		setting_err(err, errsz, "unknown setting \"%s\"\n", name);
		return false;
	}

	return setting_apply(s, value, err, errsz, dry_run);
}

static setting_defaults_t layout_defaults;

void layout_defaults_init(void) {
	setting_defaults_init(&layout_defaults);
}

void layout_defaults_capture(const layout_t layout) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return;

	setting_defaults_capture(&layout_defaults, layout, impl->settings, impl->settings_count);
}

// the recorded default storage of a setting, NULL when it was not captured
static const void *setting_default(const layout_t layout, const setting_t *s) {
	const layout_impl_t *impl = layout_get_impl(layout);
	if (impl == NULL)
		return NULL;

	return setting_defaults_get(&layout_defaults, layout, impl->settings, impl->settings_count, s);
}

bool layout_setting_default(const layout_t layout, const char *name, char *buf,
		const size_t bufsz) {
	const setting_t *s = layout_setting_find(layout, name);
	if (s == NULL)
		return false;

	const void *value = setting_default(layout, s);
	if (value == NULL)
		return false;

	setting_format_value(s, value, buf, bufsz);
	return true;
}

bool layout_setting_reset(const layout_t layout, const char *name, char *err, const size_t errsz,
		const bool dry_run) {
	const setting_t *s = layout_setting_find(layout, name);
	if (s == NULL) {
		setting_err(err, errsz, "unknown setting \"%s\"\n", name);
		return false;
	}

	char dflt[512];
	if (!layout_setting_default(layout, s->name, dflt, sizeof(dflt))) {
		setting_err(err, errsz, "%s: no recorded default\n", s->name);
		return false;
	}

	str_rtrim(dflt);
	return setting_apply(s, dflt, err, errsz, dry_run);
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
