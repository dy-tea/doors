#include "animation.h"
#include "animation_internal.h"
#include "bezier.h"
#include "desktop/scene.h"
#include "effects/effects.h"
#include "macros.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/layer.h"
#include "spring.h"
#include "str.h"
#include "surface.h"
#include "transaction.h"
#include "types.h"
#include "view.h"
#include <pixman.h>
#include <stdio.h>
#include <stdlib.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

static struct wl_list animations;
static uint32_t animation_duration_ms = 180;

struct wl_list *animation_list(void) {
	return &animations;
}

static char default_bezier_name[64] = "default";

static const char *anim_type_names[ANIM_TYPE_COUNT] = {
	[ANIM_TYPE_GEOMETRY] = "geometry",
	[ANIM_TYPE_RESIZE] = "resize",
	[ANIM_TYPE_FADE_IN] = "fade_in",
	[ANIM_TYPE_FADE_OUT] = "fade_out",
	[ANIM_TYPE_FADE_IN_LAYER] = "fade_in_layer",
	[ANIM_TYPE_FADE_OUT_LAYER] = "fade_out_layer",
	[ANIM_TYPE_WORKSPACE_SLIDE] = "workspace_slide",
	[ANIM_TYPE_OVERVIEW_OPEN_CLOSE] = "overview_open_close",
};

static animation_type_config_t anim_type_configs[ANIM_TYPE_COUNT];

void animation_entry_apply_config(animation_entry_t *entry, const enum animation_type type) {
	if (type < 0 || type >= ANIM_TYPE_COUNT)
		return;

	animation_type_config_t *cfg = &anim_type_configs[type];

	entry->use_spring = false;

	// spring takes priority over bezier
	if (cfg->spring_name[0] != '\0' && spring_exists(cfg->spring_name)) {
		entry->use_spring = true;
		entry->spring_velocity = 0.0;
		entry->spring_initial_velocity = 0.0;
		entry->spring_done = false;
		entry->spring_clamped = false;
		entry->spring_start = entry->start;
		snprintf(entry->curve_name, sizeof(entry->curve_name), "%s", cfg->spring_name);
		return;
	}

	if (cfg->bezier_name[0] != '\0' && bezier_exists(cfg->bezier_name))
		snprintf(entry->curve_name, sizeof(entry->curve_name), "%s", cfg->bezier_name);

	if (cfg->duration_ms > 0)
		entry->duration_ms = cfg->duration_ms;
}

int animation_type_from_name(const char *name) {
	for (int i = 0; i < ANIM_TYPE_COUNT; i++)
		if (streq(name, anim_type_names[i]))
			return i;

	return -1;
}

bool animation_set_type_config(const char *type_name, const char *bezier_name,
		const uint32_t duration_ms) {
	const int idx = animation_type_from_name(type_name);
	if (idx < 0)
		return false;

	if (bezier_name) {
		if (bezier_name[0] == '\0' || bezier_exists(bezier_name))
			snprintf(anim_type_configs[idx].bezier_name, sizeof(anim_type_configs[idx].bezier_name), "%s",
				bezier_name);
		else
			return false;
	}
	if (duration_ms > 0)
		anim_type_configs[idx].duration_ms = duration_ms;

	return true;
}

const char *animation_type_get_bezier(const char *type_name) {
	const int idx = animation_type_from_name(type_name);
	if (idx < 0)
		return NULL;
	return anim_type_configs[idx].bezier_name[0] ? anim_type_configs[idx].bezier_name : NULL;
}

uint32_t animation_type_get_duration(const char *type_name) {
	const int idx = animation_type_from_name(type_name);
	if (idx < 0)
		return 0;
	return anim_type_configs[idx].duration_ms;
}

animation_entry_t *animation_entry_create(void) {
	animation_entry_t *entry = calloc(1, sizeof(*entry));
	if (!entry)
		return NULL;

	entry->from_opacity = 1.0f;
	entry->to_opacity = 1.0f;
	wl_list_insert(&animations, &entry->link);
	wlr_log(WLR_DEBUG, "Created entry %p", (void *)entry);
	return entry;
}

static bool animation_entry_is_fade(const animation_entry_t *entry) {
	return entry->kind == ANIM_KIND_FADE_IN || entry->kind == ANIM_KIND_FADE_OUT;
}

