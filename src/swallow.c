#include "swallow.h"
#include "client.h"
#include "launcher.h"
#include "macros.h"
#include "server.h"
#include "settings.h"
#include "tree.h"
#include "types.h"
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

#define SWALLOW_MAX_ANCESTORS 25
#define SWALLOW_MAX_DEPTH 256

typedef struct swallow_t {
	struct wl_list link;
	node_t *parent, *child;
	bool parent_tiled;
	node_t *anchor;
	bool parent_first_child;
	split_type_t parent_split_type;
	struct wlr_box parent_rect;
} swallow_t;

static struct wl_list swallow_list;

static bool regex_full_match(const char *pattern, const char *text) {
	if (pattern == NULL || pattern[0] == '\0' || text == NULL)
		return false;

	int code = 0;
	PCRE2_SIZE offset = 0;
	pcre2_code *re = pcre2_compile((PCRE2_SPTR)pattern, PCRE2_ZERO_TERMINATED, PCRE2_UTF, &code,
		&offset, NULL);
	if (re == NULL) {
		PCRE2_UCHAR msg[256];
		pcre2_get_error_message(code, msg, sizeof(msg));
		wlr_log(WLR_ERROR, "Invalid swallow regex '%s': %s", pattern, (const char *)msg);
		return false;
	}

	pcre2_match_data *md = pcre2_match_data_create_from_pattern(re, NULL);
	const int rc = md != NULL ? pcre2_match(re, (PCRE2_SPTR)text, strlen(text), 0,
		PCRE2_ANCHORED | PCRE2_ENDANCHORED, md, NULL) : -1;

	pcre2_match_data_free(md);
	pcre2_code_free(re);
	return rc >= 0;
}

static swallow_t *swallow_find_child(const node_t *child) {
	swallow_t *s;
	wl_list_for_each(s, &swallow_list, link)
		if (s->child == child)
			return s;

	return NULL;
}

static swallow_t *swallow_find_parent(const node_t *parent) {
	swallow_t *s;
	wl_list_for_each(s, &swallow_list, link)
		if (s->parent == parent)
			return s;

	return NULL;
}

