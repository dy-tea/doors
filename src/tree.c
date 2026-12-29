#include "animation.h"
#include "client.h"
#include "ipc/ipc.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "protocol/xdg_toplevel.h"
#include "protocol/xwayland.h"
#include "render_unfocused.h"
#include "scratchpad.h"
#include "server.h"
#include "swallow.h"
#include "tabs.h"
#include "transaction.h"
#include "tree.h"
#include "tree_focus.h"
#include "types.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

node_t *make_node(uint32_t id) {
	node_t *n = (node_t *)calloc(1, sizeof(node_t));
	if (n == NULL)
		return NULL;

	n->id = id != 0 ? id : next_node_id++;
	n->split_type = TYPE_VERTICAL;
	n->split_ratio = settings.split_ratio;
	n->vacant = false;
	n->hidden = false;
	n->sticky = false;
	n->private_node = false;
	n->locked = false;
	n->marked = false;
	n->group_locked = false;
	n->presel = NULL;
	n->first_child = NULL;
	n->second_child = NULL;
	n->parent = NULL;
	n->client = NULL;
	n->constraints.min_width = 0;
	n->constraints.min_height = 0;
	wl_list_init(&n->minimize_link);

	// init transaction
	n->instruction = NULL;
	n->ntxnrefs = 0;
	n->dirty = false;
	n->destroying = false;

	// init current state
	n->current.rectangle = (struct wlr_box){0};
	n->current.split_ratio = settings.split_ratio;
	n->current.split_type = TYPE_VERTICAL;
	n->current.hidden = false;

	// init pending state
	n->pending.rectangle = (struct wlr_box){0};
	n->pending.split_ratio = settings.split_ratio;
	n->pending.split_type = TYPE_VERTICAL;
	n->pending.hidden = false;

	return n;
}

client_t *make_client(void) {
	client_t *c = (client_t *)calloc(1, sizeof(client_t));
	if (c == NULL)
		return NULL;

	c->state = STATE_TILED;
	c->last_state = STATE_TILED;
	c->flags.urgent = false;
	c->flags.shown = false;
	c->opacity = 1.0f;
	c->border_radius = settings.border_radius;
	wl_list_init(&c->layout_states);

	// initialize shadow defaults
	c->flags.shadow = false;
	c->shadow_size = settings.shadow_size;
	c->shadow_offset_x = settings.shadow_offset_x;
	c->shadow_offset_y = settings.shadow_offset_y;
	memcpy(c->shadow_color, settings.shadow_color, sizeof(settings.shadow_color));

	c->flags.glow = true;
	layout_client_created(c);
	return c;
}

void free_node(node_t *n) {
	if (n == NULL)
		return;

	// clear any desktop focus pointer that still points to this node
	output_t *o;
	wl_list_for_each(o, &mon_list, link) {
		desktop_t *d;
		wl_list_for_each(d, &o->desk_list, link) {
			if (d->focus == n)
				d->focus = NULL;
		}
	}

	desktop_minimized_forget(n);

	animation_cancel_node(n);

	if (n->scratchpad)
		scratchpad_remove(n);

	swallow_forget(n);

	if (n->freed) {
		wlr_log(WLR_ERROR, "Double-free detected on node %u!", n->id);
		return;
	}

	if (n->tab_bar != NULL)
		tabs_destroy(n);

	if (n->client != NULL) {
		render_unfocused_client_remove(n->client);
		n->client->flags.freed = true;
		client_layout_states_clear(n->client);
		free(n->client);
	}

	if (n->presel != NULL) {
		n->presel->freed = true;
		free(n->presel);
	}

	n->freed = true;

	free(n);
}

bool is_leaf(node_t *n) {
	return (n != NULL && n->first_child == NULL && n->second_child == NULL);
}

bool is_tiled(const client_t *c) {
	return c != NULL && (c->state == STATE_TILED || c->state == STATE_PSEUDO_TILED);
}

bool is_floating(const client_t *c) {
	return c != NULL && c->state == STATE_FLOATING;
}

bool client_is_maximized(const client_t *c) {
	return c != NULL && c->flags.maximized;
}

bool client_reports_maximized(const client_t *c, desktop_t *d) {
	if (c == NULL)
		return false;
	if (c->flags.maximized)
		return true;

	return layout_reports_maximized(d, c);
}

bool node_is_minimized(const node_t *n) {
	return n != NULL && n->client != NULL && n->client->flags.minimized;
}

bool node_is_invisible(const node_t *n) {
	return n == NULL || n->client == NULL || n->hidden || node_is_minimized(n);
}

bool is_first_child(node_t *n) {
	return n != NULL && n->parent != NULL && n->parent->first_child == n;
}

