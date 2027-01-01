#include "animation.h"
#include "borders.h"
#include "client.h"
#include "dim.h"
#include "effects/effects.h"
#include "input/cursor.h"
#include "input/input_method.h"
#include "input/seat.h"
#include "input/tablet.h"
#include "ipc/ipc.h"
#include "layout/layout.h"
#include "layout/tree.h"
#include "output/output.h"
#include "protocol/lock.h"
#include "protocol/workspace.h"
#include "protocol/xdg_toplevel.h"
#include "protocol/xwayland.h"
#include "server.h"
#include "surface.h"
#include "swallow.h"
#include "tabs.h"
#include "transaction.h"
#include "tree.h"
#include "tree_focus.h"
#include "view.h"
#include <math.h>
#include <pixman.h>
#include <stdlib.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

xdg_toplevel_t *view_to_xdg(view_t *view) {
	if (view == NULL || view->type != VIEW_XDG)
		return NULL;
	xdg_toplevel_t *xdg;
	return wl_container_of(view, xdg, view);
}

xwayland_toplevel_t *view_to_xwayland(view_t *view) {
	if (view == NULL || view->type != VIEW_XWAYLAND)
		return NULL;
	xwayland_toplevel_t *xwayland;
	return wl_container_of(view, xwayland, view);
}

// true when client draws own decorations
bool view_uses_csd(const view_t *view) {
	if (view == NULL || view->client == NULL)
		return settings.decoration_mode == DECORATION_CSD;

	const client_t *client = view->client;
	if (client->flags.decorate_from_rule)
		return !client->flags.decorate;

	const desktop_t *d = view->node != NULL ? view->node->desktop : NULL;
	if (d != NULL && d->decorate_from_rule)
		return !d->decorate;

	if (settings.decoration_mode == DECORATION_CSD)
		return true;

	xwayland_toplevel_t *xwayland = view_to_xwayland((view_t *)view);
	if (xwayland != NULL && xwayland->xwayland_surface != NULL)
		return xwayland->xwayland_surface->decorations != WLR_XWAYLAND_SURFACE_DECORATIONS_ALL;

	return false;
}

bool view_is_focused(const view_t *view) {
	const node_t *node = view != NULL ? view->node : NULL;
	if (node == NULL || node->desktop == NULL || node->desktop->focus == NULL)
		return false;
	return node->desktop->focus->client == view->client;
}

double view_output_scale(const view_t *view) {
	if (view != NULL && view->node != NULL && view->node->output != NULL &&
			view->node->output->wlr_output != NULL) {
		const double scale = view->node->output->wlr_output->scale;
		if (scale > 0.0)
			return scale;
	}
	return 1.0;
}

struct wlr_surface *view_wlr_surface(view_t *view) {
	if (!view)
		return NULL;

	const xdg_toplevel_t *xdg = view_to_xdg(view);
	if (xdg)
		return xdg->xdg_toplevel ? xdg->xdg_toplevel->base->surface : NULL;

	xwayland_toplevel_t *xwayland = view_to_xwayland(view);
	if (xwayland)
		return xwayland->xwayland_surface ? xwayland->xwayland_surface->surface : NULL;

	return NULL;
}

bool view_is_ready(view_t *view) {
	if (!view || !view->mapped)
		return false;
	const struct wlr_surface *surface = view_wlr_surface(view);
	return surface && surface->mapped;
}

view_t *view_from_wlr_surface(struct wlr_surface *surface) {
	if (!surface)
		return NULL;

	const struct wlr_xdg_surface *xdg_surface = wlr_xdg_surface_try_from_wlr_surface(surface);
	if (xdg_surface) {
		if (xdg_surface->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL)
			return NULL;
		xdg_toplevel_t *toplevel = xdg_surface->data;
		return toplevel ? &toplevel->view : NULL;
	}

	struct wlr_xwayland_surface *xsurface = wlr_xwayland_surface_try_from_wlr_surface(surface);
	if (xsurface) {
		xwayland_toplevel_t *xwayland = xsurface->data;
		return xwayland ? &xwayland->view : NULL;
	}

	// a client may render its window into a subsurface, in which case the view
	// that owns it is the one owning the subsurface's parent surface
	const struct wlr_subsurface *subsurface = wlr_subsurface_try_from_wlr_surface(surface);
	if (subsurface)
		return view_from_wlr_surface(subsurface->parent);

	return NULL;
}

node_t *view_attach_client(view_t *view, output_t *output, const pid_t pid, const char *app_id,
		const char *title, const int min_width, const int min_height) {
	if (view == NULL)
		return NULL;

	node_t *n = make_node(0);
	if (n == NULL) {
		wlr_log(WLR_ERROR, "Failed to create node for view %p", (void *)view);
		return NULL;
	}

	client_t *client = make_client();
	if (client == NULL) {
		wlr_log(WLR_ERROR, "Failed to create client for view %p", (void *)view);
		free_node(n);
		return NULL;
	}

	n->client = client;
	n->output = output;
	client->pid = pid;
	client->view = view;
	view->client = client;
	view->node = n;

	if (min_width > 0)
		n->constraints.min_width = (uint16_t)min_width;
	if (min_height > 0)
		n->constraints.min_height = (uint16_t)min_height;

	client_set_app_id(client, app_id);
	client_set_title(client, title);
	return n;
}

void view_discard_client(view_t *view) {
	if (view == NULL)
		return;

	if (view->client)
		view->client->view = NULL;

	node_t *n = view->node;
	view->node = NULL;
	view->client = NULL;
	free_node(n);
}

void view_unmap_node(view_t *view, output_t *output, desktop_t *desktop) {
	if (view == NULL || desktop == NULL)
		return;

	node_t *n = view->node;
	client_t *client = view->client;
	if (n == NULL)
		return;

	cursor_view_unmapped(view);

	node_set_dirty(n);
	view_notify_node_remove(n);

	// let layout drop toplevel before tree changes
	layout_client_unmapped(output, desktop, client);
	remove_node(desktop, n);
	swallow_release(desktop, n);

	n->destroying = true;
	if (client)
		client->view = NULL;

	n->ntxnrefs++;
	if (output)
		arrange(output, desktop, true);

	view->node = NULL;
	view->client = NULL;

	// focus handling after removing node
	if (!layout_focus_after_unmap(output, desktop, n)) {
		if (desktop->focus == n || !node_focusable(desktop->focus))
			desktop->focus = desktop_fallback_focus(desktop, n);

		if (output && desktop->focus != NULL)
			focus_node(output, desktop, desktop->focus);
	}

	transaction_notify_view_unmapped(n);

	n->ntxnrefs--;
	if (n->destroying && n->ntxnrefs == 0)
		free_node(n);

	desktop_special_close_if_empty(desktop);
}

