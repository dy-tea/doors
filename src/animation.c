#include "animation.h"
#include "bezier.h"
#include "client.h"
#include "desktop/scene.h"
#include "effects/effects.h"
#include "input/cursor.h"
#include "macros.h"
#include "output/output.h"
#include "overview.h"
#include "protocol/layer.h"
#include "protocol/workspace.h"
#include "server.h"
#include "spring.h"
#include "str.h"
#include "surface.h"
#include "transaction.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <pixman.h>
#include <stdio.h>
#include <stdlib.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#define SPRING_FIXED_DT 0.001
#define SPRING_MAX_STEPS 10

typedef enum {
	ANIM_KIND_NONE = 0,
	ANIM_KIND_RESIZE,
	ANIM_KIND_GEOMETRY,
	ANIM_KIND_WORKSPACE_SLIDE,
	ANIM_KIND_DESKTOP_SLIDE,
	ANIM_KIND_FADE_IN,
	ANIM_KIND_FADE_OUT,
	ANIM_KIND_OVERVIEW,
} animation_kind_t;

typedef struct {
	struct wl_list link;
	animation_kind_t kind;
	bool slide_out;
	node_t *node;
	desktop_t *desktop;
	view_t *view;
	struct wlr_scene_tree *scene_tree;
	struct wlr_scene_tree *saved_tree;
	struct wlr_box from;
	struct wlr_box to;
	struct wlr_box border_offset, border_size;
	struct timespec start;
	uint32_t duration_ms;
	output_t *output;
	float from_opacity, to_opacity;
	bool use_spring;
	double spring_position;
	double spring_velocity;
	double spring_accumulator;
	struct timespec spring_last_tick;
	bool spring_done;
	char curve_name[64];
	double eased;
	double progress;
	bool resize_grow_phase;
	bool overview_open_target;
	double from_progress, to_progress;
} animation_entry_t;

static struct wl_list animations;
static uint32_t ANIMATION_DURATION_MS = 180;
static char default_bezier_name[64] = "default";

enum animation_type {
	ANIM_TYPE_GEOMETRY = 0,
	ANIM_TYPE_RESIZE,
	ANIM_TYPE_FADE_IN,
	ANIM_TYPE_FADE_OUT,
	ANIM_TYPE_FADE_IN_LAYER,
	ANIM_TYPE_FADE_OUT_LAYER,
	ANIM_TYPE_WORKSPACE_SLIDE,
	ANIM_TYPE_OVERVIEW_OPEN_CLOSE,
	ANIM_TYPE_COUNT,
};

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

typedef struct {
	char bezier_name[64];
	uint32_t duration_ms;
	char spring_name[64];
	bool enabled;
} animation_type_config_t;

static animation_type_config_t anim_type_configs[ANIM_TYPE_COUNT];

static void apply_config_to_entry(animation_entry_t *entry, const enum animation_type type) {
	if (type < 0 || type >= ANIM_TYPE_COUNT)
		return;

	animation_type_config_t *cfg = &anim_type_configs[type];

	// spring takes priority over bezier
	if (cfg->spring_name[0] != '\0' && spring_exists(cfg->spring_name)) {
		entry->use_spring = true;
		entry->spring_position = 0.0;
		entry->spring_velocity = 0.0;
		entry->spring_done = false;
		entry->spring_accumulator = 0.0;
		clock_gettime(CLOCK_MONOTONIC, &entry->spring_last_tick);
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

static animation_entry_t *create_animation_entry(void) {
	animation_entry_t *entry = calloc(1, sizeof(*entry));
	if (!entry)
		return NULL;

	entry->from_opacity = 1.0f;
	entry->to_opacity = 1.0f;
	wl_list_insert(&animations, &entry->link);
	wlr_log(WLR_DEBUG, "Created entry %p", (void *)entry);
	return entry;
}

static animation_entry_t *find_animation(const node_t *node) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->node == node)
			return entry;

	return NULL;
}

static bool node_has_fade(const node_t *node) {
	const animation_entry_t *entry = find_animation(node);
	return entry != NULL && entry->from_opacity != entry->to_opacity;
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
		ANIMATION_DURATION_MS = ms;
		wlr_log(WLR_DEBUG, "Default duration set to %u ms", ms);
	}
}

