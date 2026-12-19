#include "input/cursor.h"
#include "input/keyboard.h"
#include "ipc/ipc.h"
#include "layout/floating.h"
#include "layout/tree.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "server.h"
#include "settings.h"
#include "str.h"
#include "test.h"
#include "tiling_drag.h"
#include "tree.h"
#include "tree_focus.h"
#include "view.h"
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#include <xdg-shell-client-protocol.h>

static char runtime_dir[256];
static char socket_name[64];

static void stop_server(void);

static bool renderer_available(void) {
	struct wl_display *display = wl_display_create();
	if (display == NULL)
		return false;

	struct wlr_session *session = NULL;
	struct wlr_backend *backend = wlr_backend_autocreate(wl_display_get_event_loop(display), &session);

	bool ok = false;
	if (backend != NULL) {
		struct wlr_renderer *renderer = wlr_renderer_autocreate(backend);
		if (renderer != NULL) {
			struct wlr_allocator *allocator = wlr_allocator_autocreate(backend, renderer);
			ok = allocator != NULL;
			if (allocator != NULL)
				wlr_allocator_destroy(allocator);
			wlr_renderer_destroy(renderer);
		}
		wlr_backend_destroy(backend);
	}

	wl_display_destroy(display);
	return ok;
}

static bool start_server(void) {
	setenv("WLR_BACKENDS", "headless", 1);
	setenv("WLR_HEADLESS_OUTPUTS", "0", 1);
	setenv("WLR_RENDERER", "pixman", 1);

	if (!renderer_available())
		return false;

	char *path = test_tmp_path("doors-multimon");
	if (path == NULL)
		return false;
	snprintf(runtime_dir, sizeof(runtime_dir), "%s", path);
	free(path);
	mkdir(runtime_dir, 0700);
	setenv("XDG_RUNTIME_DIR", runtime_dir, 1);

	server_init();

	if (!wlr_backend_start(server.backend)) {
		stop_server();
		return false;
	}

	const char *name = wl_display_add_socket_auto(server.wl_display);
	if (name == NULL) {
		stop_server();
		return false;
	}
	snprintf(socket_name, sizeof(socket_name), "%s", name);
	setenv("WAYLAND_DISPLAY", socket_name, 1);

	return true;
}

static void remove_runtime_dir(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", runtime_dir, socket_name);
	unlink(path);
	snprintf(path, sizeof(path), "%s/%s.lock", runtime_dir, socket_name);
	unlink(path);
	rmdir(runtime_dir);
}

static void stop_server(void) {
	output_t *out, *tmp;
	wl_list_for_each_safe(out, tmp, &mon_list, link)
		wlr_output_destroy(out->wlr_output);

	server_fini();
	remove_runtime_dir();
}

static void pump_ms(int ms) {
	struct wl_event_loop *loop = wl_display_get_event_loop(server.wl_display);
	for (int waited = 0; waited < ms; waited += 5) {
		wl_event_loop_dispatch(loop, 5);
		wl_display_flush_clients(server.wl_display);
	}
}

static struct wlr_backend *output_backend(void) {
	if (wlr_backend_is_headless(server.backend))
		return server.backend;
	return server.headless_backend;
}

static output_t *add_output(int width, int height) {
	struct wlr_output *wlr_output = wlr_headless_add_output(output_backend(), width, height);
	if (wlr_output == NULL)
		return NULL;

	for (int i = 0; i < 100 && wlr_output->data == NULL; i++)
		pump_ms(5);

	return output_from_wlr_output(wlr_output);
}

// the toplevel with this app id on the desktop, tiled or floating
static node_t *desktop_node(desktop_t *d, const char *app_id) {
	node_t **toplevels = NULL;
	const int count = desktop_toplevels(d, &toplevels);
	node_t *found = NULL;

	for (int i = 0; i < count && found == NULL; i++) {
		node_t *n = toplevels[i];
		if (n != NULL && n->client != NULL && streq(n->client->app_id, app_id))
			found = n;
	}

	free(toplevels);
	return found;
}

