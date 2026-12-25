#include "animation.h"
#include "borders.h"
#include "client.h"
#include "dim.h"
#include "input/cursor.h"
#include "input/keyboard.h"
#include "ipc/args.h"
#include "ipc/helpers.h"
#include "ipc/ipc.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "output/output.h"
#include "parse.h"
#include "protocol/workspace.h"
#include "rule.h"
#include "scratchpad.h"
#include "server.h"
#include "str.h"
#include "surface.h"
#include "swallow.h"
#include "tabs.h"
#include "transaction.h"
#include "tree.h"
#include "tree_focus.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>

static void hide_node_client(node_t *n) {
	client_set_visible(n->client, false);
}

static void unhide_leaves(desktop_t *desk) {
	for (node_t *ni = first_extrema(desk->root); ni; ni = next_leaf(ni, desk->root)) {
		if (!ni->client)
			continue;
		if (node_is_minimized(ni))
			continue;

		bool configured = true;
		if (ni->client->view)
			configured = ni->client->view->configured;

		if (configured)
			client_set_visible(ni->client, true);
		else
			ni->client->flags.shown = true;
	}
}

static void hide_leaves(desktop_t *desk) {
	for (node_t *ni = first_extrema(desk->root); ni; ni = next_leaf(ni, desk->root)) {
		if (!ni->client)
			continue;

		client_set_visible(ni->client, false);
	}
}

static void unlink_and_refocus(node_t *n, desktop_t *src, output_t *mon) {
	hide_node_client(n);
	remove_node(src, n);
	if (src->root) {
		node_t *nf = first_extrema(src->root);
		if (nf) {
			src->focus = nf;
			focus_node(mon, src, nf);
		} else {
			src->focus = NULL;
		}
	} else {
		src->focus = NULL;
	}
	n->destroying = false;
	n->ntxnrefs = 0;
}

static node_t *focused_client(ipc_args_t *a, output_t **mon) {
	node_t *n = ipc_focused(a, mon);
	if (!n)
		return NULL;
	if (!n->client) {
		ipc_fail(a, "Focused node has no client\n");
		return NULL;
	}
	return n;
}

static const str_pair_t direction_values[] = {
	{"north", DIR_NORTH},
	{"n", DIR_NORTH},
	{"south", DIR_SOUTH},
	{"s", DIR_SOUTH},
	{"east", DIR_EAST},
	{"e", DIR_EAST},
	{"west", DIR_WEST},
	{"w", DIR_WEST},
	IPC_ENUM_END,
};

// look up a node on the focused desktop by its reported id
static node_t *find_node_by_id(ipc_args_t *a, desktop_t *desk, const char *what) {
	const char *arg;
	if (!ipc_need(a, what, &arg))
		return NULL;

	long id;
	if (!parse_long(arg, &id) || id <= 0 || id > INT_MAX) {
		ipc_fail(a, "Invalid %s \"%s\"\n", what, arg);
		return NULL;
	}

	for (node_t *n = first_extrema(desk->root); n != NULL; n = next_leaf(n, desk->root)) {
		if (n->id == (uint32_t)id)
			return n;
	}

	ipc_fail(a, "%s %ld not found\n", what, id);
	return NULL;
}

static void node_focus(ipc_args_t *a) {
	output_t *m = server.focused_output;
	if (m && m->desk && m->desk->focus && m->desk->focus->client) {
		focus_node(m, m->desk, m->desk->focus);
		ipc_ok(a, "Focused\n");
	} else {
		ipc_fail(a, "No focused node\n");
	}
}

static void node_close(ipc_args_t *a) {
	output_t *m = server.focused_output;
	if (m && m->desk && m->desk->focus && m->desk->focus->client) {
		kill_node(m->desk, m->desk->focus);
		ipc_ok(a, "Closed\n");
	} else {
		ipc_fail(a, "No focused node to close\n");
	}
}

static void node_state(ipc_args_t *a) {
	static const struct {
		const char *name;
		void (*apply)(void);
	} states[] = {
		{"tiled", tile_focused},
		{"floating", toggle_floating},
		{"pseudo_tiled", toggle_pseudo_tiled},
		{"fullscreen", toggle_fullscreen},
		{"maximized", toggle_maximize},
		{"minimized", toggle_minimize},
	};

	const char *name;
	if (!ipc_need(a, "state", &name))
		return;

	for (size_t i = 0; i < IPC_ARRAY_LEN(states); i++) {
		if (!streq(name, states[i].name))
			continue;

		states[i].apply();

		output_t *m = server.focused_output;
		if (m && m->desk && m->desk->focus && m->desk->focus->client)
			ipc_ok(a, "State changed\n");
		else
			ipc_fail(a, "No focused node\n");
		return;
	}

	ipc_buf_t b;
	char list[128];
	ipc_buf_init(&b, list, sizeof(list));
	IPC_FORMAT_NAMES(&b, states, IPC_ARRAY_LEN(states));
	ipc_fail(a, "Unknown state, expected one of: %s\n", list);
}

