#include "animation.h"
#include "client.h"
#include "desktop/rule.h"
#include "dim.h"
#include "input/cursor.h"
#include "ipc/ipc.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "macros.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/workspace.h"
#include "scratchpad.h"
#include "server.h"
#include "str.h"
#include "tabs.h"
#include "transaction.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>

static void handle_workspace_request(struct wl_listener *listener, void *data);

static struct wlr_ext_workspace_handle_v1 *find_workspace_by_name(const char *name) {
	struct wlr_ext_workspace_handle_v1 *workspace;
	wl_list_for_each(workspace, &server.workspace_manager->workspaces, link)
		if (streq(workspace->name, name))
			return workspace;

	return NULL;
}

static struct wlr_box window_target_rect(node_t *n) {
	if (!n || !n->client)
		return (struct wlr_box){0};
	if (n->client->state == STATE_FULLSCREEN && n->output)
		return n->output->rectangle;
	if (n->client->state == STATE_FLOATING)
		return n->client->floating_rectangle;
	return n->client->tiled_rectangle;
}

typedef struct {
	desktop_t *desk;
	node_t *tree_cursor;
	view_t *cursor;
} desktop_window_iter_t;

static bool node_is_outside_tree(node_t *n, desktop_t *d) {
	for (node_t *p = n; p; p = p->parent)
		if (p == d->root)
			return false;
	return true;
}

static bool desktop_window_iter_advance(desktop_window_iter_t *it, node_t **out_node,
		struct wlr_scene_tree **out_tree) {
	if (!it)
		return false;

	while (true) {
		if (it->tree_cursor) {
			node_t *n = it->tree_cursor;
			it->tree_cursor = it->desk->root ? next_leaf(n, it->desk->root) : NULL;
			if (n && n->client) {
				struct wlr_scene_tree *tree = client_get_scene_tree(n->client);
				if (tree) {
					*out_node = n;
					*out_tree = tree;
					return true;
				}
			}
			continue;
		}

		if (it->cursor) {
			view_t *view = it->cursor;
			it->cursor = (view->link.next == &server.views) ? NULL : wl_container_of(view->link.next, view,
				link);
			if (view->mapped && view->scene_tree && view->node && view->node->client &&
					view->node->desktop == it->desk && node_is_outside_tree(view->node, it->desk)) {
				*out_node = view->node;
				*out_tree = view->scene_tree;
				return true;
			}
			continue;
		}

		return false;
	}
}

static void desktop_window_iter_init(desktop_window_iter_t *it, desktop_t *d) {
	memset(it, 0, sizeof(*it));
	it->desk = d;
	if (d && d->root)
		it->tree_cursor = first_extrema(d->root);
	it->cursor = wl_container_of(server.views.next, (view_t *)0, link);
}

struct desktop_t *find_desktop_by_name(const char *name) {
	if (!name || name[0] == '\0')
		return NULL;

	if (name[0] == '^' && name[1] >= '1' && name[1] <= '9') {
		int mon_idx = name[1] - '1';
		output_t *m;
		bool found = false;
		int i = 0;
		wl_list_for_each(m, &mon_list, link) {
			if (i == mon_idx) {
				found = m->enabled;
				break;
			}
			i++;
		}

		if (found && !wl_list_empty(&m->desk_list))
			return wl_container_of(m->desk_list.next, m->desk, link);

		return NULL;
	}

	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		if (!m->enabled)
			continue;

		desktop_t *d;
		wl_list_for_each(d, &m->desk_list, link) {
			if (streq(d->name, name))
				return d;
		}
	}
	return NULL;
}

void workspace_sync(void) {
	if (!server.workspace_manager)
		return;

	struct wlr_ext_workspace_group_handle_v1 *group = NULL;
	if (!wl_list_empty(&server.workspace_manager->groups))
		group = wl_container_of(server.workspace_manager->groups.next, group, link);

	struct wlr_ext_workspace_handle_v1 *workspace, *tmp;
	wl_list_for_each_safe(workspace, tmp, &server.workspace_manager->workspaces, link)
		wlr_ext_workspace_handle_v1_destroy(workspace);

	if (wl_list_empty(&mon_list))
		return;

	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		if (!m->enabled)
			continue;

		desktop_t *d;
		wl_list_for_each(d, &m->desk_list, link) {
			struct wlr_ext_workspace_handle_v1 *workspace =
				wlr_ext_workspace_handle_v1_create(server.workspace_manager, NULL, 0);
			if (!workspace) {
				wlr_log(WLR_ERROR, "Failed to create workspace: %s", d->name);
				continue;
			}

			wlr_ext_workspace_handle_v1_set_name(workspace, d->name);
			wlr_ext_workspace_handle_v1_set_group(workspace, group);
		}
	}

	output_t *first_mon = NULL;
	wl_list_for_each(m, &mon_list, link) {
		if (m->enabled && m->desk) {
			first_mon = m;
			break;
		}
	}

	if (first_mon) {
		struct wlr_ext_workspace_handle_v1 *active = find_workspace_by_name(first_mon->desk->name);
		if (active)
			wlr_ext_workspace_handle_v1_set_active(active, true);
	}

	wlr_log(WLR_INFO, "Workspace manager synced");
}