static node_t *node_for_app(const char *app_id) {
	output_t *out;
	wl_list_for_each(out, &mon_list, link) {
		desktop_t *d;
		wl_list_for_each(d, &out->desk_list, link) {
			node_t *n = desktop_node(d, app_id);
			if (n != NULL)
				return n;
		}
	}
	return NULL;
}

static desktop_t *desktop_for_app(const char *app_id) {
	output_t *out;
	wl_list_for_each(out, &mon_list, link) {
		desktop_t *d;
		wl_list_for_each(d, &out->desk_list, link) {
			if (desktop_node(d, app_id) != NULL)
				return d;
		}
	}
	return NULL;
}

// minimal xdg-shell client
struct client_app {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct xdg_wm_base *wm_base;
};

struct client_window {
	struct wl_surface *surface;
	struct wl_buffer *buffer;
};

static struct client_window *current_window;

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
	(void)data;
	xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = wm_base_ping,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	(void)version;
	struct client_app *app = data;

	if (streq(interface, wl_compositor_interface.name)) {
		// version 4 has damage_buffer
		app->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
			version < 4 ? version : 4);
	} else if (streq(interface, wl_shm_interface.name)) {
		app->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	} else if (streq(interface, xdg_wm_base_interface.name)) {
		app->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(app->wm_base, &wm_base_listener, app);
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
	(void)data;
	(void)registry;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

static void surface_configure(void *data, struct xdg_surface *surface, uint32_t serial) {
	(void)data;
	xdg_surface_ack_configure(surface, serial);

	// draw again at the new size, like a real client does
	if (current_window != NULL && current_window->buffer != NULL) {
		wl_surface_attach(current_window->surface, current_window->buffer, 0, 0);
		wl_surface_damage_buffer(current_window->surface, 0, 0, 320, 200);
		wl_surface_commit(current_window->surface);
	}
}

static const struct xdg_surface_listener surface_listener = {
	.configure = surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel, int32_t width,
		int32_t height, struct wl_array *states) {
	(void)data;
	(void)toplevel;
	(void)width;
	(void)height;
	(void)states;
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel) {
	(void)data;
	(void)toplevel;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
};

static int shm_file(size_t size) {
	char path[512];
	snprintf(path, sizeof(path), "%s/doors-multimon-shm-XXXXXX", runtime_dir);

	int fd = mkstemp(path);
	if (fd < 0)
		return -1;

	unlink(path);
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}

	return fd;
}

static struct wl_buffer *create_buffer(struct client_app *app, int width, int height) {
	const int stride = width * 4;
	const size_t size = (size_t)stride * (size_t)height;
	const int fd = shm_file(size);
	if (fd < 0)
		return NULL;

	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return NULL;
	}

	uint32_t *pixels = data;
	for (size_t i = 0; i < size / 4; i++)
		pixels[i] = 0xff336699;

	struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
	struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
		WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);

	return buffer;
}

static void client_run(const char *app_id) {
	struct client_app app = {0};

	app.display = wl_display_connect(NULL);
	if (app.display == NULL)
		_exit(1);

	app.registry = wl_display_get_registry(app.display);
	wl_registry_add_listener(app.registry, &registry_listener, &app);
	wl_display_roundtrip(app.display);
	wl_display_roundtrip(app.display);

	if (app.compositor == NULL || app.shm == NULL || app.wm_base == NULL)
		_exit(2);

	struct wl_surface *surface = wl_compositor_create_surface(app.compositor);
	struct xdg_surface *xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, surface);
	xdg_surface_add_listener(xdg_surface, &surface_listener, NULL);
	struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xdg_surface);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	struct client_window window = {
		.surface = surface,
	};
	current_window = &window;
	xdg_toplevel_set_app_id(toplevel, app_id);
	xdg_toplevel_set_title(toplevel, app_id);
	wl_surface_commit(surface);

	wl_display_roundtrip(app.display);

	struct wl_buffer *buffer = create_buffer(&app, 320, 200);
	if (buffer == NULL)
		_exit(3);
	window.buffer = buffer;

	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, 320, 200);
	wl_surface_commit(surface);

	// stay mapped until the test kills this process
	while (wl_display_dispatch(app.display) != -1) {} _exit(0);
}

