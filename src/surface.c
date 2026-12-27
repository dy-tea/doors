#include "animation.h"
#include "client.h"
#include "effects/backend.h"
#include "layout/tree.h"
#include "output/output.h"
#include "server.h"
#include "surface.h"
#include "view.h"
#include <pixman.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

bool scene_buffer_no_input(struct wlr_scene_buffer *buffer, double *sx, double *sy) {
	(void)buffer;
	(void)sx;
	(void)sy;
	return false;
}

void blur_pool_destroy(blur_node_pool_t *p) {
	if (!p)
		return;
	for (size_t i = 0; i < p->count; i++) {
		if (p->nodes[i])
			wlr_scene_node_destroy(&p->nodes[i]->node);
	}
	free(p->nodes);
	p->nodes = NULL;
	p->count = 0;
	p->cap = 0;
}

void blur_pool_set_count(blur_node_pool_t *p, struct wlr_scene_tree *parent, const size_t count) {
	if (!p || !parent)
		return;

	if (count > p->cap) {
		size_t cap = p->cap ? p->cap : 4;
		while (cap < count)
			cap *= 2;
		struct wlr_scene_buffer **nodes = realloc(p->nodes, cap *sizeof(*nodes));
		if (!nodes)
			return;
		for (size_t i = p->cap; i < cap; i++)
			nodes[i] = NULL;
		p->nodes = nodes;
		p->cap = cap;
	}

	for (size_t i = p->count; i < count; i++) {
		if (!p->nodes[i]) {
			p->nodes[i] = wlr_scene_buffer_create(parent, NULL);
			if (p->nodes[i])
				wlr_scene_node_lower_to_bottom(&p->nodes[i]->node);
			else
				break;
		}
	}

	for (size_t i = count; i < p->count; i++) {
		if (p->nodes[i])
			wlr_scene_node_set_enabled(&p->nodes[i]->node, false);
	}
	for (size_t i = 0; i < count; i++) {
		if (p->nodes[i] && !p->nodes[i]->node.enabled)
			wlr_scene_node_set_enabled(&p->nodes[i]->node, true);
	}
	p->count = count;
}

void blur_pool_set_buffer(blur_node_pool_t *p, struct wlr_buffer *buf) {
	if (!p)
		return;
	for (size_t i = 0; i < p->count; i++) {
		if (p->nodes[i] && p->nodes[i]->buffer != buf)
			wlr_scene_buffer_set_buffer(p->nodes[i], buf);
	}
}

void blur_pool_set_buffer_null(blur_node_pool_t *p) {
	if (!p)
		return;
	for (size_t i = 0; i < p->count; i++) {
		if (p->nodes[i] && p->nodes[i]->buffer)
			wlr_scene_buffer_set_buffer(p->nodes[i], NULL);
	}
}

typedef struct {
	struct wlr_scene_buffer **node;
	struct wlr_buffer **buf;
	uint64_t *native;
} effect_fields_t;

static effect_fields_t get_effect_fields(surface_blur_t *b, const surface_effect_t effect) {
	effect_fields_t f = {0};
	switch (effect) {
	case EFFECT_MICA:
		f.node = &b->mica_node;
		break;
	case EFFECT_ACRYLIC:
		f.node = &b->acrylic_node;
		f.buf = &b->acrylic_buf;
		f.native = b->acrylic_native;
		break;
	case EFFECT_BLUR:
		break;
	}
	return f;
}

