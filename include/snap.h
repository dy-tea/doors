#pragma once

#include <stddef.h>
#include <stdint.h>
#include <wlr/util/box.h>

void snap_move(struct wlr_box *frame, const struct wlr_box *work_area, int border,
	const struct wlr_box *targets, size_t count);

void snap_resize(struct wlr_box *frame, const struct wlr_box *work_area, int border,
	const struct wlr_box *targets, size_t count, uint32_t edges);
