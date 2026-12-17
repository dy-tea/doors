#include "ipc/args.h"
#include "ipc/registry.h"
#include "parse.h"
#include "rule.h"
#include <float.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static const str_pair_t rule_flag_names[] = {
	{"follow", RULE_TYPE_FOLLOW},
	{"focus", RULE_TYPE_FOCUS},
	{"manage", RULE_TYPE_MANAGE},
	{"locked", RULE_TYPE_LOCKED},
	{"hidden", RULE_TYPE_HIDDEN},
	{"maximized", RULE_TYPE_MAXIMIZED},
	{"minimized", RULE_TYPE_MINIMIZED},
	{"sticky", RULE_TYPE_STICKY},
	{"pin", RULE_TYPE_STICKY},
	{"blur", RULE_TYPE_BLUR},
	{"mica", RULE_TYPE_MICA},
	{"acrylic", RULE_TYPE_ACRYLIC},
	{"shadow", RULE_TYPE_SHADOW},
	{"glow", RULE_TYPE_GLOW},
	{"block_out_from_screenshare", RULE_TYPE_BLOCK_OUT_FROM_SCREENSHARE},
	{"allow_tearing", RULE_TYPE_ALLOW_TEARING},
	{"shortcuts_inhibitor", RULE_TYPE_SHORTCUTS_INHIBITOR},
	{"animations_disable", RULE_TYPE_ANIM_DISABLE},
	{"no_dim", RULE_TYPE_NO_DIM},
	{"no_initial_focus", RULE_TYPE_NO_INITIAL_FOCUS},
	{"stay_focused", RULE_TYPE_STAY_FOCUSED},
	{"idle_inhibit", RULE_TYPE_IDLE_INHIBIT},
	{"swallow", RULE_TYPE_SWALLOW},
	{"group", RULE_TYPE_GROUP},
	{"center", RULE_TYPE_CENTER},
	{"keep_aspect_ratio", RULE_TYPE_KEEP_ASPECT_RATIO},
	{"nearest_neighbor", RULE_TYPE_NEAREST_NEIGHBOR},
	{"decorate", RULE_TYPE_DECORATE},
	{"no_max_size", RULE_TYPE_NO_MAX_SIZE},
	IPC_ENUM_END,
};

// these names clear their flag when the value is on, and set it when off
static const str_pair_t rule_inverted_flag_names[] = {
	{"no_blur", RULE_TYPE_BLUR},
	{"no_shadow", RULE_TYPE_SHADOW},
	{"no_glow", RULE_TYPE_GLOW},
	{"no_anim", RULE_TYPE_ANIM_DISABLE},
	{"no_group", RULE_TYPE_GROUP},
	IPC_ENUM_END,
};

static bool rule_clear_flag(ipc_args_t *a, rule_t *r, const char *arg, bool *ok) {
	*ok = true;

	for (const str_pair_t *e = rule_inverted_flag_names; e->name; e++) {
		const char *value;
		if (!parse_kv_named(arg, e->name, &value))
			continue;

		long on;
		if (!ipc_enum_names(a, e->name, value, parse_bool_values, &on)) {
			*ok = false;
			return true;
		}

		if (on)
			r->consequence.flags &= ~e->value;
		else
			r->consequence.flags |= e->value;
		r->consequence.has |= e->value;
		return true;
	}
	return false;
}

static const str_pair_t rule_match_names[] = {
	{"xwayland", RULE_MATCH_XWAYLAND},
	{"floating", RULE_MATCH_FLOATING},
	{"fullscreen", RULE_MATCH_FULLSCREEN},
	{"pinned", RULE_MATCH_PINNED},
	{"grouped", RULE_MATCH_GROUPED},
	{"modal", RULE_MATCH_MODAL},
	IPC_ENUM_END,
};