animation_entry_t *animation_entry_find(const node_t *node) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->node == node && !animation_entry_is_fade(entry))
			return entry;

	return NULL;
}

static animation_entry_t *animation_entry_find_fade(const node_t *node) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->node == node && animation_entry_is_fade(entry))
			return entry;

	return NULL;
}

bool animation_node_has_fade(const node_t *node) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->node == node && entry->from_opacity != entry->to_opacity)
			return true;

	return false;
}

bool animation_is_opacity_fading(view_t *view) {
	if (!view)
		return false;

	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link) {
		if (entry->view == view && entry->from_opacity != entry->to_opacity)
			return true;
	}

	return false;
}

bool animation_is_layer_opacity_fading(layer_surface_t *layer) {
	if (!layer || !layer->scene_tree)
		return false;

	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link) {
		if (entry->scene_tree == layer->scene_tree && entry->from_opacity != entry->to_opacity)
			return true;
	}

	return false;
}

static double elapsed_ms(const struct timespec start, const struct timespec now) {
	return (double)(now.tv_sec - start.tv_sec) * 1000.0 + (double)(now.tv_nsec - start.tv_nsec) /
		1000000.0;
}

void animation_set_bezier(const char *name) {
	if (name && name[0] != '\0') {
		if (bezier_exists(name)) {
			str_copy(default_bezier_name, sizeof(default_bezier_name), name);
			wlr_log(WLR_DEBUG, "Default bezier set to '%s'", name);
		} else {
			wlr_log(WLR_ERROR, "No such bezier curve '%s'", name);
		}
	}
}

const char *animation_get_bezier(void) {
	return default_bezier_name;
}

void animation_set_duration(const uint32_t ms) {
	if (ms > 0) {
		animation_duration_ms = ms;
		wlr_log(WLR_DEBUG, "Default duration set to %u ms", ms);
	}
}

uint32_t animation_get_duration(void) {
	return animation_duration_ms;
}

void animation_schedule_output(output_t *output) {
	if (!output || !output->wlr_output || !output->enabled)
		return;

	output_schedule_frame(output);
}

static double animation_opacity_eased(const animation_entry_t *entry) {
	return CLAMP(entry->eased, 0.0, 1.0);
}

void animation_entry_tick(animation_entry_t *entry, const struct timespec now) {
	if (entry->use_spring) {
		const double elapsed = elapsed_ms(entry->spring_start, now) / 1000.0;

		const spring_curve_t *curve = spring_find(entry->curve_name);

		if (curve) {
			double velocity = 0.0;
			const double value = spring_evaluate_at(curve, elapsed, 0.0, 1.0, entry->spring_initial_velocity,
				&velocity, &entry->spring_done);
			entry->spring_velocity = velocity;
			if (!entry->spring_clamped && value >= 1.0 - curve->value_epsilon)
				entry->spring_clamped = true;
			entry->eased = entry->spring_clamped ? 1.0 : value;
		} else {
			entry->eased = 1.0;
			entry->spring_done = true;
		}
	} else {
		entry->progress = elapsed_ms(entry->start, now) / (double)entry->duration_ms;
		if (entry->progress < 0.0)
			entry->progress = 0.0;
		if (entry->progress > 1.0)
			entry->progress = 1.0;

		const char *bname = entry->curve_name[0] ? entry->curve_name : default_bezier_name;
		entry->eased = bezier_evaluate(bname, entry->progress);
	}
}

static bool animation_entry_done(const animation_entry_t *entry) {
	if (entry->use_spring)
		return entry->spring_done;

	return entry->progress >= 1.0;
}

bool animation_set_type_spring(const char *type_name, const char *spring_name) {
	const int idx = animation_type_from_name(type_name);

	if (idx < 0)
		return false;
	if (!spring_name)
		return false;

	if (spring_name[0] == '\0' || spring_exists(spring_name)) {
		snprintf(anim_type_configs[idx].spring_name, sizeof(anim_type_configs[idx].spring_name), "%s",
			spring_name);
		return true;
	}

	return false;
}

