#include "animation.h"
#include "cairo_buffer.h"
#include "client.h"
#include "config.h"
#include "desktop/snapshot.h"
#include "input/cursor.h"
#include "layout/floating.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/workspace.h"
#include "server.h"
#include "settings/settings.h"
#include "tabs.h"
#include "tiling_drag.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <drm_fourcc.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

#define OVERVIEW_REFRESH_MS 100
#define OVERVIEW_DRAG_THRESHOLD 8.0
#define OVERVIEW_AXIS_THRESHOLD 40.0

typedef struct overview_row_t {
	desktop_t *desktop;
	desktop_snapshot_t snapshot;
	struct wlr_scene_buffer *node;
	struct wlr_box box; // local to overview output
	uint64_t layout_sig;
	bool layout_sig_valid;
} overview_row_t;

typedef struct overview_input_t {
	bool pressed;
	bool dragging;
	bool floating;
	node_t *node; // window under press point
	desktop_t *press_desktop;
	desktop_t *press_active_desktop;
	double press_x, press_y; // output-local coordinates
	double press_desktop_x, press_desktop_y; // desktop-local coordinates
} overview_input_t;

typedef struct overview_state_t {
	bool open;
	bool closing;
	double progress;
	double zoom;
	output_t *output;
	desktop_t *active_desktop;
	overview_input_t input;
	double axis_accum;
	double scroll_pos;
	double scroll_from, scroll_to;
	double scroll_start_ms;
	bool scroll_running;
	bool scroll_valid;
	struct wlr_box output_box;
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *backdrop;
	struct wlr_scene_tree *rows_tree;
	struct wlr_scene_rect *highlight;
	struct wlr_box highlight_box;
	struct wlr_scene_buffer *drag_preview;
	struct wlr_fbox drag_preview_box;
	overview_row_t *rows;
	size_t row_count;
	struct wl_event_source *refresh_timer;
	char saved_submap[MAXLEN * 2];
	bool submap_entered;
} overview_state_t;

static overview_state_t overview = {0};

static double overview_target_zoom(void) {
	return CLAMP(settings.overview_zoom, 0.1, 1.0);
}

static void overview_clear_rows(void) {
	for (size_t i = 0; i < overview.row_count; i++) {
		if (overview.rows[i].node != NULL)
			wlr_scene_node_destroy(&overview.rows[i].node->node);
		desktop_snapshot_destroy(&overview.rows[i].snapshot);
	}
	free(overview.rows);
	overview.rows = NULL;
	overview.row_count = 0;
}

static void overview_hide_desktops(output_t *output) {
	if (output == NULL)
		return;

	desktop_t *desktop;
	wl_list_for_each(desktop, &output->desk_list, link) {
		desktop_scene_set_visible(desktop, false);
		tabs_update_desktop_visibility(desktop, false);
	}
}

static void overview_drag_preview_destroy(void);

static void overview_overview_submap_enter(void) {
	submap_t *sm = find_submap_by_name("overview");
	if (sm == NULL)
		return;
	str_copy(overview.saved_submap, sizeof(overview.saved_submap),
		active_submap ? active_submap->name : "");
	overview.submap_entered = true;
	active_submap = sm;
	wlr_log(WLR_INFO, "Entered submap: %s", sm->name);
}

static void overview_overview_submap_leave(void) {
	if (!overview.submap_entered)
		return;
	const submap_t *sm = find_submap_by_name("overview");
	if (sm != NULL && active_submap == sm) {
		active_submap = overview.saved_submap[0] ? find_submap_by_name(overview.saved_submap) : NULL;
		wlr_log(WLR_INFO, "Restored submap after overview");
	}
	overview.saved_submap[0] = '\0';
	overview.submap_entered = false;
}

static double overview_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static bool overview_scroll_anim_enabled(void) {
	return settings.enable_animations && animation_type_get_enabled("workspace_slide");
}

static double overview_scroll_duration(void) {
	const uint32_t ms = animation_type_get_duration("workspace_slide");
	return ms > 0 ? (double)ms : 200.0;
}

static double overview_scroll_current(void) {
	if (!overview.scroll_running)
		return overview.scroll_pos;
	double t = (overview_now_ms() - overview.scroll_start_ms) / overview_scroll_duration();
	if (t < 0.0)
		t = 0.0;
	if (t >= 1.0) {
		return overview.scroll_to;
	}
	t = t * t * (3.0 - 2.0 * t);
	return overview.scroll_from + (overview.scroll_to - overview.scroll_from) * t;
}

static bool overview_tick_scroll(void) {
	if (!overview.scroll_running)
		return false;
	overview.scroll_pos = overview_scroll_current();
	if (overview.scroll_pos == overview.scroll_to) {
		overview.scroll_pos = overview.scroll_to;
		overview.scroll_running = false;
	}
	return true;
}

static void overview_layout(void) {
	if (!overview.open || overview.output == NULL) {
		return;
	}

	output_t *output = overview.output;
	overview.zoom = overview_target_zoom();
	overview.output_box.width = output->width;
	overview.output_box.height = output->height;
	overview.output_box.x = output->lx;
	overview.output_box.y = output->ly;

	const double p = CLAMP(overview.progress, 0.0, 1.0);
	// at progress 0 the rows cover the output and grow to the target zoom
	const double zoom = overview.zoom + (1.0 - overview.zoom) * (1.0 - p);
	const float backdrop_color[4] = {
		settings.overview_backdrop_color[0],
		settings.overview_backdrop_color[1],
		settings.overview_backdrop_color[2],
		settings.overview_backdrop_color[3] * (float)p,
	};

	wlr_scene_rect_set_size(overview.backdrop, output->width, output->height);
	wlr_scene_rect_set_color(overview.backdrop, backdrop_color);
	wlr_scene_node_set_position(&overview.backdrop->node, output->lx, output->ly);

	const int row_width = (int)lround((double)output->width * zoom);
	const int row_height = (int)lround((double)output->height * zoom);
	const int gap = (int)lround((double)row_height * 0.1);
	const int row_x = (output->width - row_width) / 2;

	size_t active_index = 0;
	for (size_t i = 0; i < overview.row_count; i++) {
		if (overview.rows[i].desktop == output->desk) {
			active_index = i;
			break;
		}
	}
	const double active_pos = overview.scroll_valid ? overview.scroll_pos : (double)active_index;

	const double active_y = (double)(output->height - row_height) / 2.0;
	const double stack_top = active_y - active_pos * (double)(row_height + gap);
	for (size_t i = 0; i < overview.row_count; i++) {
		overview_row_t *row = &overview.rows[i];
		const int y = (int)lround(stack_top + (double)i * (double)(row_height + gap));
		row->box = (struct wlr_box){
			.x = row_x,
			.y = y,
			.width = row_width,
			.height = row_height,
		};
		if (row->node != NULL) {
			wlr_scene_buffer_set_dest_size(row->node, row_width, row_height);
			wlr_scene_node_set_position(&row->node->node, output->lx + row_x, output->ly + y);
		}
	}
}