static pid_t spawn_client(const char *app_id) {
	pid_t pid = fork();
	if (pid == 0) {
		client_run(app_id);
		_exit(0);
	}
	return pid;
}

static void stop_client(pid_t pid) {
	if (pid <= 0)
		return;

	kill(pid, SIGTERM);
	waitpid(pid, NULL, 0);
}

static node_t *wait_for_node(const char *app_id, int timeout_ms) {
	for (int waited = 0; waited < timeout_ms; waited += 5) {
		node_t *n = node_for_app(app_id);
		if (n != NULL)
			return n;
		pump_ms(5);
	}
	return NULL;
}

static int rect_right(const struct wlr_box *r) {
	return r->x + r->width;
}

static bool content_is_fullscreen(node_t *n, output_t *out) {
	const struct wlr_box *c = &n->client->content_rectangle;
	const struct wlr_box *o = &out->rectangle;
	return c->x == o->x && c->y == o->y && c->width == o->width && c->height == o->height;
}

// the client answers the configure, so the compositor needs a few round trips
static void wait_for_content(node_t *n, output_t *out, bool fullscreen, int timeout_ms) {
	for (int waited = 0; waited < timeout_ms; waited += 10) {
		const struct wlr_box *c = &n->client->content_rectangle;
		const bool matches = fullscreen ? content_is_fullscreen(n,
			out) : (c->width < out->rectangle.width && c->width > 0);
		if (matches)
			return;
		pump_ms(10);
	}
}

