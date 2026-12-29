#include "client.h"
#include "overview.h"
#include "server.h"
#include "settings/settings.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <string.h>
#include <time.h>

struct wlr_scene_tree *client_get_scene_tree(const client_t *client) {
	return client && client->view ? client->view->scene_tree : NULL;
}

struct wlr_scene_tree *client_get_content_tree(const client_t *client) {
	return client && client->view ? client->view->content_tree : NULL;
}

struct wlr_scene_tree *client_border_tree(const client_t *client) {
	return client && client->view ? client->view->border_tree : NULL;
}

struct wlr_scene_rect **client_border_rects(const client_t *client) {
	return client && client->view ? client->view->border_rects : NULL;
}

surface_rounded_t *client_get_rounded(const client_t *client) {
	return client && client->view ? client->view->rounded : NULL;
}

surface_blur_t **client_blur_slot(const client_t *client) {
	return client && client->view ? &client->view->blur : NULL;
}

surface_rounded_t **client_rounded_slot(const client_t *client) {
	return client && client->view ? &client->view->rounded : NULL;
}

surface_shadow_t **client_shadow_slot(const client_t *client) {
	return client && client->view ? &client->view->shadow : NULL;
}

bool client_is_mapped(const client_t *client) {
	return client && client->view && client->view->mapped;
}

uint64_t client_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

float client_effective_opacity(const client_t *client) {
	if (client == NULL)
		return 1.0f;

	float opacity = client->opacity;

	if (client->state == STATE_FULLSCREEN)
		opacity *= client->flags.fullscreen_opacity_from_rule ? client->rule_fullscreen_opacity :
			settings.fullscreen_opacity;

	const node_t *n = client->view ? client->view->node : NULL;
	const bool focused = n && n->desktop && n->output && n->output->desk == n->desktop &&
		n->desktop->focus == n;
	if (focused)
		opacity *= client->flags.active_opacity_from_rule ? client->rule_active_opacity :
			settings.active_opacity;
	else
		opacity *= client->flags.inactive_opacity_from_rule ? client->rule_inactive_opacity :
			settings.inactive_opacity;

	if (opacity < 0.0f)
		opacity = 0.0f;
	if (opacity > 1.0f)
		opacity = 1.0f;
	return opacity;
}

bool client_close_blocked(const client_t *client) {
	if (client == NULL || client->close_block_until_ms == 0)
		return false;

	return client_now_ms() < client->close_block_until_ms;
}

struct wlr_surface *client_wlr_surface(const client_t *client) {
	return client ? view_wlr_surface(client->view) : NULL;
}

struct wlr_ext_foreign_toplevel_handle_v1 *client_get_ext_foreign_toplevel(const client_t *client) {
	return client && client->view ? client->view->ext_foreign_toplevel : NULL;
}

struct wlr_foreign_toplevel_handle_v1 *client_get_foreign_toplevel(const client_t *client) {
	return client && client->view ? client->view->foreign_toplevel : NULL;
}

// true when a fullscreen window on the same desktop hides this one
static bool client_covered_by_fullscreen(const client_t *client) {
	const node_t *node = client_get_node(client);
	if (node == NULL || node->desktop == NULL || client->state == STATE_FULLSCREEN)
		return false;

	FOR_EACH_LEAF(leaf, node->desktop->root) {
		if (leaf->client != NULL && leaf->client != client && leaf->client->state == STATE_FULLSCREEN &&
			leaf->client->flags.shown)
			return true;
	}

	return false;
}

void client_set_shown(client_t *client, const bool show) {
	if (client == NULL || (show && client->flags.minimized))
		return;
	client->flags.shown = show;
	client_update_suspended(client);
}

void client_update_suspended(client_t *client) {
	if (client == NULL || client->view == NULL)
		return;

	const node_t *node = client_get_node(client);
	// overview thumbnails of hidden desktops must keep drawing
	const bool overview = node != NULL && node->output != NULL && overview_is_active_on(node->output);
	const bool suspended = !client->flags.shown || client->flags.minimized || (node != NULL &&
		node->hidden) || (!overview && client_covered_by_fullscreen(client));

	if (client->flags.suspended == suspended)
		return;

	client->flags.suspended = suspended;
	view_set_suspended(client->view, suspended);
}

// flips a client between visible and hidden in the scene graph
void client_set_visible(client_t *client, const bool show) {
	if (client == NULL)
		return;

	if (show && client->flags.minimized)
		return;

	client->flags.shown = show;

	struct wlr_scene_tree *st = client_get_scene_tree(client);
	if (st)
		wlr_scene_node_set_enabled(&st->node, show);

	client_update_suspended(client);
}

node_t *client_get_node(const client_t *client) {
	return client && client->view ? client->view->node : NULL;
}

void client_set_title(client_t *client, const char *title) {
	if (client == NULL || title == NULL)
		return;

	strncpy(client->title, title, MAXLEN - 1);
	client->title[MAXLEN - 1] = '\0';
}

void client_set_app_id(client_t *client, const char *app_id) {
	if (client == NULL || app_id == NULL)
		return;

	strncpy(client->app_id, app_id, MAXLEN - 1);
	client->app_id[MAXLEN - 1] = '\0';
}

output_t *client_get_output(const client_t *client) {
	node_t *n = client_get_node(client);
	return n ? n->output : NULL;
}

// desktop subtree for a stack slot, falling back to the global tree
static struct wlr_scene_tree *client_stack_tree(const client_t *client, const int stack) {
	const node_t *node = client_get_node(client);
	const desktop_t *desktop = node != NULL ? node->desktop : NULL;

	struct wlr_scene_tree *tree = desktop_scene_tree(desktop, stack);
	if (tree != NULL)
		return tree;

	return scene_stack_tree((scene_stack_t)stack);
}

struct wlr_scene_tree *client_state_tree(const client_t *client) {
	if (client == NULL)
		return NULL;

	if (client->state == STATE_FULLSCREEN)
		return client_stack_tree(client, STACK_FULLSCREEN);

	// minimized and scratchpad toplevels are parked in the floating tree
	return client_stack_tree(client,
		IS_FLOATING(client) || client->flags.minimized ? STACK_FLOATING : STACK_TILED);
}

struct wlr_scene_tree *client_layer_tree(const client_t *client) {
	if (client == NULL)
		return NULL;

	if (client->state == STATE_FULLSCREEN)
		return client_stack_tree(client, STACK_FULLSCREEN);

	switch (client->layer) {
	case CLIENT_LAYER_BELOW:
		return client_stack_tree(client, STACK_BOTTOM);
	case CLIENT_LAYER_ABOVE:
		return client_stack_tree(client, STACK_TOP);
	case CLIENT_LAYER_NORMAL:
		break;
	}

	return client_state_tree(client);
}

void client_apply_layer(const client_t *client) {
	struct wlr_scene_tree *scene_tree = client_get_scene_tree(client);
	struct wlr_scene_tree *parent = client_layer_tree(client);
	if (scene_tree == NULL || parent == NULL)
		return;
	if (scene_tree->node.parent == parent)
		return;

	wlr_scene_node_reparent(&scene_tree->node, parent);
}
