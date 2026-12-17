#include "decoration.h"
#include "desktop_rule.h"
#include "ipc/args.h"
#include "layout/layout.h"
#include "macros.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "server.h"
#include "tree_focus.h"
#include <stdlib.h>
#include <string.h>

struct wl_list desktop_rule_list;
static desktop_rule_consequence_t merged;

desktop_rule_t *make_desktop_rule(void) {
	desktop_rule_t *r = calloc(1, sizeof(*r));
	if (r != NULL) {
		r->match.mode = RULE_MATCH_EXACT;
		wl_list_init(&r->link);
	}
	return r;
}

void add_desktop_rule(desktop_rule_t *r) {
	if (r != NULL)
		wl_list_insert(desktop_rule_list.prev, &r->link);
}

void free_desktop_rule(desktop_rule_t *r) {
	if (r == NULL)
		return;

	rule_pattern_clear(&r->match);
	free(r);
}

void remove_desktop_rule(desktop_rule_t *r) {
	if (r == NULL)
		return;

	wl_list_remove(&r->link);
	free_desktop_rule(r);
}

size_t desktop_rule_count(void) {
	size_t n = 0;
	desktop_rule_t *r;
	wl_list_for_each(r, &desktop_rule_list, link)
		n++;
	return n;
}

bool remove_desktop_rule_by_index(const int idx) {
	int i = 0;
	desktop_rule_t *r, *tmp;
	wl_list_for_each_safe(r, tmp, &desktop_rule_list, link) {
		if (i == idx) {
			remove_desktop_rule(r);
			return true;
		}
		i++;
	}
	return false;
}

bool list_desktop_rules(char *buf, const size_t buf_size) {
	ipc_buf_t b;
	ipc_buf_init(&b, buf, buf_size);
	int idx = 0;

	desktop_rule_t *r;
	wl_list_for_each(r, &desktop_rule_list, link) {
		char spec[RULE_RE_MAX + 16];
		rule_pattern_spec(&r->match, spec, sizeof(spec));

		ipc_buff(&b, "%d: name=%s -> ", idx, spec);

		if (r->consequence.has & DESKTOP_RULE_LAYOUT)
			ipc_buff(&b, "layout=%s ", layout_name(r->consequence.layout));
		if (r->consequence.has & DESKTOP_RULE_WINDOW_GAP)
			ipc_buff(&b, "window_gap=%d ", r->consequence.window_gap);
		if (r->consequence.has & DESKTOP_RULE_MONITOR)
			ipc_buff(&b, "monitor=%s ", r->consequence.monitor);
		if (r->consequence.has & DESKTOP_RULE_BORDER_SIZE)
			ipc_buff(&b, "border_size=%d ", r->consequence.border_size);
		if (r->consequence.has & DESKTOP_RULE_DECORATION)
			ipc_buff(&b, "decoration=%s ", decoration_name(r->consequence.decoration));
		if (r->consequence.has & DESKTOP_RULE_DECORATE)
			ipc_buff(&b, "decorate=%s ", r->consequence.flags & DESKTOP_RULE_DECORATE ? "on" : "off");

		ipc_buff(&b, "\n");
		idx++;
	}

	if (idx == 0)
		ipc_buff(&b, "No desktop rules defined\n");

	return !b.truncated;
}

desktop_rule_consequence_t *find_matching_desktop_rule(const char *name) {
	if (name == NULL)
		return NULL;

	memset(&merged, 0, sizeof(merged));

	const desktop_rule_t *r;
	wl_list_for_each(r, &desktop_rule_list, link) {
		if (!rule_pattern_match(&r->match, name))
			continue;

		const uint32_t bits = r->consequence.has;
		merged.has |= bits;
		merged.flags = (merged.flags & ~bits) | (r->consequence.flags & bits);

		if (bits & DESKTOP_RULE_LAYOUT)
			merged.layout = r->consequence.layout;
		if (bits & DESKTOP_RULE_WINDOW_GAP)
			merged.window_gap = r->consequence.window_gap;
		if (bits & DESKTOP_RULE_MONITOR)
			strncpy(merged.monitor, r->consequence.monitor, SMALEN);
		if (bits & DESKTOP_RULE_BORDER_SIZE)
			merged.border_size = r->consequence.border_size;
		if (bits & DESKTOP_RULE_DECORATION)
			merged.decoration = r->consequence.decoration;
	}

	return merged.has ? &merged : NULL;
}

