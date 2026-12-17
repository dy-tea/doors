#include "decoration.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "output/output.h"
#include "server.h"
#include "transaction.h"
#include "view.h"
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