const char *animation_type_get_spring(const char *type_name) {
	const int idx = animation_type_from_name(type_name);
	if (idx < 0)
		return NULL;

	return anim_type_configs[idx].spring_name[0] ? anim_type_configs[idx].spring_name : NULL;
}

bool animation_type_set_enabled(const char *type_name, const bool enabled) {
	const int idx = animation_type_from_name(type_name);
	if (idx < 0)
		return false;
	anim_type_configs[idx].enabled = enabled;
	if (idx == ANIM_TYPE_WORKSPACE_SLIDE && !enabled)
		animation_cancel_workspace_slides();
	return true;
}

bool animation_type_get_enabled(const char *type_name) {
	const int idx = animation_type_from_name(type_name);
	if (idx < 0)
		return true;
	return anim_type_configs[idx].enabled;
}

bool animation_type_enabled(const enum animation_type type) {
	if (type < 0 || type >= ANIM_TYPE_COUNT)
		return false;
	return anim_type_configs[type].enabled;
}

void animation_init(void) {
	ONCE();
	wl_list_init(&animations);

	for (int i = 0; i < ANIM_TYPE_COUNT; i++)
		anim_type_configs[i].enabled = true;
}

void animation_fini(void) {
	ONCE();
	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->from_opacity != entry->to_opacity && entry->scene_tree) {
			surface_set_opacity(&entry->scene_tree->node, entry->to_opacity);
		}
		wl_list_remove(&entry->link);
		free(entry);
	}
}

static void animation_entry_cancel(animation_entry_t *entry) {
	if (entry->node != NULL && entry->node->client && entry->scene_tree)
		surface_set_opacity(&entry->scene_tree->node, entry->node->client->opacity);
	else if (entry->from_opacity != entry->to_opacity && entry->scene_tree)
		surface_set_opacity(&entry->scene_tree->node, entry->to_opacity);

	if (entry->kind == ANIM_KIND_RESIZE)
		animation_resize_release_view(entry->view);

	wl_list_remove(&entry->link);
	free(entry);
}

void animation_cancel_node(const node_t *node) {
	if (!node)
		return;
	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->node != node)
			continue;
		wlr_log(WLR_DEBUG, "Cancel node %u entry=%p", node ? node->id : 0, (void *)entry);
		animation_entry_cancel(entry);
	}
}

void animation_cancel_view(view_t *view) {
	if (!view)
		return;

	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->view != view && entry->scene_tree != view->scene_tree &&
			entry->scene_tree != view->content_tree)
			continue;

		wlr_log(WLR_DEBUG, "Cancel toplevel entry=%p node=%u", (void *)entry,
			entry->node ? entry->node->id : 0);
		animation_entry_cancel(entry);
	}
}

void animation_cancel_scene_tree(const struct wlr_scene_tree *scene_tree) {
	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->scene_tree != scene_tree)
			continue;

		if (entry->from_opacity != entry->to_opacity) {
			surface_set_opacity(&entry->scene_tree->node, entry->to_opacity);
		}

		if (entry->saved_tree)
			wlr_scene_node_destroy(&entry->saved_tree->node);

		wl_list_remove(&entry->link);
		free(entry);
	}
}

void animation_cancel_output(output_t *output) {
	if (!output)
		return;

	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->kind == ANIM_KIND_OVERVIEW)
			continue;
		const bool on_output = entry->output == output || (entry->node != NULL &&
			entry->node->output == output);
		if (!on_output)
			continue;

		if (entry->node != NULL && entry->node->client && entry->scene_tree)
			surface_set_opacity(&entry->scene_tree->node, entry->node->client->opacity);

		if (entry->saved_tree)
			wlr_scene_node_destroy(&entry->saved_tree->node);

		if (entry->kind == ANIM_KIND_DESKTOP_SLIDE && entry->desktop != NULL)
			desktop_scene_reset_position(entry->desktop);

		wl_list_remove(&entry->link);
		free(entry);
	}
}

void animation_cancel_desktop(const desktop_t *desktop) {
	if (desktop == NULL)
		return;

	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->kind != ANIM_KIND_DESKTOP_SLIDE || entry->desktop != desktop)
			continue;
		wl_list_remove(&entry->link);
		free(entry);
	}
}

