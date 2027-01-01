#include "animation.h"
#include "animation_internal.h"
#include "client.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

void animation_resize_release_view(view_t *view) {
	if (!view)
		return;
	if (view->content_tree)
		wlr_scene_subsurface_tree_set_clip(&view->content_tree->node, NULL);
	view_remove_saved_buffer(view);
}

static bool resize_entry_crosses_axes(const animation_entry_t *entry);

bool animation_entry_box(const animation_entry_t *entry, struct wlr_box *out) {
	if (!entry)
		return false;

	double e = entry->eased;
	double ew = e, eh = e;
	if (entry->kind == ANIM_KIND_RESIZE && resize_entry_crosses_axes(entry)) {
		const bool grow_w = entry->to.width > entry->from.width;
		double shrink_e = e * 2.0 > 1.0 ? 1.0 : e * 2.0;
		if (shrink_e < 0.0)
			shrink_e = 0.0;
		double grow_e = 0.0;
		if (entry->resize_grow_phase) {
			shrink_e = 1.0;
			grow_e = e * 2.0 - 1.0;
			if (grow_e < 0.0)
				grow_e = 0.0;
			if (grow_e > 1.0)
				grow_e = 1.0;
		}
		ew = grow_w ? grow_e : shrink_e;
		eh = grow_w ? shrink_e : grow_e;
	}
	struct wlr_box r = {
		.x = (int)(entry->from.x + (entry->to.x - entry->from.x) * e),
		.y = (int)(entry->from.y + (entry->to.y - entry->from.y) * e),
		.width = (int)(entry->from.width + (entry->to.width - entry->from.width) * ew),
		.height = (int)(entry->from.height + (entry->to.height - entry->from.height) * eh),
	};
	r.width = MAX(r.width, 1);
	r.height = MAX(r.height, 1);

	const int from_right = entry->from.x + entry->from.width;
	const int to_right = entry->to.x + entry->to.width;
	if (entry->from.x == entry->to.x)
		r.x = entry->from.x;
	else if (from_right == to_right)
		r.x = from_right - r.width;

	const int from_bottom = entry->from.y + entry->from.height;
	const int to_bottom = entry->to.y + entry->to.height;
	if (entry->from.y == entry->to.y)
		r.y = entry->from.y;
	else if (from_bottom == to_bottom)
		r.y = from_bottom - r.height;

	*out = r;
	return true;
}

bool animation_start_resize(view_t *view, struct wlr_box from, struct wlr_box to) {
	if (!view || !view->scene_tree || !view->content_tree || !view->node || !view->node->client ||
		!settings.enable_animations)
		return false;

	if (!animation_type_enabled(ANIM_TYPE_RESIZE) || view->node->client->flags.anim_disabled)
		return false;

	// skip if size didn't change
	if (from.width == to.width && from.height == to.height)
		return false;

	// skip trivially small size changes
	if (abs(to.width - from.width) < 10 && abs(to.height - from.height) < 10)
		return false;

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	animation_entry_t *entry = animation_entry_find(view->node);
	double carry_velocity = 0.0;
	if (entry) {
		const struct wlr_box old_from = entry->from;
		const struct wlr_box old_to = entry->to;
		animation_entry_tick(entry, now);
		animation_entry_box(entry, &from);
		const double v_e = entry->spring_clamped ? 0.0 : entry->spring_velocity;
		const double vx = (double)(old_to.x - old_from.x) * v_e;
		const double vy = (double)(old_to.y - old_from.y) * v_e;
		const double vw = (double)(old_to.width - old_from.width) * v_e;
		const double vh = (double)(old_to.height - old_from.height) * v_e;
		const double dx = (double)(to.x - from.x);
		const double dy = (double)(to.y - from.y);
		const double dw = (double)(to.width - from.width);
		const double dh = (double)(to.height - from.height);
		const double denom = dx * dx + dy * dy + dw * dw + dh * dh;
		if (denom > 0.0)
			carry_velocity = (vx * dx + vy * dy + vw * dw + vh * dh) / denom;
	} else {
		entry = animation_entry_create();
		if (!entry)
			return false;
	}

	entry->kind = ANIM_KIND_RESIZE;
	entry->node = view->node;
	entry->view = view;
	entry->scene_tree = view->scene_tree;
	entry->output = view->node->output;
	entry->from = from;
	entry->to = to;
	entry->resize_grow_phase = false;
	const bool growing = to.width >= from.width && to.height >= from.height;
	entry->resize_target_snapshot_ready = !growing;
	entry->start = now;
	entry->duration_ms = animation_get_duration();
	entry->from_opacity = view->node->client->opacity;
	entry->to_opacity = view->node->client->opacity;
	entry->eased = 0.0;
	entry->progress = 0.0;
	animation_entry_apply_config(entry, ANIM_TYPE_RESIZE);
	if (entry->use_spring)
		entry->spring_initial_velocity = carry_velocity;

	if (growing) {
		view_remove_saved_buffer(view);
		view_save_buffer(view);
	}

	// position scene tree at start of animation
	wlr_scene_node_set_position(&view->scene_tree->node, from.x, from.y);

	animation_update_resize_entry(entry);

	wlr_log(WLR_DEBUG, "Start resize entry=%p node=%u from=(%d,%d %dx%d) to=(%d,%d %dx%d)",
		(void *)entry, entry->node ? entry->node->id : 0, from.x, from.y, from.width, from.height, to.x,
		to.y, to.width, to.height);

	animation_schedule_output(view->node->output);
	return true;
}

