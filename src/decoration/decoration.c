#include "decoration.h"
#include "input/cursor.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "output/output.h"
#include "server.h"
#include "tiling_drag.h"
#include "transaction.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <linux/input-event-codes.h>
#include <math.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

static decoration_insets_t none_insets(const view_t *view) {
	(void)view;
	return (decoration_insets_t){0};
}

static void none_arrange(view_t *view, struct wlr_box frame) {
	(void)view;
	(void)frame;
}

const decoration_impl_t decoration_none_impl = {
	.name = "none",
	.insets = none_insets,
	.arrange = none_arrange,
};

static bool view_is_fullscreen(const view_t *view) {
	return view != NULL && view->client != NULL && view->client->state == STATE_FULLSCREEN;
}

static bool decoration_suppressed(const view_t *view) {
	return view_is_fullscreen(view) || view_uses_csd(view);
}

void decoration_view_sync(view_t *view) {
	if (view == NULL)
		return;

	decoration_t want = decoration_active_id();
	const desktop_t *d = view->node != NULL ? view->node->desktop : NULL;
	if (d != NULL && d->decoration_from_rule)
		want = d->decoration;
	if (view->decoration == want)
		return;

	const decoration_impl_t *old = decoration_get_impl(view->decoration);
	if (view->decoration_state != NULL && old != NULL && old->destroy != NULL)
		old->destroy(view);
	view->decoration_state = NULL;

	view->decoration = want;

	const decoration_impl_t *impl = decoration_get_impl(want);
	if (impl == NULL) {
		view->decoration = DECORATION_NONE_ID;
		return;
	}

	if (impl->create != NULL && !impl->create(view)) {
		wlr_log(WLR_ERROR, "decoration \"%s\" refused view %p, falling back to none", impl->name,
			(void *)view);
		view->decoration = DECORATION_NONE_ID;
	}
}

decoration_insets_t decoration_insets_for(const view_t *view) {
	const decoration_impl_t *impl;

	if (view != NULL) {
		decoration_view_sync((view_t *)view);
		impl = decoration_get_impl(view->decoration);
		if (impl == NULL)
			impl = decoration_active();
	} else {
		impl = decoration_active();
	}

	if (decoration_suppressed(view) || impl == NULL || impl->insets == NULL)
		return (decoration_insets_t){0};

	decoration_insets_t insets = impl->insets(view);
	if (insets.top < 0)
		insets.top = 0;
	if (insets.right < 0)
		insets.right = 0;
	if (insets.bottom < 0)
		insets.bottom = 0;
	if (insets.left < 0)
		insets.left = 0;
	return insets;
}

// positions frame for view's tile, in view-local coordinates
void decoration_arrange(view_t *view, const struct wlr_box frame) {
	if (view == NULL)
		return;

	decoration_view_sync(view);

	if (view->decoration_tree == NULL)
		return;

	if (decoration_suppressed(view)) {
		wlr_scene_node_set_enabled(&view->decoration_tree->node, false);
		return;
	}

	wlr_scene_node_set_enabled(&view->decoration_tree->node, true);

	const decoration_impl_t *impl = decoration_get_impl(view->decoration);
	if (impl != NULL && impl->arrange != NULL)
		impl->arrange(view, frame);
}

void decoration_view_update(const view_t *view) {
	if (view == NULL)
		return;

	view_t *mutable_view = (view_t *)view;
	decoration_view_sync(mutable_view);

	const decoration_impl_t *impl = decoration_get_impl(mutable_view->decoration);
	if (impl != NULL && impl->update != NULL)
		impl->update(mutable_view);
}

void decoration_update_all(void) {
	if (server.views.next == NULL)
		return;

	view_t *view;
	wl_list_for_each(view, &server.views, link)
		decoration_view_update(view);
}

// re-applies the selected decoration to every view and lays out every desktop
void decoration_reflow_all(void) {
	if (server.views.next != NULL) {
		view_t *view;
		wl_list_for_each(view, &server.views, link) {
			if (view->impl != NULL && view->impl->set_decorations != NULL)
				view->impl->set_decorations(view);
			if (view->node != NULL)
				float_node_sync_decoration(view->node);
		}
	}

	if (mon_list.next == NULL)
		return;

	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		desktop_t *d;
		wl_list_for_each(d, &m->desk_list, link)
			arrange(m, d, false);
	}

	transaction_commit_dirty();
}