static bool is_second_child(node_t *n) {
	return n != NULL && n->parent != NULL && n->parent->second_child == n;
}

void node_replace_child(desktop_t *d, node_t *old, node_t *new, node_t *parent) {
	if (parent != NULL) {
		if (is_first_child(old))
			parent->first_child = new;
		else
			parent->second_child = new;
	} else {
		d->root = new;
	}
	new->parent = parent;
}

void node_sync_split(node_t *n) {
	n->pending.split_type = n->split_type;
	n->pending.split_ratio = n->split_ratio;
	n->current.split_type = n->split_type;
	n->current.split_ratio = n->split_ratio;
}

void restore_tree_position(const bool was_first_child, const split_type_t split_type, node_t *n) {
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

void node_set_split_type(node_t *n, split_type_t type) {
	n->split_type = type;
	n->pending.split_type = type;
	n->current.split_type = type;
}

void node_set_split_ratio(node_t *n, double ratio) {
	n->split_ratio = ratio;
	n->pending.split_ratio = ratio;
	n->current.split_ratio = ratio;
}

static unsigned int clients_count_in(node_t *n) {
	if (n == NULL)
		return 0;

	if (is_leaf(n))
		return n->client != NULL ? 1 : 0;

	return clients_count_in(n->first_child) + clients_count_in(n->second_child);
}

static node_t *brother_tree(node_t *n) {
	if (n == NULL || n->parent == NULL)
		return NULL;

	return is_first_child(n) ? n->parent->second_child : n->parent->first_child;
}

node_t *first_extrema(node_t *n) {
	if (n == NULL)
		return NULL;

	for (; !is_leaf(n); n = n->first_child)
		;

	return n;
}

node_t *second_extrema(node_t *n) {
	if (n == NULL)
		return NULL;

	for (; !is_leaf(n); n = n->second_child)
		;

	return n;
}

node_t *next_leaf(node_t *n, node_t *r) {
	if (n == NULL || n == r)
		return NULL;

	node_t *p = n;
	for (; is_second_child(p) && p != r; p = p->parent)
		;

	if (p == r || p->parent == NULL)
		return NULL;

	return first_extrema(p->parent->second_child);
}

node_t *prev_leaf(node_t *n, node_t *r) {
	if (n == NULL || n == r)
		return NULL;

	node_t *p = n;
	for (; is_first_child(p) && p != r; p = p->parent)
		;

	if (p == r || p->parent == NULL)
		return NULL;

	return second_extrema(p->parent->first_child);
}

node_t *find_public(desktop_t *d) {
	unsigned int b_area = 0;
	node_t *b = NULL;

	FOR_EACH_LEAF(n, d->root) {
		if (n->vacant)
			continue;

		unsigned int n_area = node_area(n);
		if (n_area > b_area && (n->presel != NULL || !n->private_node)) {
			b = n;
			b_area = n_area;
		}
	}

	return b;
}

static bool node_outside_tree(const node_t *n, const desktop_t *d) {
	for (const node_t *p = n; p != NULL; p = p->parent)
		if (p == d->root)
			return false;
	return true;
}

int desktop_toplevels(const desktop_t *d, node_t ***out_nodes) {
	if (out_nodes != NULL)
		*out_nodes = NULL;
	if (d == NULL || out_nodes == NULL)
		return 0;

	int count = 0;
	if (d->root != NULL)
		FOR_EACH_LEAF(n, d->root)
			if (n->client != NULL)
				count++;

	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (view->mapped && view->node != NULL && view->node->client != NULL && view->node->desktop == d &&
			node_outside_tree(view->node, d))
			count++;
	}

	if (count == 0)
		return 0;

	node_t **nodes = calloc(count, sizeof(*nodes));
	if (nodes == NULL)
		return 0;

	int index = 0;
	if (d->root != NULL) {
		FOR_EACH_LEAF(n, d->root)
			if (n->client != NULL)
				nodes[index++] = n;
	}

	wl_list_for_each(view, &server.views, link) {
		if (view->mapped && view->node != NULL && view->node->client != NULL && view->node->desktop == d &&
			node_outside_tree(view->node, d))
			nodes[index++] = view->node;
	}

	*out_nodes = nodes;
	return count;
}

bool desktop_has_toplevels(const desktop_t *d) {
	if (d == NULL)
		return false;

	if (d->root != NULL) {
		FOR_EACH_LEAF(n, d->root)
			if (n->client != NULL)
				return true;
	}

	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (view->mapped && view->node != NULL && view->node->client != NULL && view->node->desktop == d)
			return true;
	}

	return false;
}

