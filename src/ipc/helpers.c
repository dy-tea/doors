#include "ipc/helpers.h"
#include "parse.h"
#include "protocol/workspace.h"
#include "server.h"
#include "str.h"
#include "transaction.h"
#include "tree.h"
#include "tree_focus.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ipc_format_color_float(char *buf, size_t bufsz, const float rgba[4]) {
	snprintf(buf, bufsz, "%.3f %.3f %.3f %.3f\n", rgba[0], rgba[1], rgba[2], rgba[3]);
}

void ipc_format_color_hex(char *buf, size_t bufsz, const float rgba[4]) {
	int c[4];
	for (int i = 0; i < 4; i++) {
		float v = CLAMP(rgba[i], 0.0f, 1.0f);
		c[i] = (int)(v * 255.0f + 0.5f);
	}
	snprintf(buf, bufsz, "%02x%02x%02x%02x", c[0], c[1], c[2], c[3]);
}

// serialise a gradient back to a string for IPC get queries.
void ipc_format_gradient(char *buf, size_t bufsz, const float *colors, int count, float angle) {
	ipc_buf_t b;
	ipc_buf_init(&b, buf, bufsz);
	for (int i = 0; i < count; i++) {
		unsigned r = (unsigned)(colors[i * 4 + 0] * 255.0f + 0.5f);
		unsigned g = (unsigned)(colors[i * 4 + 1] * 255.0f + 0.5f);
		unsigned bl = (unsigned)(colors[i * 4 + 2] * 255.0f + 0.5f);
		unsigned a = (unsigned)(colors[i * 4 + 3] * 255.0f + 0.5f);
		ipc_buff(&b, "%02x%02x%02x%02x ", r, g, bl, a);
	}
	ipc_buff(&b, "%ddeg", (int)(angle * 180.0f / 3.14159265f));
}

void ipc_json_string(ipc_buf_t *b, const char *s) {
	ipc_buff(b, "\"");

	if (s != NULL) {
		for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
			switch (*p) {
			case '"':
				ipc_buff(b, "\\\"");
				break;
			case '\\':
				ipc_buff(b, "\\\\");
				break;
			case '\n':
				ipc_buff(b, "\\n");
				break;
			case '\r':
				ipc_buff(b, "\\r");
				break;
			case '\t':
				ipc_buff(b, "\\t");
				break;
			default:
				if (*p < 0x20)
					ipc_buff(b, "\\u%04x", *p);
				else
					ipc_buff(b, "%c", *p);
			}
		}
	}

	ipc_buff(b, "\"");
}

node_t *ipc_focused(ipc_args_t *a, output_t **out) {
	output_t *m = server.focused_output;
	desktop_t *d = m ? m->desk : NULL;
	node_t *n = d ? d->focus : NULL;

	if (out)
		*out = m;

	if (!d) {
		ipc_fail(a, "No focused desktop\n");
		return NULL;
	}
	if (!n) {
		ipc_fail(a, "No focused node\n");
		return NULL;
	}
	return n;
}

// like ipc_focused(), but a receptacle has no client to act on
node_t *ipc_focused_nonvacant(ipc_args_t *a, output_t **out) {
	node_t *n = ipc_focused(a, out);
	if (!n)
		return NULL;
	if (n->vacant) {
		ipc_fail(a, "Focused node is a receptacle\n");
		return NULL;
	}
	return n;
}

desktop_t *ipc_focused_desk(ipc_args_t *a, output_t **out) {
	output_t *m = server.focused_output;
	desktop_t *d = m ? m->desk : NULL;

	if (out)
		*out = m;

	if (!d) {
		ipc_fail(a, "No focused desktop\n");
		return NULL;
	}
	return d;
}

output_t *ipc_output_by_name(ipc_args_t *a, const char *name) {
	output_t *m = find_output_by_name(name);
	if (!m)
		ipc_fail(a, "Monitor \"%s\" not found\n", name);
	return m;
}

desktop_t *ipc_desktop_by_name(ipc_args_t *a, const char *name) {
	desktop_t *d = find_desktop_by_name(name);
	if (!d)
		ipc_fail(a, "Desktop \"%s\" not found\n", name);
	return d;
}

desktop_t *ipc_desktop_by_arg(ipc_args_t *a, const char *name) {
	desktop_t *target = find_desktop_by_name(name);
	if (target != NULL)
		return target;

	long idx;
	output_t *focused = server.focused_output;
	if (focused != NULL && parse_long(name, &idx) && idx >= 1 && idx <= 10) {
		int count = 0;
		desktop_t *d;
		wl_list_for_each(d, &focused->desk_list, link) {
			if (d->special)
				continue;
			if (count == (int)(idx - 1))
				return d;
			count++;
		}
	}

	ipc_fail(a, "Desktop \"%s\" not found\n", name);
	return NULL;
}

// shared by "node -o" and "tree presel_ratio"
void ipc_presel_ratio(ipc_args_t *a) {
	double rat;
	if (!ipc_double(a, "ratio", 0, 1, &rat))
		return;
	if (rat <= 0 || rat >= 1) {
		ipc_fail(a, "Ratio must be between 0 and 1\n");
		return;
	}

	output_t *m;
	node_t *n = ipc_focused_nonvacant(a, &m);
	if (!n)
		return;

	if (!n->presel)
		n->presel = make_presel();
	n->presel->split_ratio = rat;

	transaction_commit_dirty();
	ipc_ok(a, "Presel ratio set\n");
}

static const str_pair_t circulate_values[] = {
	{"forward", 1},
	{"f", 1},
	{"backward", -1},
	{"back", -1},
	{"b", -1},
	IPC_ENUM_END,
};

// shared by "node -C" and "tree circulate"
static bool circulate_matches(const node_t *n, const bool tiled_only, const bool floating_only) {
	if (!node_focusable(n) || node_is_minimized(n))
		return false;

	const bool floating = n->client->state == STATE_FLOATING;
	if ((tiled_only && floating) || (floating_only && !floating))
		return false;

	return true;
}

void ipc_circulate(ipc_args_t *a) {
	long value;
	if (!ipc_enum(a, "direction", circulate_values, &value))
		return;

	bool tiled_only = false, floating_only = false;
	const char *opt;
	while ((opt = ipc_peek(a)) != NULL) {
		if (streq(opt, "--tiled-only"))
			tiled_only = true;
		else if (streq(opt, "--floating-only"))
			floating_only = true;
		else
			break;
		ipc_take(a);
	}

	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;

	node_t *next = NULL;
	for (node_t *cur = n; cur != NULL && next == NULL; ) {
		cur = value > 0 ? next_leaf(cur, m->desk->root) : prev_leaf(cur, m->desk->root);
		if (cur != NULL && circulate_matches(cur, tiled_only, floating_only))
			next = cur;
	}

	if (next) {
		m->desk->focus = next;
		focus_node(m, m->desk, next);
	}

	ipc_ok(a, "Circulated\n");
}
