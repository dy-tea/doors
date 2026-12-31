#include "animation.h"
#include "borders.h"
#include "client.h"
#include "dim.h"
#include "ipc/ipc.h"
#include "layout/layout.h"
#include "output/output.h"
#include "protocol/layer.h"
#include "protocol/xwayland.h"
#include "server.h"
#include "settings/settings.h"
#include "surface.h"
#include "tabs.h"
#include "tree.h"
#include "tree_focus.h"
#include "types.h"
#include "view.h"
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_scene.h>

// focus history definitions
#define FOCUS_HISTORY_MAX 64
static uint32_t focus_history[FOCUS_HISTORY_MAX];
static size_t focus_history_count;

bool node_focusable(const node_t *n) {
	if (n == NULL || n->client == NULL || n->destroying || n->freed)
		return false;

	// the toplevel behind the node has to still be alive
	return n->client->view != NULL;
}

node_t *desktop_fallback_focus(desktop_t *d, const node_t *skip) {
	if (d == NULL)
		return NULL;

	node_t **toplevels = NULL;
	const int count = desktop_toplevels(d, &toplevels);
	if (toplevels == NULL)
		return NULL;

	// get topmost floating toplevel
	node_t *best = NULL;
	for (int t = STACK_COUNT - 1; t >= 0 && best == NULL; t--) {
		struct wlr_scene_tree *tree = desktop_scene_tree(d, t);
		if (tree == NULL)
			tree = scene_stack_tree((scene_stack_t)t);
		if (tree == NULL)
			continue;

		struct wl_list *link = tree->children.prev;
		while (link != &tree->children && best == NULL) {
			struct wlr_scene_node *sn = wl_container_of(link, sn, link);

			for (int i = 0; i < count; i++) {
				node_t *n = toplevels[i];
				if (n == skip || !IS_FLOATING(n->client) || node_is_invisible(n) || !n->client->flags.shown)
					continue;

				struct wlr_scene_tree *st = client_get_scene_tree(n->client);
				if (st != NULL && &st->node == sn)
					best = n;
			}

			link = link->prev;
		}
	}

	// no toplevel above tree, take the first one of it that the user can see
	if (best == NULL && d->root != NULL) {
		FOR_EACH_LEAF(n, d->root) {
			if (n != skip && !node_is_invisible(n)) {
				best = n;
				break;
			}
		}
	}

	free(toplevels);

	return best != NULL && node_focusable(best) ? best : NULL;
}

static void focus_history_record(const node_t *n) {
	if (n == NULL)
		return;

	size_t out = 0;
	for (size_t i = 0; i < focus_history_count; i++) {
		if (focus_history[i] != n->id)
			focus_history[out++] = focus_history[i];
	}
	focus_history_count = out;

	const size_t last = focus_history_count < FOCUS_HISTORY_MAX ? focus_history_count :
		FOCUS_HISTORY_MAX - 1;
	for (size_t i = last; i > 0; i--)
		focus_history[i] = focus_history[i - 1];

	focus_history[0] = n->id;
	if (focus_history_count < FOCUS_HISTORY_MAX)
		focus_history_count++;
}

static node_t *find_toplevel_on_output(const output_t *m, const uint32_t id) {
	if (m == NULL)
		return NULL;

	desktop_t *d;
	wl_list_for_each(d, &m->desk_list, link) {
		node_t **toplevels = NULL;
		const int count = desktop_toplevels(d, &toplevels);

		node_t *found = NULL;
		for (int i = 0; i < count && found == NULL; i++) {
			if (toplevels[i]->id == id)
				found = toplevels[i];
		}

		free(toplevels);
		if (found != NULL)
			return found;
	}

	return NULL;
}

static node_t *history_lookup(const uint32_t id, const focus_history_pred_t pred, void *data,
		const node_t *skip) {
	node_t *n = find_toplevel_on_output(server.focused_output, id);
	if (n == NULL || n == skip || !node_focusable(n) || node_is_minimized(n))
		return NULL;

	if (pred != NULL && !pred(n, data))
		return NULL;

	return n;
}

node_t *focus_history_first(const focus_history_pred_t pred, void *data, const node_t *skip) {
	for (size_t i = 0; i < focus_history_count; i++) {
		node_t *n = history_lookup(focus_history[i], pred, data, skip);
		if (n != NULL)
			return n;
	}

	return NULL;
}

node_t *focus_history_last(const focus_history_pred_t pred, void *data, const node_t *skip) {
	for (size_t i = focus_history_count; i > 0; i--) {
		node_t *n = history_lookup(focus_history[i - 1], pred, data, skip);
		if (n != NULL)
			return n;
	}

	return NULL;
}