int collect_tiled_leaves(desktop_t *d, node_t ***out_nodes) {
	if (out_nodes)
		*out_nodes = NULL;
	if (!d || !d->root || !out_nodes)
		return 0;

	int count = 0;
	FOR_EACH_LEAF(n, d->root)
		if (node_is_visible_tiled(n))
			count++;

	if (count == 0)
		return 0;

	node_t **nodes = calloc((size_t)count, sizeof(*nodes));
	if (!nodes)
		return 0;

	int index = 0;
	FOR_EACH_LEAF(n, d->root)
		if (node_is_visible_tiled(n))
			nodes[index++] = n;

	*out_nodes = nodes;
	return count;
}

node_t *insert_node(desktop_t *d, node_t *n, node_t *f) {
	if (d == NULL || n == NULL)
		return NULL;

	n->desktop = d;
	if (n->client != NULL)
		client_apply_layer(n->client);

	if (n->parent != NULL) {
		wlr_log(WLR_ERROR, "Node %u already has parent %u, inserting while still in tree", n->id,
			n->parent->id);
	}

	if (n->client && IS_FLOATING(n->client)) {
		wlr_log(WLR_ERROR, "Node %u is floating (state=%d), should have been set "
			"to tiled first", n->id, n->client->state);
		n->parent = NULL;
		return NULL;
	}

	if (f == NULL)
		f = d->root;

	// fall back to the tree root to avoid corrupting the tree structure
	if (f != NULL && f != d->root && f->parent == NULL) {
		wlr_log(WLR_DEBUG, "Focus node %u is not in BSP tree "
			"(floating/orphaned), falling back to root", f->id);
		f = d->root;
	}

	if (f == NULL) {
		wlr_log(WLR_DEBUG, "Empty tree, node %u becomes root", n->id);
		d->root = n;
		n->parent = NULL;
		return f;
	}

	// if f is a receptacle (leaf with no client) with no preselection, replace it
	if (IS_RECEPTACLE(f) && f->presel == NULL) {
		wlr_log(WLR_DEBUG, "Replacing receptacle %u with node %u", f->id, n->id);
		node_t *p = f->parent;
		node_replace_child(d, f, n, p);
		free_node(f);
		return NULL;
	}

	node_t *c = make_node(0);
	node_t *p = f->parent;

	if (f->presel == NULL && f->private_node) {
		node_t *k = find_public(d);
		if (k != NULL) {
			f = k;
			p = f->parent;
		}
	}

	if (n->client != NULL && n->client->flags.deny_group && f->presel == NULL && p != NULL &&
			p->split_type == TYPE_TABBED) {
		f = p;
		p = f->parent;
	}

	n->parent = c;

	if (f->presel == NULL) {
		const bool single_tiled = f->client != NULL && IS_TILED(f->client) && tiled_count(d->root,
			true) == 1;

		if (p == NULL || settings.automatic_scheme != SCHEME_SPIRAL || single_tiled || (p != NULL &&
				p->split_type == TYPE_TABBED)) {
			// normal insertion
			node_replace_child(d, f, c, p);
			f->parent = c;

			if (settings.initial_polarity == FIRST_CHILD) {
				c->first_child = n;
				c->second_child = f;
			} else {
				c->first_child = f;
				c->second_child = n;
			}

			// determine split type
			if (p == NULL || settings.automatic_scheme == SCHEME_LONGEST_SIDE || single_tiled) {
				c->split_type = f->rectangle.width >= f->rectangle.height ? TYPE_VERTICAL : TYPE_HORIZONTAL;
			} else if (settings.automatic_scheme == SCHEME_ALTERNATE) {
				node_t *q = p;
				for (; q != NULL && (q->first_child->vacant || q->second_child->vacant); q = q->parent)
					;

				if (q == NULL)
					q = p;
				if (q != NULL)
					c->split_type = (q->split_type == TYPE_HORIZONTAL) ? TYPE_VERTICAL : TYPE_HORIZONTAL;
				else
					c->split_type = TYPE_VERTICAL;
			} else {
				c->split_type = TYPE_VERTICAL;
			}

			c->split_ratio = settings.split_ratio;

			node_sync_split(c);
		} else {
			// spiral insertion
			node_t *g = p->parent;
			node_replace_child(d, p, c, g);

			c->split_type = p->split_type;
			c->split_ratio = p->split_ratio;

			node_sync_split(c);

			p->parent = c;

			int rot;
			if (is_first_child(f)) {
				c->first_child = n;
				c->second_child = p;
				rot = 90;
			} else {
				c->first_child = p;
				c->second_child = n;
				rot = 270;
			}

			if (!n->vacant)
				rotate_tree(p, rot);
		}
	} else {
		// presel
		if (p != NULL) {
			if (is_first_child(f))
				p->first_child = c;
			else
				p->second_child = c;
		}

		node_set_split_ratio(c, f->presel->split_ratio);
		c->parent = p;
		f->parent = c;

		switch (f->presel->split_dir) {
		case DIR_WEST:
			node_set_split_type(c, TYPE_VERTICAL);
			c->first_child = n;
			c->second_child = f;
			break;
		case DIR_EAST:
			node_set_split_type(c, TYPE_VERTICAL);
			c->first_child = f;
			c->second_child = n;
			break;
		case DIR_NORTH:
			node_set_split_type(c, TYPE_HORIZONTAL);
			c->first_child = n;
			c->second_child = f;
			break;
		case DIR_SOUTH:
			node_set_split_type(c, TYPE_HORIZONTAL);
			c->first_child = f;
			c->second_child = n;
			break;
		}

		if (d->root == f)
			d->root = c;

		presel_cancel(f);
	}

	if (d->root && d->root->parent != NULL)
		wlr_log(WLR_ERROR, "Post-insert root %u has non-NULL parent %u, tree "
			"split detected", d->root->id, d->root->parent->id);

	// if new node landed inside tab group, refresh its tab bar
	node_t *t = tabbed_ancestor(n);
	if (t != NULL)
		tabs_rebuild(t);

	return f;
}