void view_notify_scale(const view_t *view, const output_t *output) {
	if (view == NULL || output == NULL || output->wlr_output == NULL)
		return;

	struct wlr_surface *surface = view_wlr_surface((view_t *)view);
	if (surface == NULL)
		return;

	const float scale = output->wlr_output->scale;
	wlr_fractional_scale_v1_notify_scale(surface, scale);
	wlr_surface_set_preferred_buffer_scale(surface, ceil(scale));
}

static void view_destroy_image_capture_surface(view_t *view) {
	if (view->image_capture_surface == NULL)
		return;

	wlr_scene_node_destroy(&view->image_capture_surface->buffer->node);
	view->image_capture_surface = NULL;
}

void view_update_image_capture(view_t *view) {
	if (view == NULL || view->image_capture == NULL)
		return;

	struct wlr_surface *surface = view_wlr_surface(view);
	const bool capture = view->client != NULL && view->mapped && surface != NULL &&
		!view->client->flags.block_out_from_screenshare;

	if (capture && view->image_capture_surface == NULL)
		view->image_capture_surface = wlr_scene_surface_create(&view->image_capture->tree, surface);
	else if (!capture)
		view_destroy_image_capture_surface(view);

	view_update_image_capture_block_out(view);
}

static void handle_foreign_activate_request(struct wl_listener *listener, void *data);
static void handle_foreign_fullscreen_request(struct wl_listener *listener, void *data);
static void handle_foreign_close_request(struct wl_listener *listener, void *data);
static void handle_foreign_destroy(struct wl_listener *listener, void *data);

void client_update_ext_foreign_toplevel(client_t *client) {
	if (!client)
		return;
	view_t *view = client->view;
	if (!view || !view->ext_foreign_toplevel)
		return;

	struct wlr_ext_foreign_toplevel_handle_v1_state state = {0};

	if (client->title[0] != '\0')
		state.title = client->title;
	if (client->app_id[0] != '\0')
		state.app_id = client->app_id;

	wlr_ext_foreign_toplevel_handle_v1_update_state(view->ext_foreign_toplevel, &state);
}

void client_update_foreign_toplevel_state(client_t *client) {
	if (!client)
		return;
	view_t *view = client->view;
	if (!view || !view->foreign_toplevel)
		return;

	const node_t *n = view->node;
	wlr_foreign_toplevel_handle_v1_set_fullscreen(view->foreign_toplevel,
		client->state == STATE_FULLSCREEN);
	wlr_foreign_toplevel_handle_v1_set_maximized(view->foreign_toplevel,
		client_reports_maximized(client, n ? n->desktop : NULL));
	wlr_foreign_toplevel_handle_v1_set_minimized(view->foreign_toplevel, client->flags.minimized);
}

void client_connect_foreign_toplevel(client_t *client,
		struct wlr_foreign_toplevel_handle_v1 *handle) {
	if (client == NULL || handle == NULL)
		return;

	client->foreign.activate.notify = handle_foreign_activate_request;
	wl_signal_add(&handle->events.request_activate, &client->foreign.activate);
	client->foreign.fullscreen.notify = handle_foreign_fullscreen_request;
	wl_signal_add(&handle->events.request_fullscreen, &client->foreign.fullscreen);
	client->foreign.close.notify = handle_foreign_close_request;
	wl_signal_add(&handle->events.request_close, &client->foreign.close);
	client->foreign.destroy.notify = handle_foreign_destroy;
	wl_signal_add(&handle->events.destroy, &client->foreign.destroy);
}

void client_disconnect_foreign_toplevel(client_t *client) {
	if (client == NULL)
		return;
	wl_list_remove(&client->foreign.activate.link);
	wl_list_remove(&client->foreign.fullscreen.link);
	wl_list_remove(&client->foreign.close.link);
	wl_list_remove(&client->foreign.destroy.link);
}

void client_send_activated(const client_t *client, const bool activated) {
	if (client == NULL)
		return;

	view_t *view = client->view;
	if (!view)
		return;

	view->activated = activated;
	if (view->foreign_toplevel)
		wlr_foreign_toplevel_handle_v1_set_activated(view->foreign_toplevel, activated);

	view->impl->set_activated(view, activated);
}

static void view_deactivate_others(const view_t *keep) {
	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		if (view == keep || !view->activated || view->client == NULL)
			continue;

		client_send_activated(view->client, false);
	}
}

void view_deactivate_focused(void) {
	view_deactivate_others(NULL);
}

void view_set_activated(view_t *view, const bool activated) {
	if (view == NULL)
		return;

	// never steal keyboard focus to a window on a non-visible desktop
	if (activated && view->node && view->node->desktop && view->node->output &&
		view->node->desktop != view->node->output->desk)
		return;

	struct wlr_seat *seat = server.seat;
	if (seat == NULL)
		return;

	struct wlr_surface *surface = view_wlr_surface(view);
	if (surface == NULL)
		return;

	const struct wlr_surface *prev_surface = seat->keyboard_state.focused_surface;
	const bool already_focused = (prev_surface == surface);

	if (activated)
		view_deactivate_others(view);

	view->activated = activated;
	if (view->foreign_toplevel)
		wlr_foreign_toplevel_handle_v1_set_activated(view->foreign_toplevel, activated);

	view->impl->set_activated(view, activated);

	if (activated && view->scene_tree)
		wlr_scene_node_raise_to_top(&view->scene_tree->node);

	if (!activated)
		return;

	// a window that appears while locked must not take the keyboard from the
	// lock screen
	if (session_lock_active())
		return;

	if (already_focused)
		return;

	if (seat->keyboard_state.keyboard != NULL)
		wlr_seat_keyboard_notify_enter(seat, surface, seat->keyboard_state.keyboard->keycodes,
			seat->keyboard_state.keyboard->num_keycodes, &seat->keyboard_state.keyboard->modifiers);

	// update input method focus
	seat_t *s = seat_default();
	if (s && s->input_method_relay)
		input_method_relay_set_focus(s->input_method_relay, surface);

	// update tablet pad focus
	if (s)
		tablet_pads_set_focus(s, surface);

	if (view->node && view->node->output)
		output_set_focused(view->node->output);

	// update borders
	if (view->node) {
		const output_t *m = view->node->output;
		const desktop_t *d = m ? m->desk : NULL;
		if (d && d->root != NULL) {
			FOR_EACH_LEAF(node, d->root) {
				if (node->client == NULL)
					continue;

				update_border_colors(node->client);
			}
		}
	}
}

