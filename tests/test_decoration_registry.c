#include "decoration.h"
#include "settings/settings.h"
#include "str.h"
#include "test.h"
#include "types.h"
#include "view.h"
#include <linux/input-event-codes.h>
#include <wlr/util/box.h>

static int test_thickness;
static int test_style;

static const str_pair_t test_styles[] = {
	{"plain", 0},
	{"fancy", 1},
	{NULL, 0},
};

static const setting_t test_settings[] = {
	{
		.name = "style",
		.type = SETTING_ENUM,
		.ptr = &test_style,
		.values = test_styles,
	},
	{
		.name = "thickness",
		.type = SETTING_INT,
		.ptr = &test_thickness,
		.min = 0,
		.max = 64,
		.fmt = "%d",
	},
};

static decoration_insets_t test_insets(const view_t *view) {
	(void)view;
	return (decoration_insets_t){
		.top = 4,
		.right = 5,
		.bottom = 6,
		.left = 7
	};
}

static const decoration_impl_t test_decoration = {
	.name = "registry_test_frame",
	.insets = test_insets,
	.settings = test_settings,
	.settings_count = sizeof(test_settings) / sizeof(test_settings[0]),
};

static void test_builtin_registry(void) {
	CHECK(decoration_count() == DECORATION_BUILTIN_COUNT);
	CHECK_STREQ(decoration_name(DECORATION_NONE_ID), "none");
	CHECK(decoration_get_impl(DECORATION_NONE_ID) == &decoration_none_impl);
	CHECK_STREQ(decoration_name(1), "titlebar");
	CHECK(decoration_get_impl(1) == &decoration_titlebar_impl);
	CHECK(decoration_get_impl((decoration_t)DECORATION_BUILTIN_COUNT) == NULL);
	CHECK_STREQ(decoration_active_name(), "none");
	CHECK(decoration_active_id() == DECORATION_NONE_ID);
	CHECK(decoration_active() == &decoration_none_impl);
	CHECK(!decoration_find_by_name(NULL, NULL));
}

static void test_geometry(void) {
	decoration_insets_t none = decoration_insets_for(NULL);
	CHECK(none.top == 0 && none.right == 0 && none.bottom == 0 && none.left == 0);

	struct wlr_box frame = {
		.x = 10,
		.y = 20,
		.width = 100,
		.height = 50
	};
	struct wlr_box content = view_frame_to_content(frame, (decoration_insets_t){
		.top = 4,
		.left = 7,
		.right = 5,
		.bottom = 6
	});
	CHECK(content.x == 17 && content.y == 24);
	CHECK(content.width == 88 && content.height == 40);

	// insets never take the whole frame
	struct wlr_box small = view_frame_to_content((struct wlr_box){
		.x = 0,
		.y = 0,
		.width = 4,
		.height = 4
	}, (decoration_insets_t){
		.top = 99,
		.left = 99,
		.right = 99,
		.bottom = 99
	});
	CHECK(small.width == 1 && small.height == 1);

	// an empty frame stays empty
	struct wlr_box empty = view_frame_to_content((struct wlr_box){
		.x = 3,
		.y = 4,
		.width = 0,
		.height = 8
	}, (decoration_insets_t){
		.top = 1,
		.left = 1,
		.right = 1,
		.bottom = 1
	});
	CHECK(empty.width == 0 && empty.height == 0);
	CHECK(empty.x == 3 && empty.y == 4);
}