static uint64_t overview_desktop_layout_signature(desktop_t *desktop, const node_t *exclude);

static bool overview_refresh_desktop(output_t *output, desktop_t *desktop, const node_t *exclude) {
	if (!overview.open || overview.output != output || desktop == NULL)
		return false;
	for (size_t i = 0; i < overview.row_count; i++) {
		overview_row_t *row = &overview.rows[i];
		if (row->desktop != desktop)
			continue;
		desktop_snapshot_t snapshot = {0};
		if (!desktop_snapshot_capture_excluding(output, desktop, &snapshot, exclude)) {
			wlr_log(WLR_DEBUG, "overview-anim: capture failed row=%zu desktop=%s exclude=%u", i,
				desktop->name, exclude != NULL ? exclude->id : 0);
			row->layout_sig_valid = false;
			return false;
		}
		wlr_log(WLR_DEBUG, "overview-anim: refreshed row=%zu desktop=%s exclude=%u buffer=%dx%d", i,
			desktop->name, exclude != NULL ? exclude->id : 0, snapshot.width, snapshot.height);
		if (row->node != NULL)
			wlr_scene_node_destroy(&row->node->node);
		desktop_snapshot_destroy(&row->snapshot);
		row->snapshot = snapshot;
		row->node = desktop_snapshot_create_node(overview.rows_tree, &row->snapshot, 1, 1);
		if (row->node == NULL) {
			desktop_snapshot_destroy(&row->snapshot);
			row->layout_sig_valid = false;
			return false;
		}
		if (row->box.width > 0 && row->box.height > 0) {
			wlr_scene_buffer_set_dest_size(row->node, row->box.width, row->box.height);
			wlr_scene_node_set_position(&row->node->node, output->lx + row->box.x, output->ly + row->box.y);
		}
		if (i + 1 < overview.row_count && overview.rows[i + 1].node != NULL)
			wlr_scene_node_place_below(&row->node->node, &overview.rows[i + 1].node->node);
		row->layout_sig = overview_desktop_layout_signature(desktop, exclude);
		row->layout_sig_valid = true;
		return true;
	}
	return false;
}

static uint64_t overview_desktop_layout_signature(desktop_t *desktop, const node_t *exclude) {
	uint64_t hash = 1469598103934665603ull;
	node_t **toplevels = NULL;
	const int total = desktop_toplevels(desktop, &toplevels);
	for (int i = 0; i < total; i++) {
		node_t *n = toplevels[i];
		if (n == NULL || n == exclude)
			continue;
		struct wlr_box rect = node_current_rect(n);
		struct wlr_box animated = {0};
		float opacity = n->client != NULL ? n->client->opacity : 1.0f;
		if (n->client != NULL && n->client->view != NULL) {
			if (animation_get_geometry_progress(n->client->view, &animated))
				rect = animated;
			animation_get_opacity_progress(n->client->view, &opacity);
		}
		const struct wlr_scene_tree *tree = n->client != NULL ? client_get_scene_tree(n->client) : NULL;
		const view_t *view = n->client != NULL ? n->client->view : NULL;
		uint32_t opacity_bits = 0;
		memcpy(&opacity_bits, &opacity, sizeof(opacity_bits));
		const uint64_t values[] = {
			(uint64_t)n->id,
			(uint64_t)(uint32_t)rect.x,
			(uint64_t)(uint32_t)rect.y,
			(uint64_t)(uint32_t)rect.width,
			(uint64_t)(uint32_t)rect.height,
			n->client != NULL ? (uint64_t)n->client->state : 0ull,
			tree != NULL ? (uint64_t)(uint32_t)tree->node.x : 0ull,
			tree != NULL ? (uint64_t)(uint32_t)tree->node.y : 0ull,
			view != NULL ? (uint64_t)(uint32_t)view->geometry.width : 0ull,
			view != NULL ? (uint64_t)(uint32_t)view->geometry.height : 0ull,
			(uint64_t)opacity_bits
		};
		for (size_t j = 0; j < sizeof(values) / sizeof(values[0]); j++) {
			hash ^= values[j];
			hash *= 1099511628211ull;
		}
	}
	free(toplevels);
	return hash;
}

static bool overview_refresh_animated_rows(output_t *output) {
	if (!overview.open || overview.output != output)
		return false;
	const node_t *dragged = overview.input.dragging ? overview.input.node : NULL;
	bool changed = false;
	for (size_t i = 0; i < overview.row_count; i++) {
		overview_row_t *row = &overview.rows[i];
		if (row->desktop == NULL)
			continue;
		const node_t *exclude = dragged != NULL && dragged->desktop == row->desktop ? dragged : NULL;
		const uint64_t signature = overview_desktop_layout_signature(row->desktop, exclude);
		if (row->layout_sig_valid && row->layout_sig == signature)
			continue;
		wlr_log(WLR_DEBUG, "overview-anim: signature changed row=%zu desktop=%s exclude=%u", i,
			row->desktop->name, exclude != NULL ? exclude->id : 0);
		if (overview_refresh_desktop(output, row->desktop, exclude))
			changed = true;
		else
			row->layout_sig_valid = false;
	}
	return changed;
}

