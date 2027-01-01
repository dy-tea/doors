#include "animation.h"
#include "desktop/snapshot.h"
#include "input/cursor.h"
#include "input/keyboard.h"
#include "ipc/ipc.h"
#include "layout/floating.h"
#include "layout/tree.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/workspace.h"
#include "server.h"
#include "settings/settings.h"
#include "str.h"
#include "test.h"
#include "tiling_drag.h"
#include "transaction.h"
#include "tree.h"
#include "tree_focus.h"
#include "view.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#include <xdg-shell-client-protocol.h>

static char runtime_dir[256];
static char socket_name[64];

static void stop_server(void);
void cursor_motion(struct wl_listener *listener, void *data);
void cursor_button(struct wl_listener *listener, void *data);
static struct wlr_pointer fake_pointer;

static void pointer_motion_to(const double lx, const double ly) {
	const double dx = lx - server.cursor->x;
	const double dy = ly - server.cursor->y;
	struct wlr_pointer_motion_event event = {
		.pointer = &fake_pointer,
		.time_msec = 1,
		.delta_x = dx,
		.delta_y = dy,
		.unaccel_dx = dx,
		.unaccel_dy = dy,
	};
	cursor_motion(NULL, &event);
}

static void pointer_release(void) {
	struct wlr_pointer_button_event event = {
		.pointer = &fake_pointer,
		.time_msec = 1,
		.button = BTN_LEFT,
		.state = WL_POINTER_BUTTON_STATE_RELEASED,
	};
	cursor_button(NULL, &event);
}

static void pointer_press(void) {
	struct wlr_pointer_button_event event = {
		.pointer = &fake_pointer,
		.time_msec = 1,
		.button = BTN_LEFT,
		.state = WL_POINTER_BUTTON_STATE_PRESSED,
	};
	cursor_button(NULL, &event);
}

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

	char *path = test_tmp_path("doors-multimon-XXXXXX");
	if (path == NULL)
		return false;
	if (mkdtemp(path) == NULL) {
		free(path);
		return false;
	}
	snprintf(runtime_dir, sizeof(runtime_dir), "%s", path);
	free(path);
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
	DIR *dir = opendir(runtime_dir);
	if (dir != NULL) {
		struct dirent *entry;
		char path[512];
		while ((entry = readdir(dir)) != NULL) {
			if (streq(entry->d_name, ".") || streq(entry->d_name, ".."))
				continue;
			snprintf(path, sizeof(path), "%s/%s", runtime_dir, entry->d_name);
			unlink(path);
		}
		closedir(dir);
	}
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

static void emulate_real_ms(int ms) {
	struct wl_event_loop *loop = wl_display_get_event_loop(server.wl_display);
	struct timespec start, now;
	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		wl_event_loop_dispatch(loop, 5);
		wl_display_flush_clients(server.wl_display);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 < ms);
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

static struct wl_buffer *create_buffer(struct client_app *app, int width, int height,
		uint32_t color) {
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
		pixels[i] = color;

	struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
	struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
		WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);

	return buffer;
}

struct frame_counter {
	struct wl_surface *surface;
	struct wl_buffer *buffer_b;
	char path[400];
	char trigger_path[400];
	unsigned count;
	bool switched;
};

static const struct wl_callback_listener frame_counter_listener;

static void frame_counter_done(void *data, struct wl_callback *callback, uint32_t time) {
	(void)time;
	wl_callback_destroy(callback);
	struct frame_counter *counter = data;
	counter->count++;
	char tmp[420];
	snprintf(tmp, sizeof(tmp), "%s.tmp", counter->path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) {
		char buf[32];
		int n = snprintf(buf, sizeof(buf), "%u\n", counter->count);
		bool ok = n > 0 && write(fd, buf, (size_t)n) == n;
		close(fd);
		if (ok)
			rename(tmp, counter->path);
		else
			unlink(tmp);
	}
	if (!counter->switched && counter->buffer_b != NULL && access(counter->trigger_path, F_OK) == 0) {
		wl_surface_attach(counter->surface, counter->buffer_b, 0, 0);
		wl_surface_damage_buffer(counter->surface, 0, 0, 320, 200);
		counter->switched = true;
	}
	struct wl_callback *next = wl_surface_frame(counter->surface);
	wl_callback_add_listener(next, &frame_counter_listener, counter);
	wl_surface_commit(counter->surface);
}

static const struct wl_callback_listener frame_counter_listener = {
	.done = frame_counter_done,
};

static unsigned read_frame_count(const char *app_id) {
	char path[512];
	snprintf(path, sizeof(path), "%s/doors-fc-%s", runtime_dir, app_id);
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	char buf[32] = {0};
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	return (unsigned)strtoul(buf, NULL, 10);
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

	struct wl_buffer *buffer = create_buffer(&app, 320, 200, 0xff336699);
	if (buffer == NULL)
		_exit(3);
	window.buffer = buffer;
	struct wl_buffer *buffer_b = create_buffer(&app, 320, 200, 0xffff00ff);

	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, 320, 200);
	wl_surface_commit(surface);

	struct frame_counter counter = {
		.surface = surface,
		.buffer_b = buffer_b,
	};
	snprintf(counter.path, sizeof(counter.path), "%s/doors-fc-%s", runtime_dir, app_id);
	snprintf(counter.trigger_path, sizeof(counter.trigger_path), "%s/doors-redraw-%s", runtime_dir,
		app_id);
	struct wl_callback *frame_cb = wl_surface_frame(surface);
	wl_callback_add_listener(frame_cb, &frame_counter_listener, &counter);
	wl_surface_commit(surface);

	// stay mapped until the test kills this process
	while (wl_display_dispatch(app.display) != -1) {} _exit(0);
}

static int buffer_color_count(struct wlr_buffer *buffer, int width, int height, uint32_t rgb) {
	void *data = NULL;
	uint32_t format = 0;
	size_t stride = 0;
	if (buffer == NULL)
		return -1;
	if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format,
		&stride))
		return -1;

	int count = 0;
	for (int y = 0; y < height; y++) {
		const uint8_t *row = (const uint8_t *)data + (size_t)y * stride;
		for (int x = 0; x < width; x++) {
			uint32_t pixel;
			memcpy(&pixel, row + (size_t)x * 4, sizeof(pixel));
			if ((pixel & 0x00ffffffu) == rgb)
				count++;
		}
	}
	wlr_buffer_end_data_ptr_access(buffer);
	return count;
}

static int snapshot_color_count(const desktop_snapshot_t *snapshot, uint32_t rgb) {
	if (snapshot == NULL || snapshot->buffer == NULL)
		return -1;
	return buffer_color_count(snapshot->buffer, snapshot->width, snapshot->height, rgb);
}