static bool rule_apply_match(ipc_args_t *a, rule_t *r, const char *arg, bool *ok) {
	*ok = true;

	for (const str_pair_t *e = rule_match_names; e->name; e++) {
		const char *value;
		if (!parse_kv_named(arg, e->name, &value) || value == NULL)
			continue;

		long on;
		if (!ipc_enum_names(a, e->name, value, parse_bool_values, &on)) {
			*ok = false;
			return true;
		}

		r->match.has |= e->value;
		if (on)
			r->match.flags |= e->value;
		else
			r->match.flags &= ~e->value;
		return true;
	}
	return false;
}

static const str_pair_t rule_state_names[] = {
	{"tiled", STATE_TILED},
	{"floating", STATE_FLOATING},
	{"fullscreen", STATE_FULLSCREEN},
	{"pseudo_tiled", STATE_PSEUDO_TILED},
	IPC_ENUM_END,
};

static bool rule_apply_flag(ipc_args_t *a, rule_t *r, const char *arg, bool *ok) {
	*ok = true;

	// the no_* aliases offer the inverse of an existing flag
	if (rule_clear_flag(a, r, arg, ok))
		return true;

	for (const str_pair_t *e = rule_flag_names; e->name; e++) {
		const char *value;
		if (!parse_kv_named(arg, e->name, &value))
			continue;

		long on;
		if (!ipc_enum_names(a, e->name, value, parse_bool_values, &on)) {
			*ok = false;
			return true;
		}

		if (on)
			r->consequence.flags |= e->value;
		else
			r->consequence.flags &= ~e->value;
		r->consequence.has |= e->value;
		return true;
	}
	return false;
}

