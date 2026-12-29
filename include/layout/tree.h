#pragma once

#include "output/output.h"
#include "settings/settings.h"
#include "types.h"
#include "view.h"

#include <wlr/util/box.h>

#define MIN_RENDER_WIDTH 1
#define MIN_RENDER_HEIGHT 1

// the area of a desktop that tiles may occupy, after output and desktop padding
struct wlr_box desktop_usable_area(const output_t *m, const desktop_t *d);

// writes pending rectangles for the subtree rooted at n, and each tiled leaf's arranged_rectangle
void apply_layout(output_t *m, desktop_t *d, node_t *n, struct wlr_box rect,
	struct wlr_box root_rect);

// resolves a single leaf's final rect (gaps, borders, min size, centring)
// from the slot the layout gave it
void render_leaf(const output_t *m, desktop_t *d, const node_t *n, struct wlr_box rect,
	struct wlr_box root_rect, bool omit_window_gap);

struct wlr_box node_apply_size_limits(const node_t *n, struct wlr_box r, struct wlr_box slot);

unsigned int node_area(const node_t *n);

// tiles in a subtree, counting empty leaves as tiles when asked
int tiled_count(node_t *n, bool include_receptacles);

// number of tiled leaves currently on the desktop
int visible_tiled_count(const desktop_t *d);

static inline int effective_border_width(const desktop_t *d) {
	if (settings.smart_borders && d && visible_tiled_count(d) <= 1)
		return 0;

	if (d != NULL && d->border_size_from_rule)
		return d->border_size;

	return settings.border_width;
}

static inline int node_border_width(const node_t *n) {
	if (n != NULL && n->client != NULL && n->client->state == STATE_FLOATING &&
		view_uses_csd(n->client->view))
		return 0;
	if (n != NULL && n->client != NULL && n->client->flags.border_size_from_rule)
		return n->client->state == STATE_FULLSCREEN ? 0 : n->client->border_size;
	if (n != NULL && n->desktop != NULL && n->desktop->border_size_from_rule)
		return n->client != NULL && n->client->state == STATE_FULLSCREEN ? 0 : n->desktop->border_size;
	return effective_border_width(n != NULL ? n->desktop : NULL);
}

static inline int compute_window_gap(const desktop_t *d) {
	if (settings.smart_gaps && visible_tiled_count(d) <= 1)
		return 0;
	return d->window_gap;
}

static inline struct wlr_box apply_bleed(struct wlr_box r, int bw, int wg) {
	int bleed = wg + 2 * bw;
	r.x += bw;
	r.y += bw;
	r.width = (bleed < r.width ? r.width - bleed : 0);
	r.height = (bleed < r.height ? r.height - bleed : 0);
	return r;
}