static void node_to_desktop(ipc_args_t *a) {
	bool follow = false;
	const char *name = NULL;
	const char *arg;
	while ((arg = ipc_peek(a)) != NULL) {
		ipc_take(a);
		if (streq(arg, "--follow"))
			follow = true;
		else if (!name)
			name = arg;
		else {
			ipc_fail(a, "Unexpected argument \"%s\"\n", arg);
			return;
		}
	}

	if (!name) {
		ipc_fail(a, "Missing desktop\n");
		return;
	}

	desktop_t *target = ipc_desktop_by_arg(a, name);
	if (!target)
		return;

	output_t *m = server.focused_output;
	if (!m || !m->desk || !m->desk->focus) {
		ipc_fail(a, "No focused node\n");
		return;
	}
	if (m->desk == target) {
		ipc_fail(a, "Already on target desktop\n");
		return;
	}

	node_t *focused_node = m->desk->focus;
	if (!focused_node->client) {
		ipc_fail(a, "Focused node has no client\n");
		return;
	}

	desktop_t *src = m->desk;
	output_t *target_out = target->output ? target->output : m;

	unlink_and_refocus(focused_node, src, m);
	if (IS_FLOATING(focused_node->client))
		focused_node->desktop = target;
	else
		insert_node(target, focused_node, find_public(target));
	focused_node->output = target_out;
	client_apply_layer(focused_node->client);
	target->focus = focused_node;

	hide_leaves(target);
	arrange(target_out, target, false);

	unhide_leaves(src);
	arrange(m, src, true);
	swallow_release(src, focused_node);
	desktop_special_close_if_empty(src);
	if (target_out != m && m->desk != NULL)
		workspace_update_visibility(m, m->desk);
	if (target_out->desk != NULL)
		workspace_update_visibility(target_out, target_out->desk);

	if (follow && target->focus != NULL) {
		workspace_switch_to_desktop(target->name);
		focus_node(target_out, target, target->focus);
	}

	ipc_ok(a, "node sent to desktop\n");
}

// a pinned window lives on the active desktop of its monitor
static void pin_node_to_current_desktop(node_t *n, output_t *m) {
	if (n == NULL || n->client == NULL || m == NULL || m->desk == NULL)
		return;
	if (n->desktop == m->desk && n->output == m)
		return;

	n->desktop = m->desk;
	n->output = m;
	client_apply_layer(n->client);
	node_set_dirty(n);
	transaction_commit_dirty();
}

static bool *node_flag_field(node_t *n, const char *key) {
	if (streq(key, "sticky"))
		return &n->sticky;
	if (streq(key, "private"))
		return &n->private_node;
	if (streq(key, "locked"))
		return &n->locked;
	if (streq(key, "marked"))
		return &n->marked;
	return NULL;
}

static bool node_flag_key_matches(const char *arg, const ipc_sub_t *sub) {
	(void)sub;
	return arg[0] != '-';
}

