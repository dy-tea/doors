#include "animation.h"
#include "config_internal.h"
#include "decoration.h"
#include "effects/effects.h"
#include "ipc/helpers.h"
#include "settings/settings.h"
#include "settings/store.h"
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CFG_DEFAULTS_ARENA (32 * 1024)

// setting the introspection commands can report on
typedef struct cfg_intro {
	const char *name;
	const char *type;
	const char *range; // accepted values, or NULL when there is nothing to say
	void (*format)(const void *self, char *buf, size_t bufsz);
	const void *self;
} cfg_intro_t;

// setting handled outside settings_table, reported by name only
typedef struct cfg_extra {
	const char *name;
	const char *type;
	const char *range;
	void (*format)(const struct cfg_extra *e, char *buf, size_t bufsz);
	const void *ref; // what format reads, NULL when unused
} cfg_extra_t;

static void cfg_intro_format_setting(const void *self, char *buf, size_t bufsz) {
	setting_format(self, buf, bufsz);
	str_rtrim(buf);
}

static void cfg_extra_vec2(const cfg_extra_t *e, char *buf, size_t bufsz) {
	const float *v = e->ref;
	snprintf(buf, bufsz, "%.3f %.3f", v[0], v[1]);
}

static void cfg_extra_blur_algorithm(const cfg_extra_t *e, char *buf, size_t bufsz) {
	(void)e;

	snprintf(buf, bufsz, "%s", effects_algorithm_to_str(settings.blur_algorithm));
}

static void cfg_extra_screen_shader(const cfg_extra_t *e, char *buf, size_t bufsz) {
	(void)e;

	snprintf(buf, bufsz, "%s", screen_shader_get_name());
}

static void cfg_extra_decoration(const cfg_extra_t *e, char *buf, size_t bufsz) {
	(void)e;

	snprintf(buf, bufsz, "%s", decoration_active_name());
}

static void cfg_extra_animation_bezier(const cfg_extra_t *e, char *buf, size_t bufsz) {
	(void)e;

	snprintf(buf, bufsz, "%s", animation_get_bezier());
}

static void cfg_extra_animation_duration(const cfg_extra_t *e, char *buf, size_t bufsz) {
	(void)e;

	snprintf(buf, bufsz, "%u", animation_get_duration());
}

static const cfg_extra_t cfg_extras[] = {
	// decorations
	{
		"decoration", "decoration", "registered decoration", cfg_extra_decoration, NULL
	},

	// materials and effects
	{
		"acrylic_light_anchor", "vec2", "-1 .. 1", cfg_extra_vec2, settings.acrylic_light_anchor
	},
	{"blur_algorithm", "enum", "none|kawase|gaussian|box|refraction|lens_refraction",
		cfg_extra_blur_algorithm, NULL},
	{"screen_shader", "enum", "none|grayscale|invert|sepia|nightlight", cfg_extra_screen_shader, NULL},

	// animation
	{
		"animation_bezier", "curve", "registered bezier curve", cfg_extra_animation_bezier, NULL
	},
	{"animation_duration", "int", "ms", cfg_extra_animation_duration, NULL},
};

// a colour is the common case, so entries without their own reader are assumed to hold one
static void cfg_extra_format(const cfg_extra_t *e, char *buf, size_t bufsz) {
	if (e->format) {
		e->format(e, buf, bufsz);
		return;
	}

	ipc_format_color_float(buf, bufsz, e->ref);
}

static void cfg_intro_format_extra(const void *self, char *buf, size_t bufsz) {
	cfg_extra_format(self, buf, bufsz);
	str_rtrim(buf);
}

size_t cfg_extra_count(void) {
	return ARRAY_LEN(cfg_extras) + cfg_tab_color_count() + cfg_gradient_count();
}

const char *cfg_extra_name(size_t i) {
	if (i < ARRAY_LEN(cfg_extras))
		return cfg_extras[i].name;
	i -= ARRAY_LEN(cfg_extras);
	if (i < cfg_tab_color_count())
		return cfg_tab_color_at(i)->name;
	i -= cfg_tab_color_count();
	if (i < cfg_gradient_count())
		return cfg_gradient_at(i)->name;
	return NULL;
}

static void cfg_intro_format_tab(const void *self, char *buf, size_t bufsz) {
	const cfg_tab_color_t *c = self;
	ipc_format_color_float(buf, bufsz, c->color);
	str_rtrim(buf);
}