void desktop_init(desktop_t *d, output_t *output, const char *name) {
	memset(d, 0, sizeof(*d));
	d->id = next_desktop_id++;
	strncpy(d->name, name, SMALEN - 1);
	d->name[SMALEN - 1] = '\0';
	d->window_gap = settings.window_gap;

	// aonitor rule picks output for new desktop
	char monitor[SMALEN];
	if (desktop_rule_monitor(d->name, monitor, sizeof(monitor))) {
		output_t *target = find_output_by_name(monitor);
		if (target != NULL)
			output = target;
	}

	d->output = output;
	wl_list_init(&d->link);
	wl_list_init(&d->minimized);
	wl_list_init(&d->layout_states);

	// the desktop has to be complete before a layout sees it
	layout_set(d, LAYOUT_TILED);
	d->user_layout = LAYOUT_TILED;

	desktop_scene_init(d);

	if (wl_list_empty(&output->desk_list))
		output->desk = d;

	wl_list_insert(output->desk_list.prev, &d->link);
	desktop_rule_apply(d, false);
}

void workspace_handle_destroy(desktop_t *desk) {
	if (!server.workspace_manager || desk == NULL)
		return;

	struct wlr_ext_workspace_handle_v1 *workspace = find_workspace_by_name(desk->name);
	if (workspace == NULL)
		return;

	const bool was_active = (workspace->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0;
	wlr_ext_workspace_handle_v1_destroy(workspace);

	wlr_log(WLR_DEBUG, "Removed workspace handle: %s", desk->name);

	// the desktop that takes over keeps a workspace active in the bar
	if (!was_active || desk->output == NULL)
		return;

	desktop_t *current = desk->output->desk;
	if (current == NULL || current == desk)
		return;

	workspace = find_workspace_by_name(current->name);
	if (workspace == NULL)
		return;

	wlr_ext_workspace_handle_v1_set_active(workspace, true);
	wlr_ext_workspace_handle_v1_set_hidden(workspace, current->special);
}

static size_t desktop_normal_count(output_t *m) {
	size_t count = 0;

	desktop_t *d;
	wl_list_for_each(d, &m->desk_list, link)
		if (!d->special)
			count++;

	return count;
}

bool workspace_delete_desktop(desktop_t *desk) {
	if (desk == NULL || desk->output == NULL)
		return false;

	output_t *m = desk->output;

	if (!desk->special && desktop_normal_count(m) <= 1)
		return false;
	if (desktop_has_toplevels(desk) || !wl_list_empty(&desk->minimized))
		return false;

	desktop_t *next = NULL;
	desktop_t *prev = NULL;
	if (desk->link.next != &m->desk_list)
		next = wl_container_of(desk->link.next, next, link);
	if (desk->link.prev != &m->desk_list)
		prev = wl_container_of(desk->link.prev, prev, link);

	const bool was_current = m->desk == desk;
	const bool was_under = m->desk_under == desk;
	wl_list_remove(&desk->link);

	if (was_current) {
		m->desk = next != NULL ? next : prev;
		if (desk->special)
			m->desk_under = NULL;
		if (m->desk != NULL)
			focus_node(m, m->desk, m->desk->focus);
	}
	if (m->last_desk == desk)
		m->last_desk = next != NULL ? next : prev;
	if (was_under)
		m->desk_under = NULL;

	if ((was_current || was_under) && m->desk != NULL)
		workspace_update_visibility(m, m->desk);

	ipc_put_status(SUB_MASK_DESKTOP_REMOVE, "desktop_remove[%s]\n", desk->name);
	workspace_handle_destroy(desk);
	desktop_minimized_clear(desk);
	layout_states_clear(desk);
	desktop_scene_fini(desk);
	free(desk);
	transaction_commit_dirty();
	return true;
}

void workspace_create_desktop(const char *name) {
	if (!server.workspace_manager)
		return;

	if (find_workspace_by_name(name)) {
		wlr_log(WLR_DEBUG, "Workspace already exists: %s", name);
		return;
	}

	struct wlr_ext_workspace_group_handle_v1 *group = NULL;
	if (!wl_list_empty(&server.workspace_manager->groups))
		group = wl_container_of(server.workspace_manager->groups.next, group, link);

	struct wlr_ext_workspace_handle_v1 *workspace =
		wlr_ext_workspace_handle_v1_create(server.workspace_manager, NULL, 0);
	if (!workspace) {
		wlr_log(WLR_ERROR, "Failed to create workspace: %s", name);
		return;
	}

	wlr_ext_workspace_handle_v1_set_name(workspace, name);
	wlr_ext_workspace_handle_v1_set_group(workspace, group);
	wlr_ext_workspace_handle_v1_set_hidden(workspace, true);

	wlr_log(WLR_INFO, "Created workspace: %s", name);
}

static bool tab_leaf_visible(const node_t *node) {
	const node_t *tabbed = tabbed_ancestor(node);
	if (tabbed == NULL || tabbed->tab_bar == NULL || tabbed->tab_bar->active_id == 0)
		return true;
	return node->id == tabbed->tab_bar->active_id;
}

bool workspace_node_visible_in_desktop(const node_t *node, const desktop_t *d) {
	if (node == NULL || node->client == NULL || d == NULL || node_is_minimized(node) ||
		!layout_wants_visible(d, node))
		return false;
	return tab_leaf_visible(node);
}

typedef struct {
	desktop_t *desk;
	bool selected;
	bool pinned;
} desktop_visibility_t;

static desktop_visibility_t *desktop_visibility_for(desktop_visibility_t *list, const size_t count,
		const desktop_t *desk) {
	if (list == NULL || desk == NULL)
		return NULL;
	for (size_t i = 0; i < count; i++)
		if (list[i].desk == desk)
			return &list[i];
	return NULL;
}

static void update_window_visibility(node_t *node, output_t *m, desktop_t *current_desktop,
		desktop_t *under, desktop_visibility_t *visible_desks, const size_t desk_count,
		const bool overview_hidden) {
	if (!node)
		return;

	client_t *c = node->client;
	if (!c || (uintptr_t)c == 0xDEADBEEF)
		return;

	struct wlr_scene_tree *scene_tree = client_get_scene_tree(c);
	if (!scene_tree)
		return;

	output_t *node_mon = node->output;
	if (!node_mon || node_mon != m)
		return;

	desktop_t *node_desk = NULL;
	desktop_t *d;
	wl_list_for_each(d, &m->desk_list, link) {
		if (d->root == NULL)
			continue;
		node_t *parent = node;
		while (parent != NULL) {
			if (parent == d->root) {
				// this node belongs to desktop d
				node_desk = d;
				break;
			}
			parent = parent->parent;
		}
		if (node_desk != NULL)
			break;
	}

	bool should_show = false;
	if (node_desk != NULL) {
		should_show = overview_hidden || (node_desk == current_desktop) || (node_desk == under);
	} else if (node->scratchpad) {
		node_desk = node->desktop;
		should_show = overview_hidden || (node->desktop == current_desktop) || (node->desktop == under);
	} else if (node->client && (node->client->state == STATE_FLOATING ||
			node->client->state == STATE_FULLSCREEN) && node->desktop != NULL) {
		// a pinned window stays on screen on every desktop of its output
		node_desk = node->desktop;
		should_show = overview_hidden || (node->desktop == current_desktop) || (node->desktop == under) ||
			node_is_pinned(node);
	}

	const desktop_visibility_t *desk_vis = desktop_visibility_for(visible_desks, desk_count,
		node_desk);
	const bool allowed = should_show && workspace_node_visible_in_desktop(node,
		node_desk != NULL ? node_desk : current_desktop);

	if (allowed) {
		bool already_configured = true;
		if (node->client->view)
			already_configured = node->client->view->configured;

		if (already_configured)
			client_set_visible(node->client, true);
		else
			node->client->flags.shown = true;
	} else if (should_show || node_desk == NULL || (desk_vis != NULL && desk_vis->pinned)) {
		client_set_visible(node->client, false);
	} else {
		client_set_shown(node->client, false);
	}
}

void workspace_update_visibility(output_t *m, desktop_t *current_desktop) {
	const bool overview_hidden = overview_is_active_on(m);
	// the desktop below a shown special desktop stays visible
	desktop_t *under = m != NULL ? m->desk_under : NULL;
	if (under == current_desktop)
		under = NULL;

	size_t desk_count = 0;
	desktop_visibility_t *visible_desks = NULL;
	if (m != NULL) {
		desk_count = (size_t)wl_list_length(&m->desk_list);
		if (desk_count > 0)
			visible_desks = calloc(desk_count, sizeof(*visible_desks));
		if (visible_desks != NULL) {
			size_t i = 0;
			desktop_t *d;
			wl_list_for_each(d, &m->desk_list, link) {
				visible_desks[i].desk = d;
				visible_desks[i].selected = d == current_desktop || d == under;
				i++;
			}

			// pinned floating windows keep hidden desktop root enabled
			view_t *view;
			wl_list_for_each(view, &server.views, link) {
				if (!view->mapped || !view->scene_tree || view->node == NULL || view->node->client == NULL)
					continue;
				node_t *n = view->node;
				if (n->output != m || n->desktop == NULL || !node_is_pinned(n))
					continue;
				desktop_visibility_t *entry = desktop_visibility_for(visible_desks, desk_count, n->desktop);
				if (entry != NULL && workspace_node_visible_in_desktop(n, n->desktop))
					entry->pinned = true;
			}
		}
	}

	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (!view->mapped || !view->scene_tree || !view->node)
			continue;
		update_window_visibility(view->node, m, current_desktop, under, visible_desks, desk_count,
			overview_hidden);
	}

	if (visible_desks != NULL) {
		for (size_t i = 0; i < desk_count; i++) {
			desktop_t *d = visible_desks[i].desk;
			if (overview_hidden) {
				visible_desks[i].selected = false;
				visible_desks[i].pinned = false;
			}
			desktop_scene_set_visible(d, visible_desks[i].selected || visible_desks[i].pinned);
			tabs_update_desktop_visibility(d, visible_desks[i].selected);
		}
	} else if (m != NULL) {
		desktop_t *d;
		wl_list_for_each(d, &m->desk_list, link) {
			const bool selected = !overview_hidden && (d == current_desktop || d == under);
			desktop_scene_set_visible(d, selected);
			tabs_update_desktop_visibility(d, selected);
		}
	}
	free(visible_desks);

	// active desktop draws above pinned windows of other desktops
	desktop_scene_raise(current_desktop);

	// scrim of shown special desktop follows visible desktops
	dim_update_output(m);
}