uint32_t animation_get_duration(void) {
	return ANIMATION_DURATION_MS;
}

static void schedule_output(output_t *output) {
	if (!output || !output->wlr_output || !output->enabled)
		return;

	output_schedule_frame(output);
}

static bool has_desktop_slide_for_output(const output_t *output) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->kind == ANIM_KIND_DESKTOP_SLIDE && entry->output == output)
			return true;
	return false;
}

static bool has_workspace_slide_for_desktop(const output_t *output, const desktop_t *desktop,
		const animation_entry_t *exclude) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link) {
		if (entry == exclude || entry->kind != ANIM_KIND_WORKSPACE_SLIDE || entry->output != output ||
			entry->node == NULL)
			continue;
		if (entry->node->desktop == desktop)
			return true;
	}
	return false;
}

static void finish_desktop_slide(animation_entry_t *entry) {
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
		schedule_output(output);
		return;
	}

	desktop_t *d;
	wl_list_for_each(d, &output->desk_list, link)
		desktop_scene_reset_position(d);

	if (output->desk != NULL) {
		workspace_update_visibility(output, output->desk);
		cursor_rebase();
	} else
		schedule_output(output);
}

static void finish_workspace_slide(animation_entry_t *entry) {
	if (entry->kind == ANIM_KIND_DESKTOP_SLIDE) {
		finish_desktop_slide(entry);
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
	schedule_output(output);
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
	wl_list_for_each_safe(entry, tmp, &animations, link)
		if (entry->output == output && (entry->kind == ANIM_KIND_WORKSPACE_SLIDE ||
			entry->kind == ANIM_KIND_DESKTOP_SLIDE))
			finish_workspace_slide(entry);
}

static void cancel_workspace_slides(void) {
	animation_entry_t *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &animations, link)
		if (entry->kind == ANIM_KIND_WORKSPACE_SLIDE || entry->kind == ANIM_KIND_DESKTOP_SLIDE)
			finish_workspace_slide(entry);
}