void overview_refresh(void) {
	if (!overview.open || overview.output == NULL)
		return;

	output_t *output = overview.output;
	overview_clear_rows();

	const size_t count = (size_t)wl_list_length(&output->desk_list);
	if (count == 0) {
		overview_layout();
		return;
	}

	overview.rows = calloc(count, sizeof(*overview.rows));
	if (overview.rows == NULL) {
		wlr_log(WLR_ERROR, "Failed to allocate overview rows");
		overview_layout();
		return;
	}

	const node_t *exclude = overview.input.dragging ? overview.input.node : NULL;
	size_t stored = 0;
	desktop_t *desktop;
	wl_list_for_each(desktop, &output->desk_list, link) {
		overview_row_t *row = &overview.rows[stored];
		row->desktop = desktop;
		if (desktop_snapshot_capture_excluding(output, desktop, &row->snapshot, exclude)) {
			row->node = desktop_snapshot_create_node(overview.rows_tree, &row->snapshot, 1, 1);
			if (row->node == NULL) {
				desktop_snapshot_destroy(&row->snapshot);
			} else {
				const node_t *row_exclude = exclude != NULL && exclude->desktop == desktop ? exclude : NULL;
				row->layout_sig = overview_desktop_layout_signature(desktop, row_exclude);
				row->layout_sig_valid = true;
			}
		}
		stored++;
	}
	overview.row_count = stored;
	overview.active_desktop = output->desk;

	size_t active_index = 0;
	for (size_t i = 0; i < overview.row_count; i++) {
		if (overview.rows[i].desktop == output->desk) {
			active_index = i;
			break;
		}
	}
	if (!overview.scroll_valid) {
		overview.scroll_valid = true;
		overview.scroll_pos = (double)active_index;
		overview.scroll_to = (double)active_index;
		overview.scroll_running = false;
	} else if ((size_t)llround(overview.scroll_to) != active_index) {
		const double from = overview_scroll_current();
		const double to = (double)active_index;
		if (overview_scroll_anim_enabled() && fabs(to - from) >= 0.5) {
			overview.scroll_from = from;
			overview.scroll_to = to;
			overview.scroll_pos = from;
			overview.scroll_start_ms = overview_now_ms();
			overview.scroll_running = true;
		} else {
			overview.scroll_pos = to;
			overview.scroll_to = to;
			overview.scroll_running = false;
		}
	}
	overview_layout();
}

bool overview_open(void) {
	if (overview.open && !overview.closing)
		return true;
	if (overview.tree == NULL || overview.backdrop == NULL || overview.rows_tree == NULL)
		return false;

	if (overview.open) {
		// reverse closing animation
		if (overview.output == NULL)
			return false;
		overview.closing = false;
		if (!animation_start_overview(overview.output, true)) {
			overview.progress = 1.0;
			overview_layout();
		}
		output_schedule_frame(overview.output);
		return true;
	}

	output_t *output = server.focused_output ? server.focused_output : output_get_valid();
	if (output == NULL || output->desk == NULL || wl_list_empty(&output->desk_list))
		return false;

	//  overview takes pointer, so stop any active drag or resize
	cursor_cancel_interaction();

	overview.open = true;
	overview.closing = false;
	overview.progress = 0.0;
	overview.output = output;
	overview.input = (overview_input_t){0};
	overview.axis_accum = 0.0;
	overview.scroll_pos = 0.0;
	overview.scroll_from = 0.0;
	overview.scroll_to = 0.0;
	overview.scroll_running = false;
	overview.scroll_valid = false;
	if (overview.highlight != NULL)
		wlr_scene_node_set_enabled(&overview.highlight->node, false);
	overview.zoom = overview_target_zoom();
	overview.active_desktop = output->desk;
	overview.output_box.width = output->width;
	overview.output_box.height = output->height;
	overview.output_box.x = output->lx;
	overview.output_box.y = output->ly;

	wlr_scene_node_set_enabled(&overview.tree->node, true);
	overview_refresh();
	overview_hide_desktops(output);
	overview_overview_submap_enter();

	// keep windows on hidden desktops unsuspended so their thumbnails update
	workspace_update_visibility(output, output->desk);

	if (!animation_start_overview(output, true)) {
		overview.progress = 1.0;
		overview_layout();
	}

	if (overview.refresh_timer != NULL)
		wl_event_source_timer_update(overview.refresh_timer, OVERVIEW_REFRESH_MS);
	output_schedule_frame(output);
	return true;
}

static void overview_stop(const bool restore_visibility) {
	if (tiling_drag_overview_active())
		tiling_drag_abort();
	overview_drag_preview_destroy();
	overview_overview_submap_leave();
	output_t *output = overview.output;
	if (output != NULL)
		animation_cancel_overview(output);
	overview_clear_rows();
	if (overview.tree != NULL)
		wlr_scene_node_set_enabled(&overview.tree->node, false);
	if (overview.refresh_timer != NULL)
		wl_event_source_timer_update(overview.refresh_timer, 0);
	desktop_snapshot_fini();

	overview.open = false;
	overview.closing = false;
	overview.progress = 0.0;
	overview.output = NULL;
	overview.active_desktop = NULL;
	overview.input = (overview_input_t){0};
	overview.axis_accum = 0.0;
	overview.scroll_pos = 0.0;
	overview.scroll_from = 0.0;
	overview.scroll_to = 0.0;
	overview.scroll_running = false;
	overview.scroll_valid = false;
	if (overview.highlight != NULL)
		wlr_scene_node_set_enabled(&overview.highlight->node, false);
	overview.output_box.width = 0;
	overview.output_box.height = 0;
	overview.output_box.x = 0;
	overview.output_box.y = 0;
	overview.zoom = overview_target_zoom();

	if (restore_visibility && output != NULL && output->desk != NULL) {
		workspace_update_visibility(output, output->desk);
		output_schedule_frame(output);
	}
}