static void workspace_keep_interactive_move(output_t *output, desktop_t *old_desk,
		desktop_t *new_desk) {
	if (output == NULL || old_desk == NULL || new_desk == NULL || old_desk == new_desk)
		return;
	if (server.cursor_mode != CURSOR_MOVE || server.grabbed_view == NULL)
		return;

	node_t *n = server.grabbed_view->node;
	if (n == NULL || n->client == NULL || n->output != output || n->desktop != old_desk ||
		!IS_FLOATING(n->client))
		return;

	float_node_follow_desktop(n, output, new_desk);
}

static void desktop_prepare_slide(output_t *output, desktop_t *d) {
	if (output == NULL || d == NULL || overview_is_active_on(output))
		return;

	desktop_scene_set_visible(d, true);
	tabs_update_desktop_visibility(d, true);

	desktop_window_iter_t it;
	desktop_window_iter_init(&it, d);
	node_t *n;
	struct wlr_scene_tree *tree;
	while (desktop_window_iter_advance(&it, &n, &tree)) {
		if (!tree || node_is_pinned(n) || !workspace_node_visible_in_desktop(n, d))
			continue;
		client_set_visible(n->client, true);
	}
}

static void workspace_switch_animate(output_t *output, desktop_t *old_desk, desktop_t *new_desk) {
	int dx = 0, dy = 0;
	int slide_dist;
	bool forward = true;

	// skip if animations are disabled
	if (old_desk == new_desk || !settings.enable_animations)
		return;

	int num_steps = 0;
	desktop_t *walk = old_desk;
	while (walk->link.next != &output->desk_list) {
		walk = wl_container_of(walk->link.next, walk, link);
		num_steps++;
		if (walk == new_desk) {
			forward = false;
			break;
		}
	}

	if (forward) {
		num_steps = 0;
		walk = old_desk;
		while (walk->link.prev != &output->desk_list) {
			if (walk == new_desk)
				break;
			walk = wl_container_of(walk->link.prev, walk, link);
			num_steps++;
		}
	}

	if (settings.workspace_anim_direction == WORKSPACE_ANIM_VERTICAL) {
		slide_dist = output->height;
		dy = forward ? slide_dist : -slide_dist;
		if (settings.workspace_anim_slide_up)
			dy = -dy;
	} else {
		slide_dist = output->width;
		dx = forward ? slide_dist : -slide_dist;
		if (settings.workspace_anim_slide_up)
			dx = -dx;
	}

	size_t cap = (size_t)wl_list_length(&output->desk_list);
	desktop_t **intermediates = cap > 0 ? calloc(cap, sizeof(*intermediates)) : NULL;
	size_t intermediate_count = 0;
	if (intermediates != NULL) {
		desktop_t *cursor = old_desk;
		while (true) {
			if (forward) {
				if (cursor->link.prev == &output->desk_list)
					break;
				cursor = wl_container_of(cursor->link.prev, cursor, link);
			} else {
				if (cursor->link.next == &output->desk_list)
					break;
				cursor = wl_container_of(cursor->link.next, cursor, link);
			}
			if (cursor == new_desk)
				break;
			intermediates[intermediate_count++] = cursor;
		}
	}

	output->desk = new_desk;
	ipc_put_status(SUB_MASK_REPORT, NULL);
	ipc_put_status(SUB_MASK_DESKTOP_FOCUS, "desktop_focus[%s]\n", new_desk->name);

	// update visibility once
	workspace_update_visibility(output, new_desk);

	for (size_t i = 0; i < intermediate_count; i++) {
		arrange(output, intermediates[i], true);
		desktop_prepare_slide(output, intermediates[i]);
	}

	desktop_prepare_slide(output, old_desk);

	// arrange new desktop
	if (desktop_has_toplevels(new_desk)) {
		arrange(output, new_desk, true);
		node_t *target = new_desk->focus != NULL ? new_desk->focus : desktop_fallback_focus(new_desk,
			NULL);
		if (target != NULL) {
			new_desk->focus = target;
			focus_node(output, new_desk, target);
		}
	}

	int old_x = 0, old_y = 0;
	desktop_scene_get_position(old_desk, &old_x, &old_y);
	const struct wlr_box old_from = {
		.x = old_x,
		.y = old_y
	};
	const struct wlr_box old_to = {
		.x = old_x + num_steps * dx,
		.y = old_y + num_steps * dy,
	};
	animation_start_desktop_slide(output, old_desk, old_from, old_to, true);

	for (size_t i = 0; i < intermediate_count; i++) {
		const int k = (int)i + 1;
		const struct wlr_box from = {
			.x = -k * dx,
			.y = -k * dy
		};
		const struct wlr_box to = {
			.x = (num_steps - k) * dx,
			.y = (num_steps - k) * dy
		};
		animation_start_desktop_slide(output, intermediates[i], from, to, true);
	}

	const struct wlr_box new_from = {
		.x = -num_steps * dx,
		.y = -num_steps * dy
	};
	const struct wlr_box new_to = {0};
	animation_start_desktop_slide(output, new_desk, new_from, new_to, false);
	free(intermediates);

	// update workspace protocol
	struct wlr_ext_workspace_handle_v1 *old_ws = workspace_get_active();
	if (old_ws)
		wlr_ext_workspace_handle_v1_set_active(old_ws, false);

	struct wlr_ext_workspace_handle_v1 *new_ws = find_workspace_by_name(new_desk->name);
	if (new_ws) {
		wlr_ext_workspace_handle_v1_set_active(new_ws, true);
		wlr_ext_workspace_handle_v1_set_hidden(new_ws, false);
	}

	workspace_keep_interactive_move(output, old_desk, new_desk);
	cursor_rebase();
	output_schedule_frame(output);
	wlr_log(WLR_DEBUG, "Switched from %s to %s (animated slide %s)", old_desk ? old_desk->name : "NULL",
		new_desk->name,
		settings.workspace_anim_direction == WORKSPACE_ANIM_VERTICAL ? "vertical" : "horizontal");
}

