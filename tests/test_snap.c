#include "settings/settings.h"
#include "snap.h"
#include "test.h"
#include <stdio.h>
#include <wlr/util/edges.h>

static void reset(void) {
	settings.snap_enabled = true;
	settings.snap_window_gap = 10;
	settings.snap_monitor_gap = 10;
	settings.snap_respect_gaps = false;
	settings.snap_border_overlap = false;
	settings.window_gap = 0;
}

int main(void) {
	const struct wlr_box work = {
		.x = 0,
		.y = 0,
		.width = 1920,
		.height = 1080
	};
	const struct wlr_box other = {
		.x = 1000,
		.y = 100,
		.width = 400,
		.height = 300
	};

	reset();
	settings.snap_enabled = false;
	struct wlr_box frame = {
		.x = 4,
		.y = 200,
		.width = 400,
		.height = 300
	};
	snap_move(&frame, &work, 0, &other, 1);
	CHECK(frame.x == 4 && frame.y == 200);

	// monitor edge
	reset();
	frame = (struct wlr_box){
		.x = 4,
		.y = 200,
		.width = 400,
		.height = 300
	};
	snap_move(&frame, &work, 0, NULL, 0);
	CHECK(frame.x == 0);
	CHECK(frame.width == 400);

	// right monitor edge keeps the size
	frame = (struct wlr_box){
		.x = 1920 - 400 - 4,
		.y = 200,
		.width = 400,
		.height = 300
	};
	snap_move(&frame, &work, 0, NULL, 0);
	CHECK(frame.x == 1520);

	// too far from the edge: no snap
	frame = (struct wlr_box){
		.x = 30,
		.y = 200,
		.width = 400,
		.height = 300
	};
	snap_move(&frame, &work, 0, NULL, 0);
	CHECK(frame.x == 30);

	// another window: the right side goes to its left side, frames touching
	frame = (struct wlr_box){
		.x = 1000 - 500 - 4,
		.y = 150,
		.width = 500,
		.height = 200
	};
	snap_move(&frame, &work, 0, &other, 1);
	CHECK(frame.x == 500);
	CHECK(frame.width == 500);

	// respect gaps: the window gap stays between the frames
	reset();
	settings.snap_respect_gaps = true;
	settings.window_gap = 12;
	frame = (struct wlr_box){
		.x = 1000 - 12 - 500 - 4,
		.y = 150,
		.width = 500,
		.height = 200
	};
	snap_move(&frame, &work, 0, &other, 1);
	CHECK(frame.x == 488);

	// border overlap: the gap is measured between the window contents
	reset();
	settings.snap_border_overlap = true;
	frame = (struct wlr_box){
		.x = 1004 - 500 - 4,
		.y = 150,
		.width = 500,
		.height = 200
	};
	snap_move(&frame, &work, 2, &other, 1);
	CHECK(frame.x == 504);

	// border overlap lets the frame hang over the monitor edge
	frame = (struct wlr_box){
		.x = -1,
		.y = 200,
		.width = 400,
		.height = 300
	};
	snap_move(&frame, &work, 3, NULL, 0);
	CHECK(frame.x == -3);

	// a window above the other one snaps its bottom side
	reset();
	frame = (struct wlr_box){
		.x = 1200,
		.y = 100 - 200 - 8,
		.width = 200,
		.height = 200
	};
	snap_move(&frame, &work, 0, &other, 1);
	CHECK(frame.y == -100);

	// no snap when the windows are not next to each other
	frame = (struct wlr_box){
		.x = 300,
		.y = 150,
		.width = 300,
		.height = 200
	};
	snap_move(&frame, &work, 0, &other, 1);
	CHECK(frame.x == 300);

	// resize: only the dragged side moves
	reset();
	frame = (struct wlr_box){
		.x = 500,
		.y = 150,
		.width = 496,
		.height = 200
	};
	snap_resize(&frame, &work, 0, &other, 1, WLR_EDGE_RIGHT);
	CHECK(frame.x == 500);
	CHECK(frame.width == 500);

	reset();
	frame = (struct wlr_box){
		.x = 1004,
		.y = 150,
		.width = 400,
		.height = 200
	};
	const struct wlr_box left_of = {
		.x = 600,
		.y = 100,
		.width = 400,
		.height = 300
	};
	snap_resize(&frame, &work, 0, &left_of, 1, WLR_EDGE_LEFT);
	CHECK(frame.x == 1000);
	CHECK(frame.width == 404);

	// resize to the monitor edge
	frame = (struct wlr_box){
		.x = 700,
		.y = 800,
		.width = 400,
		.height = 276
	};
	snap_resize(&frame, &work, 0, NULL, 0, WLR_EDGE_BOTTOM);
	CHECK(frame.y == 800);
	CHECK(frame.height == 280);

	// a resize that would collapse the frame is ignored
	frame = (struct wlr_box){
		.x = 1000,
		.y = 150,
		.width = 4,
		.height = 200
	};
	snap_resize(&frame, &work, 0, &other, 1, WLR_EDGE_RIGHT);
	CHECK(frame.width == 4);

	// without edges nothing moves
	frame = (struct wlr_box){
		.x = 500,
		.y = 150,
		.width = 496,
		.height = 200
	};
	snap_resize(&frame, &work, 0, &other, 1, 0);
	CHECK(frame.width == 496);

	if (test_failures > 0) {
		fprintf(stderr, "%d of %d check(s) failed\n", test_failures, test_checks);
		return 1;
	}

	printf("snap: %d checks passed\n", test_checks);
	return 0;
}