void view_close(view_t *view) {
	if (view == NULL)
		return;

	if (view->client && client_close_blocked(view->client)) {
		wlr_log(WLR_DEBUG, "Close blocked for %s for another %d ms",
			view->client->app_id[0] ? view->client->app_id : "?", view->client->close_block_ms);
		return;
	}

	view->impl->close(view);
}

void view_set_suspended(view_t *view, const bool suspended) {
	if (view == NULL || view->impl == NULL || view->impl->set_suspended == NULL)
		return;

	view->impl->set_suspended(view, suspended);
}

void view_configure(view_t *view, const struct wlr_box rect) {
	if (view == NULL || view->impl == NULL || view->impl->configure == NULL)
		return;

	view->impl->configure(view, rect);
}

void view_sync_tiled_state(view_t *view) {
	if (view == NULL)
		return;

	xdg_toplevel_t *xdg = view_to_xdg(view);
	if (xdg != NULL)
		xdg_toplevel_apply_tiled_state(xdg);
}

void view_set_title(const view_t *view, const char *title) {
	if (view == NULL || view->client == NULL)
		return;

	client_t *c = view->client;

	if (title) {
		client_set_title(c, title);
		wlr_log(WLR_DEBUG, "View title changed: %s", title);

		if (view->foreign_toplevel)
			wlr_foreign_toplevel_handle_v1_set_title(view->foreign_toplevel, title);
	}

	client_update_ext_foreign_toplevel(c);
	tabs_update_label_for_leaf(view->node);
	decoration_view_update(view);

	ipc_put_status(SUB_MASK_NODE_CHANGE, "node_change[%s,%s,%u,title]\n",
		c->app_id[0] ? c->app_id : "?", title ? title : "?", view->node ? view->node->id : 0);
}

void view_set_app_id(const view_t *view, const char *app_id) {
	if (view == NULL || view->client == NULL)
		return;

	client_t *c = view->client;

	if (app_id) {
		client_set_app_id(c, app_id);
		wlr_log(WLR_DEBUG, "View app_id changed: %s", app_id);

		if (view->foreign_toplevel)
			wlr_foreign_toplevel_handle_v1_set_app_id(view->foreign_toplevel, app_id);
	}

	client_update_ext_foreign_toplevel(c);
	tabs_update_label_for_leaf(view->node);
	decoration_view_update(view);

	ipc_put_status(SUB_MASK_NODE_CHANGE, "node_change[%s,%s,%u,app_id]\n", app_id ? app_id : "?",
		c->title[0] ? c->title : "?", view->node ? view->node->id : 0);
}

void view_notify_node_add(const node_t *node) {
	if (node == NULL)
		return;

	const client_t *client = node->client;
	ipc_put_status(SUB_MASK_NODE_ADD, "node_add[%s,%s,%u]\n",
		client && client->app_id[0] ? client->app_id : "?",
		client && client->title[0] ? client->title : "?", node->id);
}

void view_notify_node_remove(const node_t *node) {
	if (node == NULL)
		return;

	const client_t *client = node->client;
	ipc_put_status(SUB_MASK_NODE_REMOVE, "node_remove[%s,%s,%u]\n",
		client && client->app_id[0] ? client->app_id : "?",
		client && client->title[0] ? client->title : "?", node->id);
}

void view_create_foreign_toplevels(view_t *view, const char *app_id, const char *title) {
	if (view == NULL)
		return;

	const struct wlr_ext_foreign_toplevel_handle_v1_state ext_state = {
		.app_id = app_id,
		.title = title,
	};

	view->ext_foreign_toplevel = wlr_ext_foreign_toplevel_handle_v1_create(server.foreign_toplevel_list,
		&ext_state);
	if (view->ext_foreign_toplevel) {
		view->ext_foreign_toplevel->data = view;
		view->foreign_identifier = view->ext_foreign_toplevel->identifier;
	}

	view->foreign_toplevel = wlr_foreign_toplevel_handle_v1_create(server.foreign_toplevel_manager);

	if (view->foreign_toplevel && view->client) {
		client_connect_foreign_toplevel(view->client, view->foreign_toplevel);

		if (app_id)
			wlr_foreign_toplevel_handle_v1_set_app_id(view->foreign_toplevel, app_id);
		if (title)
			wlr_foreign_toplevel_handle_v1_set_title(view->foreign_toplevel, title);
	}
}

void view_destroy_foreign_toplevels(view_t *view) {
	if (view == NULL)
		return;

	if (view->ext_foreign_toplevel) {
		wlr_ext_foreign_toplevel_handle_v1_destroy(view->ext_foreign_toplevel);
		view->ext_foreign_toplevel = NULL;
	}

	view->foreign_identifier = NULL;

	if (view->foreign_toplevel) {
		wlr_foreign_toplevel_handle_v1_destroy(view->foreign_toplevel);
		view->foreign_toplevel = NULL;
	}
}

static void handle_foreign_activate_request(struct wl_listener *listener, void *data) {
	(void)data;
	client_t *c = wl_container_of(listener, c, foreign.activate);

	node_t *n = c->view ? c->view->node : NULL;
	if (n == NULL)
		return;

	output_t *m = n->output;
	if (!m)
		return;

	desktop_t *toplevel_desk = n->desktop;
	if (!toplevel_desk)
		return;

	if (m->desk != toplevel_desk)
		workspace_switch_to_desktop(toplevel_desk->name);

	// activating a minimized window brings it back
	if (c->flags.minimized)
		client_set_minimized(m, toplevel_desk, n, false);

	if (toplevel_desk->focus == n)
		return;

	const node_t *prev = toplevel_desk->focus;
	if (prev != NULL && prev != n)
		client_send_activated(prev->client, false);

	activate_node(m, toplevel_desk, n);
}