static void workspace_animate_special(output_t *output, desktop_t *old_desk, desktop_t *new_desk) {
	const bool showing = new_desk != NULL && new_desk->special;
	desktop_t *anim_desk = showing ? new_desk : old_desk;
	if (output == NULL || anim_desk == NULL)
		return;

	const int dy = settings.workspace_anim_slide_up ? output->height : -output->height;

	// the windows of the leaving desktop stay on screen until their slide ends
	if (!showing && !overview_is_active_on(output)) {
		desktop_scene_set_visible(anim_desk, true);
		tabs_update_desktop_visibility(anim_desk, true);
		desktop_window_iter_t it;
		desktop_window_iter_init(&it, old_desk);
		node_t *n;
		struct wlr_scene_tree *tree;
		while (desktop_window_iter_advance(&it, &n, &tree)) {
			if (!tree || node_is_minimized(n) || node_is_pinned(n))
				continue;
			client_set_visible(n->client, true);
		}
	}

	bool started = false;
	desktop_window_iter_t it;
	desktop_window_iter_init(&it, anim_desk);
	node_t *n;
	struct wlr_scene_tree *tree;
	while (desktop_window_iter_advance(&it, &n, &tree)) {
		if (!tree || node_is_minimized(n) || node_is_pinned(n))
			continue;

		struct wlr_box target = window_target_rect(n);
		struct wlr_box from = target;
		struct wlr_box to = target;
		if (showing)
			from.y += dy;
		else
			to.y += dy;

		wlr_scene_node_set_position(&tree->node, from.x, from.y);
		if (!animation_start_overlay_slide(output, n, tree, from, to, !showing)) {
			wlr_scene_node_set_position(&tree->node, target.x, target.y);
			if (!showing)
				client_set_visible(n->client, false);
			continue;
		}
		started = true;
	}

	if (!showing && !started && output->desk != NULL)
		workspace_update_visibility(output, output->desk);

	output_schedule_frame(output);
}