static int resize_surface_offset(const int anim_start, const int anim_span, const int target_start,
		const int target_span, const int geo_span, const int resting) {
	int offset;
	if (anim_start == target_start)
		offset = resting;
	else if (anim_start + anim_span == target_start + target_span)
		offset = anim_span - geo_span;
	else
		offset = (anim_span - geo_span) / 2;

	return offset > 0 ? offset : 0;
}

static int resize_entry_anchor(const animation_entry_t *entry, bool horizontal) {
	const int anchor = horizontal ? entry->view->content_anchor_x : entry->view->content_anchor_y;
	if (anchor != 0)
		return anchor;

	const int from_start = horizontal ? entry->from.x : entry->from.y;
	const int from_span = horizontal ? entry->from.width : entry->from.height;
	const int to_start = horizontal ? entry->to.x : entry->to.y;
	const int to_span = horizontal ? entry->to.width : entry->to.height;
	if (from_start == to_start)
		return -1;
	if (from_start + from_span == to_start + to_span)
		return 1;
	return 0;
}

static bool resize_entry_crosses_axes(const animation_entry_t *entry) {
	return (entry->to.width > entry->from.width && entry->to.height < entry->from.height) ||
		(entry->to.width < entry->from.width && entry->to.height > entry->from.height);
}

typedef struct {
	struct wlr_box content_offset;
	struct wlr_box border_size;
	int content_x, content_y;
} resize_layout_result_t;

static void resize_layout_frozen(animation_entry_t *entry, const struct wlr_box content_area,
		const decoration_insets_t insets, resize_layout_result_t *out) {
	// snapshot keeps window geometry inside it, excluding client-side shadows
	struct wlr_box content = entry->view->saved_content;
	if (content.width <= 0 || content.height <= 0)
		return;

	view_t *view = entry->view;
	const int geo_w = (int)view->geometry.width;
	const int geo_h = (int)view->geometry.height;
	const bool live_covers = geo_w > 0 && geo_h > 0 && geo_w >= content_area.width &&
		geo_h >= content_area.height;
	const bool saved_covers = content.width >= content_area.width &&
		content.height >= content_area.height;
	int anchor_x = resize_entry_anchor(entry, true);
	int anchor_y = resize_entry_anchor(entry, false);
	const int raw_anchor_x = anchor_x;
	const int raw_anchor_y = anchor_y;
	// pin snapshot to start when client can fill final slot
	const struct wlr_box target_content = view_frame_to_content((struct wlr_box){
		.width = entry->to.width,
		.height = entry->to.height,
	}, insets);
	const int min_w = entry->node ? entry->node->constraints.min_width : 0;
	const int min_h = entry->node ? entry->node->constraints.min_height : 0;
	if (anchor_x > 0 && target_content.width > 0 && (min_w == 0 || target_content.width >= min_w))
		anchor_x = -1;
	if (anchor_y > 0 && target_content.height > 0 && (min_h == 0 || target_content.height >= min_h))
		anchor_y = -1;
	const bool crossing = resize_entry_crosses_axes(entry);
	const bool growing = entry->to.width >= entry->from.width &&
		entry->to.height >= entry->from.height;
	int ax = 0, ay = 0;
	if (crossing && !entry->resize_grow_phase && saved_covers) {
		// crop snapshot
		view_set_resize_content(view, false);
		ax = view_anchor_offset(anchor_x, content_area.width, content.width);
		ay = view_anchor_offset(anchor_y, content_area.height, content.height);
		const struct wlr_box crop = {
			.x = content.x - ax,
			.y = content.y - ay,
			.width = content_area.width,
			.height = content_area.height,
		};
		struct wlr_box visible = {0};
		view_crop_saved_buffer(view, crop, &visible);
		if (visible.width > 0 && visible.height > 0) {
			wlr_scene_node_set_position(&view->saved_surface_tree->node, insets.left + ax - content.x,
				insets.top + ay - content.y);
		}
	} else if (crossing || (growing && (live_covers || !entry->resize_target_snapshot_ready))) {
		// mixed-axis
		view_set_resize_content(view, true);
		ax = view_anchor_offset(crossing ? raw_anchor_x : anchor_x, content_area.width, geo_w);
		ay = view_anchor_offset(crossing ? raw_anchor_y : anchor_y, content_area.height, geo_h);
		struct wlr_box clip = {
			.x = view->geometry.x - ax,
			.y = view->geometry.y - ay,
			.width = content_area.width,
			.height = content_area.height,
		};
		wlr_scene_subsurface_tree_set_clip(&view->content_tree->node, &clip);
		wlr_scene_node_set_position(&view->content_tree->node, insets.left + ax, insets.top + ay);
	} else if (!saved_covers) {
		// snapshot smaller than frame: scale uniformly as a last resort
		view_set_resize_content(view, false);
		ax = 0;
		ay = 0;
		view_scale_saved_buffer_cover(view, content_area.width, content_area.height);
		wlr_scene_node_set_position(&view->saved_surface_tree->node, insets.left, insets.top);
	} else {
		// crop snapshot to animated frame at native scale
		view_set_resize_content(view, false);
		ax = view_anchor_offset(anchor_x, content_area.width, content.width);
		ay = view_anchor_offset(anchor_y, content_area.height, content.height);
		const struct wlr_box crop = {
			.x = content.x - ax,
			.y = content.y - ay,
			.width = content_area.width,
			.height = content_area.height,
		};
		struct wlr_box visible = {0};
		view_crop_saved_buffer(view, crop, &visible);
		if (visible.width > 0 && visible.height > 0) {
			wlr_scene_node_set_position(&view->saved_surface_tree->node, insets.left + ax - content.x,
				insets.top + ay - content.y);
		}
	}
	wlr_scene_node_set_position(&view->content_tree->node, insets.left + ax, insets.top + ay);
	out->content_offset = (struct wlr_box){0};
	out->border_size.width = content_area.width + insets.left + insets.right;
	out->border_size.height = content_area.height + insets.top + insets.bottom;
}