static void node_set_urgent_flag(node_t *n, const bool urgent) {
	if (n == NULL || n->client == NULL || n->client->flags.urgent == urgent)
		return;

	n->client->flags.urgent = urgent;
	update_border_colors(n->client);
	ipc_put_status(SUB_MASK_REPORT, NULL);
	ipc_put_status(SUB_MASK_NODE_FLAG, "node_flag[%s,%s,%u,%c]\n",
		n->client->app_id[0] ? n->client->app_id : "?", n->client->title[0] ? n->client->title : "?",
		n->id, urgent ? 'U' : 'u');
}

void node_request_urgent(node_t *n) {
	node_set_urgent_flag(n, true);
}

static bool desktop_is_visible(const desktop_t *d) {
	if (d == NULL)
		return false;

	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		if (m->enabled && m->wlr_output && m->wlr_output->enabled && m->desk == d)
			return true;
	}

	return false;
}

static bool focus_node_impl(output_t *m, desktop_t *d, node_t *n) {
	if (m == NULL || d == NULL || n == NULL)
		return false;

	d->focus = n;
	output_set_focused(m);

	if (m->desk != d) {
		ipc_put_status(SUB_MASK_REPORT, NULL);
		ipc_put_status(SUB_MASK_NODE_FOCUS, "node_focus[%s,%s,%u]\n",
			n->client && n->client->app_id[0] ? n->client->app_id : "?",
			n->client && n->client->title[0] ? n->client->title : "?", n->id);
		return true;
	}

	layer_focus_clear();
	layout_on_focus(m, d, n);

	node_t *t = tabbed_ancestor(n);
	if (t != NULL) {
		tabs_update_focus(t, n);
		tabs_set_active_leaf(t, n);
	}

	if (n->client != NULL) {
		if (n->client->view)
			view_set_activated(n->client->view, true);

		node_set_urgent_flag(n, false);
		if (settings.record_history)
			focus_history_record(n);
	}

	// update border colors for all visible clients on this desktop
	if (d->root != NULL) {
		FOR_EACH_LEAF(node, d->root) {
			if (node->client == NULL)
				continue;

			update_border_colors(node->client);
			if (node->client->view != NULL) {
				decoration_view_update(node->client->view);
				if (!animation_is_opacity_fading(node->client->view)) {
					surface_set_opacity(&node->client->view->scene_tree->node,
						client_effective_opacity(node->client));
				}
			}
		}
	}

	// pointer follows focus
	if (settings.pointer_follows_focus && n->client != NULL && !server.focus_from_click) {
		int center_x = n->rectangle.x + n->rectangle.width / 2;
		int center_y = n->rectangle.y + n->rectangle.height / 2;
		wlr_cursor_warp(server.cursor, NULL, center_x, center_y);
	}

	server.focus_from_click = false;

	dim_update_output(m);

	ipc_put_status(SUB_MASK_REPORT, NULL);
	ipc_put_status(SUB_MASK_MONITOR_FOCUS, "monitor_focus[%s]\n", m->name);
	ipc_put_status(SUB_MASK_NODE_FOCUS, "node_focus[%s,%s,%u]\n",
		n->client && n->client->app_id[0] ? n->client->app_id : "?",
		n->client && n->client->title[0] ? n->client->title : "?", n->id);

	return true;
}

bool focus_node(output_t *m, desktop_t *d, node_t *n) {
	return focus_node_impl(m, d, n);
}

bool activate_node(output_t *m, desktop_t *d, node_t *n) {
	if (m == NULL || d == NULL || n == NULL)
		return false;

	// stay_focused keeps the current window on top of activation requests
	if (d->focus != NULL && d->focus != n && d->focus->client != NULL &&
			d->focus->client->flags.stay_focused) {
		wlr_log(WLR_DEBUG, "Activation ignored, focused window has stay_focused=on");
		return false;
	}

	switch (settings.focus_on_activate) {
	case FOCUS_ON_ACTIVATE_NONE:
		return false;
	case FOCUS_ON_ACTIVATE_URGENT:
		node_request_urgent(n);
		return false;
	case FOCUS_ON_ACTIVATE_SMART:
		if (!desktop_is_visible(d)) {
			node_request_urgent(n);
			return false;
		}
		return focus_node_impl(m, d, n);
	case FOCUS_ON_ACTIVATE_FOCUS:
		break;
	}

	return focus_node_impl(m, d, n);
}

node_t *find_fence_from(node_t *n, direction_t dir) {
	if (n == NULL)
		return NULL;

	node_t *p = n->parent;

	while (p != NULL) {
		node_t *brother = is_first_child(n) ? p->second_child : p->first_child;

		if (brother != NULL) {
			const bool vertical = (dir == DIR_WEST || dir == DIR_EAST);
			const bool horizontal = (dir == DIR_NORTH || dir == DIR_SOUTH);

			if ((vertical && p->split_type == TYPE_VERTICAL) || (horizontal &&
					p->split_type == TYPE_HORIZONTAL)) {
				if ((dir == DIR_WEST || dir == DIR_NORTH) != is_first_child(n))
					return brother;
			}
		}

		n = p;
		p = n->parent;
	}

	return NULL;
}