void workspace_switch_to_desktop(const char *name) {
	if (!server.workspace_manager)
		return;

	struct wlr_ext_workspace_handle_v1 *workspace = find_workspace_by_name(name);
	if (!workspace) {
		wlr_log(WLR_ERROR, "Workspace not found: %s", name);
		return;
	}

	output_t *output = server.focused_output;
	if (!output)
		output = output_get_valid();
	if (!output)
		return;

	desktop_t *d = NULL;
	desktop_t *local;
	wl_list_for_each(local, &output->desk_list, link) {
		if (streq(local->name, name)) {
			d = local;
			break;
		}
	}
	if (!d) {
		d = find_desktop_by_name(name);
		if (!d) {
			wlr_log(WLR_ERROR, "Desktop not found: %s", name);
			return;
		}
		if (d->output)
			output = d->output;
	}

	// a shown scratchpad window goes back when the desktop changes
	if (output->desk != NULL && output->desk != d && !output->desk->special && !d->special)
		scratchpad_hide_on_desktop_change(output);

	// leaving a special desktop drops the desktop below it, moving between two
	// special desktops keeps it
	if (output->desk != NULL && output->desk != d && output->desk->special && !d->special)
		output->desk_under = NULL;

	desktop_t *old_desktop = output->desk;
	if (old_desktop && old_desktop != d)
		output->last_desk = old_desktop;

	// an overlay slides over the desktop below it, so the desktop stays in place
	const bool slide = settings.enable_animations && animation_type_get_enabled("workspace_slide") &&
		old_desktop && old_desktop != d && output && !old_desktop->special && !d->special &&
		!overview_is_active_on(output);
	if (slide) {
		workspace_switch_animate(output, old_desktop, d);
		return;
	}

	animation_finish_workspace_slides(output);

	output->desk = d;
	output_set_focused(output);
	ipc_put_status(SUB_MASK_REPORT, NULL);
	ipc_put_status(SUB_MASK_DESKTOP_FOCUS, "desktop_focus[%s]\n", name);

	wlr_log(WLR_DEBUG, "Switching from %s to %s", old_desktop ? old_desktop->name : "NULL", d->name);

	workspace_update_visibility(output, d);

	struct wlr_ext_workspace_handle_v1 *old = workspace_get_active();

	if (desktop_has_toplevels(d)) {
		arrange(output, d, true);

		node_t *target = node_focusable(d->focus) ? d->focus : desktop_fallback_focus(d, NULL);
		if (target != NULL) {
			d->focus = target;
			focus_node(output, d, target);
		}
	} else {
		d->focus = NULL;
		view_deactivate_focused();
		if (server.seat)
			wlr_seat_keyboard_notify_clear_focus(server.seat);
		wlr_log(WLR_DEBUG, "Desktop %s has no toplevels, skipping arrange/focus", name);
	}

	if (settings.enable_animations && animation_type_get_enabled("workspace_slide") &&
		old_desktop != NULL && old_desktop != d && (d->special || old_desktop->special))
		workspace_animate_special(output, old_desktop, d);

	wlr_log(WLR_INFO, "Switched to desktop: %s", name);

	if (old)
		wlr_ext_workspace_handle_v1_set_active(old, false);

	wlr_ext_workspace_handle_v1_set_active(workspace, true);
	wlr_ext_workspace_handle_v1_set_hidden(workspace, d->special);

	workspace_keep_interactive_move(output, old_desktop, d);

	cursor_rebase();

	// a special desktop does not stay behind without windows
	desktop_special_close_if_empty(old_desktop);
}