void remove_node(desktop_t *d, node_t *n) {
	if (n == NULL || d == NULL)
		return;

	// rebuild tab bar for each tabbed ancestor
	node_t *tabbed_chain[TREE_MAX_DEPTH];
	int tabbed_chain_count = 0;
	for (node_t *q = n->parent; q != NULL && tabbed_chain_count < TREE_MAX_DEPTH; q = q->parent)
		if (q->split_type == TYPE_TABBED)
			tabbed_chain[tabbed_chain_count++] = q;

	node_t *p = n->parent;
	const bool n_is_first = is_first_child(n);
	node_t *displaced_parent = NULL;

	if (p == NULL) {
		if (d->root != n) {
			if (n->client && IS_TILED(n->client) && !n->hidden)
				wlr_log(WLR_ERROR, "Tiled node %u has no parent and is not root, "
					"tree is corrupt (root=%u)", n->id, d->root ? d->root->id : 0);
			else
				wlr_log(WLR_DEBUG, "Node %u has no parent and is not root, already "
					"detached", n->id);
			if (d->focus == n)
				d->focus = d->root ? first_extrema(d->root) : NULL;
			return;
		}

		wlr_log(WLR_DEBUG, "Node %u is root, clearing desktop %s root", n->id, d->name);
		d->root = NULL;
		d->focus = NULL;
	} else {
		node_t *b = brother_tree(n);
		node_t *g = p->parent;

		if (b == NULL) {
			// remove your existence if you don't have a brother
			wlr_log(WLR_ERROR, "Node %u brother is NULL, clearing desktop %s root "
				"(tree corrupted)", n->id, d->name);
			d->root = NULL;
			d->focus = NULL;
			return;
		}

		displaced_parent = p;
		const split_type_t old_split_type = p->split_type;
		const struct wlr_box old_rect = p->rectangle;

		node_replace_child(d, p, b, g);
		p->first_child = NULL;
		p->second_child = NULL;
		p->parent = NULL;

		// clear detached pointers
		n->parent = NULL;
		n->first_child = NULL;
		n->second_child = NULL;

		// propagate TYPE_TABBED so remaining leaves stay tabbed
		if (old_split_type == TYPE_TABBED && !is_leaf(b)) {
			node_set_split_type(b, TYPE_TABBED);
		}

		// adjust tree structure
		if (!n->vacant && settings.removal_adjustment && (n->client == NULL || IS_TILED(n->client))) {
			if (settings.automatic_scheme == SCHEME_SPIRAL) {
				if (n_is_first)
					rotate_tree(b, 270);
				else
					rotate_tree(b, 90);
			} else if (settings.automatic_scheme == SCHEME_LONGEST_SIDE || g == NULL) {
				if (!is_leaf(b))
					node_set_split_type(b, old_rect.width > old_rect.height ? TYPE_VERTICAL : TYPE_HORIZONTAL);
			} else if (settings.automatic_scheme == SCHEME_ALTERNATE) {
				if (g != NULL && !is_leaf(b))
					node_set_split_type(b, g->split_type == TYPE_HORIZONTAL ? TYPE_VERTICAL : TYPE_HORIZONTAL);
			}
		}

		if (d->focus == n) {
			if (b != NULL && !is_leaf(b))
				d->focus = first_extrema(b);
			else
				d->focus = b;

			// give kb focus to new node
			if (d->focus != NULL && d->focus->client != NULL)
				focus_node(d->output ? d->output : output_focused(), d, d->focus);
		}
	}

	if (d->root && d->root->parent != NULL)
		wlr_log(WLR_ERROR, "Post-remove root %u has non-NULL parent %u, tree "
			"split detected", d->root->id, d->root->parent->id);

	// cleanup tabs
	for (int i = 0; i < tabbed_chain_count; i++) {
		node_t *t = tabbed_chain[i];
		bool still_in_tree = false;
		if (d->root != NULL) {
			for (node_t *q = t; q != NULL; q = q->parent) {
				if (q == d->root) {
					still_in_tree = true;
					break;
				}
			}
		}
		if (!still_in_tree || is_leaf(t))
			tabs_destroy(t);
		else
			tabs_rebuild(t);
	}

	if (displaced_parent != NULL) {
		if (displaced_parent->dirty || displaced_parent->ntxnrefs > 0)
			displaced_parent->destroying = true;
		else
			free_node(displaced_parent);
	}
}