static void handle_foreign_fullscreen_request(struct wl_listener *listener, void *data) {
	struct wlr_foreign_toplevel_handle_v1_fullscreen_event *event = data;
	client_t *c = wl_container_of(listener, c, foreign.fullscreen);

	node_t *n = c->view ? c->view->node : NULL;
	if (n == NULL)
		return;

	output_t *m = n->output;
	desktop_t *d = m ? m->desk : NULL;

	client_set_fullscreen(m, d, n, event->fullscreen);
}

static void handle_foreign_close_request(struct wl_listener *listener, void *data) {
	(void)data;
	client_t *c = wl_container_of(listener, c, foreign.close);
	view_close(c->view);
}

static void handle_foreign_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	client_t *c = wl_container_of(listener, c, foreign.destroy);
	client_disconnect_foreign_toplevel(c);
}

static void view_disconnect_outputs_update(view_t *view) {
	if (view == NULL)
		return;
	wl_list_remove(&view->outputs_update.link);
	wl_list_init(&view->outputs_update.link);
}

void view_handle_outputs_update(struct wl_listener *listener, void *data) {
	view_t *view = wl_container_of(listener, view, outputs_update);
	const struct wlr_scene_outputs_update_event *event = data;

	struct wlr_foreign_toplevel_handle_v1 *ft = view->foreign_toplevel;
	if (ft) {
		struct wlr_foreign_toplevel_handle_v1_output *toplevel_output, *tmp;
		wl_list_for_each_safe(toplevel_output, tmp, &ft->outputs, link) {
			bool active = false;
			for (size_t i = 0; i < event->size; i++) {
				const struct wlr_scene_output *scene_output = event->active[i];
				if (scene_output->output == toplevel_output->output) {
					active = true;
					break;
				}
			}

			if (!active) {
				wlr_log(WLR_DEBUG, "Toplevel output leave: %s", toplevel_output->output->name);
				wlr_foreign_toplevel_handle_v1_output_leave(ft, toplevel_output->output);
			}
		}

		for (size_t i = 0; i < event->size; i++) {
			struct wlr_scene_output *scene_output = event->active[i];
			wlr_log(WLR_DEBUG, "Toplevel output enter: %s", scene_output->output->name);
			wlr_foreign_toplevel_handle_v1_output_enter(ft, scene_output->output);
		}
	}
}

void view_resolve_content_layout(const view_t *view, const struct wlr_box container,
		struct wlr_box *content_offset, struct wlr_box *border_size) {
	const int container_w = container.width > 0 ? container.width : 0;
	const int container_h = container.height > 0 ? container.height : 0;
	int off_x = 0, off_y = 0;
	int border_w = container_w, border_h = container_h;

	if (view && view->geometry.width > 0 && view->geometry.height > 0) {
		const int geo_w = view->geometry.width;
		const int geo_h = view->geometry.height;

		if (geo_w < container_w) {
			off_x = (container_w - geo_w) / 2;
			border_w = geo_w;
		}
		if (geo_h < container_h) {
			off_y = (container_h - geo_h) / 2;
			border_h = geo_h;
		}
	}

	if (content_offset)
		*content_offset = (struct wlr_box){
			.x = off_x,
			.y = off_y,
			.width = 0,
			.height = 0
		};
	if (border_size)
		*border_size = (struct wlr_box){
			.x = 0,
			.y = 0,
			.width = border_w,
			.height = border_h
		};
}

int view_anchor_offset(const int anchor, const int container, const int content) {
	if (container <= 0 || content <= 0 || anchor < 0)
		return 0;
	if (anchor > 0)
		return container - content;
	return content < container ? (container - content) / 2 : 0;
}

void view_resolve_tiled_layout(const view_t *view, const struct wlr_box container,
		struct wlr_box *content_offset, struct wlr_box *border_size, struct wlr_box *border_offset) {
	const int cw = container.width > 0 ? container.width : 0;
	const int ch = container.height > 0 ? container.height : 0;
	const int gw = view->geometry.width > 0 ? view->geometry.width : 0;
	const int gh = view->geometry.height > 0 ? view->geometry.height : 0;
	const int ox = view_anchor_offset(view->content_anchor_x, cw, gw);
	const int oy = view_anchor_offset(view->content_anchor_y, ch, gh);

	if (content_offset)
		*content_offset = (struct wlr_box){
			.x = ox,
			.y = oy
		};
	if (border_size)
		*border_size = (struct wlr_box){
			.x = 0,
			.y = 0,
			.width = (gw > 0 && gw < cw) ? gw : cw,
			.height = (gh > 0 && gh < ch) ? gh : ch,
		};
	if (border_offset)
		*border_offset = (struct wlr_box){
			.x = ox < 0 ? 0 : ox,
			.y = oy < 0 ? 0 : oy
		};
}

struct wlr_box view_tiled_content_clip(const view_t *view, const struct wlr_box content_rect,
		const struct wlr_box raw_offset, const struct wlr_box surface_size) {
	struct wlr_box clip = {
		.x = view->geometry.x,
		.y = view->geometry.y,
		.width = content_rect.width,
		.height = content_rect.height,
	};

	if (view->geometry.width > 0) {
		if (raw_offset.x < 0)
			clip.x -= raw_offset.x;
		else
			clip.width = surface_size.width;
	}
	if (view->geometry.height > 0) {
		if (raw_offset.y < 0)
			clip.y -= raw_offset.y;
		else
			clip.height = surface_size.height;
	}

	return clip;
}

void view_resolve_layout(const view_t *view, const struct wlr_box container,
		const decoration_insets_t insets, view_layout_t *out) {
	if (out == NULL)
		return;

	const decoration_insets_t in = {
		.top = insets.top > 0 ? insets.top : 0,
		.right = insets.right > 0 ? insets.right : 0,
		.bottom = insets.bottom > 0 ? insets.bottom : 0,
		.left = insets.left > 0 ? insets.left : 0,
	};
	const struct wlr_box content_rect = view_frame_to_content(container, in);

	struct wlr_box content_offset = {0};
	struct wlr_box border_size = {0};
	struct wlr_box border_offset = {0};

	if (view != NULL && view->client != NULL && IS_TILED(view->client)) {
		view_resolve_tiled_layout(view, content_rect, &content_offset, &border_size, &border_offset);
	} else {
		view_resolve_content_layout(view, content_rect, &content_offset, &border_size);
		border_offset = content_offset;
	}

	out->content = (struct wlr_box){
		.x = content_offset.x + in.left,
		.y = content_offset.y + in.top,
		.width = border_size.width,
		.height = border_size.height,
	};

	out->frame = (struct wlr_box){
		.x = border_offset.x,
		.y = border_offset.y,
		.width = border_size.width + in.left + in.right,
		.height = border_size.height + in.top + in.bottom,
	};
}

