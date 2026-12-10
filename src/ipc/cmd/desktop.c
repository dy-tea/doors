#include "input/keyboard.h"
#include "ipc/args.h"
#include "ipc/helpers.h"
#include "ipc/registry.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "output/output.h"
#include "parse.h"
#include "protocol/workspace.h"
#include "server.h"
#include "transaction.h"
#include "tree.h"

static void swap_desktops(desktop_t *d0, desktop_t *d1) {
	struct wl_list *a = &d0->link;
	struct wl_list *b = &d1->link;

	if (a == b)
		return;

	struct wl_list *a_prev = a->prev;
	struct wl_list *a_next = a->next;
	struct wl_list *b_prev = b->prev;
	struct wl_list *b_next = b->next;

	if (a->next == b) {
		a_prev->next = b;
		b->prev = a_prev;
		b->next = a;
		a->prev = b;
		a->next = b_next;
		b_next->prev = a;
	} else if (b->next == a) {
		b_prev->next = a;
		a->prev = b_prev;
		a->next = b;
		b->prev = a;
		b->next = a_next;
		a_next->prev = b;
	} else {
		a_prev->next = b;
		b->prev = a_prev;
		a_next->prev = b;
		b->next = a_next;
		b_prev->next = a;
		a->prev = b_prev;
		b_next->prev = a;
		a->next = b_next;
	}
}

static const str_pair_t bubble_values[] = {
	{"up", -1},
	{"prev", -1},
	{"down", 1},
	{"next", 1},
	IPC_ENUM_END,
};

typedef struct {
	desktop_t *selected;
} desktop_ctx_t;

static desktop_t *desk_target(ipc_args_t *a, output_t **mon) {
	desktop_ctx_t *ctx = a->ctx;
	if (ctx && ctx->selected) {
		*mon = ctx->selected->output;
		return ctx->selected;
	}
	return ipc_focused_desk(a, mon);
}

// desktop <name> switches focus without a subcommand
static void desk_focus(ipc_args_t *a, desktop_t *desk) {
	workspace_switch_to_desktop(desk->name);
	ipc_ok(a, "focused\n");
}

// desktop [-f] [next|last|prev]
static void desk_focus_relative(ipc_args_t *a, const char *rel) {
	output_t *m;
	desktop_t *desk = desk_target(a, &m);
	if (!desk)
		return;

	if (rel == NULL) {
		desk_focus(a, desk);
	} else if (streq(rel, "last")) {
		focus_last_desktop();
		ipc_ok(a, "focused\n");
	} else if (streq(rel, "next") || streq(rel, "next.local")) {
		focus_next_desktop();
		ipc_ok(a, "focused\n");
	} else if (streq(rel, "prev") || streq(rel, "prev.local") || streq(rel, "previous")) {
		focus_prev_desktop();
		ipc_ok(a, "focused\n");
	} else {
		desk_focus(a, desk);
	}
}

static void desk_layout(ipc_args_t *a) {
	output_t *m;
	desktop_t *desk = desk_target(a, &m);
	if (!desk)
		return;

	const char *arg = ipc_peek(a);
	bool all = arg && streq(arg, "--all");
	if (all)
		ipc_take(a);

	long value;
	if (!ipc_enum(a, "layout", layout_ipc_values(), &value))
		return;

	arg = ipc_peek(a);
	if (arg && streq(arg, "--all")) {
		all = true;
		ipc_take(a);
	}

	if (!ipc_end(a))
		return;

	if (all) {
		output_t *o;
		wl_list_for_each(o, &mon_list, link) {
			desktop_t *d;
			wl_list_for_each(d, &o->desk_list, link) {
				layout_set(d, (layout_t)value);
				arrange(o, d, true);
				ipc_put_status(SUB_MASK_DESKTOP_LAYOUT, "desktop_layout[%s,%c]\n", d->name,
					layout_to_char(d->layout));
			}
		}
	} else {
		layout_set(desk, (layout_t)value);
		arrange(m, desk, true);
		if (desk->focus != NULL)
			focus_node(m, desk, desk->focus);
		ipc_put_status(SUB_MASK_DESKTOP_LAYOUT, "desktop_layout[%s,%c]\n", desk->name,
			layout_to_char(desk->layout));
	}

	ipc_ok(a, "layout changed\n");
}