static bool rule_apply_key(ipc_args_t *a, rule_t *r, const char *arg) {
	char errbuf[256] = {0};
	const char *value;

	bool match_ok;
	if (rule_apply_match(a, r, arg, &match_ok))
		return match_ok;

	if (parse_kv_named(arg, "title", &value)) {
		if (!rule_pattern_set(&r->match.title, value, errbuf, sizeof(errbuf))) {
			ipc_fail(a, "title: %s\n", errbuf);
			return false;
		}
		return true;
	}
	if (parse_kv_named(arg, "tag", &value)) {
		if (!rule_pattern_set(&r->match.tag, value, errbuf, sizeof(errbuf))) {
			ipc_fail(a, "tag: %s\n", errbuf);
			return false;
		}
		return true;
	}
	if (parse_kv_named(arg, "app_id", &value)) {
		if (!rule_pattern_set(&r->match.app_id, value, errbuf, sizeof(errbuf))) {
			ipc_fail(a, "app_id: %s\n", errbuf);
			return false;
		}
		return true;
	}
	if (parse_kv_named(arg, "desktop", &value)) {
		snprintf(r->consequence.desktop, SMALEN, "%s", value);
		r->consequence.has |= RULE_TYPE_DESKTOP;
		return true;
	}
	if (parse_kv_named(arg, "state", &value)) {
		long state;
		if (!ipc_enum_names(a, "state", value, rule_state_names, &state))
			return false;

		r->consequence.state = (client_state_t)state;
		r->consequence.has |= RULE_TYPE_STATE;
		return true;
	}
	if (parse_kv_named(arg, "opacity", &value)) {
		float v;
		if (!ipc_float_str(a, value, "opacity", 0.0f, 1.0f, &v))
			return false;

		r->consequence.opacity = v;
		r->consequence.has |= RULE_TYPE_OPACITY;
		return true;
	}
	if (parse_kv_named(arg, "active_opacity", &value)) {
		float v;
		if (!ipc_float_str(a, value, "active_opacity", 0.0f, 1.0f, &v))
			return false;

		r->consequence.active_opacity = v;
		r->consequence.has |= RULE_TYPE_ACTIVE_OPACITY;
		return true;
	}
	if (parse_kv_named(arg, "inactive_opacity", &value)) {
		float v;
		if (!ipc_float_str(a, value, "inactive_opacity", 0.0f, 1.0f, &v))
			return false;

		r->consequence.inactive_opacity = v;
		r->consequence.has |= RULE_TYPE_INACTIVE_OPACITY;
		return true;
	}
	if (parse_kv_named(arg, "fullscreen_opacity", &value)) {
		float v;
		if (!ipc_float_str(a, value, "fullscreen_opacity", 0.0f, 1.0f, &v))
			return false;

		r->consequence.fullscreen_opacity = v;
		r->consequence.has |= RULE_TYPE_FULLSCREEN_OPACITY;
		return true;
	}
	if (parse_kv_named(arg, "move", &value)) {
		int x, y;
		char extra;
		if (value == NULL || sscanf(value, "%d , %d %c", &x, &y, &extra) != 2) {
			ipc_fail(a, "move: expected X,Y\n");
			return false;
		}
		r->consequence.move_x = x;
		r->consequence.move_y = y;
		r->consequence.has |= RULE_TYPE_MOVE;
		return true;
	}
	if (parse_kv_named(arg, "size", &value)) {
		int w, h;
		if (!parse_size(value, &w, &h) || w <= 0 || h <= 0) {
			ipc_fail(a, "size: expected WIDTHxHEIGHT\n");
			return false;
		}
		r->consequence.size_width = w;
		r->consequence.size_height = h;
		r->consequence.has |= RULE_TYPE_SIZE;
		return true;
	}
	if (parse_kv_named(arg, "border_color", &value)) {
		if (!parse_color_hex(value, r->consequence.border_color)) {
			ipc_fail(a, "border_color: expected RRGGBB or RRGGBBAA\n");
			return false;
		}
		r->consequence.has |= RULE_TYPE_BORDER_COLOR;
		return true;
	}
	if (parse_kv_named(arg, "border_color_inactive", &value)) {
		if (!parse_color_hex(value, r->consequence.border_color_inactive)) {
			ipc_fail(a, "border_color_inactive: expected RRGGBB or RRGGBBAA\n");
			return false;
		}
		r->consequence.has |= RULE_TYPE_BORDER_COLOR_INACTIVE;
		return true;
	}
	if (parse_kv_named(arg, "border_radius", &value)) {
		float v;
		if (!parse_float_range(value, 0.0f, FLT_MAX, &v))
			return false;

		r->consequence.border_radius = v;
		r->consequence.has |= RULE_TYPE_BORDER_RADIUS;
		return true;
	}
	if (parse_kv_named(arg, "border_size", &value)) {
		int v;
		if (!ipc_int_str(a, value, "border_size", 0, 255, &v))
			return false;

		r->consequence.border_size = v;
		r->consequence.has |= RULE_TYPE_BORDER_SIZE;
		return true;
	}
	if (parse_kv_named(arg, "min_size", &value)) {
		int w, h;
		if (!parse_size(value, &w, &h) || w <= 0 || h <= 0) {
			ipc_fail(a, "min_size: expected WIDTHxHEIGHT\n");
			return false;
		}
		r->consequence.min_width = w;
		r->consequence.min_height = h;
		r->consequence.has |= RULE_TYPE_MIN_SIZE;
		return true;
	}
	if (parse_kv_named(arg, "max_size", &value)) {
		int w, h;
		if (!parse_size(value, &w, &h) || w <= 0 || h <= 0) {
			ipc_fail(a, "max_size: expected WIDTHxHEIGHT\n");
			return false;
		}
		r->consequence.max_width = w;
		r->consequence.max_height = h;
		r->consequence.has |= RULE_TYPE_MAX_SIZE;
		return true;
	}
	if (parse_kv_named(arg, "no_close_for", &value)) {
		int v;
		if (!ipc_int_str(a, value, "no_close_for", 0, INT_MAX, &v))
			return false;

		r->consequence.close_block_ms = v;
		r->consequence.has |= RULE_TYPE_NO_CLOSE_FOR;
		return true;
	}
	if (parse_kv_named(arg, "render_unfocused_fps", &value)) {
		int v;
		if (!ipc_int_str(a, value, "render_unfocused_fps", 0, 1000, &v))
			return false;

		r->consequence.render_unfocused_fps = v;
		r->consequence.has |= RULE_TYPE_RENDER_UNFOCUSED_FPS;
		return true;
	}
	if (parse_kv_named(arg, "scroller_proportion_single", &value)) {
		float v;
		if (!ipc_float_str(a, value, "scroller_proportion_single", 0.0f, 1.0f, &v))
			return false;

		r->consequence.scroller_proportion_single = v;
		r->consequence.has |= RULE_TYPE_SCROLLER_PROPORTION_SINGLE;
		return true;
	}
	if (parse_kv_named(arg, "scroller_proportion", &value)) {
		float v;
		if (!ipc_float_str(a, value, "scroller_proportion", 0.0f, 1.0f, &v))
			return false;

		r->consequence.scroller_proportion = v;
		r->consequence.has |= RULE_TYPE_SCROLLER_PROPORTION;
		return true;
	}

	ipc_fail(a, "Unknown rule option \"%s\"\n", arg);
	return false;
}

