#include "animation.h"
#include "animation_internal.h"
#include "client.h"
#include "desktop/scene.h"
#include "effects/effects.h"
#include "input/cursor.h"
#include "output/output.h"
#include "protocol/workspace.h"
#include "server.h"
#include "surface.h"
#include "types.h"
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

static bool has_desktop_slide_for_output(const output_t *output) {
	animation_entry_t *entry;
	wl_list_for_each(entry, animation_list(), link)
		if (entry->kind == ANIM_KIND_DESKTOP_SLIDE && entry->output == output)
			return true;
	return false;
}

static bool has_workspace_slide_for_desktop(const output_t *output, const desktop_t *desktop,
		const animation_entry_t *exclude) {
	animation_entry_t *entry;
	wl_list_for_each(entry, animation_list(), link) {
		if (entry == exclude || entry->kind != ANIM_KIND_WORKSPACE_SLIDE || entry->output != output ||
			entry->node == NULL)
			continue;
		if (entry->node->desktop == desktop)
			return true;
	}
	return false;
}

void animation_finish_desktop_slide(animation_entry_t *entry) {
	output_t *output = entry->output;
	desktop_t *desktop = entry->desktop;
	const bool slide_out = entry->slide_out;
	const int to_x = entry->to.x;
	const int to_y = entry->to.y;

	wl_list_remove(&entry->link);
	free(entry);

	if (output == NULL)
		return;

	if (has_desktop_slide_for_output(output)) {
		if (desktop != NULL) {
			if (slide_out)
				desktop_scene_set_position(desktop, to_x, to_y);
			else
				desktop_scene_reset_position(desktop);
		}
		animation_schedule_output(output);
		return;
	}

	desktop_t *d;
	wl_list_for_each(d, &output->desk_list, link)
		desktop_scene_reset_position(d);

	if (output->desk != NULL) {
		workspace_update_visibility(output, output->desk);
		cursor_rebase();
	} else
		animation_schedule_output(output);
}

void animation_finish_workspace_slide(animation_entry_t *entry) {
	if (entry->kind == ANIM_KIND_DESKTOP_SLIDE) {
		animation_finish_desktop_slide(entry);
		return;
	}

	desktop_t *special_desk = NULL;
	if (entry->scene_tree != NULL) {
		if (!entry->slide_out) {
			wlr_scene_node_set_position(&entry->scene_tree->node, entry->to.x, entry->to.y);
		} else if (entry->node != NULL && entry->node->client != NULL) {
			const output_t *out = entry->output;
			const bool shown_now = out != NULL && entry->node->output == out &&
				entry->node->desktop == out->desk;
			client_set_visible(entry->node->client, shown_now);
			if (!shown_now && entry->node->desktop != NULL && entry->node->desktop->special &&
				!has_workspace_slide_for_desktop(out, entry->node->desktop, entry))
				special_desk = entry->node->desktop;
		}
	}

	output_t *output = entry->output;
	animation_schedule_output(output);
	wl_list_remove(&entry->link);
	free(entry);

	if (special_desk != NULL && output != NULL && output->desk != NULL) {
		workspace_update_visibility(output, output->desk);
		cursor_rebase();
	}
}

void animation_finish_workspace_slides(output_t *output) {
	if (output == NULL)
		return;

	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, animation_list(), link)
		if (entry->output == output && (entry->kind == ANIM_KIND_WORKSPACE_SLIDE ||
			entry->kind == ANIM_KIND_DESKTOP_SLIDE))
			animation_finish_workspace_slide(entry);
}

void animation_cancel_workspace_slides(void) {
	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, animation_list(), link)
		if (entry->kind == ANIM_KIND_WORKSPACE_SLIDE || entry->kind == ANIM_KIND_DESKTOP_SLIDE)
			animation_finish_workspace_slide(entry);
}

bool animation_workspace_switch_active(const output_t *output) {
	animation_entry_t *entry;
	wl_list_for_each(entry, animation_list(), link)
		if ((entry->kind == ANIM_KIND_WORKSPACE_SLIDE || entry->kind == ANIM_KIND_DESKTOP_SLIDE) &&
			entry->output == output)
			return true;

	return false;
}

bool animation_node_workspace_slide_out(const node_t *node) {
	animation_entry_t *entry;
	wl_list_for_each(entry, animation_list(), link)
		if (entry->node == node && entry->kind == ANIM_KIND_WORKSPACE_SLIDE)
			return entry->slide_out;
	return false;
}

static void configure_slide_entry(animation_entry_t *entry, output_t *output,
		const struct wlr_box to, const bool slide_out) {
	entry->output = output;
	entry->to = to;
	entry->kind = ANIM_KIND_WORKSPACE_SLIDE;
	entry->slide_out = slide_out;
	entry->eased = 0.0;
	entry->progress = 0.0;
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	entry->duration_ms = animation_get_duration();
	animation_entry_apply_config(entry, ANIM_TYPE_WORKSPACE_SLIDE);
}

void animation_apply_slide_position(const animation_entry_t *entry) {
	if (entry->from.x == entry->to.x && entry->from.y == entry->to.y)
		return;

	const int x = (int)(entry->from.x + (entry->to.x - entry->from.x) * entry->eased);
	const int y = (int)(entry->from.y + (entry->to.y - entry->from.y) * entry->eased);
	wlr_scene_node_set_position(&entry->scene_tree->node, x, y);
}

