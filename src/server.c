#include "animation.h"
#include "backend.h"
#include "bezier.h"
#include "config.h"
#include "decoration.h"
#include "desktop/rule.h"
#include "desktop/snapshot.h"
#include "effects/effects.h"
#include "input/cursor.h"
#include "input/input.h"
#include "input/input_method.h"
#include "input/seat.h"
#include "ipc/ipc.h"
#include "launcher.h"
#include "layer_rule.h"
#include "output/config.h"
#include "output/output.h"
#include "overview.h"
#include "permission.h"
#include "plugin.h"
#include "protocol/bell.h"
#include "protocol/copy_capture.h"
#include "protocol/cursor_shape.h"
#include "protocol/dialog.h"
#include "protocol/drm_lease.h"
#include "protocol/foreign_capture.h"
#include "protocol/global_shortcuts.h"
#include "protocol/idle.h"
#include "protocol/idle_power.h"
#include "protocol/layer.h"
#include "protocol/lock.h"
#include "protocol/output_mgmt.h"
#include "protocol/pointer_constraint.h"
#include "protocol/pointer_warp.h"
#include "protocol/screencopy.h"
#include "protocol/security_ctx.h"
#include "protocol/session_mgmt.h"
#include "protocol/shortcuts_inhibit.h"
#include "protocol/tearing.h"
#include "protocol/toplevel_tag.h"
#include "protocol/virtual_keyboard.h"
#include "protocol/virtual_pointer.h"
#include "protocol/workspace.h"
#include "protocol/xdg_decoration.h"
#include "protocol/xdg_shell.h"
#include "protocol/xwayland.h"
#include "render_unfocused.h"
#include "rule.h"
#include "scratchpad.h"
#include "server.h"
#include "settings/settings.h"
#include "spring.h"
#include "swallow.h"
#include "transaction.h"
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-util.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_color_representation_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_drm.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_fixes.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>
#include <wlr/util/log.h>

struct server_t server = {0};

struct wlr_scene_tree *scene_stack_tree(const scene_stack_t tree) {
	assert(tree > 0 && tree < STACK_COUNT);
	return server.trees[tree];
}

static void *require(void *ptr, const char *name) {
	if (ptr == NULL) {
		wlr_log(WLR_ERROR, "Failed to create %s", name);
		exit(EXIT_FAILURE);
	}
	return ptr;
}

void server_init(void) {
	server = (struct server_t){0};

	server.wl_display = require(wl_display_create(), "display");

	backend_init();

	server.renderer = require(wlr_renderer_autocreate(server.backend), "renderer");

	if (!wlr_renderer_init_wl_display(server.renderer, server.wl_display)) {
		wlr_log(WLR_ERROR, "Failed to init wl display");
		exit(EXIT_FAILURE);
	}

	server.allocator = require(wlr_allocator_autocreate(server.backend, server.renderer), "allocator");

	effects_init();

	server.bg_effect_manager = wlr_ext_background_effect_manager_v1_create(server.wl_display, 1,
		EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR);

	server.compositor = require(wlr_compositor_create(server.wl_display, 6, server.renderer),
		"compositor");
	require(wlr_subcompositor_create(server.wl_display), "subcompositor");

	// dmabuf support
	if (wlr_renderer_get_texture_formats(server.renderer, WLR_BUFFER_CAP_DMABUF)) {
		require(wlr_drm_create(server.wl_display, server.renderer), "drm");
		server.linux_dmabuf = require(wlr_linux_dmabuf_v1_create_with_renderer(server.wl_display, 4,
			server.renderer), "linux dmabuf");
	}

	// drm syncobj
	if (wlr_renderer_get_drm_fd(server.renderer) >= 0 && server.renderer->features.timeline &&
			server.backend->features.timeline) {
		require(wlr_linux_drm_syncobj_manager_v1_create(server.wl_display, 1,
			wlr_renderer_get_drm_fd(server.renderer)), "drm syncobj");
	}

	// data device
	require(wlr_data_device_manager_create(server.wl_display), "data device manager");

	// primary selection
	const char *disable_primary_selection = getenv("DOORS_DISABLE_PRIMARY_SELECTION");
	if (disable_primary_selection == NULL)
		require(wlr_primary_selection_v1_device_manager_create(server.wl_display),
			"primary selection manager");

	// input devices
	wl_list_init(&server.seats);
	wl_list_init(&server.keyboards);
	wl_list_init(&server.pointers);
	wl_list_init(&server.touches);
	wl_list_init(&server.switches);
	wl_list_init(&server.keyboard_groups);
	wl_list_init(&server.physical_keyboards);

	wl_list_init(&mon_list);
	wl_list_init(&orphan_desk_list);
	wl_list_init(&server.views);

	desktop_rule_init();
	output_mgmt_init();
	output_init();

	layout_init();
	decoration_init();
	plugin_init();

	// scene
	server.scene = require(wlr_scene_create(), "scene");
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);
	if (server.linux_dmabuf)
		wlr_scene_set_linux_dmabuf_v1(server.scene, server.linux_dmabuf);

	// scene trees for layering
	for (scene_stack_t stack = STACK_BG; stack < STACK_COUNT; ++stack)
		server.trees[stack] = wlr_scene_tree_create(&server.scene->tree);
	server.shader_tree = wlr_scene_tree_create(&server.scene->tree);
	server.drag_tree = wlr_scene_tree_create(&server.scene->tree);
	server.lock_tree = wlr_scene_tree_create(&server.scene->tree);

	xdg_shell_init();
	xdg_decoration_init();
	dialog_init();
	toplevel_tag_init();
	session_management_init();
	launcher_init();
	layer_init();
	cursor_init();
	pointer_constraint_init();
	pointer_warp_init();
	cursor_shape_init();
	virtual_keyboard_init();
	virtual_pointer_init();
	shortcuts_inhibit_init();
	bell_init();
	idle_init();
	session_lock_init();
	xwayland_init();

	server.relative_pointer_manager = require(wlr_relative_pointer_manager_v1_create(server.wl_display),
		"relative pointer");
	server.pointer_gestures = require(wlr_pointer_gestures_v1_create(server.wl_display),
		"pointer gestures");
	server.idle_notifier = require(wlr_idle_notifier_v1_create(server.wl_display), "idle notifier");
	server.content_type_manager = require(wlr_content_type_manager_v1_create(server.wl_display, 1),
		"content type manager");

	// drm lease