static void test_titlebar(void) {
	decoration_t id;
	CHECK(decoration_find_by_name("titlebar", &id));
	CHECK(id == (decoration_t)1);

	const decoration_impl_t *impl = decoration_get_impl(id);
	CHECK(impl != NULL);
	if (impl == NULL || impl->insets == NULL)
		return;

	client_t client = {0};
	view_t view = {0};
	view.client = &client;
	view.decoration = id;

	client.state = STATE_TILED;
	decoration_insets_t insets = impl->insets(&view);
	CHECK(insets.top == 28);
	CHECK(insets.left == 0 && insets.right == 0 && insets.bottom == 0);

	client.state = STATE_FLOATING;
	CHECK(impl->insets(&view).top == 28);

	client.state = STATE_FULLSCREEN;
	CHECK(impl->insets(&view).top == 0);

	client.state = STATE_TILED;
	char err[128] = {0};
	CHECK(decoration_setting_set(id, "height", "32", err, sizeof(err), false));
	CHECK(impl->insets(&view).top == 32);

	CHECK(decoration_setting_reset(id, "height", err, sizeof(err), false));
	CHECK(impl->insets(&view).top == 28);

	// an unattached view has no frame
	CHECK(impl->insets(NULL).top == 0);
}

static void test_registration(void) {
	decoration_t id = decoration_register(&test_decoration);
	CHECK(id == (decoration_t)DECORATION_BUILTIN_COUNT);
	CHECK(decoration_count() == DECORATION_BUILTIN_COUNT + 1);
	CHECK_STREQ(decoration_name(id), "registry_test_frame");
	CHECK(decoration_get_impl(id) == &test_decoration);

	decoration_t found = DECORATION_INVALID;
	CHECK(decoration_find_by_name("registry_test_frame", &found));
	CHECK(found == id);
	CHECK(!decoration_find_by_name("no_such_decoration", &found));

	// duplicate names and unnamed decorations are refused
	CHECK(decoration_register(&test_decoration) == DECORATION_INVALID);
	CHECK(decoration_register(NULL) == DECORATION_INVALID);
	const decoration_impl_t unnamed = {
		.name = "",
	};
	CHECK(decoration_register(&unnamed) == DECORATION_INVALID);
	CHECK(decoration_count() == DECORATION_BUILTIN_COUNT + 1);

	// an unregistered id resolves to nothing
	CHECK(decoration_get_impl((decoration_t)9999) == NULL);
	CHECK(decoration_name((decoration_t)9999) == NULL);
}

static void test_selection(void) {
	decoration_t id;
	CHECK(decoration_find_by_name("registry_test_frame", &id));

	char err[128] = {0};
	CHECK(decoration_set_active_name("registry_test_frame", err, sizeof(err)));
	CHECK(err[0] == '\0');
	CHECK(decoration_active_id() == id);
	CHECK_STREQ(decoration_active_name(), "registry_test_frame");
	CHECK(decoration_active() == &test_decoration);

	decoration_insets_t insets = decoration_insets_for(NULL);
	CHECK(insets.top == 4 && insets.right == 5 && insets.bottom == 6 && insets.left == 7);

	err[0] = '\0';
	CHECK(!decoration_set_active_name("no_such_decoration", err, sizeof(err)));
	CHECK(strstr(err, "Unknown decoration") != NULL);
	CHECK(decoration_active_id() == id);

	// ids that were never registered cannot be selected
	decoration_set_active_id((decoration_t)9999);
	CHECK(decoration_active_id() == id);

	CHECK(decoration_set_active_name("none", err, sizeof(err)));
	CHECK(decoration_active_id() == DECORATION_NONE_ID);
	CHECK_STREQ(decoration_active_name(), "none");
	CHECK(decoration_insets_for(NULL).top == 0);
}

