#pragma once

#include <stdbool.h>
#include <wayland-server.h>

bool session_lock_active(void);

void destroy_lock_surface(struct wl_listener *listener, void *data);

void session_lock_init(void);
void session_lock_fini(void);