void surface_set_effect(struct wlr_scene_tree *scene_tree, const node_t *node, surface_blur_t **blur,
		const surface_effect_t effect, const bool enabled) {
	if (!scene_tree)
		return;

	if (enabled) {
		if (!*blur) {
			*blur = calloc(1, sizeof(**blur));
			if (!*blur)
				return;
			pixman_region32_init(&(*blur)->blur_region);
		}

		if (effect == EFFECT_BLUR) {
			// keep one node around so that the blur effect is considered active
			bool had_node = blur_get(*blur, 0) != NULL;
			blur_set_node_count(*blur, scene_tree, 1);
			if (!had_node && blur_get(*blur, 0) && node && node->output) {
				struct wlr_scene_output *so = wlr_scene_get_scene_output(server.scene,
					node->output->wlr_output);
				if (so) {
					pixman_region32_union_rect(&so->damage_ring.current, &so->damage_ring.current, 0, 0,
						(unsigned int)node->output->width, (unsigned int)node->output->height);
					output_schedule_frame(node->output);
				}
			}
		} else {
			const effect_fields_t f = get_effect_fields(*blur, effect);
			if (!*f.node) {
				*f.node = wlr_scene_buffer_create(scene_tree, NULL);
				if (*f.node) {
					wlr_scene_node_lower_to_bottom(&(*f.node)->node);
					if (node && node->output) {
						struct wlr_scene_output *so = wlr_scene_get_scene_output(server.scene,
							node->output->wlr_output);
						if (so) {
							pixman_region32_union_rect(&so->damage_ring.current, &so->damage_ring.current, 0, 0,
								(unsigned int)node->output->width, (unsigned int)node->output->height);
							output_schedule_frame(node->output);
						}
					}
				}
			}
		}
	} else if (*blur) {
		if (effect == EFFECT_BLUR) {
			blur_destroy_nodes(*blur);
		} else {
			effect_fields_t f = get_effect_fields(*blur, effect);
			if (*f.node) {
				wlr_scene_node_destroy(&(*f.node)->node);
				*f.node = NULL;
			}
			if (f.buf && *f.buf)
				effects_destroy_buffer(f.buf, f.native);
			if (effect == EFFECT_MICA) {
				effects_destroy_buffer(&(*blur)->mica_win_buf, (*blur)->mica_win_native);
				(*blur)->mica_win_valid = false;
			}
		}
		// clear blur_region when blur effect is disabled
		if (effect == EFFECT_BLUR)
			pixman_region32_clear(&(*blur)->blur_region);
	}
}

void surface_blur_region_clip(pixman_region32_t *dst, const pixman_region32_t *region,
		const int surface_w, const int surface_h) {
	if (!dst || !region)
		return;

	if (surface_w <= 0 || surface_h <= 0) {
		pixman_region32_clear(dst);
		return;
	}

	pixman_region32_t clipped;
	pixman_region32_init_rect(&clipped, 0, 0, surface_w, surface_h);
	pixman_region32_intersect(&clipped, &clipped, region);
	pixman_region32_copy(dst, &clipped);
	pixman_region32_fini(&clipped);
}

static void rounded_ensure_lists(surface_rounded_t *r) {
	if (!r || r->round_lists_init)
		return;
	wl_list_init(&r->round_watches);
	wl_list_init(&r->round_hidden);
	r->round_lists_init = true;
}

static void rounded_mark_view_dirty(surface_rounded_t *r) {
	if (!r)
		return;
	r->round_dirty = true;
	if (r->view)
		surface_rounded_damage_output(r->view);
}

static void rounded_watch_commit_cb(struct wl_listener *listener, void *data) {
	(void)data;
	surface_round_watch_t *watch = wl_container_of(listener, watch, commit);
	rounded_mark_view_dirty(watch->rounded);
}

static void rounded_watch_new_subsurface_cb(struct wl_listener *listener, void *data) {
	(void)data;
	surface_round_watch_t *watch = wl_container_of(listener, watch, new_subsurface);
	rounded_mark_view_dirty(watch->rounded);
}

static void rounded_watch_destroy_cb(struct wl_listener *listener, void *data) {
	(void)data;
	surface_round_watch_t *watch = wl_container_of(listener, watch, destroy);
	surface_rounded_t *r = watch->rounded;
	wl_list_remove(&watch->commit.link);
	wl_list_remove(&watch->new_subsurface.link);
	wl_list_remove(&watch->destroy.link);
	wl_list_remove(&watch->link);
	free(watch);
	rounded_mark_view_dirty(r);
}

