#include "client.h"
#include "ipc/ipc.h"
#include "layout/layout.h"
#include "macros.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "scratchpad.h"
#include "server.h"
#include "str.h"
#include "swallow.h"
#include "transaction.h"
#include "tree.h"
#include "tree_focus.h"
#include "types.h"
#include "view.h"
#include <stdio.h>
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

typedef struct scratchpad_entry_t {
	struct wl_list link;
	node_t *node;
	client_state_t saved_state;
	bool saved_maximized;
	struct wlr_box saved_floating_rect;
	char saved_output_name[SMALEN];
	char saved_desktop_name[SMALEN];
	node_t *saved_anchor;
	bool saved_first_child;
	split_type_t saved_split_type;
	bool saved, parked;
} scratchpad_entry_t;

static struct wl_list scratchpad_list;

static scratchpad_entry_t *scratchpad_find_entry(node_t *n) {
	if (!n)
		return NULL;

	scratchpad_entry_t *entry;
	wl_list_for_each(entry, &scratchpad_list, link)
		if (entry->node == n)
			return entry;

	return NULL;
}

bool scratchpad_has(const node_t *n) {
	return n != NULL && n->scratchpad;
}

// remembers the slot the node currently occupies so it can be restored to it
static void save_tree_position(scratchpad_entry_t *entry, node_t *n) {
	entry->saved_anchor = NULL;
	entry->saved_first_child = false;
	entry->saved_split_type = TYPE_VERTICAL;

	if (n->parent == NULL)
		return;

	entry->saved_anchor = is_first_child(n) ? n->parent->second_child : n->parent->first_child;
	entry->saved_first_child = is_first_child(n);
	entry->saved_split_type = n->parent->split_type;
}

static void restore_tree_position(const bool was_first_child, const split_type_t split_type,
		node_t *n) {
	node_t *p = n->parent;
	if (p == NULL)
		return;

	if (is_first_child(n) != was_first_child) {
		node_t *tmp = p->first_child;
		p->first_child = p->second_child;
		p->second_child = tmp;
		p->split_ratio = 1.0 - p->split_ratio;
	}

	p->split_type = split_type;
	p->pending.split_type = p->split_type;
	p->current.split_type = p->split_type;
	p->pending.split_ratio = p->split_ratio;
	p->current.split_ratio = p->split_ratio;
}

static output_t *scratchpad_output_by_name(const char *name) {
	if (name == NULL || name[0] == '\0')
		return NULL;

	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		if (m->enabled && streq(m->name, name))
			return m;
	}

	return NULL;
}

static desktop_t *scratchpad_origin_desktop(const scratchpad_entry_t *entry) {
	if (entry == NULL || entry->saved_desktop_name[0] == '\0')
		return NULL;

	output_t *m = scratchpad_output_by_name(entry->saved_output_name);
	if (m == NULL)
		return NULL;

	return find_desktop_by_name_in_monitor(m, entry->saved_desktop_name);
}

static desktop_t *scratchpad_first_normal(output_t *m) {
	if (m == NULL)
		return NULL;

	desktop_t *d;
	wl_list_for_each(d, &m->desk_list, link) {
		if (!d->special)
			return d;
	}

	return NULL;
}

// pick the desktop a parked window should be restored onto
static void scratchpad_target(desktop_t **out_d, output_t **out_m,
		const scratchpad_entry_t *entry) {
	desktop_t *d = NULL;
	output_t *m = NULL;

	if (entry != NULL && settings.scratchpad_restore_to_origin) {
		d = scratchpad_origin_desktop(entry);
		if (d != NULL)
			m = d->output;
	}

	if (d == NULL) {
		m = server.focused_output;
		d = m != NULL ? m->desk : NULL;
	}

	if (d == NULL && entry != NULL) {
		m = scratchpad_output_by_name(entry->saved_output_name);
		d = scratchpad_first_normal(m);
	}

	// a scratchpad window never goes back onto the scratch overlay
	if (d != NULL && d->special) {
		desktop_t *under = m != NULL ? m->desk_under : NULL;
		d = under != NULL ? under : scratchpad_first_normal(m);
	}

	if (m == NULL && d != NULL)
		m = d->output;

	*out_d = d;
	*out_m = m;
}

