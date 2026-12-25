#include "desktop/rule.h"
#include "layout/layout.h"
#include "output/output.h"
#include "test.h"
#include <string.h>

static desktop_rule_t *add_test_rule(const char *pattern, const uint32_t has, const layout_t layout,
		const int gap) {
	desktop_rule_t *r = make_desktop_rule();
	if (r == NULL)
		return NULL;

	char err[256] = {0};
	if (!rule_pattern_set(&r->match, pattern, err, sizeof(err))) {
		free_desktop_rule(r);
		return NULL;
	}

	r->consequence.has = has;
	r->consequence.layout = layout;
	r->consequence.window_gap = gap;
	add_desktop_rule(r);
	return r;
}

static void test_matching(void) {
	layout_t master = LAYOUT_TILED;
	CHECK(layout_find_by_name("master_stack", &master));

	CHECK(add_test_rule("exact-desk", DESKTOP_RULE_LAYOUT, master, 0) != NULL);
	CHECK(add_test_rule("glob:game*", DESKTOP_RULE_WINDOW_GAP, LAYOUT_TILED, 20) != NULL);
	CHECK(add_test_rule("regex:i:^media$", DESKTOP_RULE_WINDOW_GAP, LAYOUT_TILED, 5) != NULL);

	desktop_rule_consequence_t *m = find_matching_desktop_rule("exact-desk");
	CHECK(m != NULL);
	CHECK(m && (m->has & DESKTOP_RULE_LAYOUT));
	CHECK(m && m->layout == master);

	CHECK(find_matching_desktop_rule("exact-desk-extra") == NULL);

	m = find_matching_desktop_rule("games");
	CHECK(m != NULL);
	CHECK(m && (m->has & DESKTOP_RULE_WINDOW_GAP));
	CHECK(m && m->window_gap == 20);

	m = find_matching_desktop_rule("MEDIA");
	CHECK(m != NULL);
	CHECK(m && m->window_gap == 5);

	CHECK(find_matching_desktop_rule("media2") == NULL);
}

static void test_special_names_and_last_wins(void) {
	CHECK(add_test_rule("glob:special:*", DESKTOP_RULE_WINDOW_GAP, LAYOUT_TILED, 10) != NULL);
	CHECK(add_test_rule("special:scratch", DESKTOP_RULE_WINDOW_GAP, LAYOUT_TILED, 30) != NULL);

	int gap = 0;
	CHECK(desktop_rule_window_gap("special:scratch", &gap));
	CHECK(gap == 30);

	CHECK(desktop_rule_window_gap("special:notes", &gap));
	CHECK(gap == 10);

	CHECK(!desktop_rule_window_gap("I", &gap));
}

static void test_merge_layout_and_gap(void) {
	layout_t monocle = LAYOUT_TILED;
	CHECK(layout_find_by_name("monocle", &monocle));

	CHECK(add_test_rule("merge-desk", DESKTOP_RULE_LAYOUT, monocle, 0) != NULL);
	CHECK(add_test_rule("merge-desk", DESKTOP_RULE_WINDOW_GAP, LAYOUT_TILED, 42) != NULL);

	desktop_rule_consequence_t *m = find_matching_desktop_rule("merge-desk");
	CHECK(m != NULL);
	CHECK(m && (m->has & DESKTOP_RULE_LAYOUT));
	CHECK(m && m->layout == monocle);
	CHECK(m && (m->has & DESKTOP_RULE_WINDOW_GAP));
	CHECK(m && m->window_gap == 42);
}

static void test_list_and_remove(void) {
	const size_t before = desktop_rule_count();
	CHECK(before > 0);

	char buf[4096];
	list_desktop_rules(buf, sizeof(buf));
	CHECK(strstr(buf, "name=glob:special:*") != NULL);
	CHECK(strstr(buf, "window_gap=10") != NULL);
	CHECK(strstr(buf, "layout=monocle") != NULL);

	CHECK(remove_desktop_rule_by_index(0));
	CHECK(desktop_rule_count() == before - 1);
	CHECK(find_matching_desktop_rule("exact-desk") == NULL);

	CHECK(!remove_desktop_rule_by_index(999));
}