bool overview_close(void) {
	if (!overview.open || overview.closing)
		return false;
	overview_pointer_cancel();
	if (overview.output == NULL) {
		overview_stop(false);
		return true;
	}
	overview.closing = true;
	if (!animation_start_overview(overview.output, false))
		overview_stop(true);
	else
		output_schedule_frame(overview.output);
	return true;
}

void overview_toggle(void) {
	if (overview.open && !overview.closing)
		overview_close();
	else
		overview_open();
}

void overview_set_progress(const double progress) {
	if (!overview.open)
		return;
	const double p = CLAMP(progress, 0.0, 1.0);
	if (overview.progress == p)
		return;
	overview.progress = p;
	overview_layout();
	if (overview.output != NULL)
		output_schedule_frame(overview.output);
}

void overview_animation_finished(const bool opened) {
	if (!overview.open)
		return;
	if (opened) {
		if (overview.closing)
			return;
		overview.progress = 1.0;
		overview_layout();
		if (overview.output != NULL)
			output_schedule_frame(overview.output);
		return;
	}
	if (!overview.closing)
		return;
	overview_stop(true);
}

void overview_settings_changed(void) {
	overview.zoom = overview_target_zoom();
	if (!overview.open)
		return;
	overview_layout();
	if (overview.output != NULL)
		output_schedule_frame(overview.output);
}

void overview_update_output(output_t *output) {
	if (!overview.open || overview.output != output)
		return;
	if (server.focused_output != output) {
		overview_close();
		return;
	}

	if (overview_tick_scroll())
		overview_layout();

	overview_hide_desktops(output);
	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (!view->mapped || view->node == NULL || view->node->client == NULL ||
			view->node->output != output || view->node->desktop == NULL || !view->node->client->flags.shown ||
			view->node->client->flags.minimized || !workspace_node_visible_in_desktop(view->node,
			view->node->desktop))
			continue;
		view_send_frame_done(view);
	}
	const size_t desk_count = (size_t)wl_list_length(&output->desk_list);
	const bool geometry_changed = overview.output_box.x != output->lx ||
		overview.output_box.y != output->ly;
	if (overview.active_desktop != output->desk || overview.row_count != desk_count ||
			overview.output_box.width != output->width || overview.output_box.height != output->height) {
		overview_refresh();
	} else if (geometry_changed || overview.zoom != overview_target_zoom()) {
		overview_layout();
	}
	if (overview.scroll_running)
		output_schedule_frame(output);
}

void overview_output_removed(output_t *output) {
	if (!overview.open || overview.output != output)
		return;
	overview_stop(false);
}

void overview_focus_changed(output_t *focused) {
	if (overview.open && overview.output != focused)
		overview_close();
}

static int overview_refresh_timer_handler(void *data) {
	(void)data;
	if (!overview.open || overview.output == NULL)
		return 0;

	output_t *output = overview.output;
	if (overview.input.dragging || overview_is_drag_active()) {
		if (overview_refresh_animated_rows(output))
			output_schedule_frame(output);
	} else if (!animation_any_active()) {
		overview_hide_desktops(output);
		overview_refresh();
		output_schedule_frame(output);
	}
	if (overview.refresh_timer != NULL)
		wl_event_source_timer_update(overview.refresh_timer, OVERVIEW_REFRESH_MS);
	return 0;
}

void overview_init(void) {
	if (overview.tree != NULL)
		return;

	overview = (overview_state_t){0};
	overview.zoom = overview_target_zoom();
	overview.tree = wlr_scene_tree_create(&server.scene->tree);
	if (overview.tree == NULL)
		return;
	if (server.trees[STACK_TOP] != NULL)
		wlr_scene_node_place_below(&overview.tree->node, &server.trees[STACK_TOP]->node);

	const float backdrop_color[4] = {
		settings.overview_backdrop_color[0],
		settings.overview_backdrop_color[1],
		settings.overview_backdrop_color[2],
		settings.overview_backdrop_color[3],
	};
	overview.backdrop = wlr_scene_rect_create(overview.tree, 1, 1, backdrop_color);
	overview.rows_tree = wlr_scene_tree_create(overview.tree);
	const float highlight_color[4] = {
		0.45f,
		0.72f,
		1.0f,
		0.25f
	};
	overview.highlight = wlr_scene_rect_create(overview.tree, 1, 1, highlight_color);
	if (overview.backdrop == NULL || overview.rows_tree == NULL || overview.highlight == NULL) {
		wlr_scene_node_destroy(&overview.tree->node);
		overview = (overview_state_t){0};
		return;
	}
	wlr_scene_node_set_enabled(&overview.highlight->node, false);
	wlr_scene_node_set_enabled(&overview.tree->node, false);

	overview.refresh_timer = wl_event_loop_add_timer(wl_display_get_event_loop(server.wl_display),
		overview_refresh_timer_handler, NULL);
}

void overview_fini(void) {
	if (overview.refresh_timer != NULL) {
		wl_event_source_remove(overview.refresh_timer);
		overview.refresh_timer = NULL;
	}
	overview_clear_rows();
	desktop_snapshot_fini();
	if (overview.tree != NULL) {
		wlr_scene_node_destroy(&overview.tree->node);
		overview.tree = NULL;
	}
	overview.backdrop = NULL;
	overview.rows_tree = NULL;
	overview.highlight = NULL;
	overview.open = false;
	overview.closing = false;
	overview.progress = 0.0;
	overview.output = NULL;
	overview.active_desktop = NULL;
	overview.output_box.width = 0;
	overview.output_box.height = 0;
	overview.output_box.x = 0;
	overview.output_box.y = 0;
	overview.zoom = 0.0;
}

bool overview_is_open(void) {
	return overview.open;
}

bool overview_has_pointer_grab(void) {
	return overview.open && overview.input.pressed;
}

struct wlr_scene_tree *overview_get_scene_tree(void) {
	return overview.tree;
}

bool overview_is_active_on(const output_t *output) {
	return overview.open && output != NULL && overview.output == output;
}

double overview_get_progress(void) {
	return overview.progress;
}

double overview_get_zoom(void) {
	return overview.zoom;
}

const char *overview_get_output_name(void) {
	return overview.output != NULL ? overview.output->name : "";
}