static int overview_row_color_count(size_t row, uint32_t rgb) {
	struct wlr_buffer *buffer = NULL;
	int width = 0, height = 0;
	if (!overview_get_row_buffer(row, &buffer, &width, &height))
		return 0;
	return buffer_color_count(buffer, width, height, rgb);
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

	// desktop roots control visibility and workspace switches
	output_t *root_out = add_output(1280, 720);
	CHECK(root_out != NULL);
	if (root_out != NULL && root_out->desk != NULL) {
		settings.enable_animations = false;
		output_set_focused(root_out);
		char cmd[256];
		snprintf(cmd, sizeof(cmd), "output %s add-desktops r2 r3", root_out->name);
		CHECK(ipc_run_line(cmd));

		desktop_t *rd1 = root_out->desk;
		desktop_t *rd2 = find_desktop_by_name_in_monitor(root_out, "r2");
		desktop_t *rd3 = find_desktop_by_name_in_monitor(root_out, "r3");
		CHECK(rd2 != NULL);
		CHECK(rd3 != NULL);
		if (rd2 != NULL && rd3 != NULL) {
			workspace_switch_to_desktop(rd1->name);
			pump_ms(50);

			pid_t client_one = spawn_client("root-one");
			node_t *n_one = wait_for_node("root-one", 5000);
			CHECK(n_one != NULL);
			pump_ms(150);
			if (n_one != NULL && n_one->client != NULL && n_one->client->view != NULL) {
				CHECK(n_one->desktop == rd1);
				CHECK(n_one->client->flags.shown);
				CHECK(n_one->client->view->scene_tree != NULL && n_one->client->view->scene_tree->node.enabled);
				CHECK(rd1->scene.tile != NULL && rd1->scene.tile->node.enabled);
				CHECK(rd2->scene.tile != NULL && !rd2->scene.tile->node.enabled);
				CHECK(rd3->scene.tile != NULL && !rd3->scene.tile->node.enabled);

				// switching with multiple desktops disables old root and enables new one
				workspace_switch_to_desktop(rd2->name);
				pump_ms(100);
				CHECK(root_out->desk == rd2);
				CHECK(!n_one->client->flags.shown);
				CHECK(rd1->scene.tile != NULL && !rd1->scene.tile->node.enabled);
				CHECK(rd2->scene.tile != NULL && rd2->scene.tile->node.enabled);
				CHECK(rd3->scene.tile != NULL && !rd3->scene.tile->node.enabled);

				pid_t client_two = spawn_client("root-two");
				node_t *n_two = wait_for_node("root-two", 5000);
				CHECK(n_two != NULL);
				pump_ms(100);
				if (n_two != NULL && n_two->client != NULL && n_two->client->view != NULL) {
					CHECK(n_two->desktop == rd2);
					CHECK(n_two->client->flags.shown);
					workspace_switch_to_desktop(rd3->name);
					pump_ms(100);
					CHECK(!n_one->client->flags.shown);
					CHECK(!n_two->client->flags.shown);
					CHECK(!rd1->scene.tile->node.enabled);
					CHECK(!rd2->scene.tile->node.enabled);
					CHECK(rd3->scene.tile->node.enabled);

					workspace_switch_to_desktop(rd1->name);
					pump_ms(100);
					CHECK(n_one->client->flags.shown);
					CHECK(!n_two->client->flags.shown);
					CHECK(rd1->scene.tile->node.enabled);
					CHECK(!rd2->scene.tile->node.enabled);

					// animated switch across an intermediate desktop shows and moves its root
					settings.enable_animations = true;
					animation_set_type_config("workspace_slide", NULL, 400);
					workspace_switch_to_desktop(rd3->name);
					emulate_real_ms(120);
					CHECK(rd1->scene.tile->node.enabled);
					CHECK(rd2->scene.tile->node.enabled);
					CHECK(rd3->scene.tile->node.enabled);
					CHECK(rd1->scene.tile->node.x != 0 || rd1->scene.tile->node.y != 0);
					CHECK(rd2->scene.tile->node.x != 0 || rd2->scene.tile->node.y != 0);
					emulate_real_ms(500);
					CHECK(root_out->desk == rd3);
					CHECK(!n_one->client->flags.shown);
					CHECK(!rd1->scene.tile->node.enabled);
					CHECK(!rd2->scene.tile->node.enabled);
					CHECK(rd3->scene.tile->node.enabled);
					CHECK(rd1->scene.tile->node.x == 0 && rd1->scene.tile->node.y == 0);
					CHECK(rd2->scene.tile->node.x == 0 && rd2->scene.tile->node.y == 0);
					settings.enable_animations = false;
					workspace_switch_to_desktop(rd1->name);
					pump_ms(100);
					CHECK(n_one->client->flags.shown);
				}
				stop_client(client_two);
				pump_ms(100);

				// pinned floating windows keep desktop root enabled on other desktops
				pid_t client_pin = spawn_client("root-pin");
				node_t *n_pin = wait_for_node("root-pin", 5000);
				CHECK(n_pin != NULL);
				if (n_pin != NULL && n_pin->client != NULL && n_pin->client->view != NULL) {
					for (int i = 0; i < 100 && !n_pin->client->view->configured; i++)
						pump_ms(10);
					float_node(root_out, rd1, n_pin, NULL);
					pump_ms(100);
					CHECK(n_pin->client->state == STATE_FLOATING);
					n_pin->sticky = true;
					CHECK(node_is_pinned(n_pin));
					workspace_update_visibility(root_out, rd1);
					CHECK(n_pin->client->flags.shown);

					workspace_switch_to_desktop(rd2->name);
					pump_ms(100);
					CHECK(root_out->desk == rd2);
					CHECK(n_pin->client->flags.shown);
					CHECK(n_pin->client->view->scene_tree->node.enabled);
					CHECK(rd1->scene.floating != NULL && rd1->scene.floating->node.enabled);
					CHECK(!n_one->client->flags.shown);
					CHECK(!n_one->client->view->scene_tree->node.enabled);
					CHECK(rd2->scene.tile->node.enabled);

					// hidden desktops with pinned windows captures both windows and restores state
					desktop_snapshot_t snap_pinned = {0};
					CHECK(desktop_snapshot_capture(root_out, rd1, &snap_pinned));
					// pinned window and hidden tiled window must both be drawn
					CHECK(snapshot_color_count(&snap_pinned, 0x336699) > 70000);
					CHECK(!n_one->client->view->scene_tree->node.enabled);
					CHECK(rd1->scene.floating != NULL && rd1->scene.floating->node.enabled);
					CHECK(rd2->scene.tile->node.enabled);
					desktop_snapshot_destroy(&snap_pinned);

					// animated switch keeps pinned window fixed and restores old root
					workspace_switch_to_desktop(rd1->name);
					pump_ms(100);
					// let pending layout transactions settle so they cannot move the pinned window mid-slide
					for (int waited = 0; transaction_is_pending() && waited < 5000; waited += 10)
						pump_ms(10);
					const int pin_global_x = rd1->scene.floating->node.x + n_pin->client->view->scene_tree->node.x;
					const int pin_global_y = rd1->scene.floating->node.y + n_pin->client->view->scene_tree->node.y;
					settings.enable_animations = true;
					animation_set_type_config("workspace_slide", NULL, 400);
					workspace_switch_to_desktop(rd2->name);
					for (int waited = 0; waited < 500 && rd1->scene.floating->node.y == 0; waited += 10)
						emulate_real_ms(10);
					CHECK(animation_workspace_switch_active(root_out));
					CHECK(rd1->scene.floating->node.x + n_pin->client->view->scene_tree->node.x == pin_global_x);
					CHECK(rd1->scene.floating->node.y + n_pin->client->view->scene_tree->node.y == pin_global_y);
					for (int waited = 0; waited < 2000 &&
						animation_workspace_switch_active(root_out); waited += 10)
						emulate_real_ms(10);
					CHECK(root_out->desk == rd2);
					CHECK(n_pin->client->flags.shown);
					CHECK(n_pin->client->view->scene_tree->node.enabled);
					CHECK(rd1->scene.floating->node.enabled);
					CHECK(rd1->scene.floating->node.x == 0 && rd1->scene.floating->node.y == 0);
					CHECK(rd1->scene.floating->node.x + n_pin->client->view->scene_tree->node.x == pin_global_x);
					CHECK(rd1->scene.floating->node.y + n_pin->client->view->scene_tree->node.y == pin_global_y);
					settings.enable_animations = false;

					workspace_switch_to_desktop(rd1->name);
					pump_ms(100);
					CHECK(n_pin->client->flags.shown);
					CHECK(n_one->client->flags.shown);
					CHECK(rd1->scene.tile->node.enabled);

					n_pin->sticky = false;
				}
				stop_client(client_pin);
				pump_ms(100);

				// special desktop keeps its under desktop root visible while shown
				settings.enable_animations = false;
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);
				CHECK(desktop_special_toggle(root_out, "root-ov"));
				pump_ms(100);
				desktop_t *special = desktop_special_get(root_out, "root-ov");
				CHECK(special != NULL);
				if (special != NULL) {
					CHECK(root_out->desk == special);
					CHECK(root_out->desk_under == rd1);
					CHECK(special->scene.tile != NULL && special->scene.tile->node.enabled);
					CHECK(rd1->scene.tile != NULL && rd1->scene.tile->node.enabled);
					CHECK(n_one->client->flags.shown);

					pid_t client_special = spawn_client("root-special");
					node_t *n_special = wait_for_node("root-special", 5000);
					CHECK(n_special != NULL);
					pump_ms(150);
					if (n_special != NULL && n_special->client != NULL && n_special->client->view != NULL) {
						CHECK(n_special->desktop == special);
						CHECK(n_special->client->flags.shown);
						CHECK(special->scene.tile->node.enabled);
						CHECK(rd1->scene.tile->node.enabled);
						CHECK(n_one->client->flags.shown);

						CHECK(desktop_special_toggle(root_out, "root-ov"));
						pump_ms(100);
						CHECK(root_out->desk == rd1);
						CHECK(root_out->desk_under == NULL);
						CHECK(!special->scene.tile->node.enabled);
						CHECK(rd1->scene.tile->node.enabled);
						CHECK(!n_special->client->flags.shown);
						CHECK(n_one->client->flags.shown);
					}
					stop_client(client_special);
					pump_ms(100);
				}

				// snapshots render one desktop at output size and hide other scene trees
				settings.enable_animations = false;
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);
				CHECK(n_one->client->flags.shown);

				struct wlr_scene_rect *overlay = wlr_scene_rect_create(server.trees[STACK_OVERLAY],
						root_out->width, root_out->height, (float[]){
					1.0f,
					0.0f,
					1.0f,
					1.0f
				});
				CHECK(overlay != NULL);
				if (overlay != NULL) {
					wlr_scene_node_set_position(&overlay->node, root_out->lx, root_out->ly);
					desktop_snapshot_t snap_one = {0};
					CHECK(desktop_snapshot_capture(root_out, rd1, &snap_one));
					CHECK(snap_one.buffer != NULL);
					CHECK(snap_one.width == root_out->width);
					CHECK(snap_one.height == root_out->height);
					CHECK(snapshot_color_count(&snap_one, 0x336699) > 0);
					CHECK(snapshot_color_count(&snap_one, 0xff00ff) == 0);
					CHECK(overlay->node.enabled);
					CHECK(rd1->scene.tile->node.enabled);

					struct wlr_scene_tree *node_parent = wlr_scene_tree_create(&server.scene->tree);
					CHECK(node_parent != NULL);
					if (node_parent != NULL) {
						struct wlr_scene_buffer *snap_node = desktop_snapshot_create_node(node_parent, &snap_one, 320,
							180);
						CHECK(snap_node != NULL);
						if (snap_node != NULL) {
							CHECK(snap_node->dst_width == 320);
							CHECK(snap_node->dst_height == 180);
						}
						wlr_scene_node_destroy(&node_parent->node);
					}
					desktop_snapshot_destroy(&snap_one);
					wlr_scene_node_destroy(&overlay->node);
				}

				// the background layer shows behind the desktop in snapshots
				struct wlr_scene_rect *bg_rect = wlr_scene_rect_create(server.trees[STACK_BG], root_out->width,
						root_out->height, (float[]){
					0.0f,
					1.0f,
					0.0f,
					1.0f
				});
				CHECK(bg_rect != NULL);
				if (bg_rect != NULL) {
					wlr_scene_node_set_position(&bg_rect->node, root_out->lx, root_out->ly);
					desktop_snapshot_t snap_bg = {0};
					CHECK(desktop_snapshot_capture(root_out, rd1, &snap_bg));
					CHECK(snapshot_color_count(&snap_bg, 0x00ff00) > 0);
					CHECK(bg_rect->node.enabled);
					desktop_snapshot_destroy(&snap_bg);
					wlr_scene_node_destroy(&bg_rect->node);
				}

				// a rounded toplevel still shows its client buffer in snapshots
				CHECK(ipc_run_line("config border_radius 8"));
				if (n_one->client->view != NULL)
					CHECK(n_one->client->view->rounded != NULL);
				desktop_snapshot_t snap_round = {0};
				CHECK(desktop_snapshot_capture(root_out, rd1, &snap_round));
				CHECK(snapshot_color_count(&snap_round, 0x336699) > 0);
				desktop_snapshot_destroy(&snap_round);
				CHECK(ipc_run_line("config border_radius 0"));

				// a hidden desktop still captures its own windows, not the active one
				workspace_switch_to_desktop(rd2->name);
				pump_ms(100);
				CHECK(root_out->desk == rd2);
				CHECK(!rd1->scene.tile->node.enabled);
				CHECK(rd2->scene.tile->node.enabled);
				desktop_snapshot_t snap_hidden = {0};
				desktop_snapshot_t snap_active = {0};
				CHECK(desktop_snapshot_capture(root_out, rd1, &snap_hidden));
				CHECK(snapshot_color_count(&snap_hidden, 0x336699) > 0);
				CHECK(!rd1->scene.tile->node.enabled);
				CHECK(desktop_snapshot_capture(root_out, rd2, &snap_active));
				CHECK(snapshot_color_count(&snap_active, 0x336699) == 0);
				CHECK(rd2->scene.tile->node.enabled);
				desktop_snapshot_destroy(&snap_hidden);
				desktop_snapshot_destroy(&snap_active);
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);

				// overview shows a centered stack of desktop snapshots and hides live roots
				CHECK(ipc_run_line("config overview_zoom 0.5"));
				CHECK(settings.overview_zoom == 0.5f);
				CHECK(ipc_run_line("config overview_backdrop_color \"0.1 0.2 0.3 0.4\""));
				CHECK(settings.overview_backdrop_color[0] == 0.1f);
				CHECK(settings.overview_backdrop_color[3] == 0.4f);
				CHECK(overview_open());
				CHECK(overview_is_open());
				CHECK(overview_get_progress() == 1.0);
				CHECK(overview_get_zoom() == 0.5);
				CHECK(streq(overview_get_output_name(), root_out->name));
				const size_t row_count = overview_get_row_count();
				CHECK(row_count == (size_t)wl_list_length(&root_out->desk_list));
				CHECK(!rd1->scene.tile->node.enabled);
				CHECK(!rd2->scene.tile->node.enabled);

				bool saw_active = false;
				for (size_t i = 0; i < row_count; i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					bool row_active = false;
					CHECK(overview_get_row(i, &row_desk, &row_box, &row_active));
					CHECK(row_desk != NULL);
					CHECK(row_box.width == root_out->width / 2);
					CHECK(row_box.height == root_out->height / 2);
					CHECK(row_box.x + row_box.width / 2 == root_out->width / 2);
					if (row_desk == root_out->desk) {
						saw_active = true;
						CHECK(row_active);
						CHECK(row_box.y + row_box.height / 2 == root_out->height / 2);
					} else {
						CHECK(!row_active);
					}
				}
				CHECK(saw_active);

				// a desktop change re-centers the stack and keeps live roots hidden
				workspace_switch_to_desktop(rd2->name);
				pump_ms(50);
				overview_update_output(root_out);
				CHECK(root_out->desk == rd2);
				CHECK(overview_is_open());
				CHECK(!rd2->scene.tile->node.enabled);
				// windows on hidden desktops stay unsuspended so thumbnails update
				CHECK(n_one->client->flags.shown);
				CHECK(!n_one->client->flags.suspended);
				CHECK(n_one->client->view->scene_tree->node.enabled);
				CHECK(!rd1->scene.tile->node.enabled);
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					bool row_active = false;
					CHECK(overview_get_row(i, &row_desk, &row_box, &row_active));
					if (row_desk == rd2) {
						CHECK(row_active);
						CHECK(row_box.y + row_box.height / 2 == root_out->height / 2);
					}
				}

				// zoom change updates row sizes without reopening
				CHECK(ipc_run_line("config overview_zoom 0.25"));
				CHECK(overview_get_zoom() == 0.25);
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
					CHECK(row_box.width == root_out->width / 4);
					CHECK(row_box.height == root_out->height / 4);
				}

				// the refresh timer keeps the overview open and the rows consistent
				pump_ms(150);
				CHECK(overview_is_open());
				CHECK(overview_get_row_count() == row_count);

				// hidden desktops still get frame callbacks while the overview is open
				// The overview refresh timer runs on real time, so wait in real time.
				const unsigned frames_before = read_frame_count("root-one");
				for (int i = 0; i < 100 && read_frame_count("root-one") <= frames_before; i++)
					emulate_real_ms(20);
				CHECK(read_frame_count("root-one") > frames_before);

				// a client redraw with a new buffer appears in the open overview snapshot
				size_t redraw_row = 99;
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					CHECK(overview_get_row(i, &row_desk, NULL, NULL));
					if (row_desk == rd1)
						redraw_row = i;
				}
				CHECK(redraw_row != 99);
				if (redraw_row != 99) {
					CHECK(overview_row_color_count(redraw_row, 0x336699) > 0);
					CHECK(overview_row_color_count(redraw_row, 0xff00ff) == 0);
					char trigger[512];
					snprintf(trigger, sizeof(trigger), "%s/doors-redraw-root-one", runtime_dir);
					int fd = open(trigger, O_WRONLY | O_CREAT, 0600);
					CHECK(fd >= 0);
					if (fd >= 0)
						close(fd);
					int new_pixels = 0;
					for (int i = 0; i < 100 && new_pixels == 0; i++) {
						emulate_real_ms(20);
						new_pixels = overview_row_color_count(redraw_row, 0xff00ff);
					}
					CHECK(new_pixels > 0);
					CHECK(overview_row_color_count(redraw_row, 0x336699) == 0);
					unlink(trigger);
				}

				CHECK(overview_close());
				CHECK(!overview_is_open());
				CHECK(overview_get_progress() == 0.0);
				CHECK(overview_get_row_count() == 0);
				CHECK(rd2->scene.tile->node.enabled);
				CHECK(!rd1->scene.tile->node.enabled);

				CHECK(ipc_run_line("overview toggle"));
				CHECK(overview_is_open());
				CHECK(ipc_run_line("overview status"));
				CHECK(ipc_run_line("overview close"));
				CHECK(!overview_is_open());

				// open/close animation drives progress from output repaint frames
				settings.enable_animations = true;
				animation_set_type_config("overview_open_close", NULL, 200);
				CHECK(overview_open());
				CHECK(overview_is_open());
				CHECK(overview_get_progress() == 0.0);
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
					CHECK(row_box.width == root_out->width);
					CHECK(row_box.height == root_out->height);
				}
				emulate_real_ms(80);
				const double mid_progress = overview_get_progress();
				CHECK(mid_progress > 0.0 && mid_progress < 1.0);
				emulate_real_ms(350);
				CHECK(overview_get_progress() == 1.0);
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
					CHECK(row_box.width == root_out->width / 4);
					CHECK(row_box.height == root_out->height / 4);
				}

				// close animates back, then restores the output
				CHECK(overview_close());
				CHECK(overview_is_open());
				emulate_real_ms(80);
				const double close_progress = overview_get_progress();
				CHECK(close_progress > 0.0 && close_progress < 1.0);
				emulate_real_ms(350);
				CHECK(!overview_is_open());
				CHECK(overview_get_progress() == 0.0);
				CHECK(overview_get_row_count() == 0);
				CHECK(rd2->scene.tile->node.enabled);

				// disabling the animation type mid-open finishes it in place
				CHECK(overview_open());
				emulate_real_ms(60);
				CHECK(overview_get_progress() > 0.0 && overview_get_progress() < 1.0);
				CHECK(animation_type_set_enabled("overview_open_close", false));
				emulate_real_ms(100);
				CHECK(overview_is_open());
				CHECK(overview_get_progress() == 1.0);
				CHECK(animation_type_set_enabled("overview_open_close", true));

				// close, then reopen during the close animation reverses it
				CHECK(overview_close());
				emulate_real_ms(60);
				CHECK(overview_is_open());
				CHECK(overview_get_progress() > 0.0 && overview_get_progress() < 1.0);
				overview_toggle();
				emulate_real_ms(80);
				CHECK(overview_is_open());
				CHECK(overview_get_progress() >= 0.0 && overview_get_progress() <= 1.0);
				emulate_real_ms(350);
				CHECK(overview_is_open());
				CHECK(overview_get_progress() == 1.0);

				// progress gets clamped and the layout follows it
				overview_set_progress(5.0);
				CHECK(overview_get_progress() == 1.0);
				overview_set_progress(-1.0);
				CHECK(overview_get_progress() == 0.0);
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
					CHECK(row_box.width == root_out->width);
					CHECK(row_box.height == root_out->height);
				}
				overview_set_progress(1.0);
				CHECK(overview_get_progress() == 1.0);

				// disabling the type before open or close makes them instant
				animation_set_type_config("overview_open_close", NULL, 200);
				CHECK(animation_type_set_enabled("overview_open_close", false));
				CHECK(overview_close());
				CHECK(!overview_is_open());
				CHECK(overview_open());
				CHECK(overview_get_progress() == 1.0);
				CHECK(overview_close());
				CHECK(!overview_is_open());
				CHECK(animation_type_set_enabled("overview_open_close", true));
				settings.enable_animations = false;

				// overview input mapping, click, drag and desktop scrolling
				CHECK(ipc_run_line("config overview_zoom 0.5"));
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);
				CHECK(root_out->desk == rd1);
				CHECK(overview_open());
				CHECK(overview_get_progress() == 1.0);

				size_t rd1_row = 99, rd2_row = 99;
				struct wlr_box rd1_box = {0}, rd2_box = {0};
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
					if (row_desk == rd1) {
						rd1_row = i;
						rd1_box = row_box;
					}
					if (row_desk == rd2) {
						rd2_row = i;
						rd2_box = row_box;
					}
				}
				CHECK(rd1_row != 99 && rd2_row != 99);

				// output points map to a row and a scaled local point
				overview_hit_t hit = {0};
				CHECK(overview_map_point(root_out, rd1_box.x + rd1_box.width / 2.0,
					rd1_box.y + rd1_box.height / 2.0, &hit));
				CHECK(hit.desktop == rd1);
				CHECK(hit.row == rd1_row);
				CHECK(fabs(hit.x - root_out->width / 2.0) <= 1.0);
				CHECK(fabs(hit.y - root_out->height / 2.0) <= 1.0);
				CHECK(overview_map_point(root_out, rd2_box.x + rd2_box.width / 2.0,
					rd2_box.y + rd2_box.height / 2.0, &hit));
				CHECK(hit.desktop == rd2);
				CHECK(hit.row == rd2_row);
				CHECK(hit.x > 0.0 && hit.x < root_out->width);
				CHECK(!overview_map_point(root_out, 1.0, 1.0, &hit));
				CHECK(hit.desktop == NULL);

				// raw scene hits are bypassed while the overview is open
				const struct wlr_box one_rect = node_current_rect(n_one);
				double sx = 0.0, sy = 0.0;
				struct wlr_surface *surface = NULL;
				CHECK(desktop_type_at(one_rect.x + one_rect.width / 2.0, one_rect.y + one_rect.height / 2.0,
					&surface, &sx, &sy) == NULL);
				CHECK(surface == NULL);

				// window resize edges are blocked while the overview is open
				server.cursor_mode = CURSOR_PASSTHROUGH;
				server.grabbed_view = NULL;
				view_begin_interactive(n_one->client->view, CURSOR_RESIZE, WLR_EDGE_RIGHT);
				CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
				CHECK(server.grabbed_view == NULL);

				// left click on another row closes the overview and switches desktop
				const double rd2_cx = rd2_box.x + rd2_box.width / 2.0;
				const double rd2_cy = rd2_box.y + rd2_box.height / 2.0;
				CHECK(overview_pointer_button(root_out, true, rd2_cx, rd2_cy));
				CHECK(overview_pointer_button(root_out, false, rd2_cx, rd2_cy));
				CHECK(!overview_is_open());
				CHECK(root_out->desk == rd2);
				CHECK(rd2->scene.tile->node.enabled);
				CHECK(!rd1->scene.tile->node.enabled);

				// left click on the active row closes without switching
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);
				CHECK(overview_open());
				CHECK(overview_pointer_button(root_out, true, rd1_box.x + rd1_box.width / 2.0,
					rd1_box.y + rd1_box.height / 2.0));
				CHECK(overview_pointer_button(root_out, false, rd1_box.x + rd1_box.width / 2.0,
					rd1_box.y + rd1_box.height / 2.0));
				CHECK(!overview_is_open());
				CHECK(root_out->desk == rd1);

				// opening the overview cancels an active pointer resize
				view_begin_interactive(n_one->client->view, CURSOR_RESIZE, WLR_EDGE_RIGHT);
				CHECK(server.cursor_mode == CURSOR_RESIZE);
				CHECK(overview_open());
				CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
				CHECK(server.grabbed_view == NULL);
				CHECK(overview_close());

				// left drag moves a window onto another desktop row and leaves no gap behind
				pid_t client_fill = spawn_client("root-fill");
				node_t *n_fill = wait_for_node("root-fill", 5000);
				CHECK(n_fill != NULL);
				// fade animation blocks resize animation below
				for (int waited = 0; n_fill != NULL && (n_fill->client->content_rectangle.width <= 0 ||
					transaction_layout_pending(n_fill)) && waited < 5000; waited += 10)
					pump_ms(10);
				pump_ms(20);
				if (n_fill != NULL && n_fill->client != NULL && n_fill->client->view != NULL) {
					CHECK(n_fill->desktop == rd1);
					CHECK(rd1->root != n_one && rd1->root != n_fill);
					const struct wlr_box drag_rect = node_current_rect(n_one);
					CHECK(overview_open());
					const double win_x = (double)drag_rect.x + drag_rect.width / 2.0 - root_out->lx;
					const double win_y = (double)drag_rect.y + drag_rect.height / 2.0 - root_out->ly;
					const double press_x = rd1_box.x + win_x * rd1_box.width / root_out->width;
					const double press_y = rd1_box.y + win_y * rd1_box.height / root_out->height;

					// a press with small motion is a click, not a drag
					CHECK(overview_pointer_button(root_out, true, press_x, press_y));
					CHECK(overview_pointer_motion(root_out, press_x + 2.0, press_y + 2.0));
					CHECK(!overview_get_highlight(NULL));
					CHECK(overview_pointer_button(root_out, false, press_x + 2.0, press_y + 2.0));
					CHECK(!overview_is_open());
					CHECK(root_out->desk == rd1);
					CHECK(n_one->desktop == rd1);

					CHECK(overview_open());
					settings.enable_animations = true;
					animation_set_type_config("resize", NULL, 800);
					animation_set_type_config("geometry", NULL, 800);
					server.cursor->x = root_out->lx + press_x;
					server.cursor->y = root_out->ly + press_y;
					pointer_motion_to(server.cursor->x, server.cursor->y);
					pointer_press();
					pointer_motion_to(root_out->lx + rd2_cx, root_out->ly + rd2_cy);
					struct wlr_box hint = {0};
					CHECK(overview_get_highlight(&hint));
					CHECK(hint.x == rd2_box.x && hint.y == rd2_box.y);
					CHECK(hint.width == rd2_box.width && hint.height == rd2_box.height);
					// the dragged window is floating and its full-size view is hidden
					// behind the scaled overview drag preview
					CHECK(n_one->client->state == STATE_FLOATING);
					CHECK(server.cursor_mode == CURSOR_TILING_DRAG);
					CHECK(overview_is_drag_active());
					CHECK(!n_one->client->view->scene_tree->node.enabled);
					// the refresh timer must not re-render every row while dragging;
					// only the source row updates after its layout settles
					struct wlr_buffer *row_buf = NULL;
					struct wlr_buffer *other_buf = NULL;
					int row_w = 0, row_h = 0;
					CHECK(overview_get_row_buffer(0, &row_buf, &row_w, &row_h));
					CHECK(row_buf != NULL);
					CHECK(overview_get_row_buffer(1, &other_buf, &row_w, &row_h));
					CHECK(other_buf != NULL);
					struct wlr_buffer *row_buf_mid = row_buf;
					for (int i = 0; i < 40 && row_buf_mid == row_buf; i++) {
						emulate_real_ms(20);
						CHECK(overview_get_row_buffer(0, &row_buf_mid, &row_w, &row_h));
					}
					CHECK(row_buf_mid != NULL && row_buf_mid != row_buf);
					CHECK(animation_is_resizing(n_fill));
					CHECK(overview_is_drag_active());
					struct wlr_buffer *row_buf_after = row_buf_mid;
					for (int i = 0; i < 40 && row_buf_after == row_buf_mid; i++) {
						emulate_real_ms(20);
						CHECK(overview_get_row_buffer(0, &row_buf_after, &row_w, &row_h));
					}
					struct wlr_buffer *other_buf_after = NULL;
					CHECK(row_buf_after != NULL && row_buf_after != row_buf_mid);
					CHECK(animation_is_resizing(n_fill));
					CHECK(overview_get_row_buffer(1, &other_buf_after, &row_w, &row_h));
					CHECK(other_buf_after == other_buf);
					CHECK(overview_is_drag_active());
					pointer_release();
					settings.enable_animations = false;
					animation_set_type_config("resize", NULL, 180);
					animation_set_type_config("geometry", NULL, 180);
					CHECK(!overview_get_highlight(NULL));
					CHECK(!overview_is_drag_active());
					CHECK(overview_is_open());
					CHECK(root_out->desk == rd1);
					CHECK(n_one->client->state == STATE_TILED);
					CHECK(n_one->client->view->scene_tree->node.parent == rd2->scene.tile);
					CHECK(n_one->desktop == rd2);
					CHECK(rd2->root == n_one);
					CHECK(n_fill->desktop == rd1);
					CHECK(rd1->root == n_fill);
					const struct wlr_box fill_rect = node_current_rect(n_fill);
					CHECK(fill_rect.x == one_rect.x && fill_rect.y == one_rect.y);
					CHECK(fill_rect.width == one_rect.width && fill_rect.height == one_rect.height);

					// edge drag in the overview follows the vertical workspace direction
					settings.enable_animations = false;
					settings.workspace_anim_direction = WORKSPACE_ANIM_VERTICAL;
					const struct wlr_box t_rect = node_current_rect(n_fill);
					const double t_x = rd1_box.x + ((double)t_rect.x + t_rect.width / 2.0 - root_out->lx) *
						rd1_box.width / root_out->width;
					const double t_y = rd1_box.y + ((double)t_rect.y + t_rect.height / 2.0 - root_out->ly) *
						rd1_box.height / root_out->height;
					CHECK(overview_pointer_button(root_out, true, t_x, t_y));
					CHECK(overview_pointer_motion(root_out, root_out->width / 2.0, root_out->height - 2.0));
					CHECK(overview_is_drag_active());
					emulate_real_ms(400);
					CHECK(root_out->desk == rd2);
					CHECK(overview_is_open());
					CHECK(overview_pointer_button(root_out, false, root_out->width / 2.0, root_out->height - 2.0));
					CHECK(n_fill->desktop == rd2);
					CHECK(n_fill->client->state == STATE_TILED);
					workspace_switch_to_desktop(rd1->name);
					pump_ms(50);
					overview_update_output(root_out);
				}
				stop_client(client_fill);
				pump_ms(100);

				// floating windows move between overview rows and keep their desktop position
				pid_t client_float = spawn_client("root-float");
				node_t *n_float = wait_for_node("root-float", 5000);
				CHECK(n_float != NULL);
				pump_ms(150);
				if (n_float != NULL && n_float->client != NULL && n_float->client->view != NULL) {
					float_node(root_out, rd1, n_float, NULL);
					pump_ms(100);
					CHECK(n_float->client->state == STATE_FLOATING);
					const struct wlr_box float_rect = node_current_rect(n_float);
					CHECK(overview_open());
					struct wlr_box f_rd1 = {0}, f_rd3 = {0};
					for (size_t i = 0; i < overview_get_row_count(); i++) {
						desktop_t *row_desk = NULL;
						struct wlr_box row_box = {0};
						CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
						if (row_desk == rd1)
							f_rd1 = row_box;
						if (row_desk == rd3)
							f_rd3 = row_box;
					}
					const double f_src_x = f_rd1.x + ((double)float_rect.x + float_rect.width / 2.0 - root_out->lx)
						* f_rd1.width / root_out->width;
					const double f_src_y = f_rd1.y + ((double)float_rect.y + float_rect.height / 2.0 -
						root_out->ly) * f_rd1.height / root_out->height;
					const double f_dst_x = f_rd3.x + f_rd3.width / 2.0;
					const double f_dst_y = f_rd3.y + f_rd3.height / 2.0;
					CHECK(overview_pointer_button(root_out, true, f_src_x, f_src_y));
					CHECK(overview_pointer_motion(root_out, f_dst_x, f_dst_y));
					CHECK(overview_is_drag_active());
					CHECK(server.cursor_mode == CURSOR_TILING_DRAG);
					CHECK(!n_float->client->view->scene_tree->node.enabled);
					const struct wlr_box live_rect = node_current_rect(n_float);
					CHECK(live_rect.x == root_out->lx + f_dst_x - float_rect.width / 2.0 ||
						live_rect.x != float_rect.x || live_rect.y != float_rect.y);
					struct wlr_box float_hint = {0};
					CHECK(overview_get_highlight(&float_hint));
					const int hint_x = f_rd3.x + (int)lround((double)(float_rect.x - root_out->lx) * f_rd3.width /
						root_out->width);
					const int hint_y = f_rd3.y + (int)lround((double)(float_rect.y - root_out->ly) * f_rd3.height /
						root_out->height);
					const int hint_w = (int)lround((double)float_rect.width * f_rd3.width / root_out->width);
					const int hint_h = (int)lround((double)float_rect.height * f_rd3.height / root_out->height);
					CHECK(float_hint.x == hint_x && float_hint.y == hint_y);
					CHECK(float_hint.width == hint_w && float_hint.height == hint_h);
					CHECK(n_float->desktop == rd1);
					CHECK(overview_pointer_button(root_out, false, f_dst_x, f_dst_y));
					CHECK(!overview_is_drag_active());
					CHECK(n_float->desktop == rd3);
					CHECK(n_float->client->state == STATE_FLOATING);
					const struct wlr_box moved_rect = node_current_rect(n_float);
					CHECK(moved_rect.x == float_rect.x && moved_rect.y == float_rect.y);
					CHECK(moved_rect.width == float_rect.width && moved_rect.height == float_rect.height);
					CHECK(n_float->client->view->scene_tree->node.parent == rd3->scene.floating);
					// move it back to rd1 at the source desktop position
					const double f_back_press_x = f_rd3.x + ((double)moved_rect.x + moved_rect.width / 2.0 -
						root_out->lx) * f_rd3.width / root_out->width;
					const double f_back_press_y = f_rd3.y + ((double)moved_rect.y + moved_rect.height / 2.0 -
						root_out->ly) * f_rd3.height / root_out->height;
					CHECK(overview_pointer_button(root_out, true, f_back_press_x, f_back_press_y));
					CHECK(overview_pointer_motion(root_out, f_src_x, f_src_y));
					CHECK(overview_pointer_button(root_out, false, f_src_x, f_src_y));
					CHECK(n_float->desktop == rd1);
					CHECK(n_float->client->state == STATE_FLOATING);
					const struct wlr_box back_rect = node_current_rect(n_float);
					CHECK(back_rect.x == float_rect.x && back_rect.y == float_rect.y);
					CHECK(back_rect.width == float_rect.width && back_rect.height == float_rect.height);

					// edge drag in the overview for floating windows ignores the wrong axis
					settings.workspace_anim_direction = WORKSPACE_ANIM_VERTICAL;
					pump_ms(50);
					struct wlr_box row1 = {0}, row2 = {0};
					for (size_t i = 0; i < overview_get_row_count(); i++) {
						desktop_t *row_desk = NULL;
						struct wlr_box row_box = {0};
						CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
						if (row_desk == rd1)
							row1 = row_box;
						else if (row_desk == rd2)
							row2 = row_box;
					}
					double fx = row1.x + ((double)float_rect.x + float_rect.width / 2.0 - root_out->lx) *
						row1.width / root_out->width;
					double fy = row1.y + ((double)float_rect.y + float_rect.height / 2.0 - root_out->ly) *
						row1.height / root_out->height;
					CHECK(overview_pointer_button(root_out, true, fx, fy));
					CHECK(overview_pointer_motion(root_out, root_out->width - 10.0, row1.y + row1.height / 2.0));
					emulate_real_ms(400);
					CHECK(root_out->desk == rd1);
					CHECK(overview_pointer_button(root_out, false, root_out->width - 10.0,
						row1.y + row1.height / 2.0));
					CHECK(n_float->desktop == rd1);
					CHECK(n_float->client->state == STATE_FLOATING);

					// vertical edge dwell moves the floating window to the next desktop
					const struct wlr_box axis_rect = node_current_rect(n_float);
					CHECK(axis_rect.x == float_rect.x && axis_rect.y == float_rect.y);
					CHECK(axis_rect.width == float_rect.width && axis_rect.height == float_rect.height);
					fx = row1.x + ((double)axis_rect.x + axis_rect.width / 2.0 - root_out->lx) * row1.width /
						root_out->width;
					fy = row1.y + ((double)axis_rect.y + axis_rect.height / 2.0 - root_out->ly) * row1.height /
						root_out->height;
					CHECK(overview_pointer_button(root_out, true, fx, fy));
					CHECK(overview_pointer_motion(root_out, root_out->width / 2.0, root_out->height - 10.0));
					emulate_real_ms(400);
					CHECK(root_out->desk == rd2);
					CHECK(overview_pointer_button(root_out, false, root_out->width / 2.0,
						root_out->height - 10.0));
					CHECK(n_float->desktop == rd2);
					CHECK(n_float->client->state == STATE_FLOATING);
					const struct wlr_box edge_rect = node_current_rect(n_float);
					CHECK(edge_rect.x == float_rect.x && edge_rect.y == float_rect.y);
					CHECK(edge_rect.width == float_rect.width && edge_rect.height == float_rect.height);

					// horizontal workspace direction switches on the left/right edge
					settings.workspace_anim_direction = WORKSPACE_ANIM_HORIZONTAL;
					pump_ms(300);
					row2 = (struct wlr_box){0};
					for (size_t i = 0; i < overview_get_row_count(); i++) {
						desktop_t *row_desk = NULL;
						struct wlr_box row_box = {0};
						CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
						if (row_desk == rd2)
							row2 = row_box;
					}
					server.cursor->x = root_out->lx + row2.x + row2.width / 2.0;
					server.cursor->y = root_out->ly + row2.y + row2.height / 2.0;
					fx = row2.x + ((double)edge_rect.x + edge_rect.width / 2.0 - root_out->lx) * row2.width /
						root_out->width;
					fy = row2.y + ((double)edge_rect.y + edge_rect.height / 2.0 - root_out->ly) * row2.height /
						root_out->height;
					CHECK(overview_pointer_button(root_out, true, fx, fy));
					CHECK(overview_pointer_motion(root_out, root_out->width - 10.0, row2.y + row2.height / 2.0));
					emulate_real_ms(400);
					CHECK(root_out->desk == rd3);
					CHECK(overview_pointer_button(root_out, false, root_out->width - 10.0,
						row2.y + row2.height / 2.0));
					CHECK(n_float->desktop == rd3);
					CHECK(n_float->client->state == STATE_FLOATING);
					settings.workspace_anim_direction = WORKSPACE_ANIM_VERTICAL;
					workspace_switch_to_desktop(rd1->name);
					pump_ms(50);
					overview_update_output(root_out);
				}
				stop_client(client_float);
				pump_ms(100);

				// wheel scroll changes the active desktop and keeps the overview open
				CHECK(overview_pointer_axis(root_out, WL_POINTER_AXIS_VERTICAL_SCROLL,
					WL_POINTER_AXIS_SOURCE_WHEEL, 1.0));
				CHECK(root_out->desk == rd2);
				CHECK(overview_is_open());
				CHECK(overview_pointer_axis(root_out, WL_POINTER_AXIS_VERTICAL_SCROLL,
					WL_POINTER_AXIS_SOURCE_WHEEL, -1.0));
				CHECK(root_out->desk == rd1);
				CHECK(overview_is_open());

				// two-finger drag needs enough motion before it changes desktop
				CHECK(overview_pointer_axis(root_out, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
					WL_POINTER_AXIS_SOURCE_FINGER, 15.0));
				CHECK(root_out->desk == rd1);
				CHECK(overview_pointer_axis(root_out, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
					WL_POINTER_AXIS_SOURCE_FINGER, 30.0));
				CHECK(root_out->desk == rd2);
				CHECK(overview_is_open());

				// switching with animations slides the row stack
				settings.enable_animations = true;
				animation_set_type_config("workspace_slide", NULL, 200);
				CHECK(overview_pointer_axis(root_out, WL_POINTER_AXIS_VERTICAL_SCROLL,
					WL_POINTER_AXIS_SOURCE_WHEEL, -1.0));
				CHECK(root_out->desk == rd1);
				emulate_real_ms(80);
				bool rd1_centered_mid = false;
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
					if (row_desk == rd1)
						rd1_centered_mid = row_box.y + row_box.height / 2 == root_out->height / 2;
				}
				CHECK(!rd1_centered_mid);
				emulate_real_ms(350);
				bool rd1_centered_end = false;
				for (size_t i = 0; i < overview_get_row_count(); i++) {
					desktop_t *row_desk = NULL;
					struct wlr_box row_box = {0};
					CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
					if (row_desk == rd1)
						rd1_centered_end = row_box.y + row_box.height / 2 == root_out->height / 2;
				}
				CHECK(rd1_centered_end);
				settings.enable_animations = false;
				workspace_switch_to_desktop(rd2->name);
				pump_ms(50);
				overview_update_output(root_out);
				CHECK(root_out->desk == rd2);

				// axis input is ignored while the overview is closed
				CHECK(overview_close());
				CHECK(!overview_is_open());
				CHECK(!overview_pointer_axis(root_out, WL_POINTER_AXIS_VERTICAL_SCROLL,
					WL_POINTER_AXIS_SOURCE_WHEEL, 1.0));
				CHECK(root_out->desk == rd2);
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);

				// dropping on a window in another desktop splits that window
				workspace_switch_to_desktop(rd3->name);
				pump_ms(100);
				pid_t client_swap = spawn_client("root-swap");
				node_t *n_swap = wait_for_node("root-swap", 5000);
				CHECK(n_swap != NULL);
				pump_ms(150);
				if (n_swap != NULL && n_swap->client != NULL && n_swap->client->view != NULL) {
					CHECK(n_swap->desktop == rd3);
					workspace_switch_to_desktop(rd2->name);
					pump_ms(100);
					CHECK(root_out->desk == rd2);
					CHECK(overview_open());
					struct wlr_box rd2_row_box = {0}, rd3_row_box = {0};
					for (size_t i = 0; i < overview_get_row_count(); i++) {
						desktop_t *row_desk = NULL;
						struct wlr_box row_box = {0};
						CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
						if (row_desk == rd2)
							rd2_row_box = row_box;
						if (row_desk == rd3)
							rd3_row_box = row_box;
					}
					const struct wlr_box one_box = node_current_rect(n_one);
					const struct wlr_box swap_box = node_current_rect(n_swap);
					const double src_x = rd2_row_box.x + ((double)one_box.x + one_box.width / 2.0 - root_out->lx) *
						rd2_row_box.width / root_out->width;
					const double src_y = rd2_row_box.y + ((double)one_box.y + one_box.height / 2.0 - root_out->ly)
						* rd2_row_box.height / root_out->height;
					const double dst_x = rd3_row_box.x + ((double)swap_box.x + swap_box.width / 2.0 - root_out->lx)
						* rd3_row_box.width / root_out->width;
					const double dst_y = rd3_row_box.y + ((double)swap_box.y + swap_box.height / 2.0 -
						root_out->ly) * rd3_row_box.height / root_out->height;
					CHECK(overview_pointer_button(root_out, true, src_x, src_y));
					CHECK(overview_pointer_motion(root_out, dst_x, dst_y));
					struct wlr_box row_hint = {0};
					CHECK(overview_get_highlight(&row_hint));
					const enum wlr_edges split = tiling_drag_drop_edge(n_swap, swap_box.x + swap_box.width / 2.0,
						swap_box.y + swap_box.height / 2.0);
					const struct wlr_box split_rect = tiling_drag_split_rect(n_swap, split);
					const int hint_x = rd3_row_box.x + (int)lround((double)(split_rect.x - root_out->lx) *
						rd3_row_box.width / root_out->width);
					const int hint_y = rd3_row_box.y + (int)lround((double)(split_rect.y - root_out->ly) *
						rd3_row_box.height / root_out->height);
					const int hint_w = (int)lround((double)split_rect.width * rd3_row_box.width / root_out->width);
					const int hint_h = (int)lround((double)split_rect.height * rd3_row_box.height /
						root_out->height);
					CHECK(row_hint.x == hint_x && row_hint.y == hint_y);
					CHECK(row_hint.width == hint_w && row_hint.height == hint_h);
					CHECK(overview_pointer_button(root_out, false, dst_x, dst_y));
					CHECK(!overview_get_highlight(NULL));
					// a normal split move keeps both windows on the target desktop
					CHECK(n_one->desktop == rd3);
					CHECK(n_swap->desktop == rd3);
					CHECK(n_one->client != NULL && streq(n_one->client->app_id, "root-one"));
					CHECK(n_swap->client != NULL && streq(n_swap->client->app_id, "root-swap"));
					CHECK(n_one->client->view->scene_tree->node.parent == rd3->scene.tile);
					CHECK(n_swap->client->view->scene_tree->node.parent == rd3->scene.tile);
					CHECK(overview_is_open());
					CHECK(overview_close());
				}
				stop_client(client_swap);
				pump_ms(100);
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);

				settings.overview_zoom = 0.75f;
				settings.overview_backdrop_color[0] = 0.04f;
				settings.overview_backdrop_color[1] = 0.04f;
				settings.overview_backdrop_color[2] = 0.06f;
				settings.overview_backdrop_color[3] = 0.75f;

				// removing the active desktop enables the replacement root
				settings.enable_animations = false;
				workspace_switch_to_desktop(rd1->name);
				pump_ms(100);
				snprintf(cmd, sizeof(cmd), "output %s add-desktops r4", root_out->name);
				CHECK(ipc_run_line(cmd));
				desktop_t *rd4 = find_desktop_by_name_in_monitor(root_out, "r4");
				CHECK(rd4 != NULL);
				if (rd4 != NULL) {
					workspace_switch_to_desktop(rd4->name);
					pump_ms(100);
					CHECK(root_out->desk == rd4);
					CHECK(rd4->scene.tile->node.enabled);
					CHECK(workspace_delete_desktop(rd4));
					pump_ms(50);
					CHECK(root_out->desk != NULL && root_out->desk != rd4);
					if (root_out->desk != NULL && root_out->desk->scene.tile != NULL)
						CHECK(root_out->desk->scene.tile->node.enabled);
				}
			}
			stop_client(client_one);
			pump_ms(100);
		}
	}

	// snapshot capture pool supports more live snapshots than one swapchain provides
	output_t *pool_out = add_output(1280, 720);
	CHECK(pool_out != NULL);
	if (pool_out != NULL && pool_out->desk != NULL) {
		settings.enable_animations = false;
		output_set_focused(pool_out);
		char pool_cmd[256];
		snprintf(pool_cmd, sizeof(pool_cmd), "output %s add-desktops p2 p3 p4 p5 p6 p7 p8 p9",
			pool_out->name);
		CHECK(ipc_run_line(pool_cmd));
		CHECK(wl_list_length(&pool_out->desk_list) == 9);

		desktop_snapshot_t snaps[9] = {0};
		desktop_t *pd;
		int idx = 0;
		wl_list_for_each(pd, &pool_out->desk_list, link) {
			if (idx < 9)
				CHECK(desktop_snapshot_capture(pool_out, pd, &snaps[idx]));
			idx++;
		}
		CHECK(idx == 9);
		for (int i = 0; i < 9; i++) {
			CHECK(snaps[i].buffer != NULL);
			CHECK(snaps[i].width == pool_out->width && snaps[i].height == pool_out->height);
			desktop_snapshot_destroy(&snaps[i]);
		}

		// returned capture outputs are reused for later captures
		wl_list_for_each(pd, &pool_out->desk_list, link) {
			desktop_snapshot_t snap = {0};
			CHECK(desktop_snapshot_capture(pool_out, pd, &snap));
			CHECK(snap.buffer != NULL);
			desktop_snapshot_destroy(&snap);
		}

		// the overview holds one snapshot per row and refreshes them over time
		CHECK(overview_open());
		CHECK(overview_get_row_count() == 9);
		for (size_t i = 0; i < overview_get_row_count(); i++) {
			struct wlr_buffer *buf = NULL;
			int bw = 0, bh = 0;
			CHECK(overview_get_row_buffer(i, &buf, &bw, &bh));
			CHECK(buf != NULL);
		}
		emulate_real_ms(250);
		for (size_t i = 0; i < overview_get_row_count(); i++) {
			struct wlr_buffer *buf = NULL;
			int bw = 0, bh = 0;
			CHECK(overview_get_row_buffer(i, &buf, &bw, &bh));
			CHECK(buf != NULL);
		}
		CHECK(overview_close());
		CHECK(!overview_is_open());
	}

	// scroller keeps remaining columns in place when a column before the camera is removed
	output_t *scroll_out = add_output(1280, 720);
	CHECK(scroll_out != NULL);
	if (scroll_out != NULL && scroll_out->desk != NULL) {
		settings.enable_animations = false;
		output_set_focused(scroll_out);
		desktop_t *sd = scroll_out->desk;
		workspace_switch_to_desktop(sd->name);
		CHECK(ipc_run_line("layout scroller default_column_width 0.33"));
		CHECK(ipc_run_line("desktop -l scroller"));
		CHECK(sd->layout == LAYOUT_SCROLLER);

		// map one at a time so the scroller columns stay in spawn order
		pid_t client_sa = spawn_client("scroll-a");
		node_t *n_sa = wait_for_node("scroll-a", 5000);
		pid_t client_sb = spawn_client("scroll-b");
		node_t *n_sb = wait_for_node("scroll-b", 5000);
		pid_t client_sc = spawn_client("scroll-c");
		node_t *n_sc = wait_for_node("scroll-c", 5000);
		CHECK(n_sa != NULL && n_sb != NULL && n_sc != NULL);
		pump_ms(150);
		if (n_sa != NULL && n_sb != NULL && n_sc != NULL && n_sa->client != NULL && n_sb->client != NULL &&
				n_sc->client != NULL && n_sa->client->view != NULL && n_sb->client->view != NULL &&
				n_sc->client->view != NULL) {
			focus_node(scroll_out, sd, n_sc);
			pump_ms(100);
			float_node(scroll_out, sd, n_sb, NULL);
			pump_ms(100);
			CHECK(n_sb->client->state == STATE_FLOATING);
			const struct wlr_box ra = node_current_rect(n_sa);
			const struct wlr_box rc = node_current_rect(n_sc);
			CHECK(ra.x - scroll_out->lx < 40);
			CHECK(rc.x >= ra.x + ra.width);
			CHECK(rc.x - (ra.x + ra.width) < 40);

			// scroller drag hint uses the column slot, not a tree split of the target
			const struct wlr_box sa_start = node_current_rect(n_sa);
			const struct wlr_box sc_target = node_current_rect(n_sc);
			server.cursor->x = sa_start.x + sa_start.width / 2.0;
			server.cursor->y = sa_start.y + sa_start.height / 2.0;
			tiling_drag_begin(n_sa);
			server.cursor->x = sc_target.x + sc_target.width + 5.0;
			server.cursor->y = sc_target.y + sc_target.height / 2.0;
			tiling_drag_motion();
			CHECK(server.tiling_drag.target_node == n_sc);
			CHECK(server.tiling_drag.target_edge == WLR_EDGE_RIGHT);
			CHECK(server.tiling_drag.indicator != NULL);
			const struct wlr_box sc_now = node_current_rect(n_sc);
			if (server.tiling_drag.indicator != NULL) {
				const struct wlr_box hint = {
					.x = server.tiling_drag.indicator->node.x,
					.y = server.tiling_drag.indicator->node.y,
					.width = server.tiling_drag.indicator->width,
					.height = server.tiling_drag.indicator->height,
				};
				CHECK(server.tiling_drag.indicator->node.enabled);
				CHECK(hint.x >= sc_now.x + sc_now.width);
				CHECK(hint.width > sc_now.width / 2);
				CHECK(hint.height > sc_now.height / 2);
				const struct wlr_box area = desktop_usable_area(scroll_out, sd);
				CHECK(hint.width < area.width && hint.height < area.height);
			}
			tiling_drag_finish();
			CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
			CHECK(n_sa->desktop == sd && n_sc->desktop == sd);
			CHECK(n_sa->client->state == STATE_TILED && n_sc->client->state == STATE_TILED);
			pump_ms(50);
			const struct wlr_box sc_after = node_current_rect(n_sc);
			const struct wlr_box sa_after = node_current_rect(n_sa);
			CHECK(sa_after.x >= sc_after.x);

			// scroller drag hint uses a tile slot inside the target column
			server.cursor->x = sa_after.x + sa_after.width / 2.0;
			server.cursor->y = sa_after.y + sa_after.height / 2.0;
			tiling_drag_begin(n_sa);
			server.cursor->x = sc_after.x + sc_after.width / 2.0;
			server.cursor->y = sc_after.y + sc_after.height * 0.75;
			tiling_drag_motion();
			CHECK(server.tiling_drag.target_node == n_sc);
			CHECK(server.tiling_drag.target_edge == WLR_EDGE_BOTTOM);
			CHECK(server.tiling_drag.indicator != NULL);
			const struct wlr_box sc_now2 = node_current_rect(n_sc);
			if (server.tiling_drag.indicator != NULL) {
				const struct wlr_box hint = {
					.x = server.tiling_drag.indicator->node.x,
					.y = server.tiling_drag.indicator->node.y,
					.width = server.tiling_drag.indicator->width,
					.height = server.tiling_drag.indicator->height,
				};
				CHECK(server.tiling_drag.indicator->node.enabled);
				const struct wlr_box area2 = desktop_usable_area(scroll_out, sd);
				CHECK(hint.width >= sc_now2.width && hint.width < area2.width / 2);
				CHECK(hint.height > 0 && hint.height <= sc_now2.height / 2 + 1);
				CHECK(hint.y >= sc_now2.y + sc_now2.height / 2 - 1);
			}
			tiling_drag_finish();
			CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
			pump_ms(50);
			const struct wlr_box sc_stack = node_current_rect(n_sc);
			const struct wlr_box sa_stack = node_current_rect(n_sa);
			CHECK(sa_stack.x == sc_stack.x);
			CHECK(sa_stack.y >= sc_stack.y + sc_stack.height);
		}
		stop_client(client_sa);
		stop_client(client_sb);
		stop_client(client_sc);
		pump_ms(100);
	}

	// resized scroller column keeps focused toplevel on screen
	output_t *fit_out = add_output(1280, 720);
	CHECK(fit_out != NULL);
	if (fit_out != NULL && fit_out->desk != NULL) {
		settings.enable_animations = false;
		output_set_focused(fit_out);
		desktop_t *fd = fit_out->desk;
		workspace_switch_to_desktop(fd->name);
		CHECK(ipc_run_line("layout scroller default_column_width 0.5"));
		CHECK(ipc_run_line("desktop -l scroller"));
		pid_t fa = spawn_client("fit-a");
		node_t *n_fa = wait_for_node("fit-a", 5000);
		pid_t fb = spawn_client("fit-b");
		node_t *n_fb = wait_for_node("fit-b", 5000);
		pid_t fc = spawn_client("fit-c");
		node_t *n_fc = wait_for_node("fit-c", 5000);
		CHECK(n_fa != NULL && n_fb != NULL && n_fc != NULL);
		pump_ms(150);
		if (n_fa != NULL && n_fb != NULL && n_fc != NULL && n_fa->client != NULL && n_fb->client != NULL &&
				n_fc->client != NULL) {
			const struct wlr_box out_box = fit_out->rectangle;
			const struct wlr_box area = desktop_usable_area(fit_out, fd);
			const int gap = compute_window_gap(fd);

			// focusing to the right after a full width column shows the next toplevel
			focus_node(fit_out, fd, n_fa);
			pump_ms(100);
			CHECK(ipc_run_line("layout scroller toggle_full_width"));
			pump_ms(50);
			focus_dir(DIR_EAST);
			pump_ms(100);
			CHECK(fd->focus == n_fb);
			struct wlr_box rb = node_current_rect(n_fb);
			CHECK(rb.x >= out_box.x && rb.x + rb.width <= out_box.x + out_box.width);

			// making the focused right-hand toplevel full width keeps it on screen
			CHECK(ipc_run_line("layout scroller toggle_full_width"));
			pump_ms(100);
			rb = node_current_rect(n_fb);
			CHECK(rb.x >= out_box.x && rb.x + rb.width <= out_box.x + out_box.width);
			CHECK(rb.x - area.x >= gap - 1);

			// and so does moving focus to the right from it
			focus_dir(DIR_EAST);
			pump_ms(100);
			CHECK(fd->focus == n_fc);
			struct wlr_box rc = node_current_rect(n_fc);
			CHECK(rc.x >= out_box.x && rc.x + rc.width <= out_box.x + out_box.width);
		}
		stop_client(fa);
		stop_client(fb);
		stop_client(fc);
		pump_ms(100);
	}

	// drop plans share preview and drop rules for tiled, empty and overview targets
	output_t *plan_out = add_output(1280, 720);
	CHECK(plan_out != NULL);
	if (plan_out != NULL && plan_out->desk != NULL) {
		settings.enable_animations = false;
		output_set_focused(plan_out);
		char plan_cmd[256];
		snprintf(plan_cmd, sizeof(plan_cmd), "output %s add-desktops plan-empty", plan_out->name);
		CHECK(ipc_run_line(plan_cmd));
		desktop_t *pd1 = plan_out->desk;
		desktop_t *pd2 = find_desktop_by_name_in_monitor(plan_out, "plan-empty");
		CHECK(pd2 != NULL);
		workspace_switch_to_desktop(pd1->name);
		CHECK(ipc_run_line("desktop -l tiled"));

		pid_t client_pa = spawn_client("plan-a");
		pid_t client_pb = spawn_client("plan-b");
		pid_t client_pc = spawn_client("plan-c");
		node_t *n_pa = wait_for_node("plan-a", 5000);
		node_t *n_pb = wait_for_node("plan-b", 5000);
		node_t *n_pc = wait_for_node("plan-c", 5000);
		CHECK(n_pa != NULL && n_pb != NULL && n_pc != NULL);
		pump_ms(150);
		if (n_pa != NULL && n_pb != NULL && n_pc != NULL && n_pa->client != NULL && n_pb->client != NULL &&
				n_pc->client != NULL && pd2 != NULL) {
			CHECK(n_pa->desktop == pd1 && n_pb->desktop == pd1 && n_pc->desktop == pd1);

			// an empty desktop resolves to its usable area
			tiling_drag_drop_plan_t plan = {0};
			CHECK(tiling_drag_resolve_drop(pd2, plan_out, plan_out->lx + plan_out->width / 2.0,
				plan_out->ly + plan_out->height / 2.0, n_pa, false, &plan));
			CHECK(plan.kind == TILING_DRAG_DROP_DESKTOP);
			CHECK(plan.desktop == pd2 && plan.target == NULL);
			const struct wlr_box empty_area = desktop_usable_area(plan_out, pd2);
			CHECK(plan.hint.x == empty_area.x && plan.hint.y == empty_area.y);
			CHECK(plan.hint.width == empty_area.width && plan.hint.height == empty_area.height);

			// a tiled drag on empty space hints the closest leaf split, not the whole desktop
			const struct wlr_box pa_rect = node_current_rect(n_pa);
			server.cursor->x = pa_rect.x + pa_rect.width / 2.0;
			server.cursor->y = pa_rect.y + pa_rect.height / 2.0;
			tiling_drag_begin(n_pa);
			server.cursor->x = plan_out->lx + 1.0;
			server.cursor->y = plan_out->ly + 1.0;
			tiling_drag_motion();
			CHECK(server.tiling_drag.target_node != NULL);
			CHECK(server.tiling_drag.target_node != n_pa);
			CHECK(server.tiling_drag.target_desktop == NULL);
			if (server.tiling_drag.target_node != NULL) {
				const struct wlr_box split = tiling_drag_split_rect(server.tiling_drag.target_node,
					server.tiling_drag.target_edge);
				const struct wlr_box area = desktop_usable_area(plan_out, pd1);
				CHECK(server.tiling_drag.indicator != NULL);
				if (server.tiling_drag.indicator != NULL) {
					CHECK(server.tiling_drag.indicator->node.enabled);
					CHECK(server.tiling_drag.indicator->node.x == split.x);
					CHECK(server.tiling_drag.indicator->node.y == split.y);
					CHECK(server.tiling_drag.indicator->width == split.width);
					CHECK(server.tiling_drag.indicator->height == split.height);
					CHECK(server.tiling_drag.indicator->width != area.width ||
						server.tiling_drag.indicator->height != area.height);
				}
			}
			tiling_drag_abort();
			pump_ms(50);

			// overview drag shows a split hint on a non-empty row without a hovered window
			CHECK(overview_open());
			struct wlr_box p_row1 = {0}, p_row2 = {0};
			for (size_t i = 0; i < overview_get_row_count(); i++) {
				desktop_t *row_desk = NULL;
				struct wlr_box row_box = {0};
				CHECK(overview_get_row(i, &row_desk, &row_box, NULL));
				if (row_desk == pd1)
					p_row1 = row_box;
				else if (row_desk == pd2)
					p_row2 = row_box;
			}
			CHECK(p_row1.width > 0 && p_row2.width > 0);
			const struct wlr_box pa_now = node_current_rect(n_pa);
			const double p_press_x = p_row1.x + ((double)pa_now.x + pa_now.width / 2.0 - plan_out->lx) *
				p_row1.width / plan_out->width;
			const double p_press_y = p_row1.y + ((double)pa_now.y + pa_now.height / 2.0 - plan_out->ly) *
				p_row1.height / plan_out->height;
			CHECK(overview_pointer_button(plan_out, true, p_press_x, p_press_y));
			const double p_corner_x = p_row1.x + (double)p_row1.width / plan_out->width;
			const double p_corner_y = p_row1.y + (double)p_row1.height / plan_out->height;
			CHECK(overview_pointer_motion(plan_out, p_corner_x, p_corner_y));
			CHECK(server.tiling_drag.target_node != NULL);
			CHECK(server.tiling_drag.target_node != n_pa);
			if (server.tiling_drag.target_node != NULL) {
				const struct wlr_box split = tiling_drag_split_rect(server.tiling_drag.target_node,
					server.tiling_drag.target_edge);
				const int hint_x = p_row1.x + (int)lround((double)(split.x - plan_out->lx) * p_row1.width /
					plan_out->width);
				const int hint_y = p_row1.y + (int)lround((double)(split.y - plan_out->ly) * p_row1.height /
					plan_out->height);
				const int hint_w = (int)lround((double)split.width * p_row1.width / plan_out->width);
				const int hint_h = (int)lround((double)split.height * p_row1.height / plan_out->height);
				struct wlr_box got = {0};
				CHECK(overview_get_highlight(&got));
				CHECK(got.x == hint_x && got.y == hint_y);
				CHECK(got.width == hint_w && got.height == hint_h);
			}

			// overview drop on the empty row resolves to its usable area and places the tile
			const double p_drop_x = p_row2.x + p_row2.width / 2.0;
			const double p_drop_y = p_row2.y + p_row2.height / 2.0;
			CHECK(overview_pointer_motion(plan_out, p_drop_x, p_drop_y));
			CHECK(server.tiling_drag.target_node == NULL);
			CHECK(server.tiling_drag.target_desktop == pd2);
			struct wlr_box empty_hint = {0};
			CHECK(overview_get_highlight(&empty_hint));
			const struct wlr_box area2 = desktop_usable_area(plan_out, pd2);
			const int ex = p_row2.x + (int)lround((double)(area2.x - plan_out->lx) * p_row2.width /
				plan_out->width);
			const int ey = p_row2.y + (int)lround((double)(area2.y - plan_out->ly) * p_row2.height /
				plan_out->height);
			const int ew = (int)lround((double)area2.width * p_row2.width / plan_out->width);
			const int eh = (int)lround((double)area2.height * p_row2.height / plan_out->height);
			CHECK(empty_hint.x == ex && empty_hint.y == ey);
			CHECK(empty_hint.width == ew && empty_hint.height == eh);
			CHECK(overview_pointer_button(plan_out, false, p_drop_x, p_drop_y));
			CHECK(n_pa->desktop == pd2);
			CHECK(n_pa->client->state == STATE_TILED);
			CHECK(pd2->root == n_pa);
			CHECK(overview_close());
		}
		stop_client(client_pa);
		stop_client(client_pb);
		stop_client(client_pc);
		pump_ms(100);
	}

	// realistic pointer events drive edge workspace switching and resize animations
	output_t *edge_out = add_output(1280, 720);
	CHECK(edge_out != NULL);
	if (edge_out != NULL && edge_out->desk != NULL) {
		settings.enable_animations = false;
		output_set_focused(edge_out);
		char edge_cmd[256];
		snprintf(edge_cmd, sizeof(edge_cmd), "output %s add-desktops edge2 edge3", edge_out->name);
		CHECK(ipc_run_line(edge_cmd));
		desktop_t *e1 = edge_out->desk;
		desktop_t *e2 = find_desktop_by_name_in_monitor(edge_out, "edge2");
		desktop_t *e3 = find_desktop_by_name_in_monitor(edge_out, "edge3");
		CHECK(e2 != NULL && e3 != NULL);
		workspace_switch_to_desktop(e1->name);
		pump_ms(50);

		pid_t client_edge = spawn_client("edge-move");
		node_t *n_edge = wait_for_node("edge-move", 5000);
		CHECK(n_edge != NULL);
		pump_ms(150);
		if (n_edge != NULL && n_edge->client != NULL && n_edge->client->view != NULL) {
			for (int i = 0; i < 100 && n_edge->rectangle.width == 0; i++)
				pump_ms(10);
			CHECK(n_edge->desktop == e1);
			CHECK(n_edge->client->state == STATE_TILED);

			const struct wlr_box start = node_current_rect(n_edge);
			double cx = start.x + start.width / 2.0;
			double cy = start.y + start.height / 2.0;
			// relative pointer devices can overshoot the layout edge
			double edge_x = edge_out->lx + edge_out->width + 120.0;
			double edge_y = edge_out->ly + edge_out->height / 2.0;

			// normal drags do not switch desktops at output edges; edge switching is overview-only
			server.cursor->x = cx;
			server.cursor->y = cy;
			tiling_drag_begin(n_edge);
			pointer_motion_to(cx + 10.0, cy + 10.0);
			CHECK(server.tiling_drag.threshold_reached);
			CHECK(server.tiling_drag.picked);
			CHECK(n_edge->client->state == STATE_FLOATING);
			// an active pointer constraint must not block tiled drag motion
			struct wlr_pointer_constraint_v1 fake_constraint = {0};
			fake_constraint.type = WLR_POINTER_CONSTRAINT_V1_LOCKED;
			fake_constraint.surface = server.seat->pointer_state.focused_surface;
			server.active_pointer_constraint = &fake_constraint;
			desktop_t *before_edge = edge_out->desk;
			settings.workspace_anim_direction = WORKSPACE_ANIM_VERTICAL;
			pointer_motion_to((double)edge_out->lx + edge_out->width / 2.0, edge_y);
			server.active_pointer_constraint = NULL;
			emulate_real_ms(400);
			CHECK(edge_out->desk == before_edge);
			CHECK(n_edge->desktop == before_edge);
			settings.workspace_anim_direction = WORKSPACE_ANIM_HORIZONTAL;
			pointer_motion_to(edge_x, edge_y);
			emulate_real_ms(400);
			CHECK(edge_out->desk == before_edge);
			CHECK(n_edge->desktop == before_edge);
			settings.workspace_anim_direction = WORKSPACE_ANIM_VERTICAL;
			pointer_release();
			CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
			CHECK(n_edge->client->state == STATE_TILED);
			CHECK(n_edge->desktop == before_edge);
			emulate_real_ms(400);

			// resize animation stays active through pickup and drop, then settles
			settings.enable_animations = true;
			const struct wlr_box resize_start = node_current_rect(n_edge);
			cx = resize_start.x + resize_start.width / 2.0;
			cy = resize_start.y + resize_start.height / 2.0;
			server.cursor->x = cx;
			server.cursor->y = cy;
			tiling_drag_begin(n_edge);
			pointer_motion_to(cx + 10.0, cy + 10.0);
			CHECK(server.tiling_drag.picked);
			emulate_real_ms(30);
			// dragging follows the pointer at once without a pickup animation
			CHECK(!animation_is_resizing(n_edge));
			pointer_motion_to(cx + 40.0, cy + 30.0);
			emulate_real_ms(30);
			CHECK(!animation_is_resizing(n_edge));
			pointer_release();
			CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
			CHECK(n_edge->client->state == STATE_TILED);
			// the drop still animates from the floating rectangle once the client
			// acknowledges the new size, which can take a moment on a busy runner
			for (int i = 0; i < 100 && !animation_is_resizing(n_edge); i++)
				emulate_real_ms(10);
			CHECK(animation_is_resizing(n_edge));
			emulate_real_ms(550);
			CHECK(!animation_is_resizing(n_edge));

			// a normal floating move does not switch desktop at the edge either
			settings.enable_animations = false;
			settings.workspace_anim_direction = WORKSPACE_ANIM_HORIZONTAL;
			float_node(edge_out, n_edge->desktop, n_edge, NULL);
			pump_ms(100);
			CHECK(n_edge->client->state == STATE_FLOATING);
			const struct wlr_box move_start = node_current_rect(n_edge);
			double mx = move_start.x + move_start.width / 2.0;
			double my = move_start.y + move_start.height / 2.0;
			server.cursor->x = mx;
			server.cursor->y = my;
			view_begin_interactive(n_edge->client->view, CURSOR_MOVE, 0);
			CHECK(server.cursor_mode == CURSOR_MOVE);
			desktop_t *before_move_edge = edge_out->desk;
			pointer_motion_to(mx + 10.0, my + 10.0);
			pointer_motion_to(edge_x, edge_y);
			emulate_real_ms(400);
			CHECK(edge_out->desk == before_move_edge);
			CHECK(n_edge->desktop == before_move_edge);
			CHECK(server.cursor_mode == CURSOR_MOVE);
			pointer_release();
			CHECK(server.cursor_mode == CURSOR_PASSTHROUGH);
			CHECK(n_edge->client->state == STATE_FLOATING);
			CHECK(n_edge->desktop == before_move_edge);
			settings.workspace_anim_direction = WORKSPACE_ANIM_VERTICAL;
			settings.enable_animations = false;
		}
		stop_client(client_edge);
		pump_ms(100);
	}

	stop_client(client_c);
	stop_client(client_a);
	stop_client(client_b);
	pump_ms(100);

	stop_server();
}

TEST_MAIN(run_tests)