static void focus_after_removal(output_t *m, desktop_t *d) {
	if (d == NULL)
		return;

	node_t *next = desktop_fallback_focus(d, NULL);
	d->focus = next;
	if (next != NULL && m != NULL)
		focus_node(m, d, next);
}

static void scratchpad_park(node_t *n, scratchpad_entry_t *entry) {
	desktop_t *d = n->desktop;
	output_t *out = n->output;

	// keep the data of the first park, so a parked window keeps its origin
	if (!entry->saved) {
		entry->saved_state = n->client->state;
		entry->saved_maximized = n->client->flags.maximized;
		entry->saved_floating_rect = n->client->floating_rectangle;
		snprintf(entry->saved_output_name, sizeof(entry->saved_output_name), "%s",
			out != NULL ? out->name : "");
		snprintf(entry->saved_desktop_name, sizeof(entry->saved_desktop_name), "%s",
			d != NULL ? d->name : "");
		save_tree_position(entry, n);
		entry->saved = true;
	}

	if (d != NULL)
		swallow_release(d, n);

	// detach from the split tree
	if (d != NULL && (n->parent != NULL || d->root == n)) {
		remove_node(d, n);
		n->parent = NULL;
		n->first_child = NULL;
		n->second_child = NULL;

		if (d->focus == n || d->focus == NULL)
			focus_after_removal(out, d);

		if (out != NULL && d->root != NULL)
			arrange(out, d, true);
	}

	desktop_t *scratch = out != NULL ? desktop_special_get(out, "scratch") : NULL;
	if (scratch == NULL) {
		wlr_log(WLR_ERROR, "Node %u has no output to park on", n->id);
		return;
	}

	n->client->flags.maximized = false;
	n->client->flags.minimized = false;
	n->client->last_state = entry->saved_state;
	n->client->state = STATE_FLOATING;
	n->client->floating_rectangle = entry->saved_floating_rect;
	n->output = out;
	n->desktop = scratch;
	n->scratchpad = true;
	view_sync_tiled_state(n->client->view);

	struct wlr_scene_tree *st = client_get_scene_tree(n->client);
	if (st != NULL) {
		client_apply_layer(n->client);
		wlr_scene_node_set_position(&st->node, n->client->floating_rectangle.x,
			n->client->floating_rectangle.y);
	}

	if (scratch->focus == NULL)
		scratch->focus = n;

	workspace_update_visibility(out, out->desk);
}

void scratchpad_add(node_t *n) {
	if (n == NULL || n->client == NULL || n->scratchpad)
		return;

	wlr_log(WLR_INFO, "Node=%u app_id=%s state=%d", n->id,
		n->client->app_id[0] ? n->client->app_id : "(none)", n->client->state);

	scratchpad_entry_t *entry = scratchpad_find_entry(n);
	if (entry == NULL) {
		entry = calloc(1, sizeof(*entry));
		if (entry == NULL) {
			wlr_log(WLR_ERROR, "Allocation failed");
			return;
		}
		entry->node = n;
		wl_list_insert(scratchpad_list.prev, &entry->link);
	}

	scratchpad_park(n, entry);
	entry->parked = true;

	transaction_commit_dirty();
	wlr_log(WLR_INFO, "Done, node=%u saved_state=%d", n->id, entry->saved_state);
}

void scratchpad_remove(node_t *n) {
	if (n == NULL || !n->scratchpad)
		return;

	scratchpad_entry_t *entry = scratchpad_find_entry(n);
	if (entry != NULL) {
		wl_list_remove(&entry->link);
		free(entry);
	}

	n->scratchpad = false;
	wlr_log(WLR_INFO, "Node=%u removed from scratchpad", n->id);
}

