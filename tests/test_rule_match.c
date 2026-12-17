#include "rule.h"
#include "test.h"

static rule_t *rule_for(const char *app_id) {
	char err[256] = {0};
	rule_t *r = make_rule();
	CHECK(r != NULL);
	if (r == NULL)
		return NULL;

	CHECK(rule_pattern_set(&r->match.app_id, app_id, err, sizeof(err)));
	CHECK(err[0] == '\0');
	add_rule(r);
	return r;
}

static void clear_rules(void) {
	rule_t *r, *tmp;
	wl_list_for_each_safe(r, tmp, &rule_list, link)
		remove_rule(r);
}

static void test_bool_kind(void) {
	rule_t *r = rule_for("xapp");
	r->match.has = RULE_MATCH_XWAYLAND;
	r->match.flags = RULE_MATCH_XWAYLAND;
	r->consequence.has = RULE_TYPE_OPACITY;
	r->consequence.opacity = 0.5f;

	rule_query_t query;
	rule_query_init(&query, "xapp", NULL, NULL);
	CHECK(find_matching_rule(&query) == NULL);

	query.known = RULE_MATCH_XWAYLAND;
	CHECK(find_matching_rule(&query) == NULL);

	query.flags = RULE_MATCH_XWAYLAND;
	rule_consequence_t *rule = find_matching_rule(&query);
	CHECK(rule != NULL);
	if (rule != NULL) {
		CHECK(rule->has & RULE_TYPE_OPACITY);
		CHECK_NEAR(rule->opacity, 0.5, 0.001);
	}

	clear_rules();
}

// xwayland=off matches a Wayland window
static void test_bool_kind_off(void) {
	rule_t *r = rule_for("wayapp");
	r->match.has = RULE_MATCH_XWAYLAND;
	r->match.flags = 0;
	r->consequence.has = RULE_TYPE_CENTER;
	r->consequence.flags = RULE_TYPE_CENTER;

	rule_query_t query;
	rule_query_init(&query, "wayapp", NULL, NULL);
	query.known = RULE_MATCH_XWAYLAND;
	CHECK(find_matching_rule(&query) != NULL);

	query.flags = RULE_MATCH_XWAYLAND;
	CHECK(find_matching_rule(&query) == NULL);

	clear_rules();
}

static void test_combined_kinds(void) {
	rule_t *r = rule_for("groupedapp");
	r->match.has = RULE_MATCH_FLOATING | RULE_MATCH_GROUPED;
	r->match.flags = RULE_MATCH_GROUPED;
	r->consequence.has = RULE_TYPE_CENTER;
	r->consequence.flags = RULE_TYPE_CENTER;

	rule_query_t query;
	rule_query_init(&query, "groupedapp", NULL, NULL);
	query.known = RULE_MATCH_FLOATING | RULE_MATCH_GROUPED;
	CHECK(find_matching_rule(&query) == NULL);

	query.flags = RULE_MATCH_GROUPED;
	CHECK(find_matching_rule(&query) != NULL);

	query.flags = RULE_MATCH_GROUPED | RULE_MATCH_FLOATING;
	CHECK(find_matching_rule(&query) == NULL);

	// the query cannot answer the floating kind
	query.known = RULE_MATCH_GROUPED;
	query.flags = RULE_MATCH_GROUPED;
	CHECK(find_matching_rule(&query) == NULL);

	clear_rules();
}

static void test_tag_match(void) {
	char err[256] = {0};
	rule_t *r = rule_for("tagapp");
	CHECK(rule_pattern_set(&r->match.tag, "work", err, sizeof(err)));
	r->consequence.has = RULE_TYPE_BORDER_SIZE;
	r->consequence.border_size = 5;

	rule_query_t query;
	rule_query_init(&query, "tagapp", NULL, "work");
	rule_consequence_t *rule = find_matching_rule(&query);
	CHECK(rule != NULL);
	if (rule != NULL)
		CHECK(rule->border_size == 5 && (rule->has & RULE_TYPE_BORDER_SIZE));

	rule_query_init(&query, "tagapp", NULL, "private");
	CHECK(find_matching_rule(&query) == NULL);

	rule_query_init(&query, "tagapp", NULL, NULL);
	CHECK(find_matching_rule(&query) == NULL);

	clear_rules();
}