void surface_rounded_watch_surface(surface_rounded_t *r, struct wlr_surface *surface) {
	if (!r || !surface)
		return;
	rounded_ensure_lists(r);
	surface_round_watch_t *watch;
	wl_list_for_each(watch, &r->round_watches, link) {
		if (watch->surface == surface)
			return;
	}
	watch = calloc(1, sizeof(*watch));
	if (!watch)
		return;
	watch->rounded = r;
	watch->surface = surface;
	watch->commit.notify = rounded_watch_commit_cb;
	wl_signal_add(&surface->events.commit, &watch->commit);
	watch->new_subsurface.notify = rounded_watch_new_subsurface_cb;
	wl_signal_add(&surface->events.new_subsurface, &watch->new_subsurface);
	watch->destroy.notify = rounded_watch_destroy_cb;
	wl_signal_add(&surface->events.destroy, &watch->destroy);
	wl_list_insert(&r->round_watches, &watch->link);
}

static void rounded_clear_watches(surface_rounded_t *r) {
	if (!r || !r->round_lists_init)
		return;
	while (!wl_list_empty(&r->round_watches)) {
		surface_round_watch_t *watch = wl_container_of(r->round_watches.next, watch, link);
		wl_list_remove(&watch->commit.link);
		wl_list_remove(&watch->new_subsurface.link);
		wl_list_remove(&watch->destroy.link);
		wl_list_remove(&watch->link);
		free(watch);
	}
}

surface_round_hidden_t *surface_rounded_hidden_find(surface_rounded_t *r,
		struct wlr_scene_buffer *buffer) {
	if (!r || !buffer || !r->round_lists_init)
		return NULL;
	surface_round_hidden_t *hidden;
	wl_list_for_each(hidden, &r->round_hidden, link) {
		if (hidden->buffer == buffer)
			return hidden;
	}
	return NULL;
}

static void rounded_hidden_destroy_cb(struct wl_listener *listener, void *data) {
	(void)data;
	surface_round_hidden_t *hidden = wl_container_of(listener, hidden, destroy);
	surface_rounded_t *r = hidden->rounded;
	wl_list_remove(&hidden->destroy.link);
	wl_list_remove(&hidden->link);
	free(hidden);
	rounded_mark_view_dirty(r);
}

surface_round_hidden_t *surface_rounded_hide_buffer(surface_rounded_t *r,
		struct wlr_scene_buffer *buffer) {
	if (!r || !buffer)
		return NULL;
	rounded_ensure_lists(r);
	surface_round_hidden_t *hidden = surface_rounded_hidden_find(r, buffer);
	if (hidden)
		return hidden;
	hidden = calloc(1, sizeof(*hidden));
	if (!hidden)
		return NULL;
	hidden->rounded = r;
	hidden->buffer = buffer;
	hidden->saved_opacity = buffer->opacity;
	hidden->destroy.notify = rounded_hidden_destroy_cb;
	wl_signal_add(&buffer->node.events.destroy, &hidden->destroy);
	wl_list_insert(&r->round_hidden, &hidden->link);
	return hidden;
}

static void rounded_clear_hidden(surface_rounded_t *r) {
	if (!r || !r->round_lists_init)
		return;
	while (!wl_list_empty(&r->round_hidden)) {
		surface_round_hidden_t *hidden = wl_container_of(r->round_hidden.next, hidden, link);
		wl_list_remove(&hidden->destroy.link);
		if (hidden->buffer)
			wlr_scene_buffer_set_opacity(hidden->buffer, hidden->saved_opacity);
		wl_list_remove(&hidden->link);
		free(hidden);
	}
}

static void rounded_destroy_overlay(surface_rounded_t *r) {
	if (!r)
		return;
	if (r->round_overlay) {
		wlr_scene_node_destroy(&r->round_overlay->node);
		r->round_overlay = NULL;
	}
	if (r->round_buf) {
		effects_destroy_buffer(&r->round_buf, r->round_native);
		r->round_buf_w = 0;
		r->round_buf_h = 0;
	}
}