size_t overview_get_row_count(void) {
	return overview.row_count;
}

bool overview_get_highlight(struct wlr_box *box) {
	if (overview.highlight == NULL || !overview.highlight->node.enabled)
		return false;
	if (box != NULL)
		*box = overview.highlight_box;
	return true;
}

bool overview_is_drag_active(void) {
	return overview.open && overview.input.dragging && tiling_drag_overview_active();
}

void overview_update_animation_rows(output_t *output) {
	if (!overview.open || overview.output != output)
		return;
	const bool changed = overview_refresh_animated_rows(output);
	if (changed)
		output_schedule_frame(output);
}

bool overview_get_row_buffer(size_t index, struct wlr_buffer **buffer, int *width, int *height) {
	if (index >= overview.row_count || overview.rows[index].snapshot.buffer == NULL)
		return false;
	if (buffer != NULL)
		*buffer = overview.rows[index].snapshot.buffer;
	if (width != NULL)
		*width = overview.rows[index].snapshot.width;
	if (height != NULL)
		*height = overview.rows[index].snapshot.height;
	return true;
}

bool overview_get_row(size_t index, desktop_t **desktop, struct wlr_box *box, bool *active) {
	if (index >= overview.row_count)
		return false;
	const overview_row_t *row = &overview.rows[index];
	if (desktop != NULL)
		*desktop = row->desktop;
	if (box != NULL)
		*box = row->box;
	if (active != NULL)
		*active = overview.output != NULL && row->desktop == overview.output->desk;
	return true;
}

static bool overview_input_active(const output_t *output) {
	return output != NULL && overview.open && !overview.closing && overview.output == output &&
		overview.row_count > 0;
}

static bool overview_drag_preview_create(output_t *output, desktop_t *desktop, const node_t *node,
		const struct wlr_box *rect) {
	if (overview.drag_preview != NULL || output == NULL || desktop == NULL || node == NULL ||
		rect == NULL || rect->width <= 0 || rect->height <= 0)
		return false;

	struct desktop_snapshot_t *snapshot = NULL;
	for (size_t i = 0; i < overview.row_count; i++) {
		if (overview.rows[i].desktop == desktop) {
			snapshot = &overview.rows[i].snapshot;
			break;
		}
	}
	if (snapshot == NULL || snapshot->buffer == NULL)
		return false;

	const int start_local_x = rect->x - output->lx;
	const int start_local_y = rect->y - output->ly;
	int local_x = start_local_x;
	int local_y = start_local_y;
	int width = rect->width;
	int height = rect->height;
	if (local_x < 0) {
		width += local_x;
		local_x = 0;
	}
	if (local_y < 0) {
		height += local_y;
		local_y = 0;
	}
	if (local_x + width > snapshot->width)
		width = snapshot->width - local_x;
	if (local_y + height > snapshot->height)
		height = snapshot->height - local_y;
	if (width <= 0 || height <= 0)
		return false;

	cairo_buffer_t *copy = cairo_buffer_create_image(width, height);
	if (copy == NULL)
		return false;
	struct wlr_texture *texture = wlr_texture_from_buffer(server.renderer, snapshot->buffer);
	if (texture == NULL) {
		cairo_buffer_destroy(copy);
		return false;
	}
	cairo_surface_flush(copy->surface);
	const struct wlr_box src = {
		.x = local_x,
		.y = local_y,
		.width = width,
		.height = height
	};
	const bool copied = wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
		.data = cairo_image_surface_get_data(copy->surface),
		.format = DRM_FORMAT_ARGB8888,
		.stride = (uint32_t)cairo_image_surface_get_stride(copy->surface),
		.src_box = src,
	});
	wlr_texture_destroy(texture);
	if (!copied) {
		cairo_buffer_destroy(copy);
		return false;
	}
	cairo_surface_mark_dirty(copy->surface);

	struct wlr_scene_buffer *preview = wlr_scene_buffer_create(overview.tree, NULL);
	if (preview == NULL) {
		cairo_buffer_destroy(copy);
		return false;
	}
	struct wlr_buffer *buffer = cairo_buffer_base(copy);
	wlr_scene_buffer_set_buffer(preview, buffer);
	wlr_buffer_drop(buffer);
	struct wlr_box live_rect = node_current_rect(node);
	if (live_rect.width <= 0 || live_rect.height <= 0)
		live_rect = *rect;
	const int dest_w = (int)lround((double)live_rect.width * overview.zoom);
	const int dest_h = (int)lround((double)live_rect.height * overview.zoom);
	wlr_scene_buffer_set_dest_size(preview, dest_w, dest_h);
	overview.drag_preview = preview;
	overview.drag_preview_box.width = dest_w;
	overview.drag_preview_box.height = dest_h;
	overview.drag_preview_box.x = CLAMP((overview.input.press_desktop_x - (double)start_local_x) /
		(double)rect->width, 0.0, 1.0) * (double)dest_w;
	overview.drag_preview_box.y = CLAMP((overview.input.press_desktop_y - (double)start_local_y) /
		(double)rect->height, 0.0, 1.0) * (double)dest_h;
	wlr_log(WLR_DEBUG, "overview-drag: preview node=%u src=(%d,%d %dx%d) dest=%dx%d", node->id, local_x,
		local_y, width, height, dest_w, dest_h);
	return true;
}

static void overview_drag_preview_move(output_t *output, const double x, const double y) {
	if (overview.drag_preview == NULL || output == NULL)
		return;
	wlr_scene_node_set_position(&overview.drag_preview->node,
		(int)lround(output->lx + x - overview.drag_preview_box.x),
		(int)lround(output->ly + y - overview.drag_preview_box.y));
}

static void overview_drag_preview_destroy(void) {
	if (overview.drag_preview != NULL) {
		wlr_scene_node_destroy(&overview.drag_preview->node);
		overview.drag_preview = NULL;
	}
	overview.drag_preview_box.x = 0.0;
	overview.drag_preview_box.y = 0.0;
	overview.drag_preview_box.width = 0.0;
	overview.drag_preview_box.height = 0.0;
}