static void close_node(node_t *n) {
	if (n == NULL || n->client == NULL)
		return;

	view_close(n->client->view);
}

void kill_node(desktop_t *d, node_t *n) {
	if (n == NULL)
		return;

	// freeze buffers before closing nodes
	view_freeze_sibling_buffers(d, n);

	close_node(n);
}

void swap_nodes(output_t *m1, desktop_t *d1, node_t *n1, output_t *m2, desktop_t *d2, node_t *n2) {
	if (n1 == NULL || n2 == NULL || n1 == n2)
		return;

	animation_cancel_node(n1);
	animation_cancel_node(n2);

	const bool n1_focused = (d1->focus == n1);
	const bool n2_focused = (d2->focus == n2);

	client_t *c1 = n1->client;
	client_t *c2 = n2->client;

	n1->client = c2;
	n2->client = c1;

	const bool tmp_vacant = n1->vacant;
	const bool tmp_marked = n1->marked;
	const bool tmp_group_locked = n1->group_locked;
	n1->group_locked = n2->group_locked;
	n2->group_locked = tmp_group_locked;

	const bool tmp_locked = n1->locked;
	const bool tmp_sticky = n1->sticky;
	const bool tmp_private = n1->private_node;

	n1->vacant = n2->vacant;
	n1->marked = n2->marked;
	n1->locked = n2->locked;
	n1->sticky = n2->sticky;
	n1->private_node = n2->private_node;

	n2->vacant = tmp_vacant;
	n2->marked = tmp_marked;
	n2->locked = tmp_locked;
	n2->sticky = tmp_sticky;
	n2->private_node = tmp_private;

	if (c1 != NULL && c1->view != NULL) {
		c1->view->node = n2;
		client_apply_layer(c1);
	}

	if (c2 != NULL && c2->view != NULL) {
		c2->view->node = n1;
		client_apply_layer(c2);
	}

	// the tab labels belong to the leaves, so refresh both groups
	node_t *tab1 = tabbed_ancestor(n1);
	node_t *tab2 = tabbed_ancestor(n2);
	if (tab1 != NULL)
		tabs_rebuild(tab1);
	if (tab2 != NULL && tab2 != tab1)
		tabs_rebuild(tab2);

	if (n1_focused)
		focus_node(m2, d2, n2);
	if (n2_focused)
		focus_node(m1, d1, n1);

	arrange(m1, d1, true);
	if (d1 != d2)
		arrange(m2, d2, true);
}

char client_state_to_char(const client_t *c) {
	if (c == NULL)
		return '?';
	if (c->flags.minimized)
		return 'I';
	if (c->state == STATE_FULLSCREEN)
		return 'U';
	if (c->state == STATE_FLOATING)
		return c->flags.maximized ? 'X' : 'F';
	if (c->flags.maximized)
		return 'X';
	if (c->state == STATE_PSEUDO_TILED)
		return 'P';
	if (c->state == STATE_TILED)
		return 'T';
	return '?';
}

static void announce_state(node_t *n) {
	ipc_put_status(SUB_MASK_NODE_STATE, "node_state[%s,%s,%u,%c]\n",
		n->client->app_id[0] ? n->client->app_id : "?", n->client->title[0] ? n->client->title : "?",
		n->id, client_state_to_char(n->client));
}

bool set_state(output_t *m, desktop_t *d, node_t *n, client_state_t s) {
	if (n == NULL || n->client == NULL)
		return false;

	client_state_t old = n->client->state;
	if (old == s)
		return true;

	n->client->last_state = old;
	n->client->state = s;
	if (n->client->view != NULL)
		view_sync_tiled_state(n->client->view);

	// a pin only applies to a floating window
	if (s != STATE_FLOATING)
		n->sticky = false;
	node_set_dirty(n);

	layout_client_state_changed(m, d, n, old);
	arrange(m, d, true);
	announce_state(n);
	return true;
}