static void rounded_release(surface_rounded_t *r) {
	if (!r)
		return;

	if (r->round_commit_registered) {
		wl_list_remove(&r->round_commit.link);
		wl_list_init(&r->round_commit.link);
		r->round_commit_registered = false;
	}
	if (r->round_raw_destroy_registered) {
		wl_list_remove(&r->round_raw_destroy.link);
		wl_list_init(&r->round_raw_destroy.link);
		r->round_raw_destroy_registered = false;
	}

	rounded_destroy_overlay(r);

	if (r->round_raw_buf) {
		wlr_scene_buffer_set_opacity(r->round_raw_buf,
			r->round_has_saved_opacity ? r->round_saved_opacity : 1.0f);
		if (r->round_raw_opaque_valid)
			wlr_scene_buffer_set_opaque_region(r->round_raw_buf, &r->round_raw_opaque);
	}
	if (r->round_raw_opaque_valid) {
		pixman_region32_fini(&r->round_raw_opaque);
		r->round_raw_opaque_valid = false;
	}
	rounded_clear_watches(r);
	rounded_clear_hidden(r);
	r->round_raw_buf = NULL;
	r->round_surface = NULL;
	r->round_active = false;
	r->round_deco_synced = false;
	r->round_dirty = true;
	r->round_params_valid = false;
}

void surface_rounded_clear_buffers(view_t *view) {
	if (view && view->rounded)
		rounded_release(view->rounded);
}

void surface_rounded_fini(surface_rounded_t *rounded) {
	rounded_release(rounded);
}

static struct wlr_box view_rounded_frame_box(view_t *view) {
	client_t *c = view->node->client;
	struct wlr_box container;
	if (c->state == STATE_FULLSCREEN && view->node->output)
		container = view->node->output->rectangle;
	else if (c->state == STATE_FLOATING)
		container = c->floating_rectangle;
	else
		container = c->tiled_rectangle;

	struct wlr_box anim;
	if (animation_get_geometry_progress(view, &anim)) {
		container.x = anim.x;
		container.y = anim.y;
		container.width = anim.width;
		container.height = anim.height;
	}

	view_layout_t layout = {0};
	view_resolve_layout(view, container, decoration_insets_for(view), &layout);
	struct wlr_box frame = layout.frame;

	struct wlr_box anim_off = {0};
	struct wlr_box anim_size = {0};
	if (animation_get_resize_border(view, &anim_off,
			&anim_size) && anim_size.width > 0 && anim_size.height > 0) {
		frame = (struct wlr_box){
			.x = anim_off.x,
			.y = anim_off.y,
			.width = anim_size.width,
			.height = anim_size.height,
		};
	}

	if (c->state != STATE_FULLSCREEN) {
		int bw = node_border_width(view->node);
		frame.x -= bw;
		frame.y -= bw;
		frame.width += 2 * bw;
		frame.height += 2 * bw;
	}
	return frame;
}

void surface_rounded_damage_output(view_t *view) {
	if (!view || !view->node || !view->node->client)
		return;
	output_t *output = view->node->output;
	if (!output)
		return;
	struct wlr_scene_output *so = wlr_scene_get_scene_output(server.scene, output->wlr_output);
	if (!so)
		return;

	struct wlr_box box = view_rounded_frame_box(view);
	if (box.width <= 0 || box.height <= 0)
		return;
	box.x -= output->lx;
	box.y -= output->ly;

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, box.x, box.y, box.width, box.height);
	pixman_region32_intersect_rect(&damage, &damage, 0, 0, output->width, output->height);
	if (!pixman_region32_empty(&damage)) {
		pixman_region32_union(&so->damage_ring.current, &so->damage_ring.current, &damage);
		output_schedule_frame(output);
	}
	pixman_region32_fini(&damage);
}