void workspace_switch_to_last_desktop(void) {
	if (!server.focused_output || !server.focused_output->desk || !server.focused_output->last_desk)
		return;

	output_t *output = server.focused_output;
	desktop_t *target = output->last_desk;
	if (target == output->desk)
		return;

	desktop_t *d;
	wl_list_for_each(d, &output->desk_list, link) {
		if (d == target) {
			workspace_switch_to_desktop(target->name);
			return;
		}
	}

	output->last_desk = NULL;
}

void workspace_switch_to_desktop_by_index(int index) {
	if (!server.workspace_manager || !server.focused_output)
		return;

	wlr_log(WLR_DEBUG, "Looking for desktop at index %d", index);
	desktop_t *target = NULL;
	desktop_t *d;
	int idx = 0;
	wl_list_for_each(d, &server.focused_output->desk_list, link) {
		if (d->special)
			continue;
		if (idx == index) {
			target = d;
			break;
		}
		wlr_log(WLR_DEBUG, "Desktop at idx %d: %s", idx, d->name);
		idx++;
	}

	if (!target) {
		int count = 0;
		wl_list_for_each(d, &server.focused_output->desk_list, link) {
			wlr_log(WLR_DEBUG, "Desktop %d: %s", count, d->name);
			count++;
		}

		wlr_log(WLR_ERROR, "Desktop not found at index: %d (total: %d)", index, count);
		return;
	}

	wlr_log(WLR_DEBUG, "Switching to desktop: %s", target->name);
	workspace_switch_to_desktop(target->name);
}