static void test_apply(void) {
	layout_t monocle = LAYOUT_TILED;
	CHECK(layout_find_by_name("monocle", &monocle));

	CHECK(add_test_rule("apply-desk", DESKTOP_RULE_LAYOUT, monocle, 0) != NULL);
	CHECK(add_test_rule("apply-desk", DESKTOP_RULE_WINDOW_GAP, LAYOUT_TILED, 25) != NULL);

	output_t m = {0};
	snprintf(m.name, sizeof(m.name), "HEADLESS-1");
	wl_list_init(&m.desk_list);

	desktop_t d = {0};
	snprintf(d.name, sizeof(d.name), "apply-desk");
	d.window_gap = 10;
	d.output = &m;
	wl_list_init(&d.minimized);
	wl_list_init(&d.layout_states);
	d.layout = LAYOUT_TILED;

	CHECK(desktop_rule_apply(&d, false));
	CHECK(d.layout == monocle);
	CHECK(d.window_gap == 25);

	// nothing left to change
	CHECK(!desktop_rule_apply(&d, false));

	// a rename re-evaluates the rules
	snprintf(d.name, sizeof(d.name), "other-desk");
	CHECK(!desktop_rule_apply(&d, false));
}

static void test_apply_rule_effects(void) {
	desktop_rule_t *r = add_test_rule("effect-desk",
		DESKTOP_RULE_BORDER_SIZE | DESKTOP_RULE_DECORATION | DESKTOP_RULE_DECORATE, LAYOUT_TILED, 0);
	CHECK(r != NULL);
	if (r == NULL)
		return;
	r->consequence.border_size = 5;
	r->consequence.decoration = 42;
	r->consequence.flags = DESKTOP_RULE_DECORATE;

	output_t m = {0};
	snprintf(m.name, sizeof(m.name), "HEADLESS-1");
	wl_list_init(&m.desk_list);

	desktop_t d = {0};
	snprintf(d.name, sizeof(d.name), "effect-desk");
	d.window_gap = 10;
	d.output = &m;
	wl_list_init(&d.minimized);
	wl_list_init(&d.layout_states);
	d.layout = LAYOUT_TILED;

	CHECK(desktop_rule_apply(&d, false));
	CHECK(d.border_size_from_rule && d.border_size == 5);
	CHECK(d.decoration_from_rule && d.decoration == 42);
	CHECK(d.decorate_from_rule && d.decorate);
	CHECK(!desktop_rule_apply(&d, false));

	// later matching rules overrides only fields it sets
	desktop_rule_t *r2 = add_test_rule("effect-desk", DESKTOP_RULE_BORDER_SIZE, LAYOUT_TILED, 0);
	CHECK(r2 != NULL);
	if (r2 == NULL)
		return;
	r2->consequence.border_size = 2;
	CHECK(desktop_rule_apply(&d, false));
	CHECK(d.border_size_from_rule && d.border_size == 2);
	CHECK(d.decoration_from_rule && d.decoration == 42);
	CHECK(d.decorate_from_rule && d.decorate);

	// desktop with no matching rule drops rule effects
	snprintf(d.name, sizeof(d.name), "other-desk");
	CHECK(desktop_rule_apply(&d, false));
	CHECK(!d.border_size_from_rule);
	CHECK(!d.decoration_from_rule);
	CHECK(!d.decorate_from_rule);
	CHECK(!d.decorate);
	CHECK(d.layout == LAYOUT_TILED);
	CHECK(d.window_gap == 10);
}

static void run_tests(void) {
	desktop_rule_init();
	layout_init();

	test_matching();
	test_special_names_and_last_wins();
	test_merge_layout_and_gap();
	test_apply();
	test_list_and_remove();
	test_apply_rule_effects();

	desktop_rule_fini();
}

TEST_MAIN(run_tests)