static void node_flag(ipc_args_t *a) {
	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;

	const char *arg;
	if (!ipc_need(a, "flag", &arg))
		return;

	char key[MAXLEN];
	const char *val = NULL;
	if (parse_kv(arg, &val)) {
		size_t klen = (size_t)(val - arg) - 1;
		if (klen >= sizeof(key)) {
			ipc_fail(a, "Flag name too long\n");
			return;
		}
		memcpy(key, arg, klen);
		key[klen] = '\0';
	} else {
		str_copy(key, sizeof(key), arg);
	}

	// opacity and border_radius take a number, every other flag takes a bool
	bool numeric = streq(key, "opacity") || streq(key, "border_radius");

	bool want = false;
	if (val && !numeric && !ipc_bool_str(a, val, key, &want))
		return;

	if (streq(key, "group_lock")) {
		node_t *tab = tabbed_ancestor(n);
		if (tab == NULL) {
			ipc_fail(a, "Focused node not in tab group\n");
			return;
		}

		tab->group_locked = val ? want : !tab->group_locked;
		ipc_okf(a, "Group lock %s\n", tab->group_locked ? "on" : "off");
		return;
	}

	bool *field = node_flag_field(n, key);
	if (streq(key, "hidden")) {
		node_set_hidden(n, val ? want : !n->hidden);
		transaction_commit_dirty();
		ipc_ok(a, "Flag changed\n");
	} else if (field != NULL) {
		const bool value = val ? want : !*field;
		if (streq(key, "sticky") && value && !IS_FLOATING(n->client)) {
			ipc_fail(a, "Window must be floating to pin\n");
			return;
		}

		*field = value;
		if (streq(key, "sticky") && value)
			pin_node_to_current_desktop(n, m);
		transaction_commit_dirty();
		ipc_ok(a, "Flag changed\n");
	} else if (streq(key, "blur")) {
		if (!n->client) {
			ipc_fail(a, "Focused node has no client\n");
			return;
		}
		n->client->flags.blur = val ? want : !n->client->flags.blur;
		n->client->flags.blur_from_rule = true;
		surface_client_set_effect(n->client, EFFECT_BLUR, n->client->flags.blur);
		ipc_ok(a, "Flag changed\n");
	} else if (streq(key, "mica") || streq(key, "acrylic")) {
		if (!n->client) {
			ipc_fail(a, "Focused node has no client\n");
			return;
		}

		bool mica = streq(key, "mica");
		surface_effect_t effect = mica ? EFFECT_MICA : EFFECT_ACRYLIC;
		bool cur = mica ? n->client->flags.mica : n->client->flags.acrylic;
		bool on = val ? want : !cur;

		if (mica)
			n->client->flags.mica = on;
		else
			n->client->flags.acrylic = on;

		surface_client_set_effect(n->client, effect, on);
		ipc_ok(a, "flag changed\n");
	} else if (streq(key, "shadow")) {
		if (!n->client) {
			ipc_fail(a, "Focused node has no client\n");
			return;
		}
		bool on = val ? want : !n->client->flags.shadow;
		n->client->flags.shadow = on;
		n->client->shadow_size = settings.shadow_size;
		n->client->shadow_offset_x = settings.shadow_offset_x;
		n->client->shadow_offset_y = settings.shadow_offset_y;
		memcpy(n->client->shadow_color, settings.shadow_color, sizeof(settings.shadow_color));
		surface_client_set_shadow(n->client, on);
		ipc_ok(a, "flag changed\n");
	} else if (streq(key, "no_dim")) {
		if (!n->client) {
			ipc_fail(a, "Focused node has no client\n");
			return;
		}
		n->client->flags.no_dim = val ? want : !n->client->flags.no_dim;
		dim_update();
		ipc_ok(a, "flag changed\n");
	} else if (streq(key, "deny_group")) {
		if (!n->client) {
			ipc_fail(a, "Focused node has no client\n");
			return;
		}
		n->client->flags.deny_group = val ? want : !n->client->flags.deny_group;
		ipc_ok(a, "flag changed\n");
	} else if (numeric) {
		if (!val) {
			ipc_fail(a, "Flag \"%s\" requires a value\n", key);
			return;
		}
		if (!n->client) {
			ipc_fail(a, "Focused node has no client\n");
			return;
		}

		if (streq(key, "opacity")) {
			double o;
			if (!ipc_double_str(a, val, key, 0, 1, &o))
				return;

			n->client->opacity = (float)o;

			struct wlr_scene_node *node = n->client->view ? &n->client->view->scene_tree->node : NULL;
			if (!node) {
				ipc_fail(a, "No toplevel or xwayland view\n");
				return;
			}
			surface_set_opacity(node, (float)o);
			ipc_okf(a, "%s set\n", key);
		} else {
			double r;
			if (!ipc_double_str(a, val, key, 0, INFINITY, &r))
				return;

			surface_client_set_border_radius(n->client, (float)r);
			ipc_okf(a, "%s set\n", key);
		}
	} else {
		ipc_fail(a, "Unknown flag \"%s\"\n", key);
	}
}

static void node_tag(ipc_args_t *a) {
	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;
	if (!n->client) {
		ipc_fail(a, "Focused node has no client\n");
		return;
	}

	const char *name;
	if (!ipc_need(a, "tag", &name))
		return;
	if (strlen(name) >= sizeof(n->client->tag)) {
		ipc_fail(a, "Tag is too long, the limit is %zu characters\n", sizeof(n->client->tag) - 1);
		return;
	}

	snprintf(n->client->tag, sizeof(n->client->tag), "%s", name);
	rule_reapply_client(n);
	ipc_okf(a, "Tag set to %s\n", n->client->tag);
}

static void node_clear_tags(ipc_args_t *a) {
	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;
	if (!n->client) {
		ipc_fail(a, "Focused node has no client\n");
		return;
	}

	n->client->tag[0] = '\0';
	rule_reapply_client(n);
	ipc_ok(a, "Tags cleared\n");
}

static void node_scratchpad(ipc_args_t *a) {
	output_t *m;
	if (!focused_client(a, &m))
		return;

	scratchpad_add(m->desk->focus);
	ipc_ok(a, "Sent to scratchpad\n");
}

// "<first>,<second>" as two integers
static bool parse_xy(const char *s, int *first, int *second) {
	if (s == NULL)
		return false;

	const char *comma = strchr(s, ',');
	if (comma == NULL || comma == s || comma[1] == '\0')
		return false;

	char head[16];
	size_t len = (size_t)(comma - s);
	if (len >= sizeof(head))
		return false;

	memcpy(head, s, len);
	head[len] = '\0';

	long x, y;
	if (!parse_long(head, &x) || !parse_long(comma + 1, &y))
		return false;
	if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX)
		return false;

	*first = (int)x;
	*second = (int)y;
	return true;
}

static void node_move(ipc_args_t *a) {
	int x, y;
	bool absolute = parse_xy(ipc_peek(a), &x, &y);

	if (absolute) {
		ipc_take(a);
	} else if (!ipc_int(a, "dx", INT_MIN, INT_MAX, &x) || !ipc_int(a, "dy", INT_MIN, INT_MAX, &y)) {
		return;
	}

	if (a->dry_run) {
		ipc_ok(a, "window would be moved\n");
		return;
	}

	output_t *m;
	node_t *n = focused_client(a, &m);
	if (!n)
		return;

	if (IS_FLOATING(n->client)) {
		struct wlr_box moved = n->client->floating_rectangle;
		moved.x = absolute ? x : moved.x + x;
		moved.y = absolute ? y : moved.y + y;
		float_node_set_rect(n, moved);
	} else if (absolute) {
		struct wlr_box moved = node_current_rect(n);
		moved.x = x;
		moved.y = y;
		float_node(m, m->desk, n, &moved);
	} else {
		float_node(m, m->desk, n, NULL);
	}

	ipc_ok(a, "moved\n");
}