void scratchpad_show(node_t *n) {
	if (n == NULL || n->client == NULL || !n->scratchpad)
		return;

	scratchpad_entry_t *entry = scratchpad_find_entry(n);
	if (entry == NULL)
		return;

	desktop_t *d = NULL;
	output_t *m = NULL;
	scratchpad_target(&d, &m, entry);
	if (d == NULL) {
		wlr_log(WLR_ERROR, "No desktop to show on");
		return;
	}
	if (d->output != NULL)
		m = d->output;

	wlr_log(WLR_INFO, "Node=%u output=%s desktop=%s restoring state=%d", n->id, m ? m->name : "(none)",
		d->name, entry->saved_state);

	client_state_t saved_state = entry->saved_state;
	bool saved_maximized = entry->saved_maximized;
	struct wlr_box saved_floating = entry->saved_floating_rect;
	node_t *saved_anchor = entry->saved_anchor;
	bool saved_first_child = entry->saved_first_child;
	split_type_t saved_split_type = entry->saved_split_type;
	struct wlr_scene_tree *st = client_get_scene_tree(n->client);
	desktop_t *src = n->desktop;
	output_t *src_out = n->output;

	n->desktop = d;
	n->output = m;
	n->client->flags.minimized = false;
	n->scratchpad = false;
	node_set_hidden(n, false);
	desktop_minimized_forget(n);

	// move scene tree off scratch desktop before closing
	if (st != NULL)
		client_apply_layer(n->client);

	// drop window from scratch desktop it was parked on
	if (src != NULL && src->focus == n) {
		src->focus = NULL;
		if (src_out != NULL && src_out->desk == src)
			focus_after_removal(src_out, src);
	}

	// the window stays a scratchpad window, so a desktop change can park it again
	entry->parked = false;

	// the scratch desktop has no reason to stay without its window
	desktop_special_close_if_empty(src);

	if (saved_state == STATE_FLOATING) {
		// restore as floating
		n->client->state = STATE_FLOATING;
		n->client->last_state = STATE_FLOATING;
		n->client->flags.maximized = false;
		n->client->floating_rectangle = saved_floating;
		view_sync_tiled_state(n->client->view);

		if (st) {
			client_apply_layer(n->client);
			wlr_scene_node_set_position(&st->node, n->client->floating_rectangle.x,
				n->client->floating_rectangle.y);
		}

		client_set_visible(n->client, true);
		d->focus = n;
		focus_node(m, d, n);

		ipc_put_status(SUB_MASK_NODE_ADD, "node_add[%s,%s,%u]\n",
			n->client->app_id[0] ? n->client->app_id : "?", n->client->title[0] ? n->client->title : "?",
			n->id);
	} else {
		// back into the split tree, in the slot it came from
		n->client->state = saved_state == STATE_FULLSCREEN ? STATE_TILED : saved_state;
		n->client->last_state = n->client->state;
		n->client->flags.maximized = saved_maximized;
		view_sync_tiled_state(n->client->view);

		if (st != NULL)
			client_apply_layer(n->client);
		client_set_visible(n->client, true);

		node_t *ref = saved_anchor;
		if (ref == NULL || ref->client == NULL || node_is_minimized(ref))
			ref = find_public(d);
		insert_node(d, n, ref);
		restore_tree_position(saved_first_child, saved_split_type, n);

		d->focus = n;
		focus_node(m, d, n);
		arrange(m, d, true);

		if (saved_state == STATE_FULLSCREEN)
			client_set_fullscreen(m, d, n, true);

		ipc_put_status(SUB_MASK_NODE_ADD, "node_add[%s,%s,%u]\n",
			n->client->app_id[0] ? n->client->app_id : "?", n->client->title[0] ? n->client->title : "?",
			n->id);
	}

	// the scratch desktop below the window may still be visible
	workspace_update_visibility(m, m != NULL ? m->desk : NULL);

	transaction_commit_dirty();
	wlr_log(WLR_INFO, "Done, node=%u shown on %s", n->id, d->name);
}

void scratchpad_hide_on_desktop_change(output_t *m) {
	if (!settings.hide_scratchpad_on_desktop_change || m == NULL || m->desk == NULL)
		return;

	bool parked = false;
	scratchpad_entry_t *entry;
	wl_list_for_each(entry, &scratchpad_list, link) {
		node_t *n = entry->node;
		if (entry->parked || n == NULL || n->client == NULL)
			continue;
		if (n->desktop != m->desk)
			continue;

		scratchpad_park(n, entry);
		entry->parked = true;
		parked = true;
	}

	if (parked)
		transaction_commit_dirty();
}