bool animation_fade_in(view_t *view) {
	if (!view || !view->node || !view->node->client || !view->scene_tree ||
		!settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_IN].enabled)
		return false;
	if (view->node->client->flags.anim_disabled)
		return false;

	animation_entry_t *entry = animation_entry_find_fade(view->node);
	if (entry) {
		entry->kind = ANIM_KIND_FADE_IN;
		entry->view = view;
		entry->from_opacity = 0.0f;
		entry->to_opacity = view->node->client->opacity;
		entry->view = view;
		entry->node = view->node;
		entry->scene_tree = view->scene_tree;
		entry->output = view->node->output;
		clock_gettime(CLOCK_MONOTONIC, &entry->start);
		entry->duration_ms = animation_duration_ms;
		entry->eased = 0.0;
		entry->progress = 0.0;
		animation_entry_apply_config(entry, ANIM_TYPE_FADE_IN);
	} else {
		entry = animation_entry_create();
		if (!entry)
			return false;

		entry->kind = ANIM_KIND_FADE_IN;
		entry->view = view;
		entry->node = view->node;
		entry->scene_tree = view->scene_tree;
		entry->output = view->node->output;
		entry->from.x = view->scene_tree->node.x;
		entry->from.y = view->scene_tree->node.y;
		entry->to = entry->from;
		entry->from_opacity = 0.0f;
		entry->to_opacity = view->node->client->opacity;
		clock_gettime(CLOCK_MONOTONIC, &entry->start);
		entry->duration_ms = animation_duration_ms;
		animation_entry_apply_config(entry, ANIM_TYPE_FADE_IN);
	}

	surface_set_opacity(&view->scene_tree->node, 0.0f);

	wlr_log(WLR_DEBUG, "Fade_in entry=%p", (void *)entry);
	animation_schedule_output(view->node->output);
	return true;
}

bool animation_fade_in_layer(layer_surface_t *layer) {
	if (!layer || !layer->scene_tree || !layer->output || !settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_IN_LAYER].enabled || layer->anim_disabled)
		return false;

	animation_entry_t *entry = animation_entry_create();
	if (!entry)
		return false;

	entry->node = NULL;
	entry->view = NULL;
	entry->scene_tree = layer->scene_tree;
	entry->output = layer->output;
	entry->from_opacity = 0.0f;
	entry->to_opacity = layer->opacity;
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	entry->duration_ms = animation_duration_ms;
	animation_entry_apply_config(entry, ANIM_TYPE_FADE_IN_LAYER);

	surface_set_opacity(&layer->scene_tree->node, 0.0f);

	wlr_log(WLR_DEBUG, "Fade_in_layer entry=%p", (void *)entry);
	animation_schedule_output(entry->output);
	return true;
}

bool animation_fade_out(view_t *view) {
	if (!view || !view->scene_tree || !view->node || !view->node->client || !view->node->output ||
		!settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_OUT].enabled)
		return false;
	if (view->node->client->flags.anim_disabled)
		return false;

	animation_entry_t *entry = animation_entry_create();
	if (!entry)
		return false;

	entry->node = NULL;
	entry->view = view;
	entry->scene_tree = view->scene_tree;
	entry->output = view->node->output;
	entry->from_opacity = view->node->client->opacity;
	entry->to_opacity = 0.0f;
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	entry->duration_ms = animation_duration_ms;
	animation_entry_apply_config(entry, ANIM_TYPE_FADE_OUT);

	wlr_log(WLR_DEBUG, "Fade_out entry=%p", (void *)entry);
	animation_schedule_output(entry->output);
	return true;
}

bool animation_fade_out_layer(layer_surface_t *layer) {
	if (!layer || !layer->saved_tree || !layer->output || !settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_OUT_LAYER].enabled || layer->anim_disabled)
		return false;

	animation_entry_t *entry = animation_entry_create();
	if (!entry)
		return false;

	entry->node = NULL;
	entry->view = NULL;
	entry->scene_tree = layer->saved_tree;
	entry->output = layer->output;
	entry->from_opacity = layer->opacity;
	entry->to_opacity = 0.0f;
	entry->saved_tree = layer->saved_tree;
	surface_set_opacity(&layer->saved_tree->node, layer->opacity);
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	entry->duration_ms = animation_duration_ms;
	animation_entry_apply_config(entry, ANIM_TYPE_FADE_OUT_LAYER);

	wlr_log(WLR_DEBUG, "Fade_out_layer entry=%p saved_tree=%p", (void *)entry,
		(void *)layer->saved_tree);
	animation_schedule_output(entry->output);
	return true;
}