typedef struct {
	const char *name;
	int8_t mx, my, mw, mh;
} resize_handle_t;

static const resize_handle_t resize_handles[] = {
	{"northwest", 1, 1, -1, -1},
	{"nw", 1, 1, -1, -1},
	{"left", 1, 1, -1, -1},
	{"north", 0, 1, 0, -1},
	{"n", 0, 1, 0, -1},
	{"northeast", 0, 1, 1, -1},
	{"ne", 0, 1, 1, -1},
	{"east", 0, 0, 1, 0},
	{"e", 0, 0, 1, 0},
	{"right", 0, 0, 1, 0},
	{"southeast", 0, 0, 1, 1},
	{"se", 0, 0, 1, 1},
	{"south", 0, 0, 0, 1},
	{"s", 0, 0, 0, 1},
	{"southwest", 1, 0, -1, 1},
	{"sw", 1, 0, -1, 1},
	{"west", 1, 0, -1, 0},
	{"w", 1, 0, -1, 0},
	{"center", 1, 1, 1, 1},
	{"c", 1, 1, 1, 1},
};

static int anchor_x(const resize_handle_t *h, const struct wlr_box old, const int width) {
	if (h->mx == 0)
		return old.x;
	if (h->mw == 1)
		return old.x + (old.width - width) / 2;
	return old.x + old.width - width;
}

static int anchor_y(const resize_handle_t *h, const struct wlr_box old, const int height) {
	if (h->my == 0)
		return old.y;
	if (h->mh == 1)
		return old.y + (old.height - height) / 2;
	return old.y + old.height - height;
}

static void node_resize(ipc_args_t *a) {
	const char *handle;
	if (!ipc_need(a, "handle", &handle))
		return;

	const resize_handle_t *h = NULL;
	for (size_t i = 0; i < IPC_ARRAY_LEN(resize_handles); i++) {
		if (streq(handle, resize_handles[i].name)) {
			h = &resize_handles[i];
			break;
		}
	}
	if (!h) {
		ipc_fail(a, "Unknown handle \"%s\", expected a compass direction or \"center\"\n", handle);
		return;
	}

	int dx = 0, dy = 0, width = 0, height = 0;
	const char *size = ipc_peek(a);
	bool absolute = parse_xy(size, &width, &height) || (size && parse_size(size, &width, &height));

	if (absolute) {
		ipc_take(a);
		if (width < 1 || height < 1) {
			ipc_fail(a, "width and height must be at least 1\n");
			return;
		}
	} else if (!ipc_int(a, "dx", INT_MIN, INT_MAX, &dx) || !ipc_int(a, "dy", INT_MIN, INT_MAX, &dy)) {
		return;
	}

	if (a->dry_run) {
		ipc_ok(a, "window would be resized\n");
		return;
	}

	output_t *m;
	node_t *n = focused_client(a, &m);
	if (!n)
		return;

	bool was_floating = IS_FLOATING(n->client);
	struct wlr_box resized = node_current_rect(n);

	if (absolute) {
		const struct wlr_box old = resized;
		resized.x = anchor_x(h, old, width);
		resized.y = anchor_y(h, old, height);
		resized.width = width;
		resized.height = height;
	} else {
		resized.x += h->mx * dx;
		resized.y += h->my * dy;
		resized.width += h->mw * dx;
		resized.height += h->mh * dy;
	}

	if (resized.width < 50)
		resized.width = 50;
	if (resized.height < 50)
		resized.height = 50;

	// transaction sends configure and brings border along
	if (was_floating)
		float_node_set_rect(n, resized);
	else
		float_node(m, m->desk, n, &resized);

	ipc_ok(a, "Resized\n");
}

static void node_center(ipc_args_t *a) {
	if (a->dry_run) {
		ipc_ok(a, "window would be centered\n");
		return;
	}

	output_t *m;
	node_t *n = focused_client(a, &m);
	if (!n)
		return;

	struct wlr_box area = m->usable_area;
	if (area.width <= 0 || area.height <= 0)
		area = m->rectangle;

	struct wlr_box rect = node_current_rect(n);
	rect.x = area.x + (area.width - rect.width) / 2;
	rect.y = area.y + (area.height - rect.height) / 2;

	if (IS_FLOATING(n->client))
		float_node_set_rect(n, rect);
	else
		float_node(m, m->desk, n, &rect);

	ipc_ok(a, "Centered\n");
}

static void node_activate(ipc_args_t *a) {
	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;

	activate_node(m, m->desk, n);
	ipc_ok(a, "Activated\n");
}

static void node_kill(ipc_args_t *a) {
	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;

	kill_node(m->desk, n);
	transaction_commit_dirty();
	ipc_ok(a, "killed\n");
}