#if WLR_HAS_DRM_BACKEND
	drm_lease_init();
#endif

	// color manager
	if (server.renderer->features.input_color_transform) {
		const enum wp_color_manager_v1_render_intent render_intents[] = {
			WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL,
		};
		size_t transfer_functions_len = 0, primaries_len = 0;
		enum wp_color_manager_v1_transfer_function *transfer_functions =
			wlr_color_manager_v1_transfer_function_list_from_renderer(server.renderer,
			&transfer_functions_len);
		enum wp_color_manager_v1_primaries *primaries =
			wlr_color_manager_v1_primaries_list_from_renderer(server.renderer, &primaries_len);
		struct wlr_color_manager_v1 *cm = require(wlr_color_manager_v1_create(server.wl_display, 2,
				&(struct wlr_color_manager_v1_options){
			.features = {
				.parametric = true,
				.set_mastering_display_primaries = true,
			},
			.render_intents = render_intents,
			.render_intents_len = sizeof(render_intents) / sizeof(render_intents[0]),
			.transfer_functions = transfer_functions,
			.transfer_functions_len = transfer_functions_len,
			.primaries = primaries,
			.primaries_len = primaries_len,
		}), "color manager");
		free(transfer_functions);
		free(primaries);
		wlr_scene_set_color_manager_v1(server.scene, cm);
	}

	// color representation
	enum wp_color_representation_surface_v1_alpha_mode color_representation_alpha_modes[] =
		{WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_STRAIGHT};
	const struct wlr_color_representation_v1_coeffs_and_range color_representation_coeffs_and_range[] =
			{
		{WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY,
			WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL}
	};
	const struct wlr_color_representation_v1_options color_representation_options = {
		color_representation_alpha_modes,
		sizeof(color_representation_alpha_modes) / sizeof(color_representation_alpha_modes[0]),
		color_representation_coeffs_and_range,
		sizeof(color_representation_coeffs_and_range) / sizeof(color_representation_coeffs_and_range[0]),
	};
	require(wlr_color_representation_manager_v1_create(server.wl_display, 1,
		&color_representation_options), "color representation manager");

	server.foreign_toplevel_list = require(wlr_ext_foreign_toplevel_list_v1_create(server.wl_display,
		1), "foreign toplevel list");
	server.foreign_toplevel_manager = require(wlr_foreign_toplevel_manager_v1_create(server.wl_display),
		"foreign toplevel manager");
	server.export_dmabuf_manager = require(wlr_export_dmabuf_manager_v1_create(server.wl_display),
		"export dmabuf manager");
	server.data_control_manager = require(wlr_data_control_manager_v1_create(server.wl_display),
		"data control manager");
	server.ext_data_control_manager = require(wlr_ext_data_control_manager_v1_create(server.wl_display,
		1), "ext data control manager");
	server.gamma_control_manager = require(wlr_gamma_control_manager_v1_create(server.wl_display),
		"gamma control manager");
	wlr_scene_set_gamma_control_manager_v1(server.scene, server.gamma_control_manager);

	server.tablet_v2 = require(wlr_tablet_v2_create(server.wl_display), "tablet v2");
	server.input_method_manager = require(wlr_input_method_manager_v2_create(server.wl_display),
		"input method manager");
	server.text_input_manager = require(wlr_text_input_manager_v3_create(server.wl_display),
		"text input manager");

	require(wlr_single_pixel_buffer_manager_v1_create(server.wl_display),
		"single pixel buffer manager");
	require(wlr_viewporter_create(server.wl_display), "viewporter");
	require(wlr_fractional_scale_manager_v1_create(server.wl_display, 1), "fractional scale manager");
	require(wlr_presentation_create(server.wl_display, server.backend, 2), "presentation");
	require(wlr_alpha_modifier_v1_create(server.wl_display), "alpha modifier");
	require(wlr_fixes_create(server.wl_display, 1), "fixes");

	struct wlr_xdg_foreign_registry *xdg_foreign_registry =
		wlr_xdg_foreign_registry_create(server.wl_display);
	wlr_xdg_foreign_v1_create(server.wl_display, xdg_foreign_registry);
	wlr_xdg_foreign_v2_create(server.wl_display, xdg_foreign_registry);

	// default seat
	const seat_t *default_seat = seat_create("seat0");
	server.seat = default_seat ? default_seat->wlr_seat : NULL;

	foreign_capture_init();
	tearing_init();
	screencopy_init();
	image_copy_capture_init();
	transaction_init();
	animation_init();
	bezier_init();
	spring_init();
	scratchpad_init();
	swallow_init();
	workspace_init();
	overview_init();
	render_unfocused_init();
	idle_power_init();
	permission_init();
	ipc_init();
	rule_init();
	layer_rule_init();
	output_config_init();
	input_init();
	global_shortcuts_init();
	security_ctx_init();
}