struct wlr_box view_frame_to_content(struct wlr_box frame, decoration_insets_t insets) {
	if (frame.width <= 0 || frame.height <= 0)
		return (struct wlr_box){
			.x = frame.x,
			.y = frame.y,
			.width = 0,
			.height = 0
		};

	int left = insets.left > 0 ? insets.left : 0;
	int right = insets.right > 0 ? insets.right : 0;
	int top = insets.top > 0 ? insets.top : 0;
	int bottom = insets.bottom > 0 ? insets.bottom : 0;

	// leave at least one pixel of content on each axis
	if (left > frame.width - 1)
		left = frame.width - 1;
	if (right > frame.width - 1 - left)
		right = frame.width - 1 - left;
	if (top > frame.height - 1)
		top = frame.height - 1;
	if (bottom > frame.height - 1 - top)
		bottom = frame.height - 1 - top;

	return (struct wlr_box){
		.x = frame.x + left,
		.y = frame.y + top,
		.width = frame.width - left - right,
		.height = frame.height - top - bottom,
	};
}

struct wlr_box view_content_rectangle(view_t *view, struct wlr_box frame) {
	if (view == NULL)
		return view_frame_to_content(frame, (decoration_insets_t){0});

	view->decoration_insets = decoration_insets_for(view);
	return view_frame_to_content(frame, view->decoration_insets);
}

void decoration_view_destroyed(view_t *view) {
	if (view == NULL)
		return;

	const decoration_impl_t *impl = decoration_get_impl(view->decoration);
	if (view->decoration_state != NULL && impl != NULL && impl->destroy != NULL)
		impl->destroy(view);

	view->decoration_state = NULL;
	view->decoration = DECORATION_NONE_ID;
}

bool decoration_hit_local(const view_t *view, const int lx, const int ly, decoration_hit_t *out) {
	if (view == NULL || decoration_suppressed(view))
		return false;

	const decoration_impl_t *impl = decoration_get_impl(view->decoration);
	if (impl == NULL || impl->hit_test == NULL)
		return false;

	decoration_region_t region = DECORATION_REGION_NONE;
	uint32_t edges = 0;
	if (!impl->hit_test(view, lx, ly, &region,
		&edges) || region == DECORATION_REGION_NONE || region == DECORATION_REGION_CONTENT)
		return false;

	if (out != NULL) {
		*out = (decoration_hit_t){
			.view = (view_t *)view,
			.region = region,
			.edges = edges,
			.lx = lx,
			.ly = ly,
		};
	}
	return true;
}

bool decoration_hit_frame(const struct wlr_box frame, const decoration_insets_t insets,
		const int border, const int lx, const int ly, decoration_region_t *region, uint32_t *edges) {
	if (region == NULL || edges == NULL)
		return false;

	const int bw = border > 0 ? border : 0;
	const int top = insets.top > bw ? insets.top : bw;
	if (top > bw && lx >= frame.x + bw && lx < frame.x + frame.width - bw && ly >= frame.y + bw &&
			ly < frame.y + top) {
		*region = DECORATION_REGION_TITLE;
		*edges = 0;
		return true;
	}

	uint32_t e = 0;
	if (bw > 0 && ly >= frame.y && ly < frame.y + frame.height) {
		if (lx >= frame.x && lx < frame.x + bw)
			e |= WLR_EDGE_LEFT;
		else if (lx >= frame.x + frame.width - bw && lx < frame.x + frame.width)
			e |= WLR_EDGE_RIGHT;
	}
	if (bw > 0 && lx >= frame.x && lx < frame.x + frame.width) {
		if (ly >= frame.y && ly < frame.y + bw)
			e |= WLR_EDGE_TOP;
		else if (ly >= frame.y + frame.height - bw && ly < frame.y + frame.height)
			e |= WLR_EDGE_BOTTOM;
	}
	if (e != 0) {
		*region = DECORATION_REGION_RESIZE;
		*edges = e;
		return true;
	}

	*region = DECORATION_REGION_CONTENT;
	*edges = 0;
	return false;
}