bool desktop_rule_window_gap(const char *name, int *out) {
	const desktop_rule_consequence_t *rule = find_matching_desktop_rule(name);
	if (rule == NULL || !(rule->has & DESKTOP_RULE_WINDOW_GAP))
		return false;

	if (out != NULL)
		*out = rule->window_gap;
	return true;
}

bool desktop_rule_monitor(const char *name, char *out, const size_t outsz) {
	const desktop_rule_consequence_t *rule = find_matching_desktop_rule(name);
	if (rule == NULL || !(rule->has & DESKTOP_RULE_MONITOR))
		return false;

	if (out != NULL && outsz > 0)
		snprintf(out, outsz, "%s", rule->monitor);

	return true;
}

bool desktop_rule_apply(desktop_t *d, const bool arrange_now) {
	if (d == NULL)
		return false;

	const desktop_rule_consequence_t *rule = find_matching_desktop_rule(d->name);
	bool changed = false, reflow = false;

	if (rule != NULL && (rule->has & DESKTOP_RULE_LAYOUT) && d->layout != rule->layout) {
		layout_set(d, rule->layout);
		changed = true;
	}

	if (rule != NULL && (rule->has & DESKTOP_RULE_WINDOW_GAP) && d->window_gap != rule->window_gap) {
		d->window_gap = rule->window_gap;
		changed = true;
	}

	const bool has_border_size = rule != NULL && (rule->has & DESKTOP_RULE_BORDER_SIZE);
	if (has_border_size) {
		if (!d->border_size_from_rule || d->border_size != rule->border_size) {
			d->border_size = rule->border_size;
			d->border_size_from_rule = true;
			changed = true;
		}
	} else if (d->border_size_from_rule) {
		d->border_size = 0;
		d->border_size_from_rule = false;
		changed = true;
	}

	const bool has_decoration = rule != NULL && (rule->has & DESKTOP_RULE_DECORATION);
	if (has_decoration) {
		if (!d->decoration_from_rule || d->decoration != rule->decoration) {
			d->decoration = rule->decoration;
			d->decoration_from_rule = true;
			reflow = true;
			changed = true;
		}
	} else if (d->decoration_from_rule) {
		d->decoration = DECORATION_NONE_ID;
		d->decoration_from_rule = false;
		reflow = true;
		changed = true;
	}

	const bool has_decorate = rule != NULL && (rule->has & DESKTOP_RULE_DECORATE);
	if (has_decorate) {
		const bool decorate = (rule->flags & DESKTOP_RULE_DECORATE) != 0;
		if (!d->decorate_from_rule || d->decorate != decorate) {
			d->decorate = decorate;
			d->decorate_from_rule = true;
			reflow = true;
			changed = true;
		}
	} else if (d->decorate_from_rule) {
		d->decorate = false;
		d->decorate_from_rule = false;
		reflow = true;
		changed = true;
	}

	if (rule != NULL && (rule->has & DESKTOP_RULE_MONITOR) && d->output != NULL) {
		output_t *target = find_output_by_name(rule->monitor);
		if (target != NULL && target != d->output && desktop_move_to_output(d, target))
			changed = true;
	}

	if (reflow && server.views.next != NULL)
		decoration_reflow_all();

	if (!changed)
		return false;

	output_t *m = d->output;
	if (arrange_now && m != NULL) {
		arrange(m, d, true);
		if (m->desk == d && d->focus != NULL)
			focus_node(m, d, d->focus);
	}

	return true;
}

void desktop_rule_apply_all(void) {
	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		desktop_t *d, *tmp;
		wl_list_for_each_safe(d, tmp, &m->desk_list, link)
			desktop_rule_apply(d, m->desk == d);
	}
}

void desktop_rule_init(void) {
	ONCE();
	wl_list_init(&desktop_rule_list);
}

void desktop_rule_fini(void) {
	ONCE();
	desktop_rule_t *r, *tmp;
	wl_list_for_each_safe(r, tmp, &desktop_rule_list, link)
		remove_desktop_rule(r);

	wl_list_init(&desktop_rule_list);
}