// desktop -S|--special [name] shows or hides a named overlay desktop
static void desk_special(ipc_args_t *a) {
	const char *arg = ipc_peek(a);
	const char *name = (arg != NULL && arg[0] != '-') ? ipc_take(a) : NULL;
	if (!ipc_end(a))
		return;

	output_t *m = server.focused_output;
	if (m == NULL) {
		ipc_fail(a, "No focused monitor\n");
		return;
	}

	if (!desktop_special_toggle(m, name)) {
		ipc_fail(a, "Cannot toggle special desktop\n");
		return;
	}

	transaction_commit_dirty();
	ipc_ok(a, "special desktop toggled\n");
}

static void desk_rename(ipc_args_t *a) {
	output_t *m;
	desktop_t *desk = desk_target(a, &m);
	if (!desk)
		return;

	if (!ipc_str(a, "name", desk->name, SMALEN))
		return;

	ipc_put_status(SUB_MASK_DESKTOP_CHANGE, "desktop_change[%s]\n", desk->name);
	transaction_commit_dirty();
	ipc_ok(a, "renamed\n");
}

static void desk_swap(ipc_args_t *a) {
	output_t *mon;
	desktop_t *desk = desk_target(a, &mon);
	if (!desk)
		return;

	const char *name;
	if (!ipc_need(a, "target desktop", &name))
		return;

	desktop_t *target = find_desktop_by_name_in_monitor(mon, name);
	if (!target) {
		ipc_fail(a, "Desktop \"%s\" not found on monitor \"%s\"\n", name, mon->name);
		return;
	}
	if (target == desk) {
		ipc_fail(a, "Cannot swap with self\n");
		return;
	}

	output_t *m0 = desk->output;
	output_t *m1 = target->output;
	swap_desktops(desk, target);

	if (m0 != m1) {
		desk->output = m1;
		target->output = m0;
	}

	if (mon->desk == desk)
		mon->desk = target;
	else if (mon->desk == target)
		mon->desk = desk;

	transaction_commit_dirty();
	ipc_ok(a, "swapped\n");
}

static size_t desk_count_normal(output_t *mon) {
	size_t count = 0;

	desktop_t *d;
	wl_list_for_each(d, &mon->desk_list, link)
		if (!d->special)
			count++;

	return count;
}

static void desk_remove(ipc_args_t *a) {
	output_t *mon;
	desktop_t *desk = desk_target(a, &mon);
	if (!desk)
		return;

	if (!desk->special && desk_count_normal(mon) <= 1) {
		ipc_fail(a, "Cannot remove the only desktop\n");
		return;
	}

	node_t **windows = NULL;
	const int window_count = desktop_toplevels(desk, &windows);
	free(windows);
	if (window_count > 0) {
		ipc_fail(a, "Desktop \"%s\" still has %d window(s)\n", desk->name, window_count);
		return;
	}

	desktop_t *next = desk->link.next != &mon->desk_list ? wl_container_of(desk->link.next, desk,
		link) : NULL;
	desktop_t *prev = desk->link.prev != &mon->desk_list ? wl_container_of(desk->link.prev, desk,
		link) : NULL;

	wl_list_remove(&desk->link);

	if (mon->desk == desk) {
		mon->desk = next ? next : prev;
		// the desktop under a removed overlay must not stay visible
		if (desk->special)
			mon->desk_under = NULL;
		if (mon->desk)
			focus_node(mon, mon->desk, mon->desk->focus);
	}
	if (mon->last_desk == desk)
		mon->last_desk = next ? next : prev;
	if (mon->desk_under == desk)
		mon->desk_under = NULL;

	ipc_put_status(SUB_MASK_DESKTOP_REMOVE, "desktop_remove[%s]\n", desk->name);
	workspace_remove_desktop(desk);
	desktop_minimized_clear(desk);
	layout_states_clear(desk);
	free(desk);
	transaction_commit_dirty();
	ipc_ok(a, "removed\n");
}

static void desk_bubble(ipc_args_t *a) {
	output_t *mon;
	desktop_t *desk = desk_target(a, &mon);
	if (!desk)
		return;

	long dir;
	if (!ipc_enum(a, "direction", bubble_values, &dir))
		return;

	if (dir < 0 && desk->link.prev != &mon->desk_list)
		swap_desktops(desk, wl_container_of(desk->link.prev, desk, link));
	else if (dir > 0 && desk->link.next != &mon->desk_list)
		swap_desktops(desk, wl_container_of(desk->link.next, desk, link));

	transaction_commit_dirty();
	ipc_ok(a, "bubbled\n");
}