static void tell_client_fullscreen(node_t *n, bool value) {
	view_t *view = n->client ? n->client->view : NULL;
	const xdg_toplevel_t *xdg = view_to_xdg(view);
	xwayland_toplevel_t *xwayland = view_to_xwayland(view);
	if (xdg != NULL && xdg->xdg_toplevel != NULL) {
		wlr_xdg_toplevel_set_fullscreen(xdg->xdg_toplevel, value);
		if (value && n->output != NULL) {
			const struct wlr_box r = n->output->rectangle;
			wlr_xdg_toplevel_set_size(xdg->xdg_toplevel, r.width, r.height);
			view->last_requested = r;
		}
	} else if (xwayland != NULL)
		wlr_xwayland_surface_set_fullscreen(xwayland->xwayland_surface, value);
}

static void tell_client_maximized(const node_t *n, const bool value) {
	const xdg_toplevel_t *xdg = view_to_xdg(n->client ? n->client->view : NULL);
	if (xdg != NULL && xdg->xdg_toplevel != NULL)
		wlr_xdg_toplevel_set_maximized(xdg->xdg_toplevel, value);
}

void client_set_fullscreen(output_t *m, desktop_t *d, node_t *n, const bool value) {
	if (n == NULL || n->client == NULL)
		return;

	if (client_get_scene_tree(n->client) == NULL) {
		wlr_log(WLR_ERROR, "Node %u has no scene tree", n->id);
		return;
	}

	if ((n->client->state == STATE_FULLSCREEN) == value)
		return;

	// leaving fullscreen returns the window to whatever it was before
	client_state_t restore = STATE_TILED;
	if (!value) {
		restore = n->client->last_state;
		if (restore == STATE_FULLSCREEN)
			restore = STATE_TILED;
		if (restore == STATE_FLOATING && n->parent != NULL)
			restore = STATE_TILED;
	}

	tell_client_fullscreen(n, value);
	set_state(m, d, n, value ? STATE_FULLSCREEN : restore);
	if (value && n->client->view) {
		surface_rounded_clear_buffers(n->client->view);
		surface_rounded_damage_output(n->client->view);
	}
	client_apply_layer(n->client);

	if (!value)
		node_set_hidden(n, false);

	if (n->client->view != NULL)
		client_update_foreign_toplevel_state(n->client);

	if (d != NULL) {
		node_t **nodes = NULL;
		const int count = desktop_toplevels(d, &nodes);
		for (int i = 0; i < count; i++)
			if (nodes[i]->client != NULL)
				client_update_suspended(nodes[i]->client);
		free(nodes);
	}
}

bool client_set_maximized(output_t *m, desktop_t *d, node_t *n, const bool value) {
	if (n == NULL || n->client == NULL)
		return false;

	client_t *c = n->client;
	if (c->flags.maximized == value)
		return false;

	// when maximize is disabled, restoring still works but nothing may be maximized
	if (value && !settings.enable_maximize)
		return false;

	if (value && c->state == STATE_FULLSCREEN)
		return false;

	const bool layout_owns_floating = d != NULL && layout_places_floating(d->layout, d, c);

	if (value && IS_FLOATING(c) && !layout_owns_floating) {
		if (d == NULL)
			return false;
		focus_node(m, d, n);
		tile_node(m, d, n);
	}

	// remember where the window was, so un-maximizing can put it back
	if (value)
		c->pre_maximize_rectangle = IS_FLOATING(c) ? c->floating_rectangle : c->arranged_rectangle;
	else if (IS_FLOATING(c) && c->pre_maximize_rectangle.width > 0 &&
		c->pre_maximize_rectangle.height > 0)
		c->floating_rectangle = c->pre_maximize_rectangle;

	c->flags.maximized = value;
	node_set_dirty(n);

	tell_client_maximized(n, value);

	layout_client_state_changed(m, d, n, c->state);
	arrange(m, d, true);
	announce_state(n);

	if (c->view != NULL)
		client_update_foreign_toplevel_state(c);

	return true;
}

desktop_t *desktop_for_node(node_t *n) {
	if (n == NULL)
		return NULL;

	const output_t *m = n->output;
	if (m) {
		node_t *root = n;
		while (root->parent != NULL)
			root = root->parent;

		desktop_t *d;
		wl_list_for_each(d, &m->desk_list, link) {
			if (d->root == root) {
				wlr_log(WLR_DEBUG, "Node %u belongs to desktop %s", n->id, d->name);
				return d;
			}
		}
	}

	return n->desktop;
}