static void node_to_monitor(ipc_args_t *a) {
	bool follow = false;
	const char *name = NULL;
	const char *arg;
	while ((arg = ipc_peek(a)) != NULL) {
		ipc_take(a);
		if (streq(arg, "--follow"))
			follow = true;
		else if (!name)
			name = arg;
		else {
			ipc_fail(a, "Unexpected argument \"%s\"\n", arg);
			return;
		}
	}

	if (!name) {
		ipc_fail(a, "Missing monitor\n");
		return;
	}

	output_t *target = ipc_output_by_name(a, name);
	if (!target)
		return;

	output_t *m = server.focused_output;
	if (!m || !m->desk) {
		ipc_fail(a, "No focused desktop\n");
		return;
	}
	if (m == target) {
		ipc_fail(a, "Already on target monitor\n");
		return;
	}

	node_t *n = m->desk->focus;
	if (!n || !n->client) {
		ipc_fail(a, "Focused node has no client\n");
		return;
	}

	desktop_t *target_desk = target->desk;
	if (!target_desk && !wl_list_empty(&target->desk_list))
		target_desk = wl_container_of(target->desk_list.next, target_desk, link);
	if (!target_desk) {
		ipc_fail(a, "Target monitor has no desktops\n");
		return;
	}

	desktop_t *src_desk = m->desk;
	unlink_and_refocus(n, src_desk, m);
	insert_node(target_desk, n, find_public(target_desk));
	target_desk->focus = n;
	unhide_leaves(target_desk);

	arrange(target, target_desk, true);
	arrange(m, src_desk, src_desk->root != NULL);
	if (follow)
		focus_node(target, target_desk, n);

	ipc_ok(a, "Node sent to monitor\n");
}

static void node_to_node(ipc_args_t *a) {
	output_t *m;
	node_t *n1 = ipc_focused(a, &m);
	if (!n1)
		return;
	if (!n1->client) {
		ipc_fail(a, "Focused node has no client\n");
		return;
	}

	node_t *n2 = find_node_by_id(a, m->desk, "target node");
	if (!n2)
		return;

	if (n1 == n2) {
		ipc_fail(a, "Cannot transfer to self\n");
		return;
	}

	desktop_t *src_desk = m->desk;
	desktop_t *target_desk = src_desk;
	unlink_and_refocus(n1, src_desk, m);

	if (n2->first_child) {
		n1->parent = n2;
		n2->second_child = n1;
	} else {
		n1->parent = n2;
		n2->first_child = n1;
	}

	target_desk->focus = n1;
	if (target_desk == m->desk)
		focus_node(m, target_desk, n1);

	unhide_leaves(target_desk);
	arrange(m, target_desk, true);
	if (src_desk != target_desk)
		arrange(m, src_desk, src_desk->root != NULL);

	ipc_ok(a, "Node sent to node\n");
}

static const str_pair_t layer_values[] = {
	{"below", CLIENT_LAYER_BELOW},
	{"normal", CLIENT_LAYER_NORMAL},
	{"above", CLIENT_LAYER_ABOVE},
	IPC_ENUM_END,
};

static void node_layer(ipc_args_t *a) {
	long value;
	if (!ipc_enum(a, "layer", layer_values, &value))
		return;

	output_t *m;
	node_t *n = focused_client(a, &m);
	if (!n)
		return;

	if (n->client->layer == (client_layer_t)value) {
		ipc_okf(a, "Layer already %s\n", ipc_enum_name(layer_values, value));
		return;
	}

	n->client->layer = (client_layer_t)value;

	// a fullscreen toplevel always stays on top, its layer applies when it leaves
	client_apply_layer(n->client);

	transaction_commit_dirty();

	const char *name = ipc_enum_name(layer_values, value);
	if (value != CLIENT_LAYER_NORMAL && n->client->state == STATE_FULLSCREEN)
		ipc_okf(a, "Layer set to %s, applies when leaving fullscreen\n", name);
	else
		ipc_okf(a, "Layer set to %s\n", name);
}

static void node_type_split(ipc_args_t *a, output_t *m, node_t *target, long split_type) {
	split_type_t prev_st = target->split_type;
	node_set_split_type(target, (split_type_t)split_type);

	if (prev_st == TYPE_TABBED && split_type != TYPE_TABBED) {
		tabs_destroy(target);
		for (node_t *leaf = first_extrema(target); leaf != NULL && leaf != target; leaf = next_leaf(leaf,
				target)) {
			if (leaf->client == NULL || leaf->client->state == STATE_FLOATING)
				continue;
			if (node_is_minimized(leaf))
				continue;

			client_set_visible(leaf->client, true);
		}
	}

	arrange(m, m->desk, true);

	// reapply decoration mode for all leaves
	for (node_t *leaf = first_extrema(target); leaf != NULL && leaf != target; leaf = next_leaf(leaf,
			target)) {
		view_t *view = leaf->client ? leaf->client->view : NULL;
		if (view && view->impl && view->impl->set_decorations)
			view->impl->set_decorations(view);
	}

	if (m->desk->focus != NULL)
		focus_node(m, m->desk, m->desk->focus);
	ipc_ok(a, "type changed\n");
}