void view_center_and_clip_surface(view_t *view) {
	if (!view || !view->content_tree || !view->client)
		return;

	client_t *c = view->client;
	const bool floating = (c->state == STATE_FLOATING);
	const bool fullscreen = (c->state == STATE_FULLSCREEN);
	const bool tiled = IS_TILED(c);
	const struct wlr_box *container_rect = NULL;
	bool clip_to_geometry = true;

	if (floating)
		container_rect = &c->floating_rectangle;
	else if (fullscreen) {
		output_t *m = view->node->output;
		container_rect = m ? &m->rectangle : &c->tiled_rectangle;
	} else if (tiled)
		container_rect = &c->tiled_rectangle;

	const decoration_insets_t insets = decoration_insets_for(view);
	view->decoration_insets = insets;

	struct wlr_box content_rect = {0};
	if (container_rect != NULL) {
		content_rect = view_frame_to_content(*container_rect, insets);
		view->client->content_rectangle = content_rect;
	}

	const int bw = node_border_width(view->node);
	view_layout_t layout = {0};
	if (container_rect != NULL)
		view_resolve_layout(view, *container_rect, insets, &layout);

	const struct wlr_box content_offset = {
		.x = layout.content.x,
		.y = layout.content.y,
	};
	const struct wlr_box border_size = {
		.width = layout.frame.width,
		.height = layout.frame.height,
	};
	const struct wlr_box border_offset = {
		.x = layout.frame.x,
		.y = layout.frame.y,
	};

	if (tiled && container_rect) {
		// filled slot needs no anchor
		if (view->geometry.width == content_rect.width)
			view->content_anchor_x = 0;
		if (view->geometry.height == content_rect.height)
			view->content_anchor_y = 0;
	} else {
		view->content_anchor_x = 0;
		view->content_anchor_y = 0;
	}

	const int x = content_offset.x, y = content_offset.y;

	if (container_rect && (floating || fullscreen) && (x != 0 || y != 0)) {
		wlr_log(WLR_DEBUG, "Centering surface: %dx%d at offset (%d,%d) in container %dx%d",
			view->geometry.width, view->geometry.height, x, y, container_rect->width,
			container_rect->height);
		clip_to_geometry = false;
	}

	wlr_scene_node_set_position(&view->content_tree->node, x, y);

	// when surface is smaller than its container, its border wraps the
	// the smaller size
	if (view->border_tree) {
		if (bw > 0) {
			update_borders(view->border_tree, view->border_rects, border_size, (unsigned int)bw,
				border_offset.x, border_offset.y);
			update_border_colors(c);
			if (view->rounded && (view->rounded->border_shader_node || c->border_radius > 0.0f ||
					view->rounded->gradient_count >= 2)) {
				rounded_mark_border_size(view->rounded, border_size.width, border_size.height, bw,
					view->node && view->node->output ? view->node->output->wlr_output->scale : 1.0f);
				if (view->rounded->border_shader_node && border_size.width + 2 * bw > 0)
					wlr_scene_buffer_set_dest_size(view->rounded->border_shader_node, border_size.width + 2 * bw,
						border_size.height + 2 * bw);
			}
		} else if (view->border_tree->node.enabled) {
			wlr_scene_node_set_enabled(&view->border_tree->node, false);
		}
	}

	if (!wl_list_empty(&view->content_tree->children) && container_rect) {
		struct wlr_box clip = {
			.x = view->geometry.x,
			.y = view->geometry.y,
			.width = content_rect.width,
			.height = content_rect.height,
		};
		if (tiled && view->geometry.width > 0 && view->geometry.height > 0) {
			clip = view_tiled_content_clip(view, content_rect, (struct wlr_box){
				.x = x - insets.left,
				.y = y - insets.top,
			}, (struct wlr_box){
				.width = layout.content.width,
				.height = layout.content.height,
			});
		}

		wlr_scene_subsurface_tree_set_clip(&view->content_tree->node, clip_to_geometry ? &clip : NULL);
	}

	if (view->shadow)
		view->shadow->shadow_geometry_dirty = true;
	if (view->glow)
		view->glow->glow_geometry_dirty = true;

	view_update_image_capture_block_out(view);

	// the frame is drawn in the tile's local coordinates
	decoration_arrange(view, container_rect != NULL ? layout.frame : (struct wlr_box){0});
}

void view_update_image_capture_block_out(view_t *view) {
	if (!view || !view->image_capture || !view->client)
		return;

	if (!view->client->flags.block_out_from_screenshare) {
		if (view->image_capture_rect) {
			wlr_scene_node_destroy(&view->image_capture_rect->node);
			view->image_capture_rect = NULL;
		}
		return;
	}

	int width = view->geometry.width;
	int height = view->geometry.height;
	if (width < 1)
		width = 1;
	if (height < 1)
		height = 1;

	if (!view->image_capture_rect) {
		static const float black[4] = {
			0.0f,
			0.0f,
			0.0f,
			1.0f
		};
		view->image_capture_rect = wlr_scene_rect_create(&view->image_capture->tree, width, height,
			black);
		return;
	}

	wlr_scene_rect_set_size(view->image_capture_rect, width, height);
}

bool view_get_surface_offset(view_t *view, int *ox, int *oy) {
	if (!view || !view->scene_tree || !view->content_tree)
		return false;

	const int x = view->content_tree->node.x - view->geometry.x;
	const int y = view->content_tree->node.y - view->geometry.y;
	if (ox)
		*ox = x;
	if (oy)
		*oy = y;
	return true;
}