static void tick_entry(animation_entry_t *entry, const struct timespec now) {
	if (entry->use_spring) {
		const double elapsed = elapsed_ms(entry->spring_last_tick, now) / 1000.0;
		entry->spring_last_tick = now;
		entry->spring_accumulator += elapsed;

		const spring_curve_t *curve = spring_find(entry->curve_name);

		if (curve) {
			int remaining = SPRING_MAX_STEPS;
			while (entry->spring_accumulator >= SPRING_FIXED_DT && remaining > 0 && !entry->spring_done) {
				entry->eased = spring_evaluate(curve, SPRING_FIXED_DT, &entry->spring_position,
					&entry->spring_velocity, &entry->spring_done);
				entry->spring_accumulator -= SPRING_FIXED_DT;
				remaining--;
			}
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

static bool is_entry_done(const animation_entry_t *entry) {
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
		cancel_workspace_slides();
	return true;
}

bool animation_type_get_enabled(const char *type_name) {
	const int idx = animation_type_from_name(type_name);
	if (idx < 0)
		return true;
	return anim_type_configs[idx].enabled;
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

static void resize_release_view(view_t *view) {
	if (!view)
		return;
	if (view->content_tree)
		wlr_scene_subsurface_tree_set_clip(&view->content_tree->node, NULL);
	view_remove_saved_buffer(view);
}

static void animation_entry_cancel(animation_entry_t *entry) {
	if (entry->node != NULL && entry->node->client && entry->scene_tree)
		surface_set_opacity(&entry->scene_tree->node, entry->node->client->opacity);
	else if (entry->from_opacity != entry->to_opacity && entry->scene_tree)
		surface_set_opacity(&entry->scene_tree->node, entry->to_opacity);

	if (entry->kind == ANIM_KIND_RESIZE)
		resize_release_view(entry->view);

	wl_list_remove(&entry->link);
	free(entry);
}

void animation_cancel_node(const node_t *node) {
	animation_entry_t *entry = find_animation(node);
	if (!entry)
		return;

	wlr_log(WLR_DEBUG, "Cancel node %u entry=%p", node ? node->id : 0, (void *)entry);
	animation_entry_cancel(entry);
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
	if (!view || !view->node || !view->scene_tree || !settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_IN].enabled)
		return false;
	if (view->node->client && view->node->client->flags.anim_disabled)
		return false;

	animation_entry_t *entry = find_animation(view->node);
	if (entry) {
		entry->kind = ANIM_KIND_FADE_IN;
		entry->from_opacity = 0.0f;
		entry->to_opacity = view->node->client->opacity;
		entry->view = view;
		entry->node = view->node;
		entry->scene_tree = view->scene_tree;
		entry->output = view->node->output;
		clock_gettime(CLOCK_MONOTONIC, &entry->start);
		entry->duration_ms = ANIMATION_DURATION_MS;
		entry->eased = 0.0;
		entry->progress = 0.0;
		apply_config_to_entry(entry, ANIM_TYPE_FADE_IN);
	} else {
		entry = create_animation_entry();
		if (!entry)
			return false;

		entry->kind = ANIM_KIND_FADE_IN;
		entry->node = view->node;
		entry->scene_tree = view->scene_tree;
		entry->output = view->node->output;
		entry->from.x = view->scene_tree->node.x;
		entry->from.y = view->scene_tree->node.y;
		entry->to = entry->from;
		entry->from_opacity = 0.0f;
		entry->to_opacity = view->node->client->opacity;
		clock_gettime(CLOCK_MONOTONIC, &entry->start);
		entry->duration_ms = ANIMATION_DURATION_MS;
		apply_config_to_entry(entry, ANIM_TYPE_FADE_IN);
	}

	surface_set_opacity(&view->scene_tree->node, 0.0f);

	wlr_log(WLR_DEBUG, "Fade_in entry=%p", (void *)entry);
	schedule_output(view->node->output);
	return true;
}

bool animation_fade_in_layer(layer_surface_t *layer) {
	if (!layer || !layer->scene_tree || !layer->output || !settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_IN_LAYER].enabled || layer->anim_disabled)
		return false;

	animation_entry_t *entry = create_animation_entry();
	if (!entry)
		return false;

	entry->node = NULL;
	entry->view = NULL;
	entry->scene_tree = layer->scene_tree;
	entry->output = layer->output;
	entry->from_opacity = 0.0f;
	entry->to_opacity = layer->opacity;
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	entry->duration_ms = ANIMATION_DURATION_MS;
	apply_config_to_entry(entry, ANIM_TYPE_FADE_IN_LAYER);

	surface_set_opacity(&layer->scene_tree->node, 0.0f);

	wlr_log(WLR_DEBUG, "Fade_in_layer entry=%p", (void *)entry);
	schedule_output(entry->output);
	return true;
}

bool animation_fade_out(view_t *view) {
	if (!view || !view->scene_tree || !view->node || !view->node->output ||
		!settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_OUT].enabled)
		return false;
	if (view->node->client && view->node->client->flags.anim_disabled)
		return false;

	animation_entry_t *entry = create_animation_entry();
	if (!entry)
		return false;

	entry->node = NULL;
	entry->view = view;
	entry->scene_tree = view->scene_tree;
	entry->output = view->node->output;
	entry->from_opacity = view->node->client->opacity;
	entry->to_opacity = 0.0f;
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	entry->duration_ms = ANIMATION_DURATION_MS;
	apply_config_to_entry(entry, ANIM_TYPE_FADE_OUT);

	wlr_log(WLR_DEBUG, "Fade_out entry=%p", (void *)entry);
	schedule_output(entry->output);
	return true;
}

bool animation_fade_out_layer(layer_surface_t *layer) {
	if (!layer || !layer->saved_tree || !layer->output || !settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_FADE_OUT_LAYER].enabled || layer->anim_disabled)
		return false;

	animation_entry_t *entry = create_animation_entry();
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
	entry->duration_ms = ANIMATION_DURATION_MS;
	apply_config_to_entry(entry, ANIM_TYPE_FADE_OUT_LAYER);

	wlr_log(WLR_DEBUG, "Fade_out_layer entry=%p saved_tree=%p", (void *)entry,
		(void *)layer->saved_tree);
	schedule_output(entry->output);
	return true;
}

