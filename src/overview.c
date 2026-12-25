#include "animation.h"
#include "desktop/snapshot.h"
#include "input/cursor.h"
#include "layout/floating.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/workspace.h"
#include "server.h"
#include "settings.h"
#include "tabs.h"
#include "tiling_drag.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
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
} overview_row_t;

typedef struct overview_input_t {
	bool pressed;
	bool dragging;
	node_t *node; // window under the press point, tiled windows only
	desktop_t *press_desktop;
	double press_x, press_y; // output-local coordinates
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
	overview_row_t *rows;
	size_t row_count;
	struct wl_event_source *refresh_timer;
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

	size_t stored = 0;
	desktop_t *desktop;
	wl_list_for_each(desktop, &output->desk_list, link) {
		overview_row_t *row = &overview.rows[stored];
		row->desktop = desktop;
		if (desktop_snapshot_capture(output, desktop, &row->snapshot)) {
			row->node = desktop_snapshot_create_node(overview.rows_tree, &row->snapshot, 1, 1);
			if (row->node == NULL)
				desktop_snapshot_destroy(&row->snapshot);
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
	output_t *output = overview.output;
	if (output != NULL)
		animation_cancel_overview(output);
	overview_clear_rows();
	if (overview.tree != NULL)
		wlr_scene_node_set_enabled(&overview.tree->node, false);
	if (overview.refresh_timer != NULL)
		wl_event_source_timer_update(overview.refresh_timer, 0);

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
	overview_hide_desktops(output);
	overview_refresh();
	output_schedule_frame(output);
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
	if (server.top_tree != NULL)
		wlr_scene_node_place_below(&overview.tree->node, &server.top_tree->node);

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

static node_t *overview_window_at(desktop_t *desk, const double lx, const double ly,
		const node_t *exclude) {
	if (desk == NULL)
		return NULL;

	node_t **toplevels = NULL;
	const int total = desktop_toplevels(desk, &toplevels);
	node_t *found = NULL;
	for (int i = 0; i < total; i++) {
		node_t *n = toplevels[i];
		if (n == NULL || n == exclude || n->client == NULL || node_is_invisible(n) || n->hidden ||
			node_is_minimized(n) || !IS_TILED(n->client))
			continue;
		const struct wlr_box rect = node_current_rect(n);
		if (wlr_box_contains_point(&rect, lx, ly))
			found = n;
	}
	free(toplevels);
	return found;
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

// show drop hint for the target row, or the target window inside row
static void overview_update_highlight(output_t *output, const double x, const double y) {
	if (!overview.input.dragging || overview.input.node == NULL) {
		overview_highlight_hide();
		return;
	}
	overview_hit_t hit;
	if (output == NULL || !overview_map_point(output, x, y, &hit)) {
		overview_highlight_hide();
		return;
	}

	if (hit.desktop == overview.input.node->desktop && output->width > 0 && output->height > 0) {
		node_t *target = overview_window_at(hit.desktop, output->lx + hit.x, output->ly + hit.y,
			overview.input.node);
		if (target != NULL) {
			const struct wlr_box rect = node_current_rect(target);
			const double sx = (double)(rect.x - output->lx) * (double)hit.box.width / (double)output->width;
			const double sy = (double)(rect.y - output->ly) * (double)hit.box.height /
				(double)output->height;
			const double sw = (double)rect.width * (double)hit.box.width / (double)output->width;
			const double sh = (double)rect.height * (double)hit.box.height / (double)output->height;
			const struct wlr_box box = {
				.x = hit.box.x + (int)lround(sx),
				.y = hit.box.y + (int)lround(sy),
				.width = (int)lround(sw),
				.height = (int)lround(sh),
			};
			overview_highlight_set(output, &box, true);
			return;
		}
	}
	overview_highlight_set(output, &hit.box, false);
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

static void overview_drop_window(output_t *output, node_t *node, desktop_t *desktop, const double x,
		const double y) {
	if (output == NULL || node == NULL || desktop == NULL)
		return;
	if (!tiling_drag_drop_at(node, output, desktop, output->lx + x, output->ly + y))
		return;
	if (overview.open && overview.output == output)
		overview_refresh();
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
		overview.input.dragging = true;
	}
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
		overview.input.press_x = x;
		overview.input.press_y = y;
		overview.input.node = overview_window_at(hit.desktop, output->lx + hit.x, output->ly + hit.y,
			NULL);
		overview_highlight_hide();
		return true;
	}

	if (!overview.input.pressed)
		return true;
	const overview_input_t input = overview.input;
	overview.input = (overview_input_t){0};
	overview_highlight_hide();

	if (input.dragging) {
		if (input.node != NULL) {
			overview_hit_t hit;
			if (overview_map_point(output, x, y, &hit))
				overview_drop_window(output, input.node, hit.desktop, hit.x, hit.y);
		}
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
	overview.input = (overview_input_t){0};
	overview.axis_accum = 0.0;
	overview_highlight_hide();
}