static void node_type_tab(ipc_args_t *a, output_t *m, node_t *n, int forward) {
	node_t *t = tabbed_ancestor(n);
	if (!t) {
		ipc_fail(a, "Focused node not in tab group\n");
		return;
	}

	node_t *next = forward ? tab_next_leaf(t, n) : tab_prev_leaf(t, n);
	if (next) {
		focus_node(m, m->desk, next);
		arrange(m, m->desk, true);
	}
	ipc_okf(a, "%s tab\n", forward ? "Next" : "Prev");
}

static void node_type(ipc_args_t *a) {
	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;

	static const str_pair_t split_types[] = {
		{"tabbed", TYPE_TABBED},
		{"horizontal", TYPE_HORIZONTAL},
		{"vertical", TYPE_VERTICAL},
		IPC_ENUM_END,
	};

	const char *name = ipc_peek(a);
	if (!name) {
		// no argument cycles between the two plain split directions
		node_set_split_type(n, (split_type_t)((n->split_type + 1) % 2));
		transaction_commit_dirty();
		ipc_ok(a, "Type changed\n");
		return;
	}

	if (streq(name, "next_tab") || streq(name, "next.tab")) {
		ipc_take(a);
		node_type_tab(a, m, n, 1);
		return;
	}
	if (streq(name, "prev_tab") || streq(name, "prev.tab")) {
		ipc_take(a);
		node_type_tab(a, m, n, 0);
		return;
	}

	long value;
	if (!ipc_enum_opt(a, "type", split_types, &value))
		return;

	node_t *target = n->parent;
	if (!target) {
		ipc_fail(a, "Focused node has no parent\n");
		return;
	}
	node_type_split(a, m, target, value);
}

static void node_ratio(ipc_args_t *a) {
	output_t *m;
	node_t *n = ipc_focused(a, &m);
	if (!n)
		return;

	const char *arg;
	if (!ipc_need(a, "ratio", &arg))
		return;

	double rat;
	if (arg[0] == '+' || arg[0] == '-') {
		double delta;
		if (!ipc_delta_str(a, "ratio", arg, &delta))
			return;

		if (delta > -1 && delta < 1) {
			rat = n->split_ratio + delta;
		} else {
			int max = (n->split_type == TYPE_HORIZONTAL) ? n->rectangle.height : n->rectangle.width;
			rat = ((max * n->split_ratio) + delta) / max;
		}
	} else if (!ipc_double_str(a, arg, "ratio", 0, 1, &rat)) {
		return;
	}

	if (rat <= 0 || rat >= 1) {
		ipc_fail(a, "Ratio must be between 0 and 1\n");
		return;
	}

	node_set_split_ratio(n, rat);
	transaction_commit_dirty();
	ipc_ok(a, "Ratio changed\n");
}

static void node_insert_receptacle(ipc_args_t *a) {
	output_t *m = server.focused_output;
	if (!m || !m->desk) {
		ipc_fail(a, "No focused desktop\n");
		return;
	}

	node_t *n = m->desk->focus;
	node_t *receptacle = make_node(0);
	receptacle->vacant = true;
	receptacle->split_type = TYPE_VERTICAL;
	receptacle->split_ratio = settings.split_ratio;

	if (n && !is_leaf(n)) {
		if (n->first_child) {
			receptacle->parent = n;
			n->second_child->parent = receptacle;
			receptacle->first_child = n->second_child;
			n->second_child = receptacle;
		} else {
			n->first_child = receptacle;
			receptacle->parent = n;
		}
	} else if (n) {
		node_t *parent = n->parent;
		if (parent) {
			if (parent->first_child == n)
				parent->first_child = receptacle;
			else
				parent->second_child = receptacle;
			receptacle->parent = parent;

			if (n->split_type == TYPE_VERTICAL) {
				receptacle->first_child = n;
				n->parent = receptacle;
			} else {
				receptacle->second_child = n;
				n->parent = receptacle;
			}
		} else {
			m->desk->root = receptacle;
			receptacle->first_child = n;
			n->parent = receptacle;
		}
		receptacle->split_type = TYPE_VERTICAL;
	} else {
		m->desk->root = receptacle;
	}

	transaction_commit_dirty();
	ipc_ok(a, "Receptacle inserted\n");
}

static void node_presel_dir(ipc_args_t *a) {
	const char *arg;
	if (!ipc_need(a, "direction", &arg))
		return;

	output_t *m;
	node_t *n = ipc_focused_nonvacant(a, &m);
	if (!n)
		return;

	if (streq(arg, "cancel")) {
		free(n->presel);
		n->presel = NULL;
		ipc_ok(a, "Presel cancelled\n");
		return;
	}

	long dir;
	if (!ipc_enum_names(a, "direction", arg, direction_values, &dir))
		return;

	presel_dir(n, (direction_t)dir);
	transaction_commit_dirty();
	ipc_ok(a, "Presel set\n");
}

static void node_swap(ipc_args_t *a) {
	output_t *m;
	node_t *n1 = ipc_focused(a, &m);
	if (!n1)
		return;

	node_t *n2 = find_node_by_id(a, m->desk, "target node");
	if (!n2)
		return;

	if (n1 == n2) {
		ipc_fail(a, "Cannot swap with self\n");
		return;
	}

	swap_nodes(m, m->desk, n1, m, m->desk, n2);
	m->desk->focus = n2;
	transaction_commit_dirty();
	ipc_ok(a, "Swapped\n");
}