// drop a toplevel from whichever minimize history holds it
void desktop_minimized_forget(node_t *n) {
	if (n == NULL || n->minimize_link.prev == NULL)
		return;

	wl_list_remove(&n->minimize_link);
}

// a desktop is going away, its toplevels stay minimized but are no longer tracked
void desktop_minimized_clear(desktop_t *d) {
	if (d == NULL)
		return;

	node_t *n, *tmp;
	wl_list_for_each_safe(n, tmp, &d->minimized, minimize_link)
		wl_list_remove(&n->minimize_link);
}

// remember a toplevel so the restore bind can bring it back later
void desktop_minimized_push(const desktop_t *d, node_t *n) {
	if (d == NULL || n == NULL)
		return;

	desktop_minimized_forget(n);

	wl_list_insert(d->minimized.prev, &n->minimize_link);
}

// brings back the toplevel that was minimized last, so a minimized window never becomes
// unreachable from the keyboard
bool client_restore_last_minimized(output_t *m, desktop_t *d) {
	if (d == NULL)
		return false;

	while (!wl_list_empty(&d->minimized)) {
		node_t *n = NULL;
		n = wl_container_of(d->minimized.prev, n, minimize_link);
		wl_list_remove(&n->minimize_link);

		if (!node_focusable(n) || !n->client->flags.minimized)
			continue;

		if (n->scratchpad) {
			scratchpad_show(n);
			return true;
		}

		output_t *out = n->output != NULL ? n->output : m;
		desktop_t *target = n->desktop != NULL ? n->desktop : d;
		if (out == NULL)
			return false;

		if (out->desk != target)
			workspace_switch_to_desktop(target->name);

		client_set_minimized(out, target, n, false);

		target->focus = n;
		focus_node(out, target, n);
		return true;
	}

	return false;
}

bool client_set_minimized(output_t *m, desktop_t *d, node_t *n, bool value) {
	if (n == NULL || n->client == NULL)
		return false;

	client_t *c = n->client;
	if (c->flags.minimized == value)
		return false;

	// when minimize is disabled, restoring still works but nothing may be minimized
	if (value && !settings.enable_minimize)
		return false;

	if (value && c->state == STATE_FULLSCREEN)
		client_set_fullscreen(m, d, n, false);

	if (value)
		desktop_minimized_push(d, n);
	else
		desktop_minimized_forget(n);

	if (settings.minimize_to_scratchpad) {
		if (value) {
			scratchpad_add(n);
		} else {
			scratchpad_show(n);
			announce_state(n);
		}
	} else {
		c->flags.minimized = value;
		node_set_hidden(n, value);

		client_set_visible(c, !value);

		if (value && d != NULL && d->focus == n) {
			node_t *next = desktop_fallback_focus(d, n);
			d->focus = next;
			if (next != NULL && m != NULL)
				focus_node(m, d, next);
		}

		arrange(m, d, true);
		announce_state(n);
	}

	if (c->view != NULL)
		client_update_foreign_toplevel_state(c);

	return true;
}

presel_t *make_presel(void) {
	presel_t *p = (presel_t *)calloc(1, sizeof(presel_t));
	if (p == NULL)
		return NULL;

	p->split_ratio = settings.split_ratio;
	p->split_dir = DIR_EAST;

	return p;
}

void presel_dir(node_t *n, const direction_t dir) {
	if (n == NULL || !is_leaf(n))
		return;

	if (n->presel == NULL)
		n->presel = make_presel();

	n->presel->split_dir = dir;

	if (n->client)
		update_border_colors(n->client);
}

void presel_cancel(node_t *n) {
	if (n == NULL || n->presel == NULL)
		return;

	free(n->presel);
	n->presel = NULL;

	if (n->client)
		update_border_colors(n->client);
}

void rotate_tree(node_t *n, const int deg) {
	if (n == NULL || is_leaf(n) || deg == 0)
		return;

	bool rotated = false;

	// swap children
	if ((deg == 90 && n->split_type == TYPE_HORIZONTAL) || (deg == 270 &&
			n->split_type == TYPE_VERTICAL) || (deg == -90 && n->split_type == TYPE_VERTICAL) ||
			(deg == -270 && n->split_type == TYPE_HORIZONTAL) || deg == 180 || deg == -180) {
		node_t *tmp = n->first_child;
		n->first_child = n->second_child;
		n->second_child = tmp;
		n->split_ratio = 1.0 - n->split_ratio;
		rotated = true;
	}

	// flip split type for quarter rotations
	if (deg != 180 && deg != -180) {
		if (n->split_type == TYPE_HORIZONTAL)
			n->split_type = TYPE_VERTICAL;
		else if (n->split_type == TYPE_VERTICAL)
			n->split_type = TYPE_HORIZONTAL;
		rotated = true;
	}

	if (rotated)
		node_sync_split(n);

	rotate_tree(n->first_child, deg);
	rotate_tree(n->second_child, deg);
}