static void cfg_intro_format_gradient(const void *self, char *buf, size_t bufsz) {
	cfg_gradient_format(self, buf, bufsz);
	str_rtrim(buf);
}

bool cfg_special_format_value(const char *name, char *buf, size_t bufsz) {
	for (size_t i = 0; i < ARRAY_LEN(cfg_extras); i++) {
		if (!streq(name, cfg_extras[i].name))
			continue;

		cfg_extra_format(&cfg_extras[i], buf, bufsz);
		return true;
	}

	for (size_t i = 0; i < cfg_tab_color_count(); i++) {
		const cfg_tab_color_t *c = cfg_tab_color_at(i);
		if (!streq(name, c->name))
			continue;

		ipc_format_color_float(buf, bufsz, c->color);
		return true;
	}

	const cfg_gradient_t *g = cfg_find_gradient(name);
	if (g != NULL) {
		cfg_gradient_format(g, buf, bufsz);
		return true;
	}

	return false;
}

_Static_assert(CFG_SETTINGS_COUNT + ARRAY_LEN(cfg_extras) + 15 <= CFG_INTRO_MAX,
	"CFG_INTRO_MAX is too small for the config surface");

static size_t cfg_intro_count(void) {
	return CFG_SETTINGS_COUNT + cfg_extra_count();
}

static void cfg_intro_get(size_t i, cfg_intro_t *out) {
	if (i < CFG_SETTINGS_COUNT) {
		const setting_t *s = &settings_table[i];
		out->name = s->name;
		out->type = (s->type == SETTING_RGBA &&
			(s->flags & SETTING_HEX)) ? "str" : setting_type_name(s->type);
		out->range = NULL;
		out->format = cfg_intro_format_setting;
		out->self = s;
		return;
	}

	i -= CFG_SETTINGS_COUNT;
	if (i < ARRAY_LEN(cfg_extras)) {
		const cfg_extra_t *e = &cfg_extras[i];
		out->name = e->name;
		out->type = e->type;
		out->range = e->range;
		out->format = cfg_intro_format_extra;
		out->self = e;
		return;
	}

	i -= ARRAY_LEN(cfg_extras);
	if (i < cfg_tab_color_count()) {
		const cfg_tab_color_t *c = cfg_tab_color_at(i);
		out->name = c->name;
		out->type = "rgba";
		out->range = "\"r g b [a]\"";
		out->format = cfg_intro_format_tab;
		out->self = c;
		return;
	}

	i -= cfg_tab_color_count();
	const cfg_gradient_t *g = cfg_gradient_at(i);
	out->name = g->name;
	out->type = g->lerp ? "float" : "gradient";
	out->range = g->lerp ? "[0, 1]" : "#rrggbb... [angle]";
	out->format = cfg_intro_format_gradient;
	out->self = g;
}

static char cfg_defaults_arena[CFG_DEFAULTS_ARENA];
static size_t cfg_defaults_len;
static size_t cfg_defaults_at[CFG_INTRO_MAX];
static bool cfg_defaults_ready;

void config_snapshot_defaults(void) {
	if (cfg_defaults_ready)
		return;
	cfg_defaults_ready = true;

	size_t count = cfg_intro_count();

	for (size_t i = 0; i < count && i < CFG_INTRO_MAX; i++) {
		cfg_intro_t in;
		cfg_intro_get(i, &in);

		char buf[CFG_VALUE_MAX];
		in.format(in.self, buf, sizeof(buf));

		size_t len = strlen(buf);
		if (cfg_defaults_len + len + 1 > sizeof(cfg_defaults_arena)) {
			cfg_defaults_at[i] = SIZE_MAX;
			continue;
		}

		memcpy(cfg_defaults_arena + cfg_defaults_len, buf, len + 1);
		cfg_defaults_at[i] = cfg_defaults_len;
		cfg_defaults_len += len + 1;
	}
}

static const char *cfg_intro_default(size_t i) {
	if (!cfg_defaults_ready || i >= CFG_INTRO_MAX || cfg_defaults_at[i] == SIZE_MAX)
		return "-";
	return cfg_defaults_arena + cfg_defaults_at[i];
}

static const char *cfg_canonical_name(const char *name) {
	const setting_t *s = settings_find(settings_table, CFG_SETTINGS_COUNT, name);
	return s != NULL ? s->name : name;
}