static bool node_is_urgent(const node_t *n) {
	return n != NULL && n->client != NULL && n->client->flags.urgent;
}

static bool history_urgent(const node_t *n, void *data) {
	(void)data;
	return node_is_urgent(n);
}

static bool history_on_desktop(const node_t *n, void *data) {
	return desktop_for_node((node_t *)n) == (const desktop_t *)data;
}

// any urgent window on the output, also one that was never focused
static node_t *find_urgent_node(const output_t *m, const node_t *skip) {
	if (m == NULL)
		return NULL;

	desktop_t *d;
	wl_list_for_each(d, &m->desk_list, link) {
		node_t **toplevels = NULL;
		const int count = desktop_toplevels(d, &toplevels);

		node_t *found = NULL;
		for (int i = 0; i < count && found == NULL; i++) {
			node_t *n = toplevels[i];
			if (n != skip && node_is_urgent(n) && node_focusable(n))
				found = n;
		}

		free(toplevels);
		if (found != NULL)
			return found;
	}

	return NULL;
}

static void node_focus_urgent(ipc_args_t *a) {
	output_t *m = server.focused_output;
	if (m == NULL) {
		ipc_fail(a, "No focused output\n");
		return;
	}

	node_t *current = m->desk != NULL ? m->desk->focus : NULL;

	node_t *target = focus_history_first(history_urgent, NULL, current);
	if (target == NULL)
		target = find_urgent_node(m, current);
	if (target == NULL)
		target = focus_history_first(NULL, NULL, current);
	if (target == NULL) {
		ipc_fail(a, "No window to focus\n");
		return;
	}

	desktop_t *d = desktop_for_node(target);
	if (d == NULL)
		d = m->desk;
	if (d == NULL) {
		ipc_fail(a, "No desktop\n");
		return;
	}

	if (target->client != NULL && target->client->flags.minimized)
		client_set_minimized(m, d, target, false);

	if (d != m->desk)
		workspace_switch_to_desktop(d->name);

	focus_node(m, d, target);

	// focusing a window answers its request for attention
	if (node_is_urgent(target)) {
		target->client->flags.urgent = false;
		update_border_colors(target->client);
		ipc_put_status(SUB_MASK_NODE_FLAG, "node_flag[%s,%s,%u,%c]\n",
			target->client->app_id[0] ? target->client->app_id : "?",
			target->client->title[0] ? target->client->title : "?", target->id, 'u');
		ipc_put_status(SUB_MASK_REPORT, NULL);
	}

	ipc_ok(a, "Focused\n");
}

static void node_swap_by_history(ipc_args_t *a, const bool oldest) {
	output_t *m;
	node_t *n1 = ipc_focused(a, &m);
	if (!n1)
		return;

	desktop_t *d = m->desk;
	node_t *n2 = oldest ? focus_history_last(history_on_desktop, d,
		n1) : focus_history_first(history_on_desktop, d, n1);
	if (n2 == NULL) {
		ipc_fail(a, "No other window in focus history\n");
		return;
	}

	swap_nodes(m, d, n1, m, d, n2);
	transaction_commit_dirty();
	ipc_ok(a, "Swapped\n");
}

static void node_swap_next(ipc_args_t *a) {
	node_swap_by_history(a, false);
}

static void node_swap_prev(ipc_args_t *a) {
	node_swap_by_history(a, true);
}

static void node_move_to_group(ipc_args_t *a) {
	long dir;
	if (!ipc_enum(a, "direction", direction_values, &dir))
		return;

	output_t *m;
	node_t *n = focused_client(a, &m);
	if (!n)
		return;

	if (!IS_TILED(n->client)) {
		ipc_fail(a, "Window must be tiled to join a tab group\n");
		return;
	}

	node_t *other = find_fence_from(n, (direction_t)dir);
	if (other == NULL) {
		ipc_fail(a, "No window in that direction\n");
		return;
	}

	node_t *anchor = first_extrema(other);
	node_t *group = tabbed_ancestor(anchor);
	if (group != NULL && group->group_locked) {
		ipc_fail(a, "Tab group is locked\n");
		return;
	}

	if (tab_group_join(m->desk, n, anchor) == NULL) {
		ipc_fail(a, "Cannot move window into a tab group\n");
		return;
	}

	focus_node(m, m->desk, n);
	arrange(m, m->desk, true);
	transaction_commit_dirty();
	ipc_ok(a, "Moved into tab group\n");
}

static void node_move_out_of_group(ipc_args_t *a) {
	long dir;
	if (!ipc_enum(a, "direction", direction_values, &dir))
		return;

	output_t *m;
	node_t *n = focused_client(a, &m);
	if (!n)
		return;

	node_t *group = tabbed_ancestor(n);
	if (group == NULL) {
		ipc_fail(a, "Focused node not in tab group\n");
		return;
	}
	if (group->group_locked) {
		ipc_fail(a, "Tab group is locked\n");
		return;
	}

	if (tab_group_leave(m->desk, n, (direction_t)dir) == NULL) {
		ipc_fail(a, "Cannot move window out of its tab group\n");
		return;
	}

	focus_node(m, m->desk, n);
	arrange(m, m->desk, true);
	transaction_commit_dirty();
	ipc_ok(a, "Moved out of tab group\n");
}