static int ipc_socket_handler(int fd, uint32_t mask, void *data) {
	(void)fd;
	(void)data;
	if (mask & WL_EVENT_READABLE) {
		const int client_fd = accept(ipc_get_socket_fd(), NULL, NULL);
		if (client_fd >= 0)
			ipc_handle_incoming(client_fd);
	}
	return 0;
}

int server_run(void) {
	const char *socket = wl_display_add_socket_auto(server.wl_display);
	if (!socket) {
		wlr_log(WLR_ERROR, "Failed to create wayland socket");
		return 1;
	}

	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "Failed to start backend");
		return 1;
	}

	setenv("WAYLAND_DISPLAY", socket, true);
	setenv("XDG_CURRENT_DESKTOP", "doors", true);

	// add IPC socket to event loop
	struct wl_event_loop *event_loop = wl_display_get_event_loop(server.wl_display);
	int ipc_fd = ipc_get_socket_fd();
	if (ipc_fd >= 0)
		server.ipc_event_source = wl_event_loop_add_fd(event_loop, ipc_fd, WL_EVENT_READABLE,
			ipc_socket_handler, NULL);

	// setup hotkey event listener
	setup_hotkey_event_listener(event_loop);

	// setup config watcher
	wl_event_loop_add_idle(event_loop, run_config_idle, NULL);
	wl_event_loop_add_idle(event_loop, load_hotkeys_idle, event_loop);

	wlr_log(WLR_INFO, "Running Wayland compositor on WAYLAND_DISPLAY=%s", socket);
	wl_display_run(server.wl_display);
	return 0;
}

void server_restart(void) {
	wl_display_terminate(server.wl_display);

	if (fork() == 0)
		execl("/bin/sh", "/bin/sh", "doors", (char *)NULL);
}

void server_fini(void) {
	xwayland_fini();
	screencopy_fini();
	image_copy_capture_fini();
	session_management_fini();
	render_unfocused_fini();
	idle_power_fini();
	animation_fini();
	transaction_fini();
	scratchpad_fini();
	bezier_fini();
	spring_fini();
	overview_fini();
	workspace_fini();
	ipc_fini();
	permission_fini();
	rule_fini();
	layer_rule_fini();
	desktop_rule_fini();
	output_config_fini();

	global_shortcuts_fini();
	security_ctx_fini();
	config_fini();

	wl_display_destroy_clients(server.wl_display);

	input_fini();
	backend_fini();

	xdg_shell_fini();
	xdg_decoration_fini();
	layer_fini();
	pointer_constraint_fini();
	pointer_warp_fini();
	virtual_pointer_fini();
	virtual_keyboard_fini();
	tearing_fini();
	session_lock_fini();
	launcher_fini();
	output_fini();
	output_mgmt_fini();
	toplevel_tag_fini();
	shortcuts_inhibit_fini();
	dialog_fini();
	idle_fini();
	bell_fini();
	cursor_shape_fini();
	foreign_capture_fini();

#ifdef WLR_HAS_DRM_BACKEND
	drm_lease_fini();
#endif

	wlr_backend_destroy(server.backend);

	seat_t *seat, *tmp_seat;
	wl_list_for_each_safe(seat, tmp_seat, &server.seats, link)
		seat_destroy(seat);

	wl_event_loop_dispatch_idle(wl_display_get_event_loop(server.wl_display));

	effects_fini();
	desktop_snapshot_fini();

	wlr_scene_node_destroy(&server.scene->tree.node);

	cursor_fini();
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);

	wl_display_destroy(server.wl_display);
}