static void resize_layout_tiled(animation_entry_t *entry, const struct wlr_box content_area,
		const decoration_insets_t insets, resize_layout_result_t *out) {
	struct wlr_box raw_offset = {0};
	struct wlr_box surface_size = {0};
	struct wlr_box border_offset = {0};

	view_resolve_tiled_layout(entry->view, content_area, &raw_offset, &surface_size, &border_offset);

	out->border_size.width = surface_size.width + insets.left + insets.right;
	out->border_size.height = surface_size.height + insets.top + insets.bottom;
	out->content_offset = border_offset;
	out->content_x = raw_offset.x + insets.left;
	out->content_y = raw_offset.y + insets.top;

	struct wlr_box clip = view_tiled_content_clip(entry->view, content_area, raw_offset, surface_size);
	wlr_scene_subsurface_tree_set_clip(&entry->view->content_tree->node, &clip);
}

static void resize_layout_free(animation_entry_t *entry, const struct wlr_box box,
		const struct wlr_box content_area, const decoration_insets_t insets,
		resize_layout_result_t *out) {
	const int geo_w = (int)entry->view->geometry.width;
	const int geo_h = (int)entry->view->geometry.height;
	const struct wlr_box target_content = view_frame_to_content((struct wlr_box){
		.width = entry->to.width,
		.height = entry->to.height
	}, insets);
	struct wlr_box target_offset = {0};
	struct wlr_box surface_size = {0};
	view_resolve_content_layout(entry->view, target_content, &target_offset, NULL);
	view_resolve_content_layout(entry->view, content_area, NULL, &surface_size);

	out->border_size.width = surface_size.width + insets.left + insets.right;
	out->border_size.height = surface_size.height + insets.top + insets.bottom;

	out->content_offset.x = resize_surface_offset(box.x, content_area.width, entry->to.x,
		target_content.width, geo_w, target_offset.x);
	out->content_offset.y = resize_surface_offset(box.y, content_area.height, entry->to.y,
		target_content.height, geo_h, target_offset.y);
	out->content_x = out->content_offset.x + insets.left;
	out->content_y = out->content_offset.y + insets.top;

	struct wlr_box clip = {
		.x = entry->view->geometry.x,
		.y = entry->view->geometry.y,
		.width = surface_size.width,
		.height = surface_size.height,
	};
	wlr_scene_subsurface_tree_set_clip(&entry->view->content_tree->node, &clip);
}