static struct wlr_fbox clamp_scene_buffer_source_box(struct wlr_scene_buffer *buffer,
		struct wlr_fbox box) {
	if (!buffer || !buffer->buffer)
		return (struct wlr_fbox){0};

	if (box.x < 0.0f) {
		box.width += box.x;
		box.x = 0.0f;
	}
	if (box.y < 0.0f) {
		box.height += box.y;
		box.y = 0.0f;
	}

	const float max_w = (float)buffer->buffer->width;
	const float max_h = (float)buffer->buffer->height;

	if (max_w < 1.0f || max_h < 1.0f)
		return (struct wlr_fbox){
			0,
			0,
			1,
			1
		};

	if (box.x > max_w)
		box.x = max_w;
	if (box.y > max_h)
		box.y = max_h;
	if (box.x + box.width > max_w)
		box.width = max_w - box.x;
	if (box.y + box.height > max_h)
		box.height = max_h - box.y;

	if (box.width < 1.0f)
		box.width = 1.0f;
	if (box.height < 1.0f)
		box.height = 1.0f;
	if (box.x + box.width > max_w)
		box.x = max_w - box.width;
	if (box.y + box.height > max_h)
		box.y = max_h - box.height;
	if (box.x < 0.0f)
		box.x = 0.0f;
	if (box.y < 0.0f)
		box.y = 0.0f;

	return box;
}

static void save_buffer_iterator(struct wlr_scene_buffer *buffer, const int sx, const int sy,
		void *data) {
	view_t *view = data;
	struct wlr_scene_tree *tree = view->saved_surface_tree;

	// ignore buffers with no content
	if (!buffer->buffer)
		return;

	struct wlr_scene_buffer *sbuf = wlr_scene_buffer_create(tree, NULL);
	if (!sbuf) {
		wlr_log(WLR_ERROR, "Could not allocate a scene buffer when saving surface %p", (void *)tree);
		return;
	}

	wlr_scene_buffer_set_dest_size(sbuf, buffer->dst_width, buffer->dst_height);
	wlr_scene_buffer_set_opaque_region(sbuf, &buffer->opaque_region);
	const struct wlr_fbox src_box = clamp_scene_buffer_source_box(buffer, buffer->src_box);
	wlr_scene_buffer_set_source_box(sbuf, &src_box);
	wlr_scene_node_set_position(&sbuf->node, sx, sy);
	wlr_scene_buffer_set_transform(sbuf, buffer->transform);
	wlr_scene_buffer_set_buffer(sbuf, buffer->buffer);

	saved_surface_buffer_t *states = realloc(view->saved_buffers,
		(view->saved_buffer_count + 1) * sizeof(*states));
	if (states == NULL) {
		wlr_scene_node_destroy(&sbuf->node);
		return;
	}
	view->saved_buffers = states;
	states[view->saved_buffer_count++] = (saved_surface_buffer_t){
		.buffer = sbuf,
		.x = sx,
		.y = sy,
		.dst_width = buffer->dst_width,
		.dst_height = buffer->dst_height,
		.src_box = src_box,
	};

	wlr_log(WLR_DEBUG, "Successfully copied buffer %dx%d at (%d,%d)", buffer->dst_width,
		buffer->dst_height, sx, sy);
}

static bool view_saved_buffer_bounds(const view_t *view, struct wlr_box *bounds);

void view_save_buffer(view_t *view) {
	if (!view || !view->scene_tree || !view->content_tree)
		return;

	if (view->saved_surface_tree && view->saved_surface_tree->node.enabled) {
		if (!animation_is_resizing(view->node))
			return;
		const struct wlr_box *target = &view->last_requested;
		if (target->width > 0 && target->height > 0 && view->saved_content.width >= target->width &&
			view->saved_content.height >= target->height)
			return;
	}

	view_remove_saved_buffer(view);

	view->saved_surface_tree = wlr_scene_tree_create(view->scene_tree);
	if (!view->saved_surface_tree) {
		wlr_log(WLR_ERROR, "Could not allocate a scene tree node when saving surface %p", (void *)view);
		return;
	}
	wlr_scene_node_set_enabled(&view->saved_surface_tree->node, false);

	wlr_scene_node_for_each_buffer(&view->content_tree->node, save_buffer_iterator, view);

	bool has_children = !wl_list_empty(&view->saved_surface_tree->children);

	if (!has_children) {
		// cleanup
		wlr_scene_node_destroy(&view->saved_surface_tree->node);
		view->saved_surface_tree = NULL;
		free(view->saved_buffers);
		view->saved_buffers = NULL;
		view->saved_buffer_count = 0;
		view->saved_content = (struct wlr_box){0};
	} else {
		struct wlr_box full = {0};
		view_saved_buffer_bounds(view, &full);
		struct wlr_box window = {
			.x = view->content_tree->node.x,
			.y = view->content_tree->node.y,
			.width = view->geometry.width,
			.height = view->geometry.height,
		};
		struct wlr_box content = {0};
		if (!wlr_box_intersection(&content, &full, &window))
			content = full;
		view->saved_content = content;
		wlr_scene_node_set_enabled(&view->content_tree->node, false);
		wlr_scene_node_set_enabled(&view->saved_surface_tree->node, true);
		if (view->rounded) {
			view->rounded->round_dirty = true;
			surface_rounded_damage_output(view);
		}
	}
}

static void saved_crop_union(struct wlr_box *box, int x, int y, int width, int height) {
	if (width < 1 || height < 1)
		return;

	if (box->width < 1 || box->height < 1) {
		box->x = x;
		box->y = y;
		box->width = width;
		box->height = height;
		return;
	}

	int x2 = box->x + box->width;
	int y2 = box->y + box->height;
	if (x + width > x2)
		x2 = x + width;
	if (y + height > y2)
		y2 = y + height;
	if (x < box->x)
		box->x = x;
	if (y < box->y)
		box->y = y;
	box->width = x2 - box->x;
	box->height = y2 - box->y;
}

static void crop_saved_buffer(saved_surface_buffer_t *state, const struct wlr_box *box,
		struct wlr_box *visible) {
	const int sx = state->x, sy = state->y;
	const int bw = box->width, bh = box->height;
	const int vx = sx > box->x ? sx : box->x;
	const int vy = sy > box->y ? sy : box->y;
	int vx2 = sx + state->dst_width;
	int vy2 = sy + state->dst_height;
	if (vx2 > box->x + bw)
		vx2 = box->x + bw;
	if (vy2 > box->y + bh)
		vy2 = box->y + bh;

	if (vx2 <= vx || vy2 <= vy) {
		wlr_scene_node_set_enabled(&state->buffer->node, false);
		return;
	}

	wlr_scene_node_set_enabled(&state->buffer->node, true);

	const double kx = state->dst_width > 0 ? (double)state->src_box.width / state->dst_width : 1.0;
	const double ky = state->dst_height > 0 ? (double)state->src_box.height / state->dst_height : 1.0;

	const struct wlr_fbox src = {
		.x = state->src_box.x + (vx - sx) * kx,
		.y = state->src_box.y + (vy - sy) * ky,
		.width = (vx2 - vx) * kx,
		.height = (vy2 - vy) * ky,
	};

	wlr_scene_node_set_position(&state->buffer->node, vx, vy);
	wlr_scene_buffer_set_source_box(state->buffer, &src);
	wlr_scene_buffer_set_dest_size(state->buffer, vx2 - vx, vy2 - vy);

	saved_crop_union(visible, vx, vy, vx2 - vx, vy2 - vy);
}