static bool overview_preview_desktop_rect(output_t *output, desktop_t *desktop,
		struct wlr_box *out) {
	if (overview.drag_preview == NULL || output == NULL || desktop == NULL || out == NULL ||
		output->width <= 0 || output->height <= 0)
		return false;
	for (size_t i = 0; i < overview.row_count; i++) {
		const overview_row_t *row = &overview.rows[i];
		if (row->desktop != desktop || row->box.width <= 0 || row->box.height <= 0)
			continue;
		const double scale_x = (double)output->width / (double)row->box.width;
		const double scale_y = (double)output->height / (double)row->box.height;
		const double preview_x = (double)overview.drag_preview->node.x - ((double)output->lx +
			(double)row->box.x);
		const double preview_y = (double)overview.drag_preview->node.y - ((double)output->ly +
			(double)row->box.y);
		const int x = (int)lround((double)output->lx + preview_x * scale_x);
		const int y = (int)lround((double)output->ly + preview_y * scale_y);
		const int w = (int)lround(overview.drag_preview_box.width * scale_x);
		const int h = (int)lround(overview.drag_preview_box.height * scale_y);
		if (w <= 0 || h <= 0)
			return false;
		*out = (struct wlr_box){
			.x = x,
			.y = y,
			.width = w,
			.height = h
		};
		return true;
	}
	return false;
}

static void overview_drag_set_preview_rect(node_t *node, const struct wlr_box *rect) {
	if (node == NULL || node->client == NULL || rect == NULL)
		return;
	client_t *c = node->client;
	c->floating_rectangle = *rect;
	c->arranged_rectangle = *rect;
	node->pending.rectangle = *rect;
}

static bool overview_live_drag_begin(output_t *output, const double x, const double y) {
	node_t *node = overview.input.node;
	if (output == NULL || node == NULL || node->client == NULL || output->width <= 0 ||
			output->height <= 0 || (!IS_TILED(node->client) && !IS_FLOATING(node->client))) {
		wlr_log(WLR_DEBUG, "overview-drag: begin rejected node=%p state=%d out=%p %.0fx%.0f", (void *)node,
			node != NULL && node->client != NULL ? (int)node->client->state : -1, (void *)output,
			output != NULL ? (double)output->width : 0.0, output != NULL ? (double)output->height : 0.0);
		return false;
	}
	struct wlr_box rect = node_current_rect(node);
	if (rect.width <= 0 || rect.height <= 0)
		rect = node->client->tiled_rectangle;
	if (rect.width <= 0 || rect.height <= 0) {
		wlr_log(WLR_DEBUG, "overview-drag: begin rejected node=%u empty rect", node->id);
		return false;
	}
	const double px = output->lx + overview.input.press_desktop_x;
	const double py = output->ly + overview.input.press_desktop_y;
	const double ratio_x = CLAMP((px - rect.x) / (double)rect.width, 0.0, 1.0);
	const double ratio_y = CLAMP((py - rect.y) / (double)rect.height, 0.0, 1.0);
	const double lx = output->lx + x;
	const double ly = output->ly + y;
	wlr_log(WLR_DEBUG,
		"overview-drag: begin node=%u state=%d rect=(%d,%d %dx%d) cursor=(%.1f,%.1f) ratio=(%.2f,%.2f)",
		node->id, node->client->state, rect.x, rect.y, rect.width, rect.height, lx, ly, ratio_x, ratio_y);
	tiling_drag_overview_begin(node, lx, ly, ratio_x, ratio_y);
	if (!server.tiling_drag.picked) {
		wlr_log(WLR_DEBUG, "overview-drag: begin failed node=%u not picked", node->id);
		return false;
	}
	wlr_log(WLR_DEBUG, "overview-drag: picked node=%u floating=%d desktop=%s animations=%d", node->id,
		node->client->state == STATE_FLOATING, node->desktop != NULL ? node->desktop->name : "?",
		settings.enable_animations);
	return true;
}

bool overview_map_point(output_t *output, const double x, const double y, overview_hit_t *hit) {
	if (hit != NULL)
		*hit = (overview_hit_t){0};
	if (output == NULL || !overview.open || overview.output != output || overview.row_count == 0 ||
		output->width <= 0 || output->height <= 0)
		return false;

	for (size_t i = 0; i < overview.row_count; i++) {
		const overview_row_t *row = &overview.rows[i];
		const struct wlr_box *box = &row->box;
		if (box->width <= 0 || box->height <= 0 || !wlr_box_contains_point(box, x, y))
			continue;

		double local_x = (x - box->x) * (double)output->width / (double)box->width;
		double local_y = (y - box->y) * (double)output->height / (double)box->height;
		local_x = CLAMP(local_x, 0.0, output->width);
		local_y = CLAMP(local_y, 0.0, output->height);
		if (hit != NULL) {
			hit->desktop = row->desktop;
			hit->row = i;
			hit->box = *box;
			hit->x = local_x;
			hit->y = local_y;
		}
		return true;
	}
	return false;
}

static node_t *overview_press_window_at(desktop_t *desk, const double lx, const double ly) {
	if (desk == NULL)
		return NULL;

	node_t **toplevels = NULL;
	const int total = desktop_toplevels(desk, &toplevels);
	node_t *floating = NULL;
	node_t *tiled = NULL;
	for (int i = 0; i < total; i++) {
		node_t *n = toplevels[i];
		if (n == NULL || n->client == NULL || node_is_invisible(n) || n->hidden || node_is_minimized(n) ||
			(!IS_TILED(n->client) && !IS_FLOATING(n->client)))
			continue;
		const struct wlr_box rect = node_current_rect(n);
		if (!wlr_box_contains_point(&rect, lx, ly))
			continue;
		if (IS_FLOATING(n->client))
			floating = n;
		else
			tiled = n;
	}
	free(toplevels);
	return floating != NULL ? floating : tiled;
}

static void overview_highlight_hide(void) {
	if (overview.highlight != NULL)
		wlr_scene_node_set_enabled(&overview.highlight->node, false);
	overview.highlight_box = (struct wlr_box){0};
}

