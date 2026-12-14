#include "test.h"
#include "view.h"

typedef struct {
	struct wlr_box content;
	struct wlr_box border_size;
	struct wlr_box border_offset;
} resolved_t;

static resolved_t resolve(view_t *view, const int cw, const int ch) {
	struct wlr_box container = {
		.width = cw,
		.height = ch
	};
	resolved_t out = {0};

	view_resolve_tiled_layout(view, container, &out.content, &out.border_size, &out.border_offset);

	return out;
}

int main(void) {
	view_t view = {0};
	view.geometry.width = 495;
	view.geometry.height = 793;

	// window smaller than its slot is centered
	resolved_t r = resolve(&view, 500, 800);
	CHECK(r.content.x == 2 && r.content.y == 3);
	CHECK(r.border_size.width == 495 && r.border_size.height == 793);
	CHECK(r.border_offset.x == 2 && r.border_offset.y == 3);

	// pinned to start side
	view.content_anchor_x = -1;
	view.content_anchor_y = -1;
	r = resolve(&view, 500, 800);
	CHECK(r.content.x == 0 && r.content.y == 0);
	r = resolve(&view, 510, 800);
	CHECK(r.content.x == 0);
	r = resolve(&view, 490, 800);
	CHECK(r.content.x == 0);

	// pinned to end side
	view.content_anchor_x = 1;
	view.content_anchor_y = 1;
	r = resolve(&view, 510, 800);
	CHECK(r.content.x == 510 - 495);
	CHECK(r.content.x + view.geometry.width == 510);
	CHECK(r.border_offset.x == 510 - 495 && r.border_size.width == 495);

	// client commits new rounded size
	view.geometry.width = 480;
	r = resolve(&view, 492, 800);
	CHECK(r.content.x == 492 - 480);
	CHECK(r.content.x + view.geometry.width == 492);

	// surface larger than its slot is clipped against the pinned edge
	view.geometry.width = 495;
	r = resolve(&view, 490, 800);
	CHECK(r.content.x == 490 - 495);
	CHECK(r.border_offset.x == 0 && r.border_size.width == 490);

	// start side keeps same edge when surface is larger than its slot
	view.content_anchor_x = -1;
	r = resolve(&view, 490, 800);
	CHECK(r.content.x == 0);
	CHECK(r.border_offset.x == 0 && r.border_size.width == 490);

	if (test_failures) {
		fprintf(stderr, "%d of %d checks failed\n", test_failures, test_checks);
		return 1;
	}

	printf("tiled-resize-anchor: %d checks passed\n", test_checks);
	return 0;
}