static void run_tests(void) {
	if (!start_server()) {
		printf("skipped: no renderer or backend\n");
		return;
	}

	settings.enable_animations = false;

	output_t *first = add_output(1280, 720);
	output_t *second = add_output(1280, 720);
	CHECK(first != NULL);
	CHECK(second != NULL);
	if (first == NULL || second == NULL) {
		stop_server();
		return;
	}

	// two outputs, side by side, one desktop each
	CHECK(streq(first->name, "HEADLESS-1"));
	CHECK(streq(second->name, "HEADLESS-2"));
	CHECK(first->desk != NULL && second->desk != NULL);
	CHECK(first->desk != second->desk);
	CHECK(streq(first->desk->name, first->name));
	CHECK(streq(second->desk->name, second->name));
	CHECK(second->lx >= rect_right(&first->rectangle));
	CHECK(server.focused_output == first);

	output_set_focused(first);
	pid_t client_a = spawn_client("multimon-a");
	node_t *n_a = wait_for_node("multimon-a", 5000);
	CHECK(n_a != NULL);

	output_set_focused(second);
	pid_t client_b = spawn_client("multimon-b");
	node_t *n_b = wait_for_node("multimon-b", 5000);
	CHECK(n_b != NULL);

	if (n_a == NULL || n_b == NULL) {
		stop_client(client_a);
		stop_client(client_b);
		stop_server();
		return;
	}

	desktop_t *d1 = first->desk;
	desktop_t *d2 = second->desk;
	CHECK(desktop_for_app("multimon-a") == d1);
	CHECK(desktop_for_app("multimon-b") == d2);

	// focus stays inside the output it was asked for
	CHECK(focus_node(first, d1, n_a));
	CHECK(server.focused_output == first);
	CHECK(d1->focus == n_a);
	CHECK(d2->focus == n_b);
	CHECK(first->desk == d1);
	CHECK(second->desk == d2);

	CHECK(focus_node(second, d2, n_b));
	CHECK(server.focused_output == second);
	CHECK(d1->focus == n_a);
	CHECK(d2->focus == n_b);
	CHECK(first->desk == d1);

	// a window that appears while locked must not take the keyboard
	struct wlr_keyboard_group *kb_group = wlr_keyboard_group_create();
	CHECK(kb_group != NULL);
	if (kb_group != NULL) {
		wlr_seat_set_keyboard(server.seat, &kb_group->keyboard);
		CHECK(server.seat->keyboard_state.keyboard == &kb_group->keyboard);

		CHECK(focus_node(first, d1, n_a));
		struct wlr_surface *a_surface = view_wlr_surface(n_a->client->view);
		CHECK(a_surface != NULL);
		CHECK(server.seat->keyboard_state.focused_surface == a_surface);

		server.locked = true;

		pid_t client_locked = spawn_client("multimon-locked");
		node_t *n_locked = wait_for_node("multimon-locked", 5000);
		CHECK(n_locked != NULL);

		if (n_locked != NULL && n_locked->client != NULL && n_locked->client->view != NULL) {
			struct wlr_surface *locked_surface = view_wlr_surface(n_locked->client->view);
			CHECK(locked_surface != NULL && locked_surface != a_surface);

			// the window maps and may get the focus, but the keys stay with the lock
			CHECK(server.seat->keyboard_state.focused_surface == a_surface);
			CHECK(server.locked);

			// after the unlock the focused window takes the keyboard again
			server.locked = false;
			CHECK(focus_node(first, d1, n_locked));
			CHECK(server.seat->keyboard_state.focused_surface == locked_surface);
		}

		server.locked = false;
		stop_client(client_locked);
		pump_ms(100);
		wlr_seat_set_keyboard(server.seat, NULL);
		wlr_keyboard_group_destroy(kb_group);
	}

	CHECK(focus_node(first, d1, n_a));

	// send moves the focused window to the next desktop of its own output
	CHECK(ipc_run_line("output HEADLESS-1 add-desktops 2"));
	desktop_t *extra = find_desktop_by_name_in_monitor(first, "2");
	CHECK(extra != NULL);
	CHECK(wl_list_length(&first->desk_list) == 2);
	CHECK(wl_list_length(&second->desk_list) == 1);

	CHECK(focus_node(first, d1, n_a));
	send_to_next_desktop();
	CHECK(server.focused_output == first);
	CHECK(desktop_for_app("multimon-a") == extra);
	CHECK(desktop_node(extra, "multimon-a") != NULL);
	CHECK(desktop_node(d1, "multimon-a") == NULL);
	CHECK(wl_list_length(&second->desk_list) == 1);
	CHECK(desktop_for_app("multimon-b") == d2);

	// there is no desktop after the last one, so nothing moves
	CHECK(focus_node(first, extra, n_a));
	send_to_next_desktop();
	CHECK(desktop_for_app("multimon-a") == extra);

	// a floating toplevel follows the cursor to another output and its desktop
	float_node(second, d2, n_b, NULL);
	CHECK(n_b->client->state == STATE_FLOATING);
	CHECK(float_node_follow_point(n_b, first->rectangle.x + 200.0, first->rectangle.y + 200.0));
	CHECK(n_b->output == first);
	CHECK(n_b->desktop == d1);
	CHECK(server.focused_output == first);
	CHECK(d1->focus == n_b);
	CHECK(n_b->client->flags.shown);

	// and it comes back the same way
	CHECK(float_node_follow_point(n_b, second->rectangle.x + 200.0, second->rectangle.y + 200.0));
	CHECK(n_b->output == second);
	CHECK(n_b->desktop == d2);
	CHECK(server.focused_output == second);
	CHECK(d2->focus == n_b);

	// a point on the output it already has changes nothing
	CHECK(!float_node_follow_point(n_b, second->rectangle.x + 300.0, second->rectangle.y + 300.0));

	// fullscreen covers the output of the window, not the other one
	CHECK(focus_node(second, d2, n_b));
	toggle_fullscreen();
	wait_for_content(n_b, second, true, 5000);
	CHECK(n_b->client->state == STATE_FULLSCREEN);
	CHECK(n_b->output == second);
	CHECK(content_is_fullscreen(n_b, second));
	CHECK(server.focused_output == second);
	CHECK(n_a->client->state == STATE_TILED);
	CHECK(rect_right(&n_a->rectangle) <= rect_right(&first->rectangle));

	toggle_fullscreen();
	wait_for_content(n_b, second, false, 5000);
	CHECK(n_b->client->state != STATE_FULLSCREEN);
	CHECK(n_b->client->content_rectangle.width < second->rectangle.width);

	// a fullscreen window stays fullscreen when its output comes back
	toggle_fullscreen();
	wait_for_content(n_b, second, true, 5000);
	CHECK(n_b->client->state == STATE_FULLSCREEN);

	wlr_output_destroy(second->wlr_output);
	pump_ms(200);
	CHECK(wl_list_length(&mon_list) == 1);
	CHECK(server.focused_output == first);
	CHECK(!wl_list_empty(&orphan_desk_list));
	CHECK(n_b->client->state == STATE_FULLSCREEN);

	output_t *third = add_output(1280, 720);
	CHECK(third != NULL);
	if (third != NULL) {
		wait_for_content(n_b, third, true, 5000);
		CHECK(third->desk != NULL);
		if (third->desk != NULL) {
			CHECK(streq(third->desk->name, "HEADLESS-2"));
			CHECK(desktop_for_app("multimon-b") == third->desk);
			CHECK(n_b->client->state == STATE_FULLSCREEN);
			CHECK(content_is_fullscreen(n_b, third));
		}
	}

	// a tiled drag drops on an empty output and its desktop
	output_set_focused(first);
	pid_t client_c = spawn_client("multimon-c");
	node_t *n_c = wait_for_node("multimon-c", 5000);
	CHECK(n_c != NULL);
	pump_ms(200);

	output_t *empty = add_output(1280, 720);
	CHECK(empty != NULL);

	if (n_c != NULL && n_c->client != NULL && empty != NULL && empty->desk != NULL) {
		desktop_t *d_empty = empty->desk;

		for (int i = 0; i < 100 && n_c->rectangle.width == 0; i++)
			pump_ms(10);

		CHECK(n_c->client->state == STATE_TILED);
		CHECK(desktop_for_app("multimon-c") == d1);
		CHECK(d_empty->root == NULL);
		CHECK(n_c->rectangle.width > 0);

		// grab the middle of the tiled window
		server.cursor->x = n_c->rectangle.x + n_c->rectangle.width / 2.0;
		server.cursor->y = n_c->rectangle.y + n_c->rectangle.height / 2.0;
		tiling_drag_begin(n_c);
		CHECK(server.tiling_drag.node == n_c);

		// a motion past the threshold starts the drag
		server.cursor->x += 10;
		server.cursor->y += 10;
		tiling_drag_motion();
		CHECK(server.tiling_drag.threshold_reached);

		// the empty output is the drop target, and the indicator covers its usable area
		server.cursor->x = empty->rectangle.x + empty->rectangle.width / 2.0;
		server.cursor->y = empty->rectangle.y + empty->rectangle.height / 2.0;
		tiling_drag_motion();

		CHECK(server.tiling_drag.target_node == NULL);
		CHECK(server.tiling_drag.target_desktop == d_empty);
		CHECK(server.tiling_drag.indicator != NULL);
		if (server.tiling_drag.indicator != NULL) {
			const struct wlr_box area = desktop_usable_area(empty, d_empty);
			CHECK(server.tiling_drag.indicator->node.enabled);
			CHECK(server.tiling_drag.indicator->node.x == area.x);
			CHECK(server.tiling_drag.indicator->node.y == area.y);
			CHECK(server.tiling_drag.indicator->width == area.width);
			CHECK(server.tiling_drag.indicator->height == area.height);
		}

		// the release moves the window to the empty desktop as its only tile
		tiling_drag_finish();
		CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
		CHECK(server.tiling_drag.node == NULL);
		CHECK(server.tiling_drag.indicator == NULL);
		CHECK(n_c->output == empty);
		CHECK(n_c->desktop == d_empty);
		CHECK(d_empty->root == n_c);
		CHECK(d_empty->focus == n_c);
		CHECK(desktop_for_app("multimon-c") == d_empty);
		CHECK(n_c->client->flags.shown);
		CHECK(server.focused_output == empty);

		// the layout places the tile on the new output
		for (int i = 0; i < 100 && n_c->client->arranged_rectangle.x < empty->rectangle.x; i++)
			pump_ms(10);

		const struct wlr_box placed = n_c->client->arranged_rectangle;
		CHECK(placed.x >= empty->rectangle.x);
		CHECK(placed.y >= empty->rectangle.y);
		CHECK(placed.x + placed.width <= empty->rectangle.x + empty->rectangle.width);

		// the source desktop is empty again
		CHECK(d1->root == NULL);
		CHECK(d1->focus == NULL);
		CHECK(desktop_node(d1, "multimon-c") == NULL);
	}

	// interactive floating move follows a workspace switch on its output
	settings.enable_animations = false;
	output_set_focused(first);
	workspace_switch_to_desktop(d1->name);
	pump_ms(50);

	pid_t client_d = spawn_client("multimon-d");
	node_t *n_d = wait_for_node("multimon-d", 5000);
	CHECK(n_d != NULL);
	if (n_d != NULL && n_d->client != NULL && n_d->client->view != NULL) {
		for (int i = 0; i < 100 && !n_d->client->view->configured; i++)
			pump_ms(10);

		float_node(first, d1, n_d, NULL);
		pump_ms(100);
		CHECK(n_d->client->state == STATE_FLOATING);
		CHECK(n_d->desktop == d1);
		CHECK(n_d->output == first);

		view_begin_interactive(n_d->client->view, CURSOR_MOVE, 0);
		CHECK(server.cursor_mode == CURSOR_MOVE);
		CHECK(server.grabbed_view == n_d->client->view);

		// workspace switch keeps move and brings window along
		workspace_switch_to_desktop(extra->name);
		pump_ms(50);
		CHECK(first->desk == extra);
		CHECK(n_d->desktop == extra);
		CHECK(n_d->output == first);
		CHECK(n_d->client->flags.shown);
		CHECK(n_d->client->view->scene_tree != NULL && n_d->client->view->scene_tree->node.enabled);
		CHECK(server.cursor_mode == CURSOR_MOVE);
		CHECK(server.grabbed_view == n_d->client->view);
		CHECK(extra->focus == n_d);
		CHECK(d1->focus != n_d);

		// ditto, animated
		settings.enable_animations = true;
		workspace_switch_to_desktop(d1->name);
		pump_ms(300);
		CHECK(first->desk == d1);
		CHECK(n_d->desktop == d1);
		CHECK(n_d->client->flags.shown);
		CHECK(n_d->client->view->scene_tree != NULL && n_d->client->view->scene_tree->node.enabled);
		CHECK(server.cursor_mode == CURSOR_MOVE);
		CHECK(d1->focus == n_d);
		CHECK(extra->focus != n_d);
		settings.enable_animations = false;

		server.cursor_mode = CURSOR_PASSTHROUGH;
		server.grabbed_view = NULL;
	}
	stop_client(client_d);
	pump_ms(100);

	// tiling drag dropped on desktop after workspace switch stays visible
	CHECK(ipc_run_line("output HEADLESS-1 add-desktops 3 4"));
	desktop_t *d3 = find_desktop_by_name_in_monitor(first, "3");
	desktop_t *d4 = find_desktop_by_name_in_monitor(first, "4");
	CHECK(d3 != NULL);
	CHECK(d4 != NULL);

	if (d3 != NULL && d4 != NULL) {
		settings.enable_animations = false;
		workspace_switch_to_desktop(d1->name);
		pump_ms(50);

		pid_t client_e = spawn_client("multimon-e");
		node_t *n_e = wait_for_node("multimon-e", 5000);
		CHECK(n_e != NULL);
		if (n_e != NULL && n_e->client != NULL && n_e->client->view != NULL) {
			for (int i = 0; i < 100 && n_e->rectangle.width == 0; i++)
				pump_ms(10);
			CHECK(n_e->client->state == STATE_TILED);
			CHECK(n_e->desktop == d1);

			server.cursor->x = n_e->rectangle.x + n_e->rectangle.width / 2.0;
			server.cursor->y = n_e->rectangle.y + n_e->rectangle.height / 2.0;
			tiling_drag_begin(n_e);
			server.cursor->x += 10;
			server.cursor->y += 10;
			tiling_drag_motion();
			CHECK(server.tiling_drag.threshold_reached);

			// switch workspaces while dragging, with slide animation running
			settings.enable_animations = true;
			workspace_switch_to_desktop(d3->name);
			server.cursor->x = first->rectangle.x + first->rectangle.width / 2.0;
			server.cursor->y = first->rectangle.y + first->rectangle.height / 2.0;
			tiling_drag_motion();
			CHECK(server.tiling_drag.target_node == NULL);
			CHECK(server.tiling_drag.target_desktop == d3);
			tiling_drag_finish();
			pump_ms(350);

			CHECK(n_e->output == first);
			CHECK(n_e->desktop == d3);
			CHECK(d3->root == n_e);
			CHECK(d3->focus == n_e);
			CHECK(n_e->client->flags.shown);
			CHECK(n_e->client->view->scene_tree != NULL && n_e->client->view->scene_tree->node.enabled);
			settings.enable_animations = false;
		}
		stop_client(client_e);
		pump_ms(100);

		// drop onto existing tile after switching to its workspace
		workspace_switch_to_desktop(d4->name);
		pump_ms(50);
		pid_t client_f = spawn_client("multimon-f");
		node_t *n_f = wait_for_node("multimon-f", 5000);
		CHECK(n_f != NULL);
		if (n_f != NULL && n_f->client != NULL && n_f->client->view != NULL) {
			for (int i = 0; i < 100 && n_f->rectangle.width == 0; i++)
				pump_ms(10);
			CHECK(n_f->desktop == d4);
			CHECK(n_f->client->state == STATE_TILED);

			workspace_switch_to_desktop(d1->name);
			pump_ms(50);
			pid_t client_g = spawn_client("multimon-g");
			node_t *n_g = wait_for_node("multimon-g", 5000);
			CHECK(n_g != NULL);
			if (n_g != NULL && n_g->client != NULL && n_g->client->view != NULL) {
				for (int i = 0; i < 100 && n_g->rectangle.width == 0; i++)
					pump_ms(10);
				CHECK(n_g->desktop == d1);
				CHECK(n_g->client->state == STATE_TILED);

				server.cursor->x = n_g->rectangle.x + n_g->rectangle.width / 2.0;
				server.cursor->y = n_g->rectangle.y + n_g->rectangle.height / 2.0;
				tiling_drag_begin(n_g);
				server.cursor->x += 10;
				server.cursor->y += 10;
				tiling_drag_motion();
				CHECK(server.tiling_drag.threshold_reached);

				workspace_switch_to_desktop(d4->name);
				pump_ms(50);
				CHECK(first->desk == d4);
				CHECK(!n_g->client->flags.shown);

				const struct wlr_box target_rect = n_f->rectangle;
				server.cursor->x = target_rect.x + 1;
				server.cursor->y = target_rect.y + target_rect.height / 2.0;
				tiling_drag_motion();
				CHECK(server.tiling_drag.target_node == n_f);
				CHECK(server.tiling_drag.target_edge != WLR_EDGE_NONE);
				tiling_drag_finish();

				CHECK(n_g->output == first);
				CHECK(n_g->desktop == d4);
				CHECK(n_g->client->flags.shown);
				CHECK(n_g->client->view->scene_tree != NULL && n_g->client->view->scene_tree->node.enabled);
				CHECK(d4->focus == n_g);
			}
			stop_client(client_g);
			pump_ms(100);
		}
		stop_client(client_f);
		pump_ms(100);
	}

	stop_client(client_c);
	stop_client(client_a);
	stop_client(client_b);
	pump_ms(100);

	stop_server();
}

TEST_MAIN(run_tests)
