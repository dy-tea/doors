#include "decoration.h"
#include "layout/layout.h"
#include "plugin.h"
#include "test.h"

#ifndef STRIP_PLUGIN_PATH
#define STRIP_PLUGIN_PATH "strip.so"
#endif

#ifndef FRAME_PLUGIN_PATH
#define FRAME_PLUGIN_PATH "frame.so"
#endif

static void count_plugin(const doors_plugin_t *p, const char *path, void *user) {
	(void)p;
	(void)path;
	(*(int *)user)++;
}

static void test_load(void) {
	layout_init();
	plugin_init();
	CHECK(layout_count() == LAYOUT_BUILTIN_COUNT);
	CHECK(!plugin_is_loaded("strip"));

	CHECK(!plugin_load("/fakepath/no_such_plugin.so"));
	CHECK(layout_count() == LAYOUT_BUILTIN_COUNT);

	CHECK(plugin_load(STRIP_PLUGIN_PATH));
	CHECK(plugin_is_loaded("strip"));
	CHECK(layout_count() == LAYOUT_BUILTIN_COUNT + 1);

	layout_t id = (layout_t)-1;
	CHECK(layout_find_by_name("strip", &id));
	CHECK((size_t)id == LAYOUT_BUILTIN_COUNT);
	CHECK_STREQ(layout_name(id), "strip");
	CHECK(layout_get_impl(id) != NULL);
	CHECK_STREQ(layout_get_impl(id)->name, "strip");

	// a plugin layout carries its own settings and commands
	char err[128] = {0};
	CHECK(layout_setting_set(id, "gap", "20", err, sizeof(err), false));
	CHECK(err[0] == '\0');

	char value[64] = {0};
	CHECK(layout_setting_format(id, "gap", value, sizeof(value)));
	CHECK_STREQ(value, "20\n");

	// registration records the plugin's defaults for `layout strip reset`
	memset(value, 0, sizeof(value));
	CHECK(layout_setting_default(id, "gap", value, sizeof(value)));
	CHECK_STREQ(value, "0\n");
	CHECK(layout_setting_reset(id, "gap", err, sizeof(err), false));
	memset(value, 0, sizeof(value));
	CHECK(layout_setting_format(id, "gap", value, sizeof(value)));
	CHECK_STREQ(value, "0\n");
	CHECK(layout_setting_find(id, "nope") == NULL);

	const command_t *command = layout_command_find(id, "focus_first");
	CHECK(command != NULL);
	CHECK_STREQ(command->usage, "layout strip focus_first");
	CHECK(layout_command_find(id, "nope") == NULL);

	CHECK(!plugin_load(STRIP_PLUGIN_PATH));
	CHECK(layout_count() == LAYOUT_BUILTIN_COUNT + 1);

	int listed = 0;
	plugin_iter(count_plugin, &listed);
	CHECK(listed == 1);
}

static void test_decorations(void) {
	const size_t layouts_before = layout_count();
	decoration_init();
	CHECK(decoration_count() == DECORATION_BUILTIN_COUNT);
	CHECK(!decoration_find_by_name("frame", NULL));

	// a decoration-only plugin needs no layout to load
	CHECK(plugin_load(FRAME_PLUGIN_PATH));
	CHECK(plugin_is_loaded("frame"));
	CHECK(layout_count() == layouts_before);
	CHECK(decoration_count() == DECORATION_BUILTIN_COUNT + 1);

	decoration_t id = DECORATION_INVALID;
	CHECK(decoration_find_by_name("frame", &id));
	const decoration_impl_t *impl = decoration_get_impl(id);
	CHECK(impl != NULL);
	CHECK_STREQ(impl->name, "frame");
	CHECK(impl->insets != NULL);
	CHECK(impl->insets(NULL).top == 2);
	CHECK(impl->insets(NULL).left == 2);

	// the decoration's own settings are reachable through the registry
	char err[128] = {0};
	char buf[64] = {0};
	CHECK(decoration_setting_find(id, "width") != NULL);
	CHECK(decoration_setting_set(id, "width", "5", err, sizeof(err), false));
	CHECK(impl->insets(NULL).top == 5);
	CHECK(decoration_setting_format(id, "width", buf, sizeof(buf)));
	CHECK_STREQ(buf, "5");

	err[0] = '\0';
	CHECK(!decoration_setting_set(id, "width", "999", err, sizeof(err), false));
	CHECK(err[0] != '\0');
	CHECK(decoration_setting_reset(id, "width", err, sizeof(err), false));
	CHECK(impl->insets(NULL).left == 2);

	// a plugin name can only be loaded once
	CHECK(!plugin_load(FRAME_PLUGIN_PATH));
	CHECK(decoration_count() == DECORATION_BUILTIN_COUNT + 1);

	int listed = 0;
	plugin_iter(count_plugin, &listed);
	CHECK(listed == 2);
}

int main(void) {
	test_load();
	test_decorations();
	printf("%d checks passed\n", test_checks);
	return test_failures ? 1 : 0;
}