static bool view_saved_buffer_bounds(const view_t *view, struct wlr_box *bounds) {
	struct wlr_box box = {0};

	if (view != NULL && view->saved_surface_tree != NULL) {
		for (size_t i = 0; i < view->saved_buffer_count; i++) {
			const saved_surface_buffer_t *state = &view->saved_buffers[i];
			saved_crop_union(&box, state->x, state->y, state->dst_width, state->dst_height);
		}
	}

	if (bounds != NULL)
		*bounds = box;
	return box.width > 0 && box.height > 0;
}

void view_crop_saved_buffer(view_t *view, struct wlr_box box, struct wlr_box *visible) {
	struct wlr_box union_box = {0};

	if (visible)
		*visible = (struct wlr_box){0};

	if (!view || !view->saved_surface_tree)
		return;

	// states keep starting snapshot, so cropping is repeatable
	for (size_t i = 0; i < view->saved_buffer_count; i++)
		crop_saved_buffer(&view->saved_buffers[i], &box, &union_box);

	if (visible)
		*visible = union_box;
}

void view_scale_saved_buffer_cover(view_t *view, int width, int height) {
	if (!view || !view->saved_surface_tree || width <= 0 || height <= 0)
		return;

	const struct wlr_box content = view->saved_content;
	if (content.width <= 0 || content.height <= 0)
		return;

	double scale = (double)width / (double)content.width;
	const double scale_y = (double)height / (double)content.height;
	if (scale_y > scale)
		scale = scale_y;
	const int scaled_w = MAX(1, (int)lround((double)content.width * scale));
	const int scaled_h = MAX(1, (int)lround((double)content.height * scale));
	const int off_x = (width - scaled_w) / 2;
	const int off_y = (height - scaled_h) / 2;
	for (size_t i = 0; i < view->saved_buffer_count; i++) {
		saved_surface_buffer_t *state = &view->saved_buffers[i];
		struct wlr_scene_buffer *buffer = state->buffer;
		if (!buffer)
			continue;
		const int sx = (int)lround((double)(state->x - content.x) * scale) + off_x;
		const int sy = (int)lround((double)(state->y - content.y) * scale) + off_y;
		const int sw = MAX(1, (int)lround((double)state->dst_width * scale));
		const int sh = MAX(1, (int)lround((double)state->dst_height * scale));
		const int vx = sx > 0 ? sx : 0;
		const int vy = sy > 0 ? sy : 0;
		int vx2 = sx + sw;
		int vy2 = sy + sh;
		if (vx2 > width)
			vx2 = width;
		if (vy2 > height)
			vy2 = height;
		if (vx2 <= vx || vy2 <= vy) {
			wlr_scene_node_set_enabled(&buffer->node, false);
			continue;
		}
		const double src_x1 = state->src_box.x + (double)(vx - sx) * state->src_box.width / sw;
		const double src_y1 = state->src_box.y + (double)(vy - sy) * state->src_box.height / sh;
		const double src_x2 = state->src_box.x + (double)(vx2 - sx) * state->src_box.width / sw;
		const double src_y2 = state->src_box.y + (double)(vy2 - sy) * state->src_box.height / sh;
		const struct wlr_fbox src = {
			.x = src_x1,
			.y = src_y1,
			.width = src_x2 - src_x1,
			.height = src_y2 - src_y1,
		};
		wlr_scene_node_set_enabled(&buffer->node, true);
		wlr_scene_node_set_position(&buffer->node, vx, vy);
		wlr_scene_buffer_set_source_box(buffer, &src);
		wlr_scene_buffer_set_dest_size(buffer, vx2 - vx, vy2 - vy);
	}
}

void view_set_resize_content(view_t *view, bool live) {
	if (!view || !view->saved_surface_tree || !view->content_tree)
		return;

	const bool live_now = view->content_tree->node.enabled;
	const bool saved_now = view->saved_surface_tree->node.enabled;
	if (live_now == live && saved_now == !live)
		return;

	wlr_scene_node_set_enabled(&view->content_tree->node, live);
	wlr_scene_node_set_enabled(&view->saved_surface_tree->node, !live);
	if (view->rounded) {
		view->rounded->round_dirty = true;
		surface_rounded_damage_output(view);
	}
}

void view_remove_saved_buffer(view_t *view) {
	if (!view)
		return;

	free(view->saved_buffers);
	view->saved_buffers = NULL;
	view->saved_buffer_count = 0;
	view->saved_content = (struct wlr_box){0};

	if (!view->saved_surface_tree)
		return;

	wlr_scene_node_destroy(&view->saved_surface_tree->node);
	view->saved_surface_tree = NULL;

	if (view->content_tree)
		wlr_scene_node_set_enabled(&view->content_tree->node, true);
	if (view->rounded) {
		view->rounded->round_dirty = true;
		surface_rounded_damage_output(view);
	}
}

void view_freeze_sibling_buffers(desktop_t *d, node_t *n) {
	if (!d || !d->root)
		return;
	if (!settings.enable_animations)
		return;
	if (n->client && n->client->flags.anim_disabled)
		return;

	node_t *root = d->root;
	node_t *leaf = first_extrema(root);
	while (leaf) {
		view_t *view = leaf->client ? leaf->client->view : NULL;
		if (leaf != n && leaf->client && leaf->client->flags.shown && view && !view->saved_surface_tree) {
			view_save_buffer(view);
			wlr_log(WLR_DEBUG, "Froze buffer for sibling node %u", leaf->id);
		}
		leaf = next_leaf(leaf, root);
	}
}