void surface_set_border_radius(struct wlr_scene_tree *scene_tree,
		struct wlr_scene_tree *content_tree, struct wlr_scene_tree *border_tree, node_t *node,
		surface_rounded_t **rounded, surface_shadow_t **shadow, float radius) {
	(void)border_tree;
	if (!scene_tree || !content_tree)
		return;

	if (node && node->client)
		node->client->border_radius = radius;

	if (*shadow)
		(*shadow)->shadow_dirty = true;

	if (radius > 0.0f) {
		if (!*rounded) {
			*rounded = calloc(1, sizeof(**rounded));
			if (!*rounded)
				return;
			rounded_ensure_lists(*rounded);
		} (*rounded)->view = node && node->client ? node->client->view : NULL;
		if ((*rounded)->cached_radius != radius) {
			(*rounded)->cached_radius = radius;
			(*rounded)->border_dirty = true;
			(*rounded)->round_dirty = true;
		}
	} else if (*rounded) {
		rounded_release(*rounded);

		bool has_gradient = ((*rounded)->gradient_count >= 2);
		if (!has_gradient) {
			if ((*rounded)->border_shader_node) {
				wlr_scene_node_destroy(&(*rounded)->border_shader_node->node);
				(*rounded)->border_shader_node = NULL;

				if ((*rounded)->border_shader_buf) {
					effects_destroy_buffer(&(*rounded)->border_shader_buf, (*rounded)->border_shader_native);
					(*rounded)->border_shader_buf_w = 0;
					(*rounded)->border_shader_buf_h = 0;
				} (*rounded)->border_cache_valid = false;
			} (*rounded)->border_dirty = false;
			(*rounded)->round_dirty = false;
		} else {
			(*rounded)->border_dirty = true;
			(*rounded)->round_dirty = true;
		}
	}

	if (node && node->client && node->client->view) {
		decoration_view_update(node->client->view);
		surface_rounded_damage_output(node->client->view);
	}
}

void surface_set_shadow(struct wlr_scene_tree *scene_tree, const node_t *node,
		surface_shadow_t **shadow, const bool enabled) {
	if (!scene_tree)
		return;

	if (node && node->client)
		node->client->flags.shadow = enabled;

	if (enabled) {
		if (!*shadow) {
			*shadow = calloc(1, sizeof(**shadow));
			if (!*shadow)
				return;
		} (*shadow)->shadow_dirty = true;
	} else if (*shadow) {
		if ((*shadow)->shadow_node) {
			wlr_scene_node_destroy(&(*shadow)->shadow_node->node);
			(*shadow)->shadow_node = NULL;
		}
		if ((*shadow)->shadow_buf) {
			effects_destroy_buffer(&(*shadow)->shadow_buf, (*shadow)->shadow_native);
		} (*shadow)->shadow_dirty = false;
	}
}

void surface_update_rounded(surface_rounded_t **rounded, float color[4], border_theme_t *bt) {
	if (!*rounded) {
		*rounded = calloc(1, sizeof(**rounded));
		if (!*rounded)
			return;
		rounded_ensure_lists(*rounded);
	}

	surface_rounded_t *r = *rounded;

	bool changed = false;
	if (memcmp(r->border_color, color, sizeof(r->border_color)) != 0)
		changed = true;
	if (r->gradient_count != bt->gradient_count)
		changed = true;
	if (r->gradient_angle != bt->gradient_angle)
		changed = true;
	if (r->gradient2_count != bt->gradient2_count)
		changed = true;
	if (r->gradient2_angle != bt->gradient2_angle)
		changed = true;
	if (r->gradient_lerp != bt->gradient_lerp)
		changed = true;
	if (bt->gradient_count > 0 && memcmp(r->gradient_colors, bt->gradient,
		bt->gradient_count * 4 * sizeof(float)) != 0)
		changed = true;
	if (bt->gradient2_count > 0 && memcmp(r->gradient2_colors, bt->gradient2,
		bt->gradient2_count * 4 * sizeof(float)) != 0)
		changed = true;

	memcpy(r->border_color, color, sizeof(r->border_color));
	memcpy(r->gradient_colors, bt->gradient, bt->gradient_count * 4 * sizeof(float));
	r->gradient_count = bt->gradient_count;
	r->gradient_angle = bt->gradient_angle;
	memcpy(r->gradient2_colors, bt->gradient2, bt->gradient2_count * 4 * sizeof(float));
	r->gradient2_count = bt->gradient2_count;
	r->gradient2_angle = bt->gradient2_angle;
	r->gradient_lerp = bt->gradient_lerp;

	if (changed) {
		r->border_dirty = true;
		r->round_dirty = true;
	}
}