static void resize_entry_update_decorations(animation_entry_t *entry,
		const resize_layout_result_t *layout) {
	const struct wlr_box *content_offset = &layout->content_offset;
	const struct wlr_box *border_size = &layout->border_size;
	const unsigned int bw = entry->node &&
		entry->node->client ? (unsigned int)node_border_width(entry->node) : 0;

	// update borders to follow the animated size
	if (entry->view->border_tree) {
		update_borders(entry->view->border_tree, entry->view->border_rects, *border_size, bw,
			content_offset->x, content_offset->y);
		if (entry->node && entry->node->client)
			update_border_colors(entry->node->client);
	}

	// update rounded corners every animation tick
	if (entry->view->rounded) {
		if (entry->view->rounded->border_shader_node && bw > 0) {
			int new_fw = border_size->width + 2 * (int)bw;
			int new_fh = border_size->height + 2 * (int)bw;
			if (new_fw > 0 && new_fh > 0)
				wlr_scene_buffer_set_dest_size(entry->view->rounded->border_shader_node, new_fw, new_fh);
		}
		entry->view->rounded->border_dirty = true;
		entry->view->rounded->round_dirty = true;
	}

	// follow animated frame with shadow and glow too
	if (entry->view->shadow)
		entry->view->shadow->shadow_geometry_dirty = true;
	if (entry->view->glow)
		entry->view->glow->glow_geometry_dirty = true;

	// keep decoration on animated frame
	decoration_arrange(entry->view, (struct wlr_box){
		.x = content_offset->x,
		.y = content_offset->y,
		.width = border_size->width,
		.height = border_size->height,
	});
}

void animation_update_resize_entry(animation_entry_t *entry) {
	if (!entry->view || !entry->view->content_tree)
		return;

	if (entry->from.width <= 0 || entry->from.height <= 0)
		return;

	if (!entry->resize_grow_phase && resize_entry_crosses_axes(entry) && entry->eased >= 0.5)
		entry->resize_grow_phase = true;

	struct wlr_box box;
	if (!animation_entry_box(entry, &box))
		return;

	// update scene tree position
	wlr_scene_node_set_position(&entry->view->scene_tree->node, box.x, box.y);

	decoration_insets_t insets = decoration_insets_for(entry->view);
	insets.left = insets.left > 0 ? insets.left : 0;
	insets.right = insets.right > 0 ? insets.right : 0;
	insets.top = insets.top > 0 ? insets.top : 0;
	insets.bottom = insets.bottom > 0 ? insets.bottom : 0;
	// surface sits inside frame reserved by decoration
	const struct wlr_box content_area = view_frame_to_content((struct wlr_box){
		.width = box.width,
		.height = box.height
	}, insets);

	if (!entry->resize_target_snapshot_ready && (entry->resize_grow_phase ||
			(entry->to.width >= entry->from.width && entry->to.height >= entry->from.height))) {
		const struct wlr_box target_content = view_frame_to_content((struct wlr_box){
			.width = entry->to.width,
			.height = entry->to.height,
		}, insets);
		view_remove_saved_buffer(entry->view);
		view_save_buffer(entry->view);
		if (entry->view->saved_surface_tree && target_content.width > 0 && target_content.height > 0 &&
			entry->view->saved_content.width >= target_content.width &&
			entry->view->saved_content.height >= target_content.height)
			entry->resize_target_snapshot_ready = true;
	}

	const bool frozen = entry->view->saved_surface_tree != NULL;

	// border geometry is in tile coordinates and wraps whole frame
	resize_layout_result_t layout = {
		.border_size = box,
	};

	const client_t *c = entry->node ? entry->node->client : NULL;
	if (frozen)
		resize_layout_frozen(entry, content_area, insets, &layout);
	else if (c != NULL && IS_TILED(c))
		resize_layout_tiled(entry, content_area, insets, &layout);
	else
		resize_layout_free(entry, box, content_area, insets, &layout);

	entry->border_offset = layout.content_offset;
	entry->border_size = layout.border_size;

	if (!frozen && c != NULL && (IS_TILED(c) || c->state == STATE_FLOATING ||
		c->state == STATE_FULLSCREEN))
		wlr_scene_node_set_position(&entry->view->content_tree->node, layout.content_x, layout.content_y);

	resize_entry_update_decorations(entry, &layout);
}

bool animation_is_resizing(node_t *node) {
	if (!node)
		return false;
	animation_entry_t *entry;
	wl_list_for_each(entry, animation_list(), link)
		if (entry->node == node && entry->kind == ANIM_KIND_RESIZE)
			return true;
	return false;
}

bool animation_get_resize_border(view_t *view, struct wlr_box *offset, struct wlr_box *size) {
	if (!view || !view->node)
		return false;

	animation_entry_t *entry = NULL;
	animation_entry_t *it;
	wl_list_for_each(it, animation_list(), link)
		if (it->node == view->node && it->kind == ANIM_KIND_RESIZE) {
			entry = it;
		break;
	}
	if (!entry)
		return false;

	if (offset)
		*offset = entry->border_offset;
	if (size)
		*size = entry->border_size;
	return true;
}