static void desk_to_monitor(ipc_args_t *a) {
	output_t *mon;
	desktop_t *desk = desk_target(a, &mon);
	if (!desk)
		return;

	const char *name;
	if (!ipc_need(a, "monitor", &name))
		return;

	output_t *target = ipc_output_by_name(a, name);
	if (!target)
		return;
	if (desk->output == target) {
		ipc_fail(a, "Already on target monitor\n");
		return;
	}
	if (!desk->special && desk_count_normal(mon) <= 1) {
		ipc_fail(a, "Cannot move the only desktop\n");
		return;
	}
	if (wl_list_empty(&target->desk_list)) {
		ipc_fail(a, "Target monitor has no desktop\n");
		return;
	}

	output_t *src_mon = desk->output;
	wl_list_remove(&desk->link);
	wl_list_insert(target->desk_list.prev, &desk->link);
	desk->output = target;
	desktop_clear_output(desk, target);

	if (src_mon->desk == desk) {
		src_mon->desk = wl_list_empty(&src_mon->desk_list) ? NULL :
			wl_container_of(src_mon->desk_list.next, desk, link);
		if (src_mon->desk)
			focus_node(src_mon, src_mon->desk, src_mon->desk->focus);
	}
	if (src_mon->last_desk == desk)
		src_mon->last_desk = src_mon->desk;
	if (src_mon->desk_under == desk)
		src_mon->desk_under = NULL;

	transaction_commit_dirty();
	ipc_ok(a, "desktop moved to monitor\n");
}

static void desk_focus_sub(ipc_args_t *a) {
	const char *rel = ipc_take(a);

	if (rel && !ipc_end(a))
		return;

	desk_focus_relative(a, rel);
}

const ipc_sub_t desktop_subs[] = {
	IPC_SUB("-f", "--focus", "desktop -f|--focus [next|last|prev]", desk_focus_sub),
	IPC_SUB("-l", "--layout", "desktop -l|--layout <layout> [--all]", desk_layout),
	IPC_SUB("-S", "--special", "desktop -S|--special [name]", desk_special),
	IPC_SUB("-n", "--rename", "desktop -n|--rename <name>", desk_rename),
	IPC_SUB("-s", "--swap", "desktop -s|--swap <desktop>", desk_swap),
	IPC_SUB("-r", "--remove", "desktop -r|--remove", desk_remove),
	IPC_SUB("-b", "--bubble", "desktop -b|--bubble up|down", desk_bubble),
	IPC_SUB("-m", "--to-monitor", "desktop -m|--to-monitor <monitor>", desk_to_monitor),
	IPC_SUB_END,
};

// desktop next|last|prev move focus without naming a desktop
static bool is_relative_word(const char *arg) {
	return streq(arg, "next") || streq(arg, "last") || streq(arg, "prev") || streq(arg, "previous");
}

void ipc_cmd_desktop(ipc_args_t *a) {
	const char *arg = ipc_peek(a);
	if (!arg) {
		ipc_fail(a, "Missing arguments\n");
		return;
	}

	if (arg && is_relative_word(arg)) {
		desk_focus_relative(a, ipc_take(a));
		return;
	}

	// a bare desktop name is only meaningful relative to an output
	if (arg && arg[0] != '-' && server.focused_output == NULL) {
		ipc_fail(a, "No focused monitor\n");
		return;
	}

	desktop_ctx_t ctx = {0};
	output_t *mon = server.focused_output;
	if (arg && arg[0] != '-') {
		desktop_t *desk = find_desktop_by_name_in_monitor(mon, arg);
		if (!desk) {
			long idx;
			if (parse_long(arg, &idx) && idx >= 1 && idx <= 10) {
				workspace_switch_to_desktop_by_index(idx - 1);
				ipc_ok(a, "focused\n");
				return;
			}
			ipc_fail(a, "Unknown desktop \"%s\"\n", arg);
			return;
		}
		ctx.selected = desk;
		ipc_take(a);

		// with nothing else to do the command was a plain focus request
		if (!ipc_peek(a)) {
			desk_focus(a, desk);
			return;
		}
	}

	void *saved = a->ctx;
	a->ctx = &ctx;
	bool handled = ipc_sub_dispatch(a, desktop_subs);
	a->ctx = saved;

	if (!handled)
		ipc_fail_unknown(a, desktop_subs);
}