void flip_tree(node_t *n, const flip_t flp) {
	if (n == NULL || is_leaf(n))
		return;

	// flip if split direction matched flip type
	if ((flp == FLIP_HORIZONTAL && n->split_type == TYPE_HORIZONTAL) || (flp == FLIP_VERTICAL &&
			n->split_type == TYPE_VERTICAL)) {
		node_t *tmp = n->first_child;
		n->first_child = n->second_child;
		n->second_child = tmp;
	}

	flip_tree(n->first_child, flp);
	flip_tree(n->second_child, flp);
}

static void equalize_rec(node_t *n) {
	if (n == NULL)
		return;
	if (is_leaf(n))
		return;

	node_set_split_ratio(n, 0.5);

	equalize_rec(n->first_child);
	equalize_rec(n->second_child);
}

void equalize_tree(node_t *n) {
	if (n == NULL)
		return;

	equalize_rec(n);
}

static void balance_rec(node_t *n) {
	if (n == NULL)
		return;
	if (is_leaf(n))
		return;

	unsigned int c1 = clients_count_in(n->first_child);
	unsigned int total = c1 + clients_count_in(n->second_child);
	if (total > 0)
		node_set_split_ratio(n, (double)c1 / (double)total);

	balance_rec(n->first_child);
	balance_rec(n->second_child);
}

void balance_tree(node_t *n) {
	if (n == NULL)
		return;

	balance_rec(n);
}

// Transaction helper functions

void node_set_dirty(node_t *n) {
	if (!n)
		return;

	transaction_add_dirty_node(n);
}

void node_set_pending_rectangle(node_t *n, struct wlr_box rect) {
	if (!n)
		return;

	n->pending.rectangle = rect;
	node_set_dirty(n);
}

void node_set_hidden(node_t *n, const bool hidden) {
	if (!n || n->hidden == hidden)
		return;

	n->hidden = hidden;
	n->pending.hidden = hidden;
	node_set_dirty(n);

	if (n->client != NULL)
		client_update_suspended(n->client);
}

static bool validate_subtree(node_t *n, const node_t *expected_parent, const int depth) {
	if (n == NULL)
		return true;

	if (depth > TREE_MAX_DEPTH) {
		wlr_log(WLR_ERROR, "Depth limit reached at node %u, possible cycle", n->id);
		return false;
	}

	if (n->parent != expected_parent) {
		wlr_log(WLR_ERROR, "Node %u has wrong parent: expected %u, got %u", n->id,
			expected_parent ? expected_parent->id : 0, n->parent ? n->parent->id : 0);
		return false;
	}

	if (is_leaf(n))
		return true;

	bool ok = true;
	if (n->first_child == NULL) {
		wlr_log(WLR_ERROR, "Internal node %u has NULL first_child", n->id);
		ok = false;
	}
	if (n->second_child == NULL) {
		wlr_log(WLR_ERROR, "Internal node %u has NULL second_child", n->id);
		ok = false;
	}
	if (!ok)
		return false;

	ok &= validate_subtree(n->first_child, n, depth + 1);
	ok &= validate_subtree(n->second_child, n, depth + 1);
	return ok;
}

void validate_tree(const char *context, desktop_t *d) {
	if (d == NULL)
		return;

	if (d->root == NULL) {
		wlr_log(WLR_DEBUG, "Tree %s validation: root is NULL", context);
		return;
	}

	if (d->root->parent != NULL) {
		wlr_log(WLR_ERROR, "Tree %s validation: d->root (node %u) has non-NULL "
			"parent (node %u), second tree detected", context, d->root->id, d->root->parent->id);
		return;
	}

	if (!validate_subtree(d->root, NULL, 0)) {
		wlr_log(WLR_ERROR, "Tree %s validation: tree is CORRUPT, my life is OVER "
			":deadge: (root=%u)", context, d->root->id);
		return;
	}

	// verify d->focus is either in the tree or explicitly floating/NULL
	if (d->focus != NULL && d->focus->client != NULL && IS_TILED(d->focus->client)) {
		bool found = false;
		FOR_EACH_LEAF(f, d->root) {
			if (f == d->focus) {
				found = true;
				break;
			}
		}
		if (!found)
			wlr_log(WLR_ERROR, "Tree %s validation: d->focus (node %u, tiled) is NOT "
				"reachable from root %u, second tree", context, d->focus->id, d->root->id);
	}

	wlr_log(WLR_DEBUG, "Tree %s validation: OK (root=%u, focus=%u)", context, d->root->id,
		d->focus ? d->focus->id : 0);
}