bool animation_workspace_switch_active(const output_t *output) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if ((entry->kind == ANIM_KIND_WORKSPACE_SLIDE || entry->kind == ANIM_KIND_DESKTOP_SLIDE) &&
			entry->output == output)
			return true;

	return false;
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
		entry = create_animation_entry();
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
	entry->duration_ms = ANIMATION_DURATION_MS;
	clock_gettime(CLOCK_MONOTONIC, &entry->start);
	apply_config_to_entry(entry, ANIM_TYPE_OVERVIEW_OPEN_CLOSE);

	schedule_output(output);
	return true;
}

static void finish_overview_animation(animation_entry_t *entry) {
	const bool opened = entry->overview_open_target;
	output_t *output = entry->output;

	wl_list_remove(&entry->link);
	free(entry);

	overview_animation_finished(opened);
	schedule_output(output);
}

bool animation_node_workspace_slide_out(const node_t *node) {
	const animation_entry_t *entry = find_animation(node);
	return entry && entry->kind == ANIM_KIND_WORKSPACE_SLIDE && entry->slide_out;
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
	entry->duration_ms = ANIMATION_DURATION_MS;
	apply_config_to_entry(entry, ANIM_TYPE_WORKSPACE_SLIDE);
}

static void apply_slide_position(const animation_entry_t *entry) {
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

	if (!anim_type_configs[ANIM_TYPE_WORKSPACE_SLIDE].enabled)
		return false;
	if (node->client && node->client->flags.anim_disabled)
		return false;

	animation_entry_t *entry = find_animation(node);
	if (entry) {
		entry->from.x = scene_tree->node.x;
		entry->from.y = scene_tree->node.y;
		entry->from.width = to.width;
		entry->from.height = to.height;
		configure_slide_entry(entry, output, to, slide_out);
		entry->from_opacity = node->client->opacity;
		entry->to_opacity = node->client->opacity;
		schedule_output(output);
		wlr_log(WLR_DEBUG, "Workspace_slide update entry=%p node=%u from=(%d,%d) to=(%d,%d)",
			(void *)entry, node->id, entry->from.x, entry->from.y, to.x, to.y);
		return true;
	}

	entry = create_animation_entry();
	if (!entry)
		return false;

	entry->node = node;
	entry->scene_tree = scene_tree;
	entry->from = from;
	configure_slide_entry(entry, output, to, slide_out);
	entry->from_opacity = node->client->opacity;
	entry->to_opacity = node->client->opacity;

	wlr_scene_node_set_position(&scene_tree->node, entry->from.x, entry->from.y);
	schedule_output(output);
	wlr_log(WLR_DEBUG, "Workspace_slide entry=%p node=%u from=(%d,%d) to=(%d,%d)", (void *)entry,
		node->id, from.x, from.y, to.x, to.y);
	return true;
}

static animation_entry_t *find_desktop_slide(const desktop_t *desktop) {
	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link)
		if (entry->kind == ANIM_KIND_DESKTOP_SLIDE && entry->desktop == desktop)
			return entry;
	return NULL;
}

static void apply_desktop_slide_position(const animation_entry_t *entry) {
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

	if (!anim_type_configs[ANIM_TYPE_WORKSPACE_SLIDE].enabled)
		return false;

	animation_entry_t *entry = find_desktop_slide(desktop);
	if (entry != NULL) {
		desktop_scene_get_position(desktop, &entry->from.x, &entry->from.y);
		entry->from.width = to.width;
		entry->from.height = to.height;
		configure_slide_entry(entry, output, to, slide_out);
		entry->kind = ANIM_KIND_DESKTOP_SLIDE;
		schedule_output(output);
		return true;
	}

	entry = create_animation_entry();
	if (!entry)
		return false;

	entry->desktop = desktop;
	entry->from = from;
	configure_slide_entry(entry, output, to, slide_out);
	entry->kind = ANIM_KIND_DESKTOP_SLIDE;
	entry->from_opacity = 1.0f;
	entry->to_opacity = 1.0f;
	desktop_scene_set_position(desktop, from.x, from.y);
	schedule_output(output);
	return true;
}