static animation_entry_t *find_overview_animation(const output_t *output) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->kind == ANIM_KIND_OVERVIEW && entry->output == output)
			return entry;
	return NULL;
}

void animation_cancel_overview(output_t *output) {
	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->kind != ANIM_KIND_OVERVIEW || entry->output != output)
			continue;
		wl_list_remove(&entry->link);
		free(entry);
	}
}

bool animation_start_overview(output_t *output, const bool open) {
	if (!output)
		return false;

	if (!settings.enable_animations || !anim_type_configs[ANIM_TYPE_OVERVIEW_OPEN_CLOSE].enabled) {
		animation_cancel_overview(output);
		return false;
	}

	const double from = overview_get_progress();
	const double to = open ? 1.0 : 0.0;
	if (from == to) {
		// nothing to move
		animation_cancel_overview(output);
		return false;
	}

	animation_entry_t *entry = find_overview_animation(output);
	if (entry == NULL) {
		entry = animation_entry_create();
		if (entry == NULL)
			return false;
		entry->kind = ANIM_KIND_OVERVIEW;
		entry->output = output;
	}

	entry->node = NULL;
	entry->view = NULL;
	entry->scene_tree = NULL;
	entry->saved_tree = NULL;
	entry->overview_open_target = open;
	entry->from_progress = from;
	entry->to_progress = to;
	entry->use_spring = false;
	entry->curve_name[0] = '\0';
	entry->from_opacity = 1.0f;
	entry->to_opacity = 1.0f;
	entry->eased = 0.0;
	entry->progress = 0.0;
	entry->duration_ms = animation_duration_ms;
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	animation_entry_apply_config(entry, ANIM_TYPE_OVERVIEW_OPEN_CLOSE);

	animation_schedule_output(output);
	return true;
}

static void finish_overview_animation(animation_entry_t *entry) {
	const bool opened = entry->overview_open_target;
	output_t *output = entry->output;

	wl_list_remove(&entry->link);
	free(entry);

	overview_animation_finished(opened);
	animation_schedule_output(output);
}

bool animation_any_active(void) {
	return !wl_list_empty(&animations);
}

bool animation_get_geometry_progress(view_t *view, struct wlr_box *out) {
	if (!view || !view->node)
		return false;

	const animation_entry_t *entry = animation_entry_find(view->node);
	if (!entry)
		return false;

	if (entry->kind == ANIM_KIND_RESIZE || entry->kind == ANIM_KIND_GEOMETRY ||
			entry->kind == ANIM_KIND_WORKSPACE_SLIDE) {
		if (out)
			animation_entry_box(entry, out);
		return true;
	}

	return false;
}

bool animation_get_opacity_progress(view_t *view, float *out) {
	if (!view || !view->node)
		return false;

	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link) {
		if (entry->node != view->node || entry->from_opacity == entry->to_opacity)
			continue;
		if (out)
			*out = (float)(entry->from_opacity + (entry->to_opacity - entry->from_opacity) *
				animation_opacity_eased(entry));
		return true;
	}
	return false;
}

bool animation_has_fade_out(struct wlr_scene_tree *scene_tree) {
	if (!scene_tree)
		return false;

	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->scene_tree == scene_tree && entry->to_opacity < entry->from_opacity)
			return true;

	return false;
}

bool animation_apply_geometry(node_t *node, struct wlr_scene_tree *scene_tree,
		const struct wlr_box target, const bool animate) {
	struct wlr_box from;
	from.x = scene_tree->node.x;
	from.y = scene_tree->node.y;
	from.width = target.width;
	from.height = target.height;
	return animation_apply_geometry_from(node, scene_tree, from, target, animate);
}