// node lives in the tree of the desktop
static bool node_in_desktop_tree(const desktop_t *desk, const node_t *node) {
	if (desk == NULL || node == NULL)
		return false;

	const node_t *q = node;
	int depth = 0;
	while (q->parent != NULL && depth++ < SWALLOW_MAX_DEPTH)
		q = q->parent;

	return q == desk->root;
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

static node_t *swallow_candidate(const node_t *child, const desktop_t *desk) {
	const pid_t child_pid = child->client->pid;
	if (child_pid <= 0)
		return NULL;

	pid_t pid = child_pid;
	for (int depth = 0; depth < SWALLOW_MAX_ANCESTORS; depth++) {
		pid = launcher_parent_pid(pid);
		if (pid <= 1)
			break;

		view_t *view;
		wl_list_for_each(view, &server.views, link) {
			node_t *n = view->node;
			if (!view->mapped || n == NULL || n == child || n->client == NULL || n->client->pid != pid ||
				n->desktop != desk || n->scratchpad || n->hidden || node_is_minimized(n) ||
				n->client->flags.freed || (n->client->flags.swallow_from_rule && !n->client->flags.swallow) ||
				swallow_find_parent(n) != NULL || !regex_full_match(settings.swallow_regex,
				n->client->app_id) || regex_full_match(settings.swallow_exception_regex, n->client->title))
				continue;

			return n;
		}
	}

	return NULL;
}

bool swallow_take(node_t *child, desktop_t *desk, const rule_consequence_t *rule) {
	if (child == NULL || child->client == NULL || desk == NULL)
		return false;

	// a rule on the child overrides the global setting
	bool allow = settings.enable_swallow;
	if (rule != NULL && (rule->has & RULE_TYPE_SWALLOW))
		allow = rule_flag(rule, RULE_TYPE_SWALLOW);
	if (!allow)
		return false;
	if (child->client->flags.swallow_from_rule && !child->client->flags.swallow)
		return false;
	if (settings.swallow_regex[0] == '\0')
		return false;

	node_t *parent = swallow_candidate(child, desk);
	if (parent == NULL)
		return false;

	swallow_t *s = calloc(1, sizeof(*s));
	if (s == NULL)
		return false;

	s->parent = parent;
	s->child = child;
	s->parent_rect = parent->client->floating_rectangle;
	s->parent_tiled = !IS_FLOATING(parent->client);

	if (s->parent_tiled) {
		if (desk->root == parent) {
			desk->root = NULL;
			desk->focus = NULL;
			parent->parent = NULL;
		} else if (parent->parent != NULL) {
			s->anchor = is_first_child(parent) ? parent->parent->second_child : parent->parent->first_child;
			s->parent_first_child = is_first_child(parent);
			s->parent_split_type = parent->parent->split_type;
			remove_node(desk, parent);
		} else {
			free(s);
			return false;
		}
	}

	node_set_hidden(parent, true);
	client_set_visible(parent->client, false);
	wlr_log(WLR_INFO, "Swallow: node %u (%s) hides node %u (%s)", child->id,
		child->client->app_id[0] ? child->client->app_id : "?", parent->id,
		parent->client->app_id[0] ? parent->client->app_id : "?");

	if (IS_FLOATING(child->client)) {
		child->desktop = desk;
		client_apply_layer(child->client);
		if (s->parent_tiled) {
			const struct wlr_box tile = parent->client->tiled_rectangle;
			struct wlr_box *rect = &child->client->floating_rectangle;
			if (tile.width > 0 && tile.height > 0) {
				rect->x = tile.x + (tile.width - rect->width) / 2;
				rect->y = tile.y + (tile.height - rect->height) / 2;
			}
		} else if (s->parent_rect.width > 0 && s->parent_rect.height > 0) {
			child->client->floating_rectangle = s->parent_rect;
		}
	} else {
		insert_node(desk, child, s->parent_tiled ? s->anchor : desk->focus);
		if (s->parent_tiled && s->anchor != NULL)
			restore_tree_position(s->parent_first_child, s->parent_split_type, child);
	}

	wl_list_insert(&swallow_list, &s->link);
	return true;
}

void swallow_release(desktop_t *desk, node_t *child) {
	swallow_t *s = swallow_find_child(child);
	if (s == NULL)
		return;

	node_t *parent = s->parent;
	node_t *anchor = s->anchor;
	const bool first_child = s->parent_first_child;
	const split_type_t split_type = s->parent_split_type;
	const struct wlr_box rect = s->parent_rect;

	wl_list_remove(&s->link);
	free(s);

	if (desk == NULL || parent == NULL || parent->client == NULL || parent->freed)
		return;
	// the parent came back some other way
	if (!parent->hidden)
		return;

	node_set_hidden(parent, false);
	client_set_visible(parent->client, true);
	parent->desktop = desk;
	client_apply_layer(parent->client);
	if (parent->output == NULL)
		parent->output = desk->output;

	if (parent->client->state == STATE_FLOATING) {
		if (rect.width > 0 && rect.height > 0)
			parent->client->floating_rectangle = rect;
	} else {
		node_t *ref = node_in_desktop_tree(desk, anchor) ? anchor : desk->focus;
		insert_node(desk, parent, ref);
		if (ref != NULL && ref == anchor)
			restore_tree_position(first_child, split_type, parent);

		desk->focus = parent;
		if (desk->output != NULL)
			focus_node(desk->output, desk, parent);
	}

	wlr_log(WLR_INFO, "Swallow: node %u gets its place back", parent->id);
}

void swallow_forget(node_t *node) {
	if (node == NULL)
		return;

	swallow_t *s, *tmp;
	wl_list_for_each_safe(s, tmp, &swallow_list, link) {
		if (s->parent != node && s->child != node)
			continue;

		wl_list_remove(&s->link);
		free(s);
	}
}

void swallow_init(void) {
	ONCE();
	wl_list_init(&swallow_list);
}

void swallow_fini(void) {
	ONCE();
	swallow_t *s, *tmp;
	wl_list_for_each_safe(s, tmp, &swallow_list, link) {
		wl_list_remove(&s->link);
		free(s);
	}
}
