#include "decoration.h"
#include "desktop/rule.h"
#include "ipc/args.h"
#include "ipc/registry.h"
#include "layout/layout.h"
#include "parse.h"
#include <limits.h>
#include <stdio.h>
#include <string.h>

static void desktop_rule_add(ipc_args_t *a) {
	desktop_rule_t *r = make_desktop_rule();
	if (r == NULL) {
		ipc_fail(a, "Failed to create desktop rule\n");
		return;
	}

	bool have_name = false;
	char errbuf[256] = {0};

	ipc_foreach(a, arg) {
		// desktop name pattern
		if (arg[0] != '-' && !strchr(arg, '=')) {
			if (!have_name) {
				if (!rule_pattern_set(&r->match, arg, errbuf, sizeof(errbuf))) {
					free_desktop_rule(r);
					ipc_fail(a, "name: %s\n", errbuf);
					return;
				}
				have_name = true;
			}
			continue;
		}

		const char *value;
		if (parse_kv_named(arg, "layout", &value)) {
			layout_t layout;
			if (!layout_find_by_name(value, &layout)) {
				free_desktop_rule(r);
				ipc_fail(a, "Unknown layout \"%s\"\n", value);
				return;
			}
			r->consequence.layout = layout;
			r->consequence.has |= DESKTOP_RULE_LAYOUT;
			continue;
		}
		if (parse_kv_named(arg, "window_gap", &value)) {
			int v;
			if (!ipc_int_str(a, value, "window_gap", 0, INT_MAX, &v)) {
				free_desktop_rule(r);
				return;
			}
			r->consequence.window_gap = v;
			r->consequence.has |= DESKTOP_RULE_WINDOW_GAP;
			continue;
		}
		if (parse_kv_named(arg, "monitor", &value)) {
			if (value == NULL || value[0] == '\0') {
				free_desktop_rule(r);
				ipc_fail(a, "monitor: expected an output name\n");
				return;
			}
			snprintf(r->consequence.monitor, SMALEN, "%s", value);
			r->consequence.has |= DESKTOP_RULE_MONITOR;
			continue;
		}
		if (parse_kv_named(arg, "border_size", &value)) {
			int v;
			if (!ipc_int_str(a, value, "border_size", 0, 255, &v)) {
				free_desktop_rule(r);
				return;
			}
			r->consequence.border_size = v;
			r->consequence.has |= DESKTOP_RULE_BORDER_SIZE;
			continue;
		}
		if (parse_kv_named(arg, "decoration", &value)) {
			decoration_t id;
			if (!decoration_find_by_name(value, &id)) {
				free_desktop_rule(r);
				ipc_fail(a, "Unknown decoration \"%s\"\n", value != NULL ? value : "");
				return;
			}
			r->consequence.decoration = id;
			r->consequence.has |= DESKTOP_RULE_DECORATION;
			continue;
		}
		if (parse_kv_named(arg, "decorate", &value)) {
			long on;
			if (!ipc_enum_names(a, "decorate", value, parse_bool_values, &on)) {
				free_desktop_rule(r);
				return;
			}
			if (on)
				r->consequence.flags |= DESKTOP_RULE_DECORATE;
			else
				r->consequence.flags &= ~DESKTOP_RULE_DECORATE;
			r->consequence.has |= DESKTOP_RULE_DECORATE;
			continue;
		}

		free_desktop_rule(r);
		ipc_fail(a, "Unknown desktop rule option \"%s\"\n", arg);
		return;
	}

	if (!have_name || r->match.pattern[0] == '\0') {
		free_desktop_rule(r);
		ipc_fail(a, "Must specify a desktop name\n");
		return;
	}

	if (!r->consequence.has) {
		free_desktop_rule(r);
		ipc_fail(a, "Must specify layout=, window_gap=, monitor=, border_size=, decoration= or "
			"decorate=\n");
		return;
	}

	if (a->dry_run) {
		free_desktop_rule(r);
		ipc_ok(a, "desktop rule would be added\n");
		return;
	}

	add_desktop_rule(r);
	desktop_rule_apply_all();
	ipc_ok(a, "desktop rule added\n");
}

static void desktop_rule_remove(ipc_args_t *a) {
	int idx;
	if (!ipc_int(a, "index", 0, INT_MAX, &idx))
		return;

	if (remove_desktop_rule_by_index(idx)) {
		desktop_rule_apply_all();
		ipc_ok(a, "desktop rule removed\n");
	} else {
		ipc_fail(a, "Invalid index %d\n", idx);
	}
}

static void desktop_rule_show_list(ipc_args_t *a) {
	ipc_list_send(a, list_desktop_rules);
}

const ipc_sub_t desktop_rule_subs[] = {
	IPC_SUB("-a", "--add", "desktop_rule -a|--add <name> [layout=<layout>] [window_gap=<px>] "
		"[monitor=<name>] [border_size=<px>] [decoration=<name>] [decorate=on|off]", desktop_rule_add),
	IPC_SUB("-r", "--remove", "desktop_rule -r|--remove <index>", desktop_rule_remove),
	IPC_SUB("-l", "--list", "desktop_rule -l|--list", desktop_rule_show_list),
	IPC_SUB_END,
};

void ipc_cmd_desktop_rule(ipc_args_t *a) {
	if (!ipc_sub_dispatch(a, desktop_rule_subs))
		ipc_fail_unknown(a, desktop_rule_subs);
}