bool cfg_default_value(const char *name, char *buf, size_t bufsz) {
	if (!cfg_defaults_ready)
		return false;

	const char *canonical = cfg_canonical_name(name);
	size_t count = cfg_intro_count();

	for (size_t i = 0; i < count; i++) {
		cfg_intro_t in;
		cfg_intro_get(i, &in);

		if (!streq(canonical, in.name))
			continue;

		if (cfg_defaults_at[i] == SIZE_MAX)
			return false;

		snprintf(buf, bufsz, "%s", cfg_defaults_arena + cfg_defaults_at[i]);
		return true;
	}

	return false;
}


#define CFG_COL_NAME 34
#define CFG_COL_TYPE 10
#define CFG_COL_VALUE 26

// right pads `s` to `width`, leaving longer values alone
static void cfg_column(ipc_buf_t *b, const char *s, int width) {
	ipc_buff(b, "%-*s", width, s);
}

static void cfg_list_json(ipc_args_t *a, bool changed) {
	IPC_REPLY_GROWING(b);
	ipc_buff(&b, "[\n");

	bool first = true;
	size_t count = cfg_intro_count();

	for (size_t i = 0; i < count; i++) {
		cfg_intro_t in;
		cfg_intro_get(i, &in);

		char value[CFG_VALUE_MAX];
		in.format(in.self, value, sizeof(value));

		const char *dflt = cfg_intro_default(i);
		if (changed && streq(value, dflt))
			continue;

		char range[256] = {0};
		if (!in.range) {
			setting_t *s = (setting_t *)in.self;
			if (i < CFG_SETTINGS_COUNT)
				setting_range(s, range, sizeof(range));
			else
				range[0] = '\0';
		} else {
			snprintf(range, sizeof(range), "%s", in.range);
		}

		if (!first)
			ipc_buff(&b, ",\n");
		first = false;

		ipc_buff(&b, "  {\"name\": ");
		ipc_json_string(&b, in.name);
		ipc_buff(&b, ", \"type\": ");
		ipc_json_string(&b, in.type);
		ipc_buff(&b, ", \"value\": ");
		ipc_json_string(&b, value);
		ipc_buff(&b, ", \"default\": ");
		ipc_json_string(&b, dflt);
		ipc_buff(&b, ", \"range\": ");
		ipc_json_string(&b, range);
		ipc_buff(&b, "}");
	}

	ipc_buff(&b, "%s]\n", first ? "" : "\n");
	ipc_buf_send(a, &b);
}

static void cfg_list_text(ipc_args_t *a, bool changed, bool header) {
	IPC_REPLY_GROWING(b);

	if (header) {
		cfg_column(&b, "NAME", CFG_COL_NAME);
		cfg_column(&b, "TYPE", CFG_COL_TYPE);
		cfg_column(&b, "VALUE", CFG_COL_VALUE);
		cfg_column(&b, "DEFAULT", CFG_COL_VALUE);
		ipc_buff(&b, "RANGE\n");
	}

	size_t count = cfg_intro_count();

	for (size_t i = 0; i < count; i++) {
		cfg_intro_t in;
		cfg_intro_get(i, &in);

		char value[CFG_VALUE_MAX];
		in.format(in.self, value, sizeof(value));

		const char *dflt = cfg_intro_default(i);
		if (changed && streq(value, dflt))
			continue;

		char range[256] = {0};
		if (!in.range) {
			if (i < CFG_SETTINGS_COUNT)
				setting_range((setting_t *)in.self, range, sizeof(range));
		} else {
			snprintf(range, sizeof(range), "%s", in.range);
		}

		cfg_column(&b, in.name, CFG_COL_NAME);
		cfg_column(&b, in.type, CFG_COL_TYPE);
		cfg_column(&b, value, CFG_COL_VALUE);
		cfg_column(&b, dflt, CFG_COL_VALUE);
		ipc_buff(&b, "%s\n", range);
	}

	ipc_buf_send(a, &b);
}

// doorsctl config --list [--json] [--changed] [--no-header]
void cfg_list(ipc_args_t *a) {
	bool json = false, changed = false, header = true;

	ipc_foreach(a, arg) {
		if (streq(arg, "--json"))
			json = true;
		else if (streq(arg, "--changed"))
			changed = true;
		else if (streq(arg, "--no-header"))
			header = false;
		else {
			ipc_fail(a, "Unknown option \"%s\"\n", arg);
			return;
		}
	}

	if (json)
		cfg_list_json(a, changed);
	else
		cfg_list_text(a, changed, header);
}