static void overview_highlight_set(output_t *output, const struct wlr_box *box, const bool strong) {
	if (overview.highlight == NULL || output == NULL || box == NULL || box->width <= 0 ||
			box->height <= 0) {
		overview_highlight_hide();
		return;
	}
	const float color[4] = {
		0.45f,
		0.72f,
		1.0f,
		strong ? 0.38f : 0.22f
	};
	wlr_scene_rect_set_color(overview.highlight, color);
	wlr_scene_rect_set_size(overview.highlight, box->width, box->height);
	wlr_scene_node_set_position(&overview.highlight->node, output->lx + box->x, output->ly + box->y);
	wlr_scene_node_set_enabled(&overview.highlight->node, true);
	overview.highlight_box = *box;
}

static bool overview_resolve_drop_plan(output_t *output, const double x, const double y,
		node_t *node, const bool keep_floating, overview_hit_t *hit_out, tiling_drag_drop_plan_t *plan) {
	if (hit_out != NULL)
		*hit_out = (overview_hit_t){0};
	if (plan != NULL)
		*plan = (tiling_drag_drop_plan_t){0};
	overview_hit_t hit;
	if (output == NULL || plan == NULL || !overview_map_point(output, x, y, &hit))
		return false;
	if (hit_out != NULL)
		*hit_out = hit;
	return tiling_drag_resolve_drop(hit.desktop, output, output->lx + hit.x, output->ly + hit.y, node,
		keep_floating, plan);
}

static bool overview_plan_row_box(output_t *output, const struct wlr_box *row,
		const struct wlr_box *rect, struct wlr_box *out) {
	if (output == NULL || row == NULL || rect == NULL || out == NULL || output->width <= 0 ||
		output->height <= 0)
		return false;
	const double sx = (double)(rect->x - output->lx) * (double)row->width / (double)output->width;
	const double sy = (double)(rect->y - output->ly) * (double)row->height / (double)output->height;
	const double sw = (double)rect->width * (double)row->width / (double)output->width;
	const double sh = (double)rect->height * (double)row->height / (double)output->height;
	int x0 = MAX(row->x + (int)lround(sx), row->x);
	int y0 = MAX(row->y + (int)lround(sy), row->y);
	int x1 = MIN(x0 + (int)lround(sw), row->x + row->width);
	int y1 = MIN(y0 + (int)lround(sh), row->y + row->height);
	if (x1 <= x0 || y1 <= y0)
		return false;
	*out = (struct wlr_box){
		.x = x0,
		.y = y0,
		.width = x1 - x0,
		.height = y1 - y0,
	};
	return true;
}

// show drop hint for resolved drop position inside target row
static void overview_update_highlight(output_t *output, const double x, const double y) {
	server.tiling_drag.target_node = NULL;
	server.tiling_drag.target_desktop = NULL;
	server.tiling_drag.target_edge = WLR_EDGE_NONE;
	if (!overview.input.dragging || overview.input.node == NULL) {
		overview_highlight_hide();
		return;
	}
	overview_hit_t hit;
	tiling_drag_drop_plan_t plan;
	if (!overview_resolve_drop_plan(output, x, y, overview.input.node, overview.input.floating, &hit,
			&plan)) {
		overview_highlight_hide();
		return;
	}
	if (overview.input.floating) {
		server.tiling_drag.target_desktop = plan.desktop;
	} else {
		server.tiling_drag.target_node = plan.target;
		server.tiling_drag.target_desktop = plan.target != NULL ? NULL : plan.desktop;
		server.tiling_drag.target_edge = plan.edge;
	}
	struct wlr_box box;
	if (!overview_plan_row_box(output, &hit.box, &plan.hint, &box)) {
		overview_highlight_hide();
		return;
	}
	const bool strong = overview.input.floating ? plan.desktop != overview.input.node->desktop :
		plan.target != NULL;
	overview_highlight_set(output, &box, strong);
}

static void overview_activate_desktop(output_t *output, desktop_t *desktop) {
	if (output == NULL || desktop == NULL)
		return;
	if (output->desk == desktop) {
		overview_close();
		return;
	}
	// close before switch so workspace animation can run
	overview_stop(true);
	output_set_focused(output);
	workspace_switch_to_desktop(desktop->name);
}

bool overview_pointer_motion(output_t *output, const double x, const double y) {
	if (!overview_input_active(output))
		return false;
	if (!overview.input.pressed)
		return true;
	if (!overview.input.dragging) {
		const double dx = x - overview.input.press_x;
		const double dy = y - overview.input.press_y;
		if (dx * dx + dy * dy < OVERVIEW_DRAG_THRESHOLD * OVERVIEW_DRAG_THRESHOLD)
			return true;
		overview.input.floating = overview.input.node != NULL && overview.input.node->client != NULL &&
			overview.input.node->client->state == STATE_FLOATING;
		node_t *node = overview.input.node;
		desktop_t *source_desk = node != NULL ? node->desktop : NULL;
		struct wlr_box start_rect = {0};
		if (node != NULL) {
			start_rect = node_current_rect(node);
			if (start_rect.width <= 0 || start_rect.height <= 0)
				start_rect = node->client != NULL ? node->client->tiled_rectangle : start_rect;
		}
		if (!overview_live_drag_begin(output, x, y)) {
			overview.input.pressed = false;
			overview_hide_desktops(output);
			return true;
		}
		overview.input.dragging = true;
		if (overview_drag_preview_create(output, source_desk, node, &start_rect)) {
			view_t *view = node != NULL && node->client != NULL ? node->client->view : NULL;
			if (view != NULL && view->scene_tree != NULL)
				wlr_scene_node_set_enabled(&view->scene_tree->node, false);
			overview_drag_preview_move(output, x, y);
		}
		if (node->desktop != NULL)
			overview_refresh_desktop(output, node->desktop, node);
	}
	if (tiling_drag_overview_active())
		tiling_drag_overview_move(output->lx + x, output->ly + y);
	overview_drag_preview_move(output, x, y);
	if (overview.input.dragging && tiling_drag_overview_active())
		tiling_drag_edge_motion(output->lx + x, output->ly + y);
	overview_update_highlight(output, x, y);
	return true;
}