void view_send_frame_done_iterator(struct wlr_scene_buffer *scene_buffer, int x, int y,
		void *data) {
	(void)x;
	(void)y;
	const struct timespec *when = data;
	const struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
	if (scene_surface == NULL)
		return;

	wlr_surface_send_frame_done(scene_surface->surface, when);
}

void view_send_frame_done(view_t *view) {
	if (!view || !view->content_tree)
		return;

	struct timespec when;
	clock_gettime(CLOCK_MONOTONIC, &when);

	struct wlr_scene_node *node;
	wl_list_for_each(node, &view->content_tree->children, link)
		wlr_scene_node_for_each_buffer(node, view_send_frame_done_iterator, &when);
}

bool view_init(view_t *view, view_type_t type) {
	view->type = type;
	view->tearing_hint = WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC;
	wl_list_init(&view->link);

	// create parent scene tree container
	view->scene_tree = wlr_scene_tree_create(server.trees[STACK_TILED]);
	if (!view->scene_tree) {
		wlr_log(WLR_ERROR, "Failed to create scene tree for view %p", (void *)view);
		return false;
	}

	// keep scene invisible until arrange_node_geometry positions and enables it
	wlr_scene_node_set_enabled(&view->scene_tree->node, false);

	// create content tree as child
	view->content_tree = wlr_scene_tree_create(view->scene_tree);
	if (!view->content_tree) {
		wlr_log(WLR_ERROR, "Failed to create content tree for view %p", (void *)view);
		wlr_scene_node_destroy(&view->scene_tree->node);
		view->scene_tree = NULL;
		return false;
	}

	view->decoration = DECORATION_NONE_ID;
	view->decoration_tree = wlr_scene_tree_create(view->scene_tree);
	if (!view->decoration_tree)
		wlr_log(WLR_ERROR, "Failed to create decoration tree for view %p", (void *)view);

	for (int i = 0; i < 4; i++)
		view->border_rects[i] = NULL;

	// create image capture
	view->image_capture = wlr_scene_create();
	view->image_capture_tree = wlr_scene_tree_create(&view->image_capture->tree);

	view->output_handler = wlr_scene_buffer_create(view->scene_tree, NULL);
	if (!view->output_handler) {
		wlr_log(WLR_ERROR, "Failed to create output handler for view %p", (void *)view);
	} else {
		view->output_handler->point_accepts_input = scene_buffer_no_input;
		view->outputs_update.notify = view_handle_outputs_update;
		wl_signal_add(&view->output_handler->events.outputs_update, &view->outputs_update);
	}

	return true;
}

void view_destroy(view_t *view) {
	if (view == NULL)
		return;

	decoration_view_destroyed(view);

	cursor_view_unmapped(view);

	// stop any playing animation and detach the client
	animation_cancel_view(view);
	if (view->client) {
		if (view->node)
			animation_cancel_node(view->node);
		view->client->view = NULL;
	}
	view->node = NULL;
	view->client = NULL;

	view_destroy_foreign_toplevels(view);

	if (view->image_capture != NULL) {
		wlr_scene_node_destroy(&view->image_capture->tree.node);
		view->image_capture = NULL;
		view->image_capture_surface = NULL;
		view->image_capture_rect = NULL;
		view->image_capture_source = NULL;
	}

	view_remove_saved_buffer(view);
	view_free_effects(view);
	destroy_borders(&view->border_tree, view->border_rects);
	view_disconnect_outputs_update(view);

	if (view->output_handler) {
		wlr_scene_node_destroy(&view->output_handler->node);
		view->output_handler = NULL;
	}

	dim_destroy_view(view);

	if (view->scene_tree) {
		wlr_scene_node_destroy(&view->scene_tree->node);
		view->scene_tree = NULL;
		view->content_tree = NULL;
	}

	wl_list_remove(&view->link);
	wl_list_init(&view->link);
}

void view_free_effects(view_t *view) {
	if (view->blur) {
		region_blur_cache_fini(&view->blur->region_cache);
		blur_destroy_nodes(view->blur);

		if (view->blur->blur_buf)
			effects_destroy_buffer(&view->blur->blur_buf, view->blur->blur_native);
		view->blur->blur_buf_cap_w = 0;
		view->blur->blur_buf_cap_h = 0;

		if (view->blur->mica_node) {
			wlr_scene_node_destroy(&view->blur->mica_node->node);
			view->blur->mica_node = NULL;
		}

		if (view->blur->acrylic_node) {
			wlr_scene_node_destroy(&view->blur->acrylic_node->node);
			view->blur->acrylic_node = NULL;
		}

		if (view->blur->acrylic_buf)
			effects_destroy_buffer(&view->blur->acrylic_buf, view->blur->acrylic_native);

		if (view->blur->mica_win_buf)
			effects_destroy_buffer(&view->blur->mica_win_buf, view->blur->mica_win_native);
		view->blur->mica_win_cap_w = 0;
		view->blur->mica_win_cap_h = 0;

		pixman_region32_fini(&view->blur->blur_region);
		free(view->blur);
		view->blur = NULL;
	}

	if (view->rounded) {
		surface_rounded_fini(view->rounded);

		if (view->rounded->border_shader_buf) {
			effects_destroy_buffer(&view->rounded->border_shader_buf, view->rounded->border_shader_native);
			view->rounded->border_shader_buf_w = 0;
			view->rounded->border_shader_buf_h = 0;
		}

		if (view->rounded->border_shader_node) {
			wlr_scene_node_destroy(&view->rounded->border_shader_node->node);
			view->rounded->border_shader_node = NULL;
		}

		free(view->rounded);
		view->rounded = NULL;
	}

	if (view->shadow) {
		if (view->shadow->shadow_node) {
			wlr_scene_node_destroy(&view->shadow->shadow_node->node);
			view->shadow->shadow_node = NULL;
		}
		if (view->shadow->shadow_buf) {
			effects_destroy_buffer(&view->shadow->shadow_buf, view->shadow->shadow_native);
		}
		free(view->shadow);
		view->shadow = NULL;
	}

	if (view->glow) {
		if (view->glow->glow_node) {
			wlr_scene_node_destroy(&view->glow->glow_node->node);
			view->glow->glow_node = NULL;
		}
		if (view->glow->glow_buf) {
			effects_destroy_buffer(&view->glow->glow_buf, view->glow->glow_native);
		}
		free(view->glow);
		view->glow = NULL;
	}
}