static void rule_add(ipc_args_t *a) {
	rule_t *r = make_rule();
	if (!r) {
		ipc_fail(a, "Failed to create rule\n");
		return;
	}

	r->consequence.has = RULE_TYPE_FOLLOW | RULE_TYPE_FOCUS | RULE_TYPE_MANAGE;
	r->consequence.flags = RULE_TYPE_FOLLOW | RULE_TYPE_FOCUS | RULE_TYPE_MANAGE;

	bool have_app_id = false;
	char errbuf[256] = {0};

	ipc_foreach(a, arg) {
		if (streq(arg, "one_shot")) {
			r->match.one_shot = true;
			continue;
		}

		// a bare word is the app_id shorthand, and only the first one wins
		if (arg[0] != '-' && !strchr(arg, '=')) {
			if (!have_app_id) {
				if (!rule_pattern_set(&r->match.app_id, arg, errbuf, sizeof(errbuf))) {
					free_rule(r);
					ipc_fail(a, "app_id: %s\n", errbuf);
					return;
				}
				have_app_id = true;
			}
			continue;
		}

		bool applied;
		if (rule_apply_flag(a, r, arg, &applied)) {
			if (!applied) {
				free_rule(r);
				return;
			}
			continue;
		}

		if (!rule_apply_key(a, r, arg)) {
			free_rule(r);
			return;
		}

		if (parse_kv_named(arg, "app_id", NULL))
			have_app_id = true;
	}

	if (!have_app_id && r->match.title.pattern[0] == '\0' && r->match.tag.pattern[0] == '\0' &&
			r->match.has == 0) {
		free_rule(r);
		ipc_fail(a, "Must specify an app_id, title=, tag= or a match kind\n");
		return;
	}

	if (a->dry_run) {
		free_rule(r);
		ipc_ok(a, "rule would be added\n");
		return;
	}

	add_rule(r);
	rule_reapply_all();
	ipc_ok(a, "rule added\n");
}

static void rule_remove(ipc_args_t *a) {
	int idx;
	if (!ipc_int(a, "index", 0, INT_MAX, &idx))
		return;

	if (remove_rule_by_index(idx))
		ipc_ok(a, "rule removed\n");
	else
		ipc_fail(a, "Invalid index %d\n", idx);
}

static void rule_show_list(ipc_args_t *a) {
	ipc_list_send(a, list_rules);
}

const ipc_sub_t rule_subs[] = {
	IPC_SUB("-a", "--add", "rule -a|--add <app_id> [one_shot] [<key>=<value>...]", rule_add),
	IPC_SUB("-r", "--remove", "rule -r|--remove <index>", rule_remove),
	IPC_SUB("-l", "--list", "rule -l|--list", rule_show_list),
	IPC_SUB_END,
};

void ipc_cmd_rule(ipc_args_t *a) {
	if (!ipc_sub_dispatch(a, rule_subs))
		ipc_fail_unknown(a, rule_subs);
}