bool animation_apply_geometry_from(node_t *node, struct wlr_scene_tree *scene_tree,
		struct wlr_box from, const struct wlr_box target, const bool animate) {
	if (!node || !scene_tree)
		return false;

	animation_entry_t *slide = animation_entry_find(node);
	if (slide && slide->kind == ANIM_KIND_WORKSPACE_SLIDE)
		return true;

	// if the size changes, delegate to the resize animation system
	if ((from.width != target.width || from.height != target.height) && node->client &&
			node->client->view && from.width > 0 && from.height > 0) {
		if (animation_start_resize(node->client->view, from, target))
			return true;
	}

	if (animation_is_resizing(node)) {
		animation_entry_t *entry = animation_entry_find(node);
		if (entry)
			entry->to = target;
		return true;
	}

	if (animation_node_has_fade(node)) {
		wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
		return false;
	}

	output_t *output = node->output;
	if (!animate || !settings.enable_animations || !output || !output->enabled || !node->client ||
			!node->client->flags.shown) {
		animation_cancel_node(node);
		wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
		return false;
	}

	if (!anim_type_configs[ANIM_TYPE_GEOMETRY].enabled) {
		animation_cancel_node(node);
		wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
		return false;
	}
	if (node->client && node->client->flags.anim_disabled) {
		animation_cancel_node(node);
		wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
		return false;
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	animation_entry_t *entry = animation_entry_find(node);
	double carry_velocity = 0.0;
	if (entry) {
		// keep running animation when layout target did not change
		if (entry->kind == ANIM_KIND_GEOMETRY && entry->to.x == target.x && entry->to.y == target.y &&
			entry->to.width == target.width && entry->to.height == target.height)
			return true;

		animation_entry_tick(entry, now);
		double e = entry->eased;
		const struct wlr_box old_from = entry->from;
		const struct wlr_box old_to = entry->to;
		from.x = (int)(entry->from.x + (entry->to.x - entry->from.x) * e);
		from.y = (int)(entry->from.y + (entry->to.y - entry->from.y) * e);
		const double v_e = entry->spring_clamped ? 0.0 : entry->spring_velocity;
		const double vx = (double)(old_to.x - old_from.x) * v_e;
		const double vy = (double)(old_to.y - old_from.y) * v_e;
		const double dx = (double)(target.x - from.x);
		const double dy = (double)(target.y - from.y);
		const double denom = dx * dx + dy * dy;
		if (denom > 0.0)
			carry_velocity = (vx * dx + vy * dy) / denom;
	} else {
		entry = animation_entry_create();
		if (!entry) {
			wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
			return false;
		}
	}

	entry->kind = ANIM_KIND_GEOMETRY;
	entry->node = node;
	entry->scene_tree = scene_tree;
	entry->from = from;
	entry->to = target;
	entry->start = now;
	entry->duration_ms = animation_duration_ms;
	entry->from_opacity = node->client->opacity;
	entry->to_opacity = node->client->opacity;
	entry->eased = 0.0;
	entry->progress = 0.0;
	animation_entry_apply_config(entry, ANIM_TYPE_GEOMETRY);
	if (entry->use_spring)
		entry->spring_initial_velocity = carry_velocity;

	if (entry->from.x == entry->to.x && entry->from.y == entry->to.y) {
		animation_cancel_node(node);
		wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
		return false;
	}

	wlr_scene_node_set_position(&scene_tree->node, entry->from.x, entry->from.y);
	animation_schedule_output(output);
	return true;
}

bool animation_update_output(output_t *output, const struct timespec now) {
	bool active = false;
	animation_entry_t *entry, *tmp;

	wl_list_for_each_safe(entry, tmp, &animations, link) {
		if (entry->kind == ANIM_KIND_OVERVIEW) {
			if (entry->output != output)
				continue;
			if (!settings.enable_animations || !anim_type_configs[ANIM_TYPE_OVERVIEW_OPEN_CLOSE].enabled) {
				finish_overview_animation(entry);
				continue;
			}
			animation_entry_tick(entry, now);
			const double p = entry->from_progress + (entry->to_progress - entry->from_progress) *
				entry->eased;
			overview_set_progress(p);
			if (animation_entry_done(entry))
				finish_overview_animation(entry);
			else
				active = true;
			continue;
		}

		if ((entry->kind == ANIM_KIND_WORKSPACE_SLIDE || entry->kind == ANIM_KIND_DESKTOP_SLIDE) &&
				(!settings.enable_animations || !anim_type_configs[ANIM_TYPE_WORKSPACE_SLIDE].enabled)) {
			if (entry->output == output)
				animation_finish_workspace_slide(entry);
			continue;
		}

		if (!entry->node) {
			if (entry->output != output) {
				wlr_log(WLR_DEBUG, "Skip entry=%p output mismatch", (void *)entry);
				continue;
			}

			if (entry->kind == ANIM_KIND_DESKTOP_SLIDE) {
				animation_entry_tick(entry, now);
				animation_apply_desktop_slide_position(entry);
				animation_update_blur_desktop_slide(output, entry);

				if (animation_entry_done(entry))
					animation_finish_desktop_slide(entry);
				else
					active = true;
				continue;
			}

			if (!entry->scene_tree) {
				wl_list_remove(&entry->link);
				free(entry);
				continue;
			}

			animation_entry_tick(entry, now);

			if (animation_entry_done(entry)) {
				surface_set_opacity(&entry->scene_tree->node, entry->to_opacity);

				if (entry->to_opacity < entry->from_opacity)
					wlr_scene_node_set_enabled(&entry->scene_tree->node, false);

				if (entry->saved_tree)
					wlr_scene_node_destroy(&entry->saved_tree->node);

				wl_list_remove(&entry->link);
				free(entry);
			} else {
				const float opacity = (float)(entry->from_opacity + (entry->to_opacity - entry->from_opacity) *
					animation_opacity_eased(entry));
				surface_set_opacity(&entry->scene_tree->node, opacity);
				active = true;
			}
			continue;
		}

		if (!entry->scene_tree || !entry->node->client) {
			wl_list_remove(&entry->link);
			free(entry);
			continue;
		}

		if (entry->node->output != output)
			continue;

		if (!entry->node->client->flags.shown || !entry->scene_tree->node.enabled) {
			// if this is a resize animation finishing early, clean up the clip
			// and hand the surface back
			if (entry->kind == ANIM_KIND_RESIZE)
				animation_resize_release_view(entry->view);
			surface_set_opacity(&entry->scene_tree->node, entry->node->client->opacity);
			wl_list_remove(&entry->link);
			free(entry);
			continue;
		}

		animation_entry_tick(entry, now);

		if (entry->kind == ANIM_KIND_RESIZE) {
			// interpolate position and size, update clip and borders
			animation_update_resize_entry(entry);

			if (animation_entry_done(entry)) {
				wlr_scene_node_set_position(&entry->scene_tree->node, entry->to.x, entry->to.y);
				// newer layouts may still need frozen snapshot to stay on screen
				if (entry->view && !transaction_layout_pending(entry->node)) {
					view_remove_saved_buffer(entry->view);
					view_center_and_clip_surface(entry->view);
				}
				wlr_log(WLR_DEBUG, "Resize complete entry=%p node=%u", (void *)entry,
					entry->node ? entry->node->id : 0);
				wl_list_remove(&entry->link);
				free(entry);
			} else {
				active = true;
			}
		} else {
			if (!animation_entry_is_fade(entry))
				animation_apply_slide_position(entry);

			if (entry->kind == ANIM_KIND_WORKSPACE_SLIDE)
				animation_update_blur_slide(output, entry);

			if (animation_entry_done(entry)) {
				surface_set_opacity(&entry->scene_tree->node, entry->node->client->opacity);
				if (entry->kind == ANIM_KIND_WORKSPACE_SLIDE) {
					wlr_log(WLR_DEBUG, "Workspace slide complete node=%u", entry->node->id);
					animation_finish_workspace_slide(entry);
				} else {
					if (entry->kind == ANIM_KIND_GEOMETRY)
						wlr_scene_node_set_position(&entry->scene_tree->node, entry->to.x, entry->to.y);
					wl_list_remove(&entry->link);
					free(entry);
				}
			} else {
				if (entry->from_opacity != entry->to_opacity) {
					const float cur_opacity = (float)(entry->from_opacity + (entry->to_opacity -
						entry->from_opacity) * animation_opacity_eased(entry));
					surface_set_opacity(&entry->scene_tree->node, cur_opacity);
				}
				active = true;
			}
		}
	}

	return active;
}