void scratchpad_hide(node_t *n) {
	if (n == NULL || n->client == NULL || n->scratchpad)
		return;

	wlr_log(WLR_INFO, "Node=%u scratchpad=%d", n->id, n->scratchpad);

	scratchpad_add(n);
	transaction_commit_dirty();
	wlr_log(WLR_INFO, "Done, node=%u hidden", n->id);
}

void scratchpad_toggle(node_t *n) {
	if (n == NULL || n->client == NULL)
		return;

	wlr_log(WLR_INFO, "Node=%u scratchpad=%d", n->id, n->scratchpad);

	if (n->scratchpad) {
		scratchpad_show(n);
		return;
	}

	output_t *focused = server.focused_output;
	if (focused == NULL || focused->desk == NULL) {
		wlr_log(WLR_ERROR, "No focused output");
		return;
	}

	if (n->desktop == focused->desk)
		scratchpad_hide(n);
	else
		scratchpad_hide(n), scratchpad_show(n);
}

void scratchpad_toggle_auto(void) {
	output_t *out = server.focused_output;
	if (out == NULL || out->desk == NULL)
		return;

	if (out->desk->special && streq(out->desk->name, "special:scratch")) {
		desktop_special_toggle(out, "scratch");
		transaction_commit_dirty();
		return;
	}

	scratchpad_entry_t *entry;
	wl_list_for_each(entry, &scratchpad_list, link) {
		if (entry->parked && entry->node != NULL && entry->node->client != NULL &&
				entry->node->output == out) {
			scratchpad_show(entry->node);
			transaction_commit_dirty();
			return;
		}
	}

	node_t *focused = out->desk->focus;
	if (focused != NULL && focused->client != NULL && !focused->scratchpad) {
		scratchpad_add(focused);
		transaction_commit_dirty();
		return;
	}

	wlr_log(WLR_DEBUG, "No scratchpad entries to show");
}

const char *scratchpad_origin_name(const node_t *n) {
	const scratchpad_entry_t *entry = scratchpad_find_entry((node_t *)n);
	if (entry == NULL || entry->saved_desktop_name[0] == '\0')
		return NULL;

	return entry->saved_desktop_name;
}

node_t *scratchpad_find_by_app_id(const char *app_id) {
	if (app_id == NULL)
		return NULL;

	scratchpad_entry_t *entry;
	wl_list_for_each(entry, &scratchpad_list, link) {
		if (!entry->parked)
			continue;
		if (entry->node != NULL && entry->node->client != NULL && streq(entry->node->client->app_id,
			app_id))
			return entry->node;
	}
	return NULL;
}

node_t *scratchpad_find_by_title(const char *title) {
	if (title == NULL)
		return NULL;

	scratchpad_entry_t *entry;
	wl_list_for_each(entry, &scratchpad_list, link) {
		if (!entry->parked)
			continue;
		if (entry->node != NULL && entry->node->client != NULL && streq(entry->node->client->title,
			title))
			return entry->node;
	}
	return NULL;
}

node_t *scratchpad_find(const char *app_id, const char *title) {
	node_t *n = NULL;
	if (app_id != NULL)
		n = scratchpad_find_by_app_id(app_id);
	if (n == NULL && title != NULL)
		n = scratchpad_find_by_title(title);
	return n;
}

int scratchpad_count(void) {
	int count = 0;
	scratchpad_entry_t *entry;
	wl_list_for_each(entry, &scratchpad_list, link)
		if (entry->parked)
			count++;
	return count;
}

node_t *scratchpad_nth(const int index) {
	if (index < 0)
		return NULL;

	int i = 0;
	scratchpad_entry_t *entry;
	wl_list_for_each(entry, &scratchpad_list, link) {
		if (!entry->parked)
			continue;
		if (i == index)
			return entry->node;
		i++;
	}
	return NULL;
}

void scratchpad_init(void) {
	ONCE();
	wl_list_init(&scratchpad_list);
	wlr_log(WLR_INFO, "Scratchpad initialized");
}

void scratchpad_fini(void) {
	ONCE();
	scratchpad_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &scratchpad_list, link) {
		if (entry->node != NULL)
			entry->node->scratchpad = false;
		wl_list_remove(&entry->link);
		free(entry);
	}
	wlr_log(WLR_INFO, "Scratchpad finalized");
}