bool animation_start_workspace_slide(output_t *output, node_t *node,
		struct wlr_scene_tree *scene_tree, const struct wlr_box from, const struct wlr_box to,
		const bool slide_out) {
	if (!node || !scene_tree || !output || !settings.enable_animations)
		return false;

	if (!animation_type_enabled(ANIM_TYPE_WORKSPACE_SLIDE))
		return false;
	if (node->client && node->client->flags.anim_disabled)
		return false;

	const float opacity = node->client != NULL ? node->client->opacity : 1.0f;
	animation_entry_t *entry = animation_entry_find(node);
	if (entry) {
		entry->from.x = scene_tree->node.x;
		entry->from.y = scene_tree->node.y;
		entry->from.width = to.width;
		entry->from.height = to.height;
		configure_slide_entry(entry, output, to, slide_out);
		entry->from_opacity = opacity;
		entry->to_opacity = opacity;
		animation_schedule_output(output);
		wlr_log(WLR_DEBUG, "Workspace_slide update entry=%p node=%u from=(%d,%d) to=(%d,%d)",
			(void *)entry, node->id, entry->from.x, entry->from.y, to.x, to.y);
		return true;
	}

	entry = animation_entry_create();
	if (!entry)
		return false;

	entry->node = node;
	entry->scene_tree = scene_tree;
	entry->from = from;
	configure_slide_entry(entry, output, to, slide_out);
	entry->from_opacity = opacity;
	entry->to_opacity = opacity;

	wlr_scene_node_set_position(&scene_tree->node, entry->from.x, entry->from.y);
	animation_schedule_output(output);
	wlr_log(WLR_DEBUG, "Workspace_slide entry=%p node=%u from=(%d,%d) to=(%d,%d)", (void *)entry,
		node->id, from.x, from.y, to.x, to.y);
	return true;
}

static animation_entry_t *find_desktop_slide(const desktop_t *desktop) {
	animation_entry_t *entry;
	wl_list_for_each(entry, animation_list(), link)
		if (entry->kind == ANIM_KIND_DESKTOP_SLIDE && entry->desktop == desktop)
			return entry;
	return NULL;
}

void animation_apply_desktop_slide_position(const animation_entry_t *entry) {
	if (entry->desktop == NULL || (entry->from.x == entry->to.x && entry->from.y == entry->to.y))
		return;

	const int x = (int)(entry->from.x + (entry->to.x - entry->from.x) * entry->eased);
	const int y = (int)(entry->from.y + (entry->to.y - entry->from.y) * entry->eased);
	desktop_scene_set_position(entry->desktop, x, y);
}

bool animation_start_desktop_slide(output_t *output, desktop_t *desktop, const struct wlr_box from,
		const struct wlr_box to, const bool slide_out) {
	if (desktop == NULL || output == NULL || !settings.enable_animations)
		return false;

	if (!animation_type_enabled(ANIM_TYPE_WORKSPACE_SLIDE))
		return false;

	animation_entry_t *entry = find_desktop_slide(desktop);
	if (entry != NULL) {
		desktop_scene_get_position(desktop, &entry->from.x, &entry->from.y);
		entry->from.width = to.width;
		entry->from.height = to.height;
		configure_slide_entry(entry, output, to, slide_out);
		entry->kind = ANIM_KIND_DESKTOP_SLIDE;
		animation_schedule_output(output);
		return true;
	}

	entry = animation_entry_create();
	if (!entry)
		return false;

	entry->desktop = desktop;
	entry->from = from;
	configure_slide_entry(entry, output, to, slide_out);
	entry->kind = ANIM_KIND_DESKTOP_SLIDE;
	entry->from_opacity = 1.0f;
	entry->to_opacity = 1.0f;
	desktop_scene_set_position(desktop, from.x, from.y);
	animation_schedule_output(output);
	return true;
}

bool animation_start_overlay_slide(output_t *output, node_t *node, struct wlr_scene_tree *scene_tree,
		const struct wlr_box from, const struct wlr_box to, const bool slide_out) {
	if (!animation_start_workspace_slide(output, node, scene_tree, from, to, slide_out))
		return false;

	animation_entry_t *entry = animation_entry_find(node);
	if (entry == NULL || node->client == NULL)
		return true;

	entry->from_opacity = slide_out ? node->client->opacity : 0.0f;
	entry->to_opacity = slide_out ? 0.0f : node->client->opacity;
	if (entry->from_opacity != entry->to_opacity)
		surface_set_opacity(&scene_tree->node, entry->from_opacity);

	return true;
}

void animation_update_blur_slide(output_t *output, animation_entry_t *entry) {
	if (!output || !entry->node || !entry->node->client)
		return;

	view_t *tl = entry->node->client->view;
	if (!tl)
		return;
	effects_update_slide_blur(output, tl);
}

void animation_update_blur_desktop_slide(output_t *output, const animation_entry_t *entry) {
	if (output == NULL || entry->desktop == NULL)
		return;

	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (view->node == NULL || view->node->client == NULL || view->node->desktop != entry->desktop ||
			!view->node->client->flags.shown)
			continue;
		effects_update_slide_blur(output, view);
	}
}