static void test_setting_access(void) {
	decoration_t id;
	CHECK(decoration_find_by_name("registry_test_frame", &id));

	const setting_t *s = decoration_setting_find(id, "thickness");
	CHECK(s == &test_settings[1]);
	CHECK(decoration_setting_find(id, "no_such_setting") == NULL);
	CHECK(decoration_setting_find(DECORATION_INVALID, "thickness") == NULL);
	CHECK(decoration_command_find(id, "thickness") == NULL);

	char buf[64];
	CHECK(decoration_setting_format(id, "thickness", buf, sizeof(buf)));
	CHECK_STREQ(buf, "0");

	char err[128] = {0};
	CHECK(decoration_setting_set(id, "thickness", "12", err, sizeof(err), false));
	CHECK(test_thickness == 12);
	CHECK(decoration_setting_set(id, "style", "fancy", err, sizeof(err), false));
	CHECK(test_style == 1);

	// a dry run validates without writing
	CHECK(decoration_setting_set(id, "thickness", "20", err, sizeof(err), true));
	CHECK(test_thickness == 12);

	err[0] = '\0';
	CHECK(!decoration_setting_set(id, "thickness", "999", err, sizeof(err), false));
	CHECK(test_thickness == 12);
	CHECK(err[0] != '\0');

	// defaults were captured when the decoration was registered
	CHECK(decoration_setting_default(id, "thickness", buf, sizeof(buf)));
	CHECK_STREQ(buf, "0");
	CHECK(decoration_setting_reset(id, "thickness", err, sizeof(err), false));
	CHECK(test_thickness == 0);
	CHECK(decoration_setting_reset(id, "style", err, sizeof(err), false));
	CHECK(test_style == 0);

	// unknown settings are refused
	err[0] = '\0';
	CHECK(!decoration_setting_reset(id, "no_such_setting", err, sizeof(err), false));
	CHECK(err[0] != '\0');
}

static void test_ipc_values(void) {
	const str_pair_t *values = decoration_ipc_values();
	CHECK(values != NULL);

	size_t n = 0;
	bool found = false;
	for (; values[n].name != NULL; n++) {
		if (streq(values[n].name, "registry_test_frame")) {
			decoration_t id;
			CHECK(decoration_find_by_name("registry_test_frame", &id));
			CHECK(values[n].value == (long)id);
			found = true;
		}
	}

	CHECK(found);
	CHECK(n == decoration_count());
	CHECK_STREQ(values[0].name, "none");
}

static bool test_button_used;
static int test_button_lx, test_button_ly;
static decoration_region_t test_button_region;

static bool test_hit_test(const view_t *view, const int lx, const int ly,
		decoration_region_t *region, uint32_t *edges) {
	(void)view;
	if (ly < 0 || ly >= 10)
		return false;
	if (lx >= 12 && lx < 20) {
		*region = DECORATION_REGION_BUTTON;
		return true;
	}
	if (lx >= 5 && lx < 10) {
		*region = DECORATION_REGION_CLOSE;
		return true;
	}
	if (lx >= 0 && lx < 5) {
		*region = DECORATION_REGION_CONTENT;
		return true;
	}
	if (lx < 0) {
		*region = DECORATION_REGION_RESIZE;
		*edges = WLR_EDGE_RIGHT;
		return true;
	}
	return false;
}

static bool test_button(view_t *view, const int lx, const int ly, const decoration_region_t region,
		uint32_t button, bool pressed) {
	(void)view;
	(void)button;
	(void)pressed;
	if (region != DECORATION_REGION_BUTTON)
		return false;
	test_button_used = true;
	test_button_lx = lx;
	test_button_ly = ly;
	test_button_region = region;
	return true;
}

static const decoration_impl_t test_input_decoration = {
	.name = "registry_test_input",
	.insets = test_insets,
	.hit_test = test_hit_test,
	.button = test_button,
};

