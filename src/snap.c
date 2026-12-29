#include "settings/settings.h"
#include "snap.h"
#include <stdbool.h>
#include <stdlib.h>
#include <wlr/util/edges.h>

// true when a is closer than gap to b
static bool near_edge(int a, int b, int gap) {
	return gap > 0 && abs(a - b) < gap;
}

static bool ranges_overlap(int a0, int a1, int b0, int b1) {
	return a0 <= b1 && b0 <= a1;
}

// space left between two window frames
static int window_spacing(void) {
	return settings.snap_respect_gaps ? settings.window_gap : 0;
}

static int window_shift(int border) {
	return settings.snap_border_overlap ? 2 * border : 0;
}

// a frame may hang over a monitor edge by one border
static int monitor_shift(int border) {
	return settings.snap_border_overlap ? border : 0;
}

void snap_move(struct wlr_box *frame, const struct wlr_box *work_area, int border,
		const struct wlr_box *targets, size_t count) {
	if (frame == NULL || !settings.snap_enabled)
		return;

	const int gap = settings.snap_window_gap;
	const int spacing = window_spacing();
	const int shift = window_shift(border);

	for (size_t i = 0; targets != NULL && i < count; i++) {
		const struct wlr_box *other = &targets[i];
		const int left = other->x + other->width + spacing - shift;
		const int right = other->x - spacing + shift;
		const int top = other->y + other->height + spacing - shift;
		const int bottom = other->y - spacing + shift;

		if (ranges_overlap(frame->y, frame->y + frame->height, bottom, top)) {
			if (near_edge(frame->x, left, gap))
				frame->x = left;
			else if (near_edge(frame->x + frame->width, right, gap))
				frame->x = right - frame->width;
		}

		if (ranges_overlap(frame->x, frame->x + frame->width, right, left)) {
			if (near_edge(frame->y, top, gap))
				frame->y = top;
			else if (near_edge(frame->y + frame->height, bottom, gap))
				frame->y = bottom - frame->height;
		}

		if (frame->x == left || frame->x + frame->width == right) {
			if (near_edge(frame->y, top, gap))
				frame->y = top;
			else if (near_edge(frame->y + frame->height, bottom, gap))
				frame->y = bottom - frame->height;
		}
		if (frame->y == top || frame->y + frame->height == bottom) {
			if (near_edge(frame->x, left, gap))
				frame->x = left;
			else if (near_edge(frame->x + frame->width, right, gap))
				frame->x = right - frame->width;
		}
	}

	if (work_area == NULL)
		return;

	const int mgap = settings.snap_monitor_gap;
	const int mspacing = window_spacing();
	const int mshift = monitor_shift(border);
	const int wl = work_area->x + mspacing - mshift;
	const int wr = work_area->x + work_area->width - mspacing + mshift;
	const int wt = work_area->y + mspacing - mshift;
	const int wb = work_area->y + work_area->height - mspacing + mshift;

	if (near_edge(frame->x, wl, mgap))
		frame->x = wl;
	else if (near_edge(frame->x + frame->width, wr, mgap))
		frame->x = wr - frame->width;

	if (near_edge(frame->y, wt, mgap))
		frame->y = wt;
	else if (near_edge(frame->y + frame->height, wb, mgap))
		frame->y = wb - frame->height;
}

static void snap_resize_x(struct wlr_box *frame, int target, bool left) {
	const int right = frame->x + frame->width;
	const int width = left ? right - target : target - frame->x;
	if (width < 1)
		return;

	if (left)
		frame->x = target;
	frame->width = width;
}

static void snap_resize_y(struct wlr_box *frame, int target, bool top) {
	const int bottom = frame->y + frame->height;
	const int height = top ? bottom - target : target - frame->y;
	if (height < 1)
		return;

	if (top)
		frame->y = target;
	frame->height = height;
}

void snap_resize(struct wlr_box *frame, const struct wlr_box *work_area, int border,
		const struct wlr_box *targets, size_t count, uint32_t edges) {
	if (frame == NULL || !settings.snap_enabled || edges == 0)
		return;

	const int gap = settings.snap_window_gap;
	const int spacing = window_spacing();
	const int shift = window_shift(border);

	const bool left = (edges & WLR_EDGE_LEFT) != 0;
	const bool right = (edges & WLR_EDGE_RIGHT) != 0;
	const bool top = (edges & WLR_EDGE_TOP) != 0;
	const bool bottom = (edges & WLR_EDGE_BOTTOM) != 0;

	for (size_t i = 0; targets != NULL && i < count; i++) {
		const struct wlr_box *other = &targets[i];
		const int other_left = other->x - spacing + shift;
		const int other_right = other->x + other->width + spacing - shift;
		const int other_top = other->y - spacing + shift;
		const int other_bottom = other->y + other->height + spacing - shift;

		if (left || right) {
			if (!ranges_overlap(frame->y, frame->y + frame->height, other_top, other_bottom))
				continue;

			if (left && near_edge(frame->x, other_right, gap))
				snap_resize_x(frame, other_right, true);
			else if (right && near_edge(frame->x + frame->width, other_left, gap))
				snap_resize_x(frame, other_left, false);
		}

		if (top || bottom) {
			if (!ranges_overlap(frame->x, frame->x + frame->width, other_left, other_right))
				continue;

			if (top && near_edge(frame->y, other_bottom, gap))
				snap_resize_y(frame, other_bottom, true);
			else if (bottom && near_edge(frame->y + frame->height, other_top, gap))
				snap_resize_y(frame, other_top, false);
		}
	}

	if (work_area == NULL)
		return;

	const int mgap = settings.snap_monitor_gap;
	const int mspacing = window_spacing();
	const int mshift = monitor_shift(border);
	const int wl = work_area->x + mspacing - mshift;
	const int wr = work_area->x + work_area->width - mspacing + mshift;
	const int wt = work_area->y + mspacing - mshift;
	const int wb = work_area->y + work_area->height - mspacing + mshift;

	if (left && near_edge(frame->x, wl, mgap))
		snap_resize_x(frame, wl, true);
	else if (right && near_edge(frame->x + frame->width, wr, mgap))
		snap_resize_x(frame, wr, false);

	if (top && near_edge(frame->y, wt, mgap))
		snap_resize_y(frame, wt, true);
	else if (bottom && near_edge(frame->y + frame->height, wb, mgap))
		snap_resize_y(frame, wb, false);
}