bool animation_start_overlay_slide(output_t *output, node_t *node, struct wlr_scene_tree *scene_tree,
		const struct wlr_box from, const struct wlr_box to, const bool slide_out) {
	if (!animation_start_workspace_slide(output, node, scene_tree, from, to, slide_out))
		return false;

	animation_entry_t *entry = find_animation(node);
	if (entry == NULL || node->client == NULL)
		return true;

	entry->from_opacity = slide_out ? node->client->opacity : 0.0f;
	entry->to_opacity = slide_out ? 0.0f : node->client->opacity;
	if (entry->from_opacity != entry->to_opacity)
		surface_set_opacity(&scene_tree->node, entry->from_opacity);

	return true;
}

static void update_resize_entry(animation_entry_t *entry);

static bool resize_entry_crosses_axes(const animation_entry_t *entry);

static bool anim_entry_box(const animation_entry_t *entry, struct wlr_box *out) {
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
	if (r.width < 1)
		r.width = 1;
	if (r.height < 1)
		r.height = 1;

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

bool animation_any_active(void) {
	return !wl_list_empty(&animations);
}

bool animation_start_resize(view_t *view, struct wlr_box from, struct wlr_box to) {
	if (!view || !view->scene_tree || !view->content_tree || !view->node ||
		!settings.enable_animations)
		return false;

	if (!anim_type_configs[ANIM_TYPE_RESIZE].enabled)
		return false;
	if (view->node->client && view->node->client->flags.anim_disabled)
		return false;

	// skip if the size didn't actually change
	if (from.width == to.width && from.height == to.height)
		return false;

	// skip trivially small size changes
	if (abs(to.width - from.width) < 10 && abs(to.height - from.height) < 10)
		return false;

	if (node_has_fade(view->node)) {
		wlr_scene_node_set_position(&view->scene_tree->node, to.x, to.y);
		return false;
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	animation_entry_t *entry = find_animation(view->node);
	if (entry) {
		anim_entry_box(entry, &from);
	} else {
		entry = create_animation_entry();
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
	entry->start = now;
	entry->duration_ms = ANIMATION_DURATION_MS;
	entry->from_opacity = view->node->client->opacity;
	entry->to_opacity = view->node->client->opacity;
	entry->eased = 0.0;
	entry->progress = 0.0;
	apply_config_to_entry(entry, ANIM_TYPE_RESIZE);

	// position the scene tree at the start of the animation
	wlr_scene_node_set_position(&view->scene_tree->node, from.x, from.y);

	update_resize_entry(entry);

	wlr_log(WLR_DEBUG, "Start resize entry=%p node=%u from=(%d,%d %dx%d) to=(%d,%d %dx%d)",
		(void *)entry, entry->node ? entry->node->id : 0, from.x, from.y, from.width, from.height, to.x,
		to.y, to.width, to.height);

	schedule_output(view->node->output);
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
	const int anchor_x = resize_entry_anchor(entry, true);
	const int anchor_y = resize_entry_anchor(entry, false);
	int ax = 0, ay = 0;
	int eff_w = content.width, eff_h = content.height;
	if (live_covers &&
			(resize_entry_crosses_axes(entry) ? entry->resize_grow_phase : (view->content_tree->node.enabled ||
			!saved_covers))) {
		// reveal live client buffer
		view_set_resize_content(view, true);
		eff_w = geo_w;
		eff_h = geo_h;
		ax = view_anchor_offset(anchor_x, content_area.width, geo_w);
		ay = view_anchor_offset(anchor_y, content_area.height, geo_h);
		struct wlr_box clip = {
			.x = view->geometry.x - ax,
			.y = view->geometry.y - ay,
			.width = content_area.width,
			.height = content_area.height,
		};
		wlr_scene_subsurface_tree_set_clip(&view->content_tree->node, &clip);
		wlr_scene_node_set_position(&view->content_tree->node, insets.left + ax, insets.top + ay);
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
	// border wraps shown surface
	const int surf_w = eff_w < content_area.width ? eff_w : content_area.width;
	const int surf_h = eff_h < content_area.height ? eff_h : content_area.height;
	out->content_offset.x = ax > 0 ? ax : 0;
	out->content_offset.y = ay > 0 ? ay : 0;
	out->border_size.width = surf_w + insets.left + insets.right;
	out->border_size.height = surf_h + insets.top + insets.bottom;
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

static void update_resize_entry(animation_entry_t *entry) {
	if (!entry->view || !entry->view->content_tree)
		return;

	if (entry->from.width <= 0 || entry->from.height <= 0)
		return;

	if (!entry->resize_grow_phase && resize_entry_crosses_axes(entry) && entry->eased >= 0.5)
		entry->resize_grow_phase = true;

	struct wlr_box box;
	if (!anim_entry_box(entry, &box))
		return;

	// update scene tree position
	wlr_scene_node_set_position(&entry->view->scene_tree->node, box.x, box.y);

	const bool frozen = entry->view->saved_surface_tree != NULL;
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
	const animation_entry_t *entry = find_animation(node);
	return entry && entry->kind == ANIM_KIND_RESIZE;
}

bool animation_get_geometry_progress(view_t *view, struct wlr_box *out) {
	if (!view || !view->node)
		return false;

	const animation_entry_t *entry = find_animation(view->node);
	if (!entry)
		return false;

	if (entry->kind == ANIM_KIND_RESIZE || entry->kind == ANIM_KIND_GEOMETRY ||
			entry->kind == ANIM_KIND_WORKSPACE_SLIDE) {
		if (out)
			anim_entry_box(entry, out);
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
			*out = (float)(entry->from_opacity + (entry->to_opacity - entry->from_opacity) * entry->eased);
		return true;
	}
	return false;
}

bool animation_get_resize_border(view_t *view, struct wlr_box *offset, struct wlr_box *size) {
	if (!view || !view->node)
		return false;

	animation_entry_t *entry = find_animation(view->node);
	if (!entry || entry->kind != ANIM_KIND_RESIZE)
		return false;

	if (offset)
		*offset = entry->border_offset;
	if (size)
		*size = entry->border_size;
	return true;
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

	animation_entry_t *slide = find_animation(node);
	if (slide && slide->kind == ANIM_KIND_WORKSPACE_SLIDE)
		return true;

	// if the size changes, delegate to the resize animation system
	if ((from.width != target.width || from.height != target.height) && node->client &&
			node->client->view && from.width > 0 && from.height > 0) {
		if (animation_start_resize(node->client->view, from, target))
			return true;
	}

	if (animation_is_resizing(node)) {
		animation_entry_t *entry = find_animation(node);
		if (entry)
			entry->to = target;
		return true;
	}

	if (node_has_fade(node)) {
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

	animation_entry_t *entry = find_animation(node);
	if (entry) {
		// keep running animation when layout target did not change
		if (entry->kind == ANIM_KIND_GEOMETRY && entry->to.x == target.x && entry->to.y == target.y &&
			entry->to.width == target.width && entry->to.height == target.height)
			return true;

		double e = entry->eased;
		from.x = (int)(entry->from.x + (entry->to.x - entry->from.x) * e);
		from.y = (int)(entry->from.y + (entry->to.y - entry->from.y) * e);
	} else {
		entry = create_animation_entry();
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
	entry->duration_ms = ANIMATION_DURATION_MS;
	entry->from_opacity = node->client->opacity;
	entry->to_opacity = node->client->opacity;
	entry->eased = 0.0;
	entry->progress = 0.0;
	apply_config_to_entry(entry, ANIM_TYPE_GEOMETRY);

	if (entry->from.x == entry->to.x && entry->from.y == entry->to.y) {
		animation_cancel_node(node);
		wlr_scene_node_set_position(&scene_tree->node, target.x, target.y);
		return false;
	}

	wlr_scene_node_set_position(&scene_tree->node, entry->from.x, entry->from.y);
	schedule_output(output);
	return true;
}

static void update_blur_for_slide_animation(output_t *output, animation_entry_t *entry) {
	if (!output || !entry->node || !entry->node->client)
		return;

	view_t *tl = entry->node->client->view;
	if (!tl)
		return;
	effects_update_slide_blur(output, tl);
}

static void update_blur_for_desktop_slide(output_t *output, const animation_entry_t *entry) {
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

void animation_update_slide_blur(output_t *output) {
	if (!output)
		return;

	animation_entry_t *entry;
	wl_list_for_each(entry, &animations, link) {
		if (entry->kind == ANIM_KIND_DESKTOP_SLIDE) {
			if (entry->output == output)
				update_blur_for_desktop_slide(output, entry);
			continue;
		}
		if (entry->kind != ANIM_KIND_WORKSPACE_SLIDE)
			continue;
		if (entry->node && entry->node->output != output)
			continue;
		if (!entry->node || !entry->output || entry->output != output)
			continue;

		update_blur_for_slide_animation(output, entry);
	}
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
			tick_entry(entry, now);
			const double p = entry->from_progress + (entry->to_progress - entry->from_progress) *
				entry->eased;
			overview_set_progress(p);
			if (is_entry_done(entry))
				finish_overview_animation(entry);
			else
				active = true;
			continue;
		}

		if ((entry->kind == ANIM_KIND_WORKSPACE_SLIDE || entry->kind == ANIM_KIND_DESKTOP_SLIDE) &&
				(!settings.enable_animations || !anim_type_configs[ANIM_TYPE_WORKSPACE_SLIDE].enabled)) {
			if (entry->output == output)
				finish_workspace_slide(entry);
			continue;
		}

		if (!entry->node) {
			if (entry->output != output) {
				wlr_log(WLR_DEBUG, "Skip entry=%p output mismatch", (void *)entry);
				continue;
			}

			if (entry->kind == ANIM_KIND_DESKTOP_SLIDE) {
				tick_entry(entry, now);
				apply_desktop_slide_position(entry);
				update_blur_for_desktop_slide(output, entry);

				if (is_entry_done(entry))
					finish_desktop_slide(entry);
				else
					active = true;
				continue;
			}

			if (!entry->scene_tree) {
				wl_list_remove(&entry->link);
				free(entry);
				continue;
			}

			tick_entry(entry, now);

			if (is_entry_done(entry)) {
				surface_set_opacity(&entry->scene_tree->node, entry->to_opacity);

				if (entry->to_opacity < entry->from_opacity)
					wlr_scene_node_set_enabled(&entry->scene_tree->node, false);

				if (entry->saved_tree)
					wlr_scene_node_destroy(&entry->saved_tree->node);

				wl_list_remove(&entry->link);
				free(entry);
			} else {
				const float opacity = (float)(entry->from_opacity + (entry->to_opacity - entry->from_opacity) *
					entry->eased);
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
				resize_release_view(entry->view);
			surface_set_opacity(&entry->scene_tree->node, entry->node->client->opacity);
			wl_list_remove(&entry->link);
			free(entry);
			continue;
		}

		tick_entry(entry, now);

		if (entry->kind == ANIM_KIND_RESIZE) {
			// interpolate position and size, update clip and borders
			update_resize_entry(entry);

			if (is_entry_done(entry)) {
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
			apply_slide_position(entry);

			if (entry->kind == ANIM_KIND_WORKSPACE_SLIDE) {
				update_blur_for_slide_animation(output, entry);
				if (entry->node && entry->node->client && entry->node->client->view) {
					view_t *tl = entry->node->client->view;
					if (tl->rounded) {
						tl->rounded->round_dirty = true;
						tl->rounded->border_dirty = true;
					}
				}
			}

			if (is_entry_done(entry)) {
				surface_set_opacity(&entry->scene_tree->node, entry->node->client->opacity);
				if (entry->kind == ANIM_KIND_WORKSPACE_SLIDE) {
					wlr_log(WLR_DEBUG, "Workspace slide complete node=%u", entry->node->id);
					finish_workspace_slide(entry);
				} else {
					if (entry->kind == ANIM_KIND_GEOMETRY)
						wlr_scene_node_set_position(&entry->scene_tree->node, entry->to.x, entry->to.y);
					wl_list_remove(&entry->link);
					free(entry);
				}
			} else {
				if (entry->from_opacity != entry->to_opacity) {
					const float cur_opacity = (float)(entry->from_opacity + (entry->to_opacity -
						entry->from_opacity) * entry->eased);
					surface_set_opacity(&entry->scene_tree->node, cur_opacity);
				}
				active = true;
			}
		}
	}

	return active;
}
