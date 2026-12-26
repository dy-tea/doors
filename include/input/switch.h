#pragma once

#include <wayland-server.h>
#include <wlr/types/wlr_input_device.h>

typedef struct {
	struct wlr_switch *wlr_switch;
	struct wl_listener toggle;
	struct wl_listener destroy;
	struct wl_list link;
} switch_device_t;

void switch_create(struct wlr_input_device *device);
