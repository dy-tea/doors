#include "client.h"
#include "decoration.h"
#include "test.h"
#include "tree.h"
#include "view.h"
#include <wlr/util/box.h>

static void check_box(struct wlr_box actual, struct wlr_box expected) {
	CHECK(actual.x == expected.x);
	CHECK(actual.y == expected.y);
	CHECK(actual.width == expected.width);
	CHECK(actual.height == expected.height);
}

static void test_zero_insets(void) {
	const struct wlr_box frame = {
		.x = 10,
		.y = 20,
		.width = 800,
		.height = 600
	};
	const struct wlr_box content = view_frame_to_content(frame, (decoration_insets_t){0});
	check_box(content, frame);
}

static void test_top_inset(void) {
	const struct wlr_box frame = {
		.x = 10,
		.y = 20,
		.width = 800,
		.height = 600
	};
	const struct wlr_box content = view_frame_to_content(frame, (decoration_insets_t){
		.top = 30
	});
	check_box(content, (struct wlr_box){
		.x = 10,
		.y = 50,
		.width = 800,
		.height = 570
	});
}

static void test_all_sides(void) {
	const struct wlr_box frame = {
		.x = 0,
		.y = 0,
		.width = 200,
		.height = 100
	};
	const struct wlr_box content = view_frame_to_content(frame, (decoration_insets_t){
		.top = 5,
		.right = 10,
		.bottom = 15,
		.left = 20
	});
	check_box(content, (struct wlr_box){
		.x = 20,
		.y = 5,
		.width = 170,
		.height = 80
	});
}

static void test_negative_insets_are_ignored(void) {
	const struct wlr_box frame = {
		.x = 3,
		.y = 4,
		.width = 50,
		.height = 60
	};
	const struct wlr_box content = view_frame_to_content(frame, (decoration_insets_t){
		.top = -5,
		.right = -5,
		.bottom = -5,
		.left = -5
	});
	check_box(content, frame);
}

static void test_oversized_insets_clamp_to_one_pixel(void) {
	const struct wlr_box frame = {
		.x = 10,
		.y = 20,
		.width = 20,
		.height = 10
	};
	const struct wlr_box content = view_frame_to_content(frame, (decoration_insets_t){
		.top = 50,
		.right = 50,
		.bottom = 50,
		.left = 50
	});
	check_box(content, (struct wlr_box){
		.x = 29,
		.y = 29,
		.width = 1,
		.height = 1
	});
}

static void test_empty_frame(void) {
	const struct wlr_box content = view_frame_to_content((struct wlr_box){
		.x = 5,
		.y = 6,
		.width = 0,
		.height = 10
	}, (decoration_insets_t){
		.top = 5,
		.left = 5
	});
	check_box(content, (struct wlr_box){
		.x = 5,
		.y = 6,
		.width = 0,
		.height = 0
	});
}

static void test_framed_layout(void) {
	client_t client = {0};
	view_t view = {0};
	view.client = &client;
	client.state = STATE_TILED;
	view.geometry = (struct wlr_box){
		.width = 300,
		.height = 180
	};

	const struct wlr_box container = {
		.width = 300,
		.height = 200
	};
	view_layout_t layout = {0};
	view_resolve_layout(&view, container, (decoration_insets_t){
		.top = 20
	}, &layout);

	// the content sits below the decoration and the frame fills the tile
	check_box(layout.content, (struct wlr_box){
		.x = 0,
		.y = 20,
		.width = 300,
		.height = 180
	});
	check_box(layout.frame, container);
}

static void test_framed_undersized_layout(void) {
	client_t client = {0};
	view_t view = {0};
	view.client = &client;
	client.state = STATE_TILED;
	view.geometry = (struct wlr_box){
		.width = 200,
		.height = 100
	};

	const struct wlr_box container = {
		.width = 300,
		.height = 200
	};
	view_layout_t layout = {0};
	view_resolve_layout(&view, container, (decoration_insets_t){
		.top = 20
	}, &layout);

	// the surface is centered in the content area
	check_box(layout.content, (struct wlr_box){
		.x = 50,
		.y = 60,
		.width = 200,
		.height = 100
	});
	// the frame wraps the surface plus its decoration, so no inner gaps appear
	check_box(layout.frame, (struct wlr_box){
		.x = 50,
		.y = 40,
		.width = 200,
		.height = 120
	});
}

static void test_unframed_undersized_layout(void) {
	client_t client = {0};
	view_t view = {0};
	view.client = &client;
	client.state = STATE_TILED;
	view.geometry = (struct wlr_box){
		.width = 200,
		.height = 100
	};

	const struct wlr_box container = {
		.width = 300,
		.height = 200
	};
	view_layout_t layout = {0};
	view_resolve_layout(&view, container, (decoration_insets_t){0}, &layout);

	check_box(layout.content, (struct wlr_box){
		.x = 50,
		.y = 50,
		.width = 200,
		.height = 100
	});
	check_box(layout.frame, layout.content);
}

static void test_none_decoration(void) {
	const decoration_impl_t *impl = decoration_active();
	CHECK(impl != NULL);
	CHECK_STREQ(impl->name, "none");
	CHECK(impl->insets != NULL);

	const decoration_insets_t insets = decoration_insets_for(NULL);
	CHECK(insets.top == 0);
	CHECK(insets.right == 0);
	CHECK(insets.bottom == 0);
	CHECK(insets.left == 0);
}

int main(void) {
	test_zero_insets();
	test_top_inset();
	test_all_sides();
	test_negative_insets_are_ignored();
	test_oversized_insets_clamp_to_one_pixel();
	test_empty_frame();
	test_framed_layout();
	test_framed_undersized_layout();
	test_unframed_undersized_layout();
	test_none_decoration();

	if (test_failures) {
		fprintf(stderr, "%d of %d checks failed\n", test_failures, test_checks);
		return 1;
	}
	printf("%d checks passed\n", test_checks);
	return 0;
}
