#include "animation.h"
#include "settings/settings.h"
#include "swallow.h"
#include "tabs.h"
#include "test.h"
#include "tree.h"
#include <stdlib.h>

static node_t *make_leaf(const uint32_t id) {
	node_t *n = make_node(id);
	if (n == NULL)
		return NULL;

	client_t *c = calloc(1, sizeof(*c));
	if (c == NULL) {
		CHECK(false);
		return NULL;
	}

	c->state = STATE_TILED;
	n->client = c;
	return n;
}

static node_t *make_split(const uint32_t id, const split_type_t type, node_t *first,
		node_t *second) {
	node_t *n = make_node(id);
	if (n == NULL)
		return NULL;

	node_set_split_type(n, type);
	n->split_ratio = 1.0;
	n->first_child = first;
	n->second_child = second;
	if (first != NULL)
		first->parent = n;
	if (second != NULL)
		second->parent = n;
	return n;
}

// the test builds its own nodes, so it frees them itself
static void free_tree(node_t *n) {
	if (n == NULL)
		return;

	free_tree(n->first_child);
	free_tree(n->second_child);
	free(n->client);
	free(n);
}

static void test_leave_of_two(void) {
	node_t *a = make_leaf(1);
	node_t *b = make_leaf(2);
	node_t *c = make_leaf(3);
	node_t *g = make_split(100, TYPE_TABBED, a, b);
	node_t *p = make_split(101, TYPE_VERTICAL, g, c);

	desktop_t d = {0};
	d.root = p;
	d.focus = c;

	// the group loses its last tab and becomes a plain leaf beside the node
	node_t *split = tab_group_leave(&d, a, DIR_EAST);
	CHECK(split != NULL);
	CHECK(split->split_type == TYPE_VERTICAL);
	CHECK(split->first_child == b);
	CHECK(split->second_child == a);
	CHECK(b->parent == split);
	CHECK(a->parent == split);
	CHECK(split->parent == p);
	CHECK(p->first_child == split);
	CHECK(p->second_child == c);
	CHECK(tabbed_ancestor(a) == NULL);
	CHECK(tabbed_ancestor(b) == NULL);

	free_tree(d.root);
}

static void test_leave_from_three(void) {
	node_t *a = make_leaf(11);
	node_t *b = make_leaf(12);
	node_t *c = make_leaf(13);
	node_t *inner = make_split(110, TYPE_VERTICAL, b, c);
	node_t *g = make_split(111, TYPE_TABBED, a, inner);

	desktop_t d = {0};
	d.root = g;
	d.focus = a;

	node_t *split = tab_group_leave(&d, c, DIR_SOUTH);
	CHECK(split != NULL);
	CHECK(split->split_type == TYPE_HORIZONTAL);
	CHECK(split->first_child == g);
	CHECK(split->second_child == c);
	CHECK(d.root == split);
	CHECK(split->parent == NULL);
	CHECK(g->parent == split);
	CHECK(tabbed_leaf_count(g) == 2);
	CHECK(tabbed_ancestor(b) == g);
	CHECK(tabbed_ancestor(c) == NULL);

	free_tree(d.root);
}

static void test_leave_without_group(void) {
	node_t *x = make_leaf(21);
	node_t *y = make_leaf(22);
	node_t *p = make_split(120, TYPE_VERTICAL, x, y);

	desktop_t d = {0};
	d.root = p;
	d.focus = x;

	CHECK(tab_group_leave(&d, x, DIR_EAST) == NULL);
	CHECK(d.root == p);
	CHECK(p->first_child == x);
	CHECK(p->second_child == y);

	free_tree(d.root);
}

static void test_join_starts_group(void) {
	node_t *a = make_leaf(31);
	node_t *b = make_leaf(32);
	node_t *p = make_split(130, TYPE_VERTICAL, a, b);

	desktop_t d = {0};
	d.root = p;
	d.focus = a;

	node_t *g = tab_group_join(&d, b, a);
	CHECK(g != NULL);
	CHECK(d.root == g);
	CHECK(g->split_type == TYPE_TABBED);
	CHECK(g->first_child == a);
	CHECK(g->second_child == b);
	CHECK(a->parent == g);
	CHECK(b->parent == g);
	CHECK(tabbed_ancestor(b) == g);
	CHECK(tabbed_leaf_count(g) == 2);

	free_tree(d.root);
}

static void test_join_existing_group(void) {
	node_t *a = make_leaf(41);
	node_t *b = make_leaf(42);
	node_t *n = make_leaf(43);
	node_t *g = make_split(140, TYPE_TABBED, a, b);
	node_t *p = make_split(141, TYPE_VERTICAL, g, n);

	desktop_t d = {0};
	d.root = p;
	d.focus = a;

	node_t *res = tab_group_join(&d, n, b);
	CHECK(res != NULL);
	CHECK(d.root == g);
	CHECK(tabbed_ancestor(n) == g);
	CHECK(tabbed_leaf_count(g) == 3);
	CHECK(g->parent == NULL);

	free_tree(d.root);
}

static void test_join_refuses_floating(void) {
	node_t *a = make_leaf(51);
	node_t *b = make_leaf(52);
	node_t *f = make_leaf(53);
	f->client->state = STATE_FLOATING;
	node_t *p = make_split(150, TYPE_VERTICAL, a, b);

	desktop_t d = {0};
	d.root = p;
	d.focus = a;

	CHECK(tab_group_join(&d, f, a) == NULL);
	CHECK(d.root == p);
	CHECK(tabbed_leaf_count(p) == 2);

	free_tree(f);
	free_tree(d.root);
}

static void test_deny_group_client(void) {
	node_t *a = make_leaf(61);
	node_t *b = make_leaf(62);
	node_t *n = make_leaf(63);
	n->client->flags.deny_group = true;
	node_t *g = make_split(160, TYPE_TABBED, a, b);

	desktop_t d = {0};
	d.root = g;
	d.focus = a;

	insert_node(&d, n, a);
	CHECK(tabbed_ancestor(n) == NULL);
	CHECK(tabbed_leaf_count(g) == 2);
	CHECK(g->parent != NULL);
	CHECK(d.root == g->parent);
	CHECK(g->parent->first_child == n || g->parent->second_child == n);
	CHECK(n->client->state == STATE_TILED);

	free_tree(d.root);
}

static void run_tests(void) {
	wl_list_init(&mon_list);
	animation_init();
	swallow_init();
	settings.split_ratio = 0.5;
	settings.initial_polarity = FIRST_CHILD;
	settings.automatic_scheme = SCHEME_LONGEST_SIDE;
	settings.removal_adjustment = false;

	test_leave_of_two();
	test_leave_from_three();
	test_leave_without_group();
	test_join_starts_group();
	test_join_existing_group();
	test_join_refuses_floating();
	test_deny_group_client();
}

TEST_MAIN(run_tests)