void surface_client_set_effect(const client_t *client, const surface_effect_t effect,
		const bool enabled) {
	surface_set_effect(client_get_scene_tree(client), client_get_node(client), client_blur_slot(client),
		effect, enabled);
}

void surface_client_set_border_radius(client_t *client, const float radius) {
	if (client_get_scene_tree(client) == NULL) {
		// no view yet, just remember it for when there is one
		client->border_radius = radius;
		return;
	}
	surface_set_border_radius(client_get_scene_tree(client), client_get_content_tree(client),
		client_border_tree(client), client_get_node(client), client_rounded_slot(client),
		client_shadow_slot(client), radius);
}

void surface_client_set_shadow(client_t *client, bool enabled) {
	surface_set_shadow(client_get_scene_tree(client), client_get_node(client),
		client_shadow_slot(client), enabled);
}

void surface_client_set_glow(client_t *client, bool enabled) {
	if (!client)
		return;

	client->flags.glow = enabled;
	if (client->view && client->view->glow)
		client->view->glow->glow_dirty = true;
}

typedef struct {
	float opacity;
	surface_rounded_t *rounded;
} opacity_iter_t;

static void surface_set_opacity_for_each_buffer(struct wlr_scene_buffer *buffer, int x, int y,
		void *data) {
	(void)x;
	(void)y;
	opacity_iter_t *it = data;
	if (!buffer)
		return;
	if (it->rounded && buffer == it->rounded->round_raw_buf) {
		wlr_scene_buffer_set_opacity(buffer, it->rounded->round_active ? 0.0f : it->opacity);
		return;
	}
	wlr_scene_buffer_set_opacity(buffer, it->opacity);
}

void surface_set_opacity(struct wlr_scene_node *node, float opacity) {
	if (!node)
		return;

	opacity = CLAMP(opacity, 0.0f, 1.0f);

	view_t *view = NULL;
	view_t *v;
	wl_list_for_each(v, &server.views, link) {
		if (v->scene_tree && &v->scene_tree->node == node) {
			view = v;
			break;
		}
	}

	surface_rounded_t *rounded = NULL;
	if (view && view->rounded && view->client && view->client->border_radius > 0.0f) {
		rounded = view->rounded;
		rounded->round_saved_opacity = opacity;
		rounded->round_has_saved_opacity = true;
	}

	opacity_iter_t it = {
		.opacity = opacity,
		.rounded = rounded,
	};
	wlr_scene_node_for_each_buffer(node, surface_set_opacity_for_each_buffer, &it);
	if (rounded && rounded->round_active) {
		rounded->round_dirty = true;
		if (view)
			surface_rounded_damage_output(view);
	}
}

void rounded_mark_border_size(surface_rounded_t *rounded, const int content_w, const int content_h,
		const int border_w, const float scale) {
	if (!rounded)
		return;

	const int new_fw = content_w + 2 * border_w;
	const int new_fh = content_h + 2 * border_w;
	if (new_fw <= 0 || new_fh <= 0)
		return;

	const int pfw = (int)((double)new_fw * scale + 0.5);
	const int pfh = (int)((double)new_fh * scale + 0.5);
	if (rounded->border_shader_buf_w != pfw || rounded->border_shader_buf_h != pfh) {
		rounded->border_dirty = true;
		rounded->round_dirty = true;
	}
}