static void test_merge(void) {
	rule_t *first = rule_for("mergeapp");
	first->consequence.has = RULE_TYPE_BORDER_SIZE | RULE_TYPE_CENTER | RULE_TYPE_ACTIVE_OPACITY |
		RULE_TYPE_MOVE | RULE_TYPE_BORDER_COLOR;
	first->consequence.flags = RULE_TYPE_CENTER;
	first->consequence.border_size = 2;
	first->consequence.active_opacity = 0.5f;
	first->consequence.move_x = 10;
	first->consequence.move_y = 20;
	first->consequence.border_color[0] = 0.1f;

	rule_t *second = rule_for("mergeapp");
	second->consequence.has = RULE_TYPE_BORDER_SIZE | RULE_TYPE_DECORATE | RULE_TYPE_ACTIVE_OPACITY |
		RULE_TYPE_SIZE | RULE_TYPE_NO_MAX_SIZE | RULE_TYPE_BORDER_COLOR_INACTIVE;
	second->consequence.flags = RULE_TYPE_DECORATE | RULE_TYPE_NO_MAX_SIZE;
	second->consequence.border_size = 7;
	second->consequence.active_opacity = 0.8f;
	second->consequence.size_width = 640;
	second->consequence.size_height = 480;
	second->consequence.border_color_inactive[0] = 0.2f;

	rule_query_t query;
	rule_query_init(&query, "mergeapp", NULL, NULL);
	rule_consequence_t *rule = find_matching_rule(&query);
	CHECK(rule != NULL);
	if (rule != NULL) {
		CHECK(rule->border_size == 7);
		CHECK(rule_flag(rule, RULE_TYPE_CENTER));
		CHECK(rule_flag(rule, RULE_TYPE_DECORATE));
		CHECK(rule_flag(rule, RULE_TYPE_NO_MAX_SIZE));
		CHECK_NEAR(rule->active_opacity, 0.8, 0.001);
		CHECK(rule->move_x == 10 && rule->move_y == 20);
		CHECK(rule->size_width == 640 && rule->size_height == 480);
		CHECK_NEAR(rule->border_color[0], 0.1, 0.001);
		CHECK_NEAR(rule->border_color_inactive[0], 0.2, 0.001);
	}

	clear_rules();
}

static void test_one_shot(void) {
	rule_t *r = rule_for("onceapp");
	r->match.one_shot = true;
	r->consequence.has = RULE_TYPE_OPACITY;
	r->consequence.opacity = 0.3f;

	rule_query_t query;
	rule_query_init(&query, "onceapp", NULL, NULL);

	CHECK(find_matching_rule(&query) != NULL);
	CHECK(rule_count() == 0);
	CHECK(find_matching_rule(&query) == NULL);

	clear_rules();
}

// new consequences keep their value and their flag
static void test_consequences(void) {
	rule_t *r = rule_for("effectapp");
	r->consequence.has = RULE_TYPE_KEEP_ASPECT_RATIO | RULE_TYPE_NEAREST_NEIGHBOR |
		RULE_TYPE_BORDER_SIZE | RULE_TYPE_MOVE | RULE_TYPE_SIZE | RULE_TYPE_ACTIVE_OPACITY |
		RULE_TYPE_INACTIVE_OPACITY | RULE_TYPE_FULLSCREEN_OPACITY | RULE_TYPE_BORDER_COLOR |
		RULE_TYPE_BORDER_COLOR_INACTIVE | RULE_TYPE_NO_MAX_SIZE;
	r->consequence.flags = RULE_TYPE_KEEP_ASPECT_RATIO | RULE_TYPE_NEAREST_NEIGHBOR |
		RULE_TYPE_NO_MAX_SIZE;
	r->consequence.border_size = 0;
	r->consequence.move_x = 10;
	r->consequence.move_y = 20;
	r->consequence.size_width = 640;
	r->consequence.size_height = 480;
	r->consequence.active_opacity = 0.9f;
	r->consequence.inactive_opacity = 0.7f;
	r->consequence.fullscreen_opacity = 1.0f;
	r->consequence.border_color[0] = 0.1f;
	r->consequence.border_color_inactive[0] = 0.2f;

	rule_query_t query;
	rule_query_init(&query, "effectapp", NULL, NULL);
	rule_consequence_t *rule = find_matching_rule(&query);
	CHECK(rule != NULL);
	if (rule != NULL) {
		CHECK(rule_flag(rule, RULE_TYPE_KEEP_ASPECT_RATIO));
		CHECK(rule_flag(rule, RULE_TYPE_NEAREST_NEIGHBOR));
		CHECK(!rule_flag(rule, RULE_TYPE_CENTER));
		CHECK(rule_flag(rule, RULE_TYPE_NO_MAX_SIZE));
		CHECK(rule->has & RULE_TYPE_BORDER_SIZE);
		CHECK(rule->border_size == 0);
		CHECK(rule->move_x == 10 && rule->move_y == 20);
		CHECK(rule->size_width == 640 && rule->size_height == 480);
		CHECK_NEAR(rule->active_opacity, 0.9, 0.001);
		CHECK_NEAR(rule->inactive_opacity, 0.7, 0.001);
		CHECK_NEAR(rule->fullscreen_opacity, 1.0, 0.001);
		CHECK_NEAR(rule->border_color[0], 0.1, 0.001);
		CHECK_NEAR(rule->border_color_inactive[0], 0.2, 0.001);
	}

	clear_rules();
}

static void run_tests(void) {
	rule_init();

	test_bool_kind();
	test_bool_kind_off();
	test_combined_kinds();
	test_tag_match();
	test_merge();
	test_one_shot();
	test_consequences();

	clear_rules();
	CHECK(rule_count() == 0);
}

TEST_MAIN(run_tests)
