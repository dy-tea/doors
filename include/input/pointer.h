#pragma once

#include "seat.h"
#include <wlr/types/wlr_input_device.h>

typedef struct pointer_t {
	seat_t *seat;
	struct wlr_pointer *wlr_pointer;
	double scroll_factor;
	struct wl_listener destroy;
	struct wl_list link;
} pointer_t;

void pointer_create(struct wlr_input_device *device);