struct wlr_ext_workspace_handle_v1 *workspace_get_active(void) {
	if (!server.workspace_manager)
		return NULL;

	struct wlr_ext_workspace_handle_v1 *workspace;
	wl_list_for_each(workspace, &server.workspace_manager->workspaces, link)
		if ((workspace->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0)
			return workspace;

	return NULL;
}

static void handle_workspace_request(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_ext_workspace_v1_commit_event *event = data;
	struct wlr_ext_workspace_v1_request *request;

	wl_list_for_each(request, event->requests, link) {
		switch (request->type) {
		case WLR_EXT_WORKSPACE_V1_REQUEST_CREATE_WORKSPACE:
			workspace_create_desktop(request->create_workspace.name);
			break;
		case WLR_EXT_WORKSPACE_V1_REQUEST_ACTIVATE:
			if (request->activate.workspace)
				workspace_switch_to_desktop(request->activate.workspace->name);
			break;
		case WLR_EXT_WORKSPACE_V1_REQUEST_DEACTIVATE:
			if (request->deactivate.workspace != NULL &&
				(request->deactivate.workspace->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE))
				workspace_switch_to_last_desktop();
			break;
		case WLR_EXT_WORKSPACE_V1_REQUEST_ASSIGN:
			if (request->assign.workspace != NULL && request->assign.group != NULL)
				wlr_ext_workspace_handle_v1_set_group(request->assign.workspace, request->assign.group);
			break;
		case WLR_EXT_WORKSPACE_V1_REQUEST_REMOVE:
			if (request->remove.workspace != NULL)
				workspace_delete_desktop(find_desktop_by_name(request->remove.workspace->name));
			break;
		}
	}
}

void workspace_init(void) {
	ONCE();
	server.workspace_manager = wlr_ext_workspace_manager_v1_create(server.wl_display, 1);
	if (!server.workspace_manager) {
		wlr_log(WLR_ERROR, "Failed to create workspace manager");
		return;
	}

	server.workspace_commit.notify = handle_workspace_request;
	wl_signal_add(&server.workspace_manager->events.commit, &server.workspace_commit);

	struct wlr_ext_workspace_group_handle_v1 *group =
		wlr_ext_workspace_group_handle_v1_create(server.workspace_manager, 0);
	if (!group) {
		wlr_log(WLR_ERROR, "Failed to create workspace group");
		return;
	}

	wlr_log(WLR_INFO, "Workspace manager initialized");
}

void workspace_fini(void) {
	ONCE();
	if (!server.workspace_manager)
		return;

	struct wlr_ext_workspace_handle_v1 *workspace, *tmp;
	wl_list_for_each_safe(workspace, tmp, &server.workspace_manager->workspaces, link)
		wlr_ext_workspace_handle_v1_destroy(workspace);

	struct wlr_ext_workspace_group_handle_v1 *group, *tmp_group;
	wl_list_for_each_safe(group, tmp_group, &server.workspace_manager->groups, link)
		wlr_ext_workspace_group_handle_v1_destroy(group);

	wl_list_remove(&server.workspace_commit.link);
	server.workspace_manager = NULL;
}

desktop_t *find_desktop_by_name_in_monitor(output_t *mon, const char *name) {
	desktop_t *d;
	wl_list_for_each(d, &mon->desk_list, link) {
		if (streq(d->name, name))
			return d;
	}
	return NULL;
}

bool desktop_special_name(const char *name, char *out, const size_t size) {
	if (out == NULL || size == 0)
		return false;

	out[0] = '\0';
	if (name == NULL || name[0] == '\0')
		return false;

	if (streq(name, "special"))
		snprintf(out, size, "special:special");
	else if (strncmp(name, "special:", 8) == 0)
		snprintf(out, size, "%s", name);
	else
		snprintf(out, size, "special:%s", name);

	return true;
}

static desktop_t *desktop_first_normal(output_t *m) {
	if (m == NULL)
		return NULL;

	desktop_t *d;
	wl_list_for_each(d, &m->desk_list, link)
		if (!d->special)
			return d;

	return NULL;
}

desktop_t *desktop_next_normal(desktop_t *d, const bool forward) {
	if (d == NULL || d->output == NULL)
		return NULL;

	struct wl_list *stop = &d->output->desk_list;
	for (struct wl_list *l = forward ? d->link.next : d->link.prev; l != stop; l = forward ? l->next :
			l->prev) {
		desktop_t *cand = wl_container_of(l, cand, link);
		if (!cand->special)
			return cand;
	}

	return NULL;
}

desktop_t *desktop_special_get(output_t *m, const char *name) {
	char full[SMALEN];
	if (m == NULL || !desktop_special_name(name, full, sizeof(full)))
		return NULL;

	desktop_t *d = find_desktop_by_name_in_monitor(m, full);
	if (d != NULL)
		return d;

	d = calloc(1, sizeof(*d));
	if (d == NULL) {
		wlr_log(WLR_ERROR, "Allocation failed for special desktop %s", full);
		return NULL;
	}

	desktop_init(d, m, full);
	d->special = true;
	layout_set(d, LAYOUT_FLOATING);
	desktop_rule_apply(d, false);
	workspace_create_desktop(d->name);

	wlr_log(WLR_INFO, "Created special desktop %s on %s", d->name, m->name);
	return d;
}

void desktop_special_close_if_empty(desktop_t *d) {
	if (d == NULL || !d->special || desktop_has_toplevels(d))
		return;

	if (!wl_list_empty(&d->minimized))
		return;

	output_t *m = d->output;
	if (m == NULL)
		return;

	if (m->desk == d) {
		desktop_t *back = m->desk_under != NULL ? m->desk_under : desktop_first_normal(m);
		if (back == NULL || back == d)
			return;

		m->desk_under = NULL;
		m->desk = back;
		m->last_desk = NULL;
		workspace_update_visibility(m, back);

		if (back->focus == NULL)
			back->focus = desktop_fallback_focus(back, NULL);
		if (back->focus != NULL)
			focus_node(m, back, back->focus);

		struct wlr_ext_workspace_handle_v1 *back_ws = find_workspace_by_name(back->name);
		if (back_ws != NULL) {
			wlr_ext_workspace_handle_v1_set_active(back_ws, true);
			wlr_ext_workspace_handle_v1_set_hidden(back_ws, false);
		}
	}

	if (m->desk_under == d)
		m->desk_under = NULL;
	if (m->last_desk == d)
		m->last_desk = NULL;

	wl_list_remove(&d->link);
	workspace_handle_destroy(d);
	desktop_minimized_clear(d);
	layout_states_clear(d);
	desktop_scene_fini(d);
	wlr_log(WLR_INFO, "Removed empty special desktop %s", d->name);
	free(d);
}

bool desktop_special_toggle(output_t *m, const char *name) {
	if (m == NULL)
		return false;

	desktop_t *sp = desktop_special_get(m, name);
	if (sp == NULL)
		return false;

	if (m->desk == sp) {
		desktop_t *back = m->desk_under != NULL ? m->desk_under : desktop_first_normal(m);
		if (back == NULL || back == sp)
			return false;
		m->desk_under = NULL;
		workspace_switch_to_desktop(back->name);
		return true;
	}

	if (m->desk != NULL && !m->desk->special)
		m->desk_under = m->desk;
	else if (m->desk_under == NULL)
		m->desk_under = desktop_first_normal(m);

	workspace_switch_to_desktop(sp->name);
	return true;
}

bool desktop_move_to_output(desktop_t *desk, output_t *target) {
	if (desk == NULL || target == NULL || desk->output == target)
		return false;

	output_t *src = desk->output;
	if (src == NULL)
		return false;

	// do not leave an output without a normal desktop
	if (!desk->special) {
		int normal = 0;
		desktop_t *d;
		wl_list_for_each(d, &src->desk_list, link)
			if (!d->special)
				normal++;
		if (normal <= 1)
			return false;
	}

	wl_list_remove(&desk->link);
	wl_list_insert(target->desk_list.prev, &desk->link);
	desk->output = target;
	desktop_clear_output(desk, target);

	if (target->desk == NULL)
		target->desk = desk;

	if (src->desk == desk) {
		desktop_t *repl = NULL;
		desktop_t *d;
		wl_list_for_each(d, &src->desk_list, link) {
			if (!d->special) {
				repl = d;
				break;
			}
			if (repl == NULL)
				repl = d;
		}
		src->desk = repl;
		if (repl != NULL) {
			workspace_update_visibility(src, repl);
			arrange(src, repl, true);
			node_t *focus = node_focusable(repl->focus) ? repl->focus : desktop_fallback_focus(repl, NULL);
			if (focus != NULL) {
				repl->focus = focus;
				focus_node(src, repl, focus);
			}
		}
	}

	if (src->last_desk == desk)
		src->last_desk = src->desk;
	if (src->desk_under == desk)
		src->desk_under = NULL;

	if (target->desk == desk && target->enabled && server.focused_output == target) {
		workspace_update_visibility(target, desk);
		arrange(target, desk, true);
	}

	return true;
}