static void node_interactive_move(ipc_args_t *a) {
	if (!cursor_interactive_move()) {
		ipc_fail(a, "No movable window under the cursor\n");
		return;
	}
	ipc_ok(a, "moving\n");
}

static void node_interactive_resize(ipc_args_t *a) {
	if (!cursor_interactive_resize()) {
		ipc_fail(a, "No resizable window under the cursor\n");
		return;
	}
	ipc_ok(a, "resizing\n");
}

static void node_tiling_drag(ipc_args_t *a) {
	if (!cursor_tiling_drag()) {
		ipc_fail(a, "No tiled window under the cursor\n");
		return;
	}
	ipc_ok(a, "dragging\n");
}

const ipc_sub_t node_subs[] = {
	IPC_SUB("-f", "--focus", "node -f|--focus", node_focus),
	IPC_SUB("-c", "--close", "node -c|--close", node_close),
	IPC_SUB("-t", "--state",
		"node -t|--state tiled|floating|pseudo_tiled|fullscreen|maximized|minimized", node_state),
	IPC_SUB("-d", "--to-desktop", "node -d|--to-desktop <desktop> [--follow]", node_to_desktop),
	IPC_SUB("interactive_move", NULL, "node interactive_move", node_interactive_move),
	IPC_SUB("interactive_resize", NULL, "node interactive_resize", node_interactive_resize),
	IPC_SUB("tiling_drag", NULL, "node tiling_drag", node_tiling_drag),
	IPC_SUBM("-g", "--flag", "node -g|--flag <key>[=true|false]", node_flag, node_flag_key_matches),
	IPC_SUB("-S", "--scratchpad", "node -S|--scratchpad", node_scratchpad),
	IPC_SUB("-v", "--move", "node -v|--move <dx> <dy>|<x>,<y>", node_move),
	IPC_SUB("-z", "--resize", "node -z|--resize <handle> <dx> <dy>|<w>x<h>", node_resize),
	IPC_SUB("-e", "--center", "node -e|--center", node_center),
	IPC_SUB("-a", "--activate", "node -a|--activate", node_activate),
	IPC_SUB("-k", "--kill", "node -k|--kill", node_kill),
	IPC_SUB("-m", "--to-monitor", "node -m|--to-monitor <monitor> [--follow]", node_to_monitor),
	IPC_SUB("-n", "--to-node", "node -n|--to-node <id>", node_to_node),
	IPC_SUB("-l", "--layer", "node -l|--layer below|normal|above", node_layer),
	IPC_SUB("-y", "--type", "node -y|--type [tabbed|horizontal|vertical|next_tab|prev_tab]",
		node_type),
	IPC_SUB("-r", "--ratio", "node -r|--ratio [+|-]<ratio|px>", node_ratio),
	IPC_SUB("-C", "--circulate", "node -C|--circulate forward|backward [--tiled-only|--floating-only]",
		ipc_circulate),
	IPC_SUB("-i", "--insert-receptacle", "node -i|--insert-receptacle", node_insert_receptacle),
	IPC_SUB("-p", "--presel-dir", "node -p|--presel-dir west|east|north|south|cancel",
		node_presel_dir),
	IPC_SUB("-o", "--presel-ratio", "node -o|--presel-ratio <ratio>", ipc_presel_ratio),
	IPC_SUB("-s", "--swap", "node -s|--swap <id>", node_swap),
	IPC_SUB("-N", "--swap-next", "node -N|--swap-next", node_swap_next),
	IPC_SUB("-P", "--swap-prev", "node -P|--swap-prev", node_swap_prev),
	IPC_SUB("-u", "--focus-urgent", "node -u|--focus-urgent", node_focus_urgent),
	IPC_SUB("-M", "--move-to-group", "node -M|--move-to-group <direction>", node_move_to_group),
	IPC_SUB("-x", "--move-out-of-group", "node -x|--move-out-of-group <direction>",
		node_move_out_of_group),
	IPC_SUB("--tag", NULL, "node --tag <name>", node_tag),
	IPC_SUB("--clear-tags", NULL, "node --clear-tags", node_clear_tags),
	IPC_SUB_END,
};

static bool node_dry_run_supported(const char *arg) {
	return arg != NULL && (streq(arg, "-v") || streq(arg, "--move") || streq(arg, "-z") || streq(arg,
		"--resize") || streq(arg, "-e") || streq(arg, "--center"));
}

void ipc_cmd_node(ipc_args_t *a) {
	if (a->dry_run && !node_dry_run_supported(ipc_peek(a))) {
		ipc_fail(a, "\"%s\" is not supported with --dry-run\n", ipc_peek(a) ? ipc_peek(a) : "");
		return;
	}

	if (!ipc_sub_dispatch(a, node_subs))
		ipc_fail_unknown(a, node_subs);
}