static view_t *scene_node_view(struct wlr_scene_node *node) {
	for (; node != NULL; node = node->parent != NULL ? &node->parent->node : NULL) {
		view_t *view;
		wl_list_for_each(view, &server.views, link) {
			if (view->scene_tree != NULL && &view->scene_tree->node == node)
				return view;
		}
	}
	return NULL;
}

bool decoration_hit_at(const double lx, const double ly, decoration_hit_t *out) {
	if (server.scene == NULL)
		return false;

	double nx, ny;
	struct wlr_scene_node *node = wlr_scene_node_at(&server.scene->tree.node, lx, ly, &nx, &ny);
	if (node == NULL)
		return false;

	view_t *view = scene_node_view(node);
	if (view == NULL)
		return false;

	const node_t *vnode = view->node;
	const output_t *m = output_at(lx, ly);
	if (vnode == NULL || vnode->client == NULL || m == NULL || vnode->desktop != m->desk ||
		node_is_invisible(vnode) || !vnode->client->flags.shown || view->decoration_tree == NULL ||
		!view->decoration_tree->node.enabled)
		return false;

	int tx, ty;
	if (!wlr_scene_node_coords(&view->decoration_tree->node, &tx, &ty))
		return false;

	const int vx = (int)floor(lx - tx);
	const int vy = (int)floor(ly - ty);
	return decoration_hit_local(view, vx, vy, out);
}

const char *decoration_pointer_cursor(const decoration_hit_t *hit) {
	if (hit == NULL || hit->view == NULL)
		return "default";

	const decoration_impl_t *impl = decoration_get_impl(hit->view->decoration);
	if (impl != NULL && impl->cursor != NULL) {
		const char *name = impl->cursor(hit->view, hit->lx, hit->ly, hit->region);
		if (name != NULL)
			return name;
	}

	switch (hit->region) {
	case DECORATION_REGION_CLOSE:
	case DECORATION_REGION_MINIMIZE:
	case DECORATION_REGION_MAXIMIZE:
	case DECORATION_REGION_BUTTON:
		return "pointer";
	case DECORATION_REGION_TITLE:
		return "move";
	case DECORATION_REGION_RESIZE: {
		const bool horiz = (hit->edges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) != 0;
		const bool vert = (hit->edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) != 0;
		if (horiz && vert) {
			const bool main = (hit->edges & WLR_EDGE_LEFT && hit->edges & WLR_EDGE_TOP) ||
				(hit->edges & WLR_EDGE_RIGHT && hit->edges & WLR_EDGE_BOTTOM);
			return main ? "nwse-resize" : "nesw-resize";
		}
		if (horiz)
			return "ew-resize";
		if (vert)
			return "ns-resize";
		return "default";
	}
	default:
		return "default";
	}
}

bool decoration_pointer_button(view_t *view, const decoration_hit_t *hit, const uint32_t button,
		const bool pressed) {
	if (view == NULL || hit == NULL)
		return false;

	const decoration_impl_t *impl = decoration_get_impl(view->decoration);
	if (impl != NULL && impl->button != NULL && impl->button(view, hit->lx, hit->ly, hit->region,
		button, pressed))
		return true;

	if (button != BTN_LEFT || !pressed)
		return true;
	if (view->node == NULL || view->node->client == NULL)
		return false;

	node_t *node = view->node;
	output_t *m = node->output;
	desktop_t *d = node->desktop;

	switch (hit->region) {
	case DECORATION_REGION_CLOSE:
		view_close(view);
		break;
	case DECORATION_REGION_MINIMIZE:
		if (m != NULL && d != NULL)
			client_set_minimized(m, d, node, true);
		break;
	case DECORATION_REGION_MAXIMIZE:
		if (m != NULL && d != NULL)
			client_set_maximized(m, d, node, !node->client->flags.maximized);
		break;
	case DECORATION_REGION_TITLE:
		if (node->client->state == STATE_FLOATING)
			view_begin_interactive(view, CURSOR_MOVE, 0);
		else if (IS_TILED(node->client))
			tiling_drag_begin(node);
		break;
	case DECORATION_REGION_RESIZE:
		view_begin_interactive(view, CURSOR_RESIZE, hit->edges);
		break;
	default:
		break;
	}
	return true;
}