static void test_pointer_input(void) {
	decoration_t id = decoration_register(&test_input_decoration);
	CHECK(id != DECORATION_INVALID);

	client_t client = {0};
	client.state = STATE_TILED;
	view_t view = {0};
	view.client = &client;
	view.decoration = id;

	decoration_hit_t hit = {0};
	CHECK(!decoration_hit_local(&view, 2, 2, &hit)); // content passes through
	CHECK(!decoration_hit_local(&view, 30, 2, &hit));
	CHECK(!decoration_hit_local(&view, 12, 20, &hit));

	CHECK(decoration_hit_local(&view, 14, 3, &hit));
	CHECK(hit.view == &view);
	CHECK(hit.region == DECORATION_REGION_BUTTON);
	CHECK(hit.lx == 14 && hit.ly == 3);
	CHECK_STREQ(decoration_pointer_cursor(&hit), "pointer");

	// the plugin button callback consumes the click
	test_button_used = false;
	CHECK(decoration_pointer_button(&view, &hit, BTN_LEFT, true));
	CHECK(test_button_used);
	CHECK(test_button_lx == 14 && test_button_ly == 3);
	CHECK(test_button_region == DECORATION_REGION_BUTTON);

	// default regions get default cursors
	CHECK(decoration_hit_local(&view, 6, 2, &hit));
	CHECK(hit.region == DECORATION_REGION_CLOSE);
	CHECK_STREQ(decoration_pointer_cursor(&hit), "pointer");
	CHECK(decoration_hit_local(&view, -1, 2, &hit));
	CHECK(hit.region == DECORATION_REGION_RESIZE);
	CHECK(hit.edges == WLR_EDGE_RIGHT);
	CHECK_STREQ(decoration_pointer_cursor(&hit), "ew-resize");

	hit.region = DECORATION_REGION_TITLE;
	CHECK_STREQ(decoration_pointer_cursor(&hit), "move");
	hit.region = DECORATION_REGION_NONE;
	CHECK_STREQ(decoration_pointer_cursor(&hit), "default");
}

static void test_hit_frame_helper(void) {
	const struct wlr_box frame = {
		.x = 10,
		.y = 20,
		.width = 100,
		.height = 80,
	};
	const decoration_insets_t insets = {
		.top = 30,
		.right = 4,
		.bottom = 4,
		.left = 4,
	};

	decoration_region_t region = DECORATION_REGION_NONE;
	uint32_t edges = 0;

	// the top strip between border and top inset is the title
	CHECK(decoration_hit_frame(frame, insets, 4, 50, 25, &region, &edges));
	CHECK(region == DECORATION_REGION_TITLE);
	CHECK(edges == 0);

	// border sides and corners are resize regions
	CHECK(decoration_hit_frame(frame, insets, 4, 11, 60, &region, &edges));
	CHECK(region == DECORATION_REGION_RESIZE);
	CHECK(edges == WLR_EDGE_LEFT);
	CHECK(decoration_hit_frame(frame, insets, 4, 50, 21, &region, &edges));
	CHECK(region == DECORATION_REGION_RESIZE);
	CHECK(edges == WLR_EDGE_TOP);
	CHECK(decoration_hit_frame(frame, insets, 4, 11, 21, &region, &edges));
	CHECK(edges == (WLR_EDGE_LEFT | WLR_EDGE_TOP));
	CHECK(decoration_hit_frame(frame, insets, 4, 109, 99, &region, &edges));
	CHECK(edges == (WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM));

	// content area and points outside the frame pass through
	CHECK(!decoration_hit_frame(frame, insets, 4, 50, 60, &region, &edges));
	CHECK(region == DECORATION_REGION_CONTENT);
	CHECK(edges == 0);
	CHECK(!decoration_hit_frame(frame, insets, 4, 50, 5, &region, &edges));
	CHECK(region == DECORATION_REGION_CONTENT);

	// a title-only frame has no resize border
	const decoration_insets_t title_only = {
		.top = 28,
	};
	CHECK(decoration_hit_frame(frame, title_only, 0, 50, 25, &region, &edges));
	CHECK(region == DECORATION_REGION_TITLE);
	CHECK(!decoration_hit_frame(frame, title_only, 0, 50, 60, &region, &edges));
	CHECK(region == DECORATION_REGION_CONTENT);
}

int main(void) {
	decoration_init();
	test_builtin_registry();
	test_geometry();
	test_titlebar();
	test_registration();
	test_selection();
	test_setting_access();
	test_pointer_input();
	test_hit_frame_helper();
	test_ipc_values();
	printf("%d checks passed\n", test_checks);
	return test_failures ? 1 : 0;
}