bool overview_pointer_button(output_t *output, const bool pressed, const double x, const double y) {
	if (!overview_input_active(output))
		return false;

	if (pressed) {
		if (overview.input.pressed)
			return true;
		overview_hit_t hit;
		if (!overview_map_point(output, x, y, &hit))
			return true;
		overview.input.pressed = true;
		overview.input.dragging = false;
		overview.input.press_desktop = hit.desktop;
		overview.input.press_active_desktop = output->desk;
		overview.input.press_desktop_x = hit.x;
		overview.input.press_desktop_y = hit.y;
		overview.input.press_x = x;
		overview.input.press_y = y;
		overview.input.node = overview_press_window_at(hit.desktop, output->lx + hit.x,
			output->ly + hit.y);
		overview.input.floating = false;
		overview_highlight_hide();
		return true;
	}

	if (!overview.input.pressed)
		return true;
	const overview_input_t input = overview.input;
	overview.input = (overview_input_t){0};
	overview_highlight_hide();

	if (input.dragging) {
		desktop_t *old_desk = input.node != NULL ? input.node->desktop : NULL;
		overview_hit_t hit;
		desktop_t *drop_desk = NULL;
		node_t *target = NULL;
		enum wlr_edges edge = WLR_EDGE_NONE;
		double lx = output->lx + x;
		double ly = output->ly + y;
		bool resolved = false;
		if (input.node != NULL && tiling_drag_overview_active()) {
			const bool edge_switched = output->desk != NULL && output->desk != input.press_active_desktop;
			tiling_drag_drop_plan_t plan = {0};
			if (edge_switched) {
				// active desktop switched during drag
				drop_desk = output->desk;
				lx = output->lx + output->width / 2.0;
				ly = output->ly + output->height / 2.0;
			} else if (overview_resolve_drop_plan(output, x, y, input.node, input.floating, &hit, &plan)) {
				resolved = true;
				drop_desk = plan.desktop;
				lx = output->lx + hit.x;
				ly = output->ly + hit.y;
				if (!input.floating) {
					target = plan.target;
					edge = plan.edge;
				}
			} else {
				drop_desk = output->desk;
				lx = output->lx + output->width / 2.0;
				ly = output->ly + output->height / 2.0;
			}
			if (drop_desk != NULL) {
				node_t *dragged = input.node;
				const bool was_floating = dragged != NULL && dragged->client != NULL &&
					dragged->client->state == STATE_FLOATING;
				struct wlr_box preview_from = {0};
				const bool has_preview = was_floating && resolved && overview_preview_desktop_rect(output,
					drop_desk, &preview_from);
				if (has_preview && input.floating && dragged->client != NULL) {
					preview_from.width = dragged->client->floating_rectangle.width;
					preview_from.height = dragged->client->floating_rectangle.height;
				}
				if (has_preview)
					overview_drag_set_preview_rect(dragged, &preview_from);
				tiling_drag_overview_finish(drop_desk, target, edge, lx, ly);
				overview_drag_preview_destroy();
				if (has_preview && input.floating && dragged != NULL && dragged->client != NULL &&
						dragged->client->state == STATE_FLOATING && settings.enable_animations &&
						dragged->client->view != NULL) {
					struct wlr_scene_tree *st = client_get_scene_tree(dragged->client);
					if (st != NULL)
						animation_apply_geometry_from(dragged, st, preview_from, node_current_rect(dragged), true);
				}
				if (overview.open && overview.output == output) {
					if (old_desk != NULL)
						overview_refresh_desktop(output, old_desk, NULL);
					if (drop_desk != old_desk)
						overview_refresh_desktop(output, drop_desk, NULL);
				}
			} else {
				tiling_drag_abort();
				overview_drag_preview_destroy();
			}
		} else if (tiling_drag_overview_active()) {
			tiling_drag_abort();
			overview_drag_preview_destroy();
		} else {
			overview_drag_preview_destroy();
		}
		output_schedule_frame(output);
		return true;
	}
	if (input.press_desktop != NULL)
		overview_activate_desktop(output, input.press_desktop);
	return true;
}

static void overview_switch_desktop_step(output_t *output, const int step) {
	desktop_t *cur = output != NULL ? output->desk : NULL;
	if (cur == NULL)
		return;

	desktop_t *target = NULL;
	if (step > 0) {
		if (cur->link.next != &output->desk_list)
			target = wl_container_of(cur->link.next, target, link);
	} else if (step < 0) {
		if (cur->link.prev != &output->desk_list)
			target = wl_container_of(cur->link.prev, target, link);
	}
	if (target == NULL || target == cur)
		return;

	output_set_focused(output);
	workspace_switch_to_desktop(target->name);
	overview_update_output(output);
}

bool overview_pointer_axis(output_t *output, const uint32_t orientation, const uint32_t source,
		const double delta) {
	if (!overview_input_active(output))
		return false;
	if (orientation != WL_POINTER_AXIS_VERTICAL_SCROLL &&
		orientation != WL_POINTER_AXIS_HORIZONTAL_SCROLL)
		return true;

	double step_delta = delta;
	if (source == WL_POINTER_AXIS_SOURCE_FINGER) {
		overview.axis_accum += delta;
		if (fabs(overview.axis_accum) < OVERVIEW_AXIS_THRESHOLD)
			return true;
		step_delta = overview.axis_accum;
		overview.axis_accum = 0.0;
	} else if (orientation != WL_POINTER_AXIS_VERTICAL_SCROLL) {
		return true;
	}

	if (step_delta == 0.0)
		return true;
	overview_switch_desktop_step(output, step_delta > 0.0 ? 1 : -1);
	return true;
}

void overview_pointer_cancel(void) {
	if (tiling_drag_overview_active())
		tiling_drag_abort();
	overview_drag_preview_destroy();
	overview.input = (overview_input_t){0};
	overview.axis_accum = 0.0;
	overview_highlight_hide();
}
