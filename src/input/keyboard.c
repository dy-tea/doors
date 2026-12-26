#include "client.h"
#include "config.h"
#include "input/input.h"
#include "input/input_method.h"
#include "input/keyboard.h"
#include "input/seat.h"
#include "ipc/ipc.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "layout/scroller.h"
#include "macros.h"
#include "output/output.h"
#include "protocol/global_shortcuts.h"
#include "protocol/idle_power.h"
#include "protocol/workspace.h"
#include "protocol/xdg_toplevel.h"
#include "protocol/xwayland.h"
#include "server.h"
#include "swallow.h"
#include "tabs.h"
#include "tree.h"
#include "types.h"
#include <stdlib.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

extern keybind_t keybinds[MAX_KEYBINDS];
extern size_t num_keybinds;
extern submap_t *active_submap;

static void destroy_empty_wlr_keyboard_group(void *data) {
	keyboard_group_t *group = data;
	struct wlr_keyboard_group *wlr_group = group->wlr_group;
	wlr_keyboard_group_destroy(wlr_group);
	free(group);
}

static output_t *find_monitor_for_desktop(desktop_t *d) {
	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		desktop_t *desk;
		wl_list_for_each(desk, &m->desk_list, link) {
			if (desk == d)
				return m;
		}
	}
	return NULL;
}

keyboard_t *keyboard_create(struct wlr_input_device *device) {
	struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);

	keyboard_t *keyboard = calloc(1, sizeof(*keyboard));
	if (!keyboard) {
		wlr_log(WLR_ERROR, "Allocation failed");
		return NULL;
	}
	keyboard->wlr_keyboard = wlr_keyboard;
	keyboard->seat = seat_default();

	input_config_t *config = input_config_get_for_device(device->name, INPUT_CONFIG_TYPE_KEYBOARD);
	if (config) {
		input_config_apply(config, device);
		input_config_destroy(config);
	} else {
		struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
		struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);

		wlr_keyboard_set_keymap(wlr_keyboard, keymap);
		xkb_keymap_unref(keymap);
		xkb_context_unref(context);

		wlr_keyboard_set_repeat_info(wlr_keyboard, 25, 600);
	}

	keyboard->destroy.notify = keyboard_destroy;
	wl_signal_add(&device->events.destroy, &keyboard->destroy);

	wl_list_insert(&server.physical_keyboards, &keyboard->all_link);
	keyboard_group_add(keyboard);

	if (!server.seat->keyboard_state.keyboard)
		wlr_seat_set_keyboard(server.seat, keyboard->wlr_keyboard);

	wlr_log(WLR_INFO, "New keyboard configured: %s", device->name);
	return keyboard;
}

static void schedule_bind_repeat(const keybind_t *kb, keyboard_t *keyboard);
static void arm_long_press(const keybind_t *kb, uint32_t keycode, xkb_keysym_t keysym);
static void cancel_long_press(void);
static bool bind_may_execute(const keybind_t *kb);
static keybind_t *find_catchall_bind(submap_t *sm);

typedef struct long_press_state {
	keybind_t kb; // copy
	uint32_t keycode;
	xkb_keysym_t keysym;
	struct wl_event_source *source;
	bool active;
} long_press_state_t;

static long_press_state_t long_press = {0};

void keyboard_modifiers(struct wl_listener *listener, void *data) {
	(void)data;
	keyboard_t *keyboard = wl_container_of(listener, keyboard, modifiers);
	seat_t *seat = keyboard->seat;
	if (!seat)
		return;
	struct wlr_seat *wlr_seat = seat->wlr_seat;

	wlr_seat_set_keyboard(wlr_seat, keyboard->wlr_keyboard);

	if (seat->input_method_relay &&
		!input_method_keyboard_grab_forward_modifiers(keyboard->wlr_keyboard, seat->input_method_relay))
		wlr_seat_keyboard_notify_modifiers(wlr_seat, &keyboard->wlr_keyboard->modifiers);
}

void keyboard_key(struct wl_listener *listener, void *data) {
	keyboard_t *keyboard = wl_container_of(listener, keyboard, key);
	struct wlr_keyboard_key_event *event = data;
	seat_t *seat = keyboard->seat;
	if (!seat)
		return;
	struct wlr_seat *wlr_seat = seat->wlr_seat;

	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, wlr_seat);
	idle_power_notify_activity();
	cancel_bind_repeat();

	// releasing the key before the timer ends skips a long press bind
	if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED && long_press.active &&
		long_press.keycode == event->keycode)
		cancel_long_press();

	// get keysym
	const uint32_t keycode = event->keycode + 8;
	const xkb_keysym_t *syms;
	int nsyms = xkb_state_key_get_syms(keyboard->wlr_keyboard->xkb_state, keycode, &syms);

	bool handled = false;
	bool forward = false;
	const uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard->wlr_keyboard);

	// check keyboard shortcuts inhibitor
	bool shortcuts_inhibited = false;
	if (server.keyboard_shortcuts_inhibit_manager) {
		const struct wlr_surface *focused = wlr_seat->keyboard_state.focused_surface;
		struct wlr_keyboard_shortcuts_inhibitor_v1 *inhib;
		wl_list_for_each(inhib, &server.keyboard_shortcuts_inhibit_manager->inhibitors, link) {
			if (inhib->active && inhib->surface == focused && inhib->seat == wlr_seat) {
				shortcuts_inhibited = true;
				break;
			}
		}
	}

	// dont_inhibit binds stay reachable while a client holds a shortcuts inhibitor
	if (shortcuts_inhibited && event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		keybind_t *kb = find_keybind(modifiers, XKB_KEY_NoSymbol, event->keycode, true, true);
		if ((!kb || !(kb->flags & BINDF_DONT_INHIBIT)) && nsyms > 0)
			kb = find_keybind(modifiers, syms[0], 0, false, true);

		if (kb && (kb->flags & BINDF_DONT_INHIBIT) && bind_may_execute(kb)) {
			if (kb->flags & BINDF_LONG_PRESS)
				arm_long_press(kb, event->keycode, nsyms > 0 ? syms[0] : XKB_KEY_NoSymbol);
			else
				execute_keybind(kb);
			handled = true;
		}
	}

	if (!shortcuts_inhibited && event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		// raw keycode for number keys
		const bind_event_result_t r = handle_keybind_raw(modifiers, event->keycode, true,
			nsyms > 0 ? syms[0] : XKB_KEY_NoSymbol);
		handled = r.consumed;
		forward = r.forward;
		if (r.bind && (r.bind->flags & BINDF_REPEAT))
			schedule_bind_repeat(r.bind, keyboard);

		if (!handled) {
			// fallback to keysym binds
			for (int i = 0; i < nsyms && !handled; i++) {
				bind_event_result_t sym_result = handle_keybind(modifiers, syms[i]);
				handled = sym_result.consumed;
				forward = sym_result.forward;
				if (sym_result.bind && (sym_result.bind->flags & BINDF_REPEAT))
					schedule_bind_repeat(sym_result.bind, keyboard);
			}
		}

		if (!handled && active_submap) {
			// catch-all bind owns key
			const keybind_t *catchall = find_catchall_bind(active_submap);
			if (catchall) {
				handled = true;
				forward = (catchall->flags & BINDF_NON_CONSUMING) != 0;
				if (bind_may_execute(catchall))
					execute_keybind(catchall);
			}
		}
	} else if (!shortcuts_inhibited) {
		// release events may trigger release-flagged binds
		bind_event_result_t r = handle_keybind_raw(modifiers, event->keycode, false, XKB_KEY_NoSymbol);
		handled = r.consumed;
		forward = r.forward;
	}

	// xx-hotkey-v1 global shortcuts
	if (!shortcuts_inhibited && global_shortcuts_handle_key(keyboard->wlr_keyboard, wlr_seat, keycode,
		event->state, event->time_msec))
		handled = true;

	if (!handled || forward) {
		// forward key to input method if grabbed
		if (!input_method_keyboard_grab_forward_key(keyboard->wlr_keyboard, event,
				seat->input_method_relay)) {
			// pass key to focused client
			wlr_seat_set_keyboard(wlr_seat, keyboard->wlr_keyboard);
			wlr_seat_keyboard_notify_key(wlr_seat, event->time_msec, event->keycode, event->state);
		}
	}

	if (server.focused_output)
		output_schedule_frame(server.focused_output);
}

void keyboard_destroy(struct wl_listener *listener, void *data) {
	keyboard_t *keyboard = wl_container_of(listener, keyboard, destroy);
	struct wlr_input_device *device = data;
	(void)device;

	const bool is_standalone = (keyboard->group == NULL);

	if (keyboard->group)
		keyboard_group_remove(keyboard);

	if (keyboard->all_link.next || keyboard->all_link.prev)
		wl_list_remove(&keyboard->all_link);

	if (is_standalone)
		if (keyboard->active_link.next || keyboard->active_link.prev)
			wl_list_remove(&keyboard->active_link);

	if (keyboard->modifiers.link.next)
		wl_list_remove(&keyboard->modifiers.link);
	if (keyboard->key.link.next)
		wl_list_remove(&keyboard->key.link);
	if (keyboard->destroy.link.next)
		wl_list_remove(&keyboard->destroy.link);

	free(keyboard);
	input_update_seat_caps();
}

void keyboard_detach_seat(const seat_t *seat) {
	keyboard_t *keyboard, *tmp;

	wl_list_for_each_safe(keyboard, tmp, &server.physical_keyboards, all_link)
		if (keyboard->seat == seat)
			keyboard->seat = NULL;

	wl_list_for_each_safe(keyboard, tmp, &server.keyboards, active_link)
		if (keyboard->seat == seat)
			keyboard->seat = NULL;
}

// keybind processing
#define MAX_BIND_PRESSES 32

typedef struct bind_press_record {
	bool used;
	uint32_t keycode;
	xkb_keysym_t keysym;
	uint32_t modifiers_at_press;
	char submap_at_press[MAXLEN];
	bool interrupted; // something else was pressed while this key was held
} bind_press_record_t;

static bind_press_record_t bind_press_records[MAX_BIND_PRESSES];

void bind_press_interrupt(const uint32_t keycode) {
	for (int i = 0; i < MAX_BIND_PRESSES; i++)
		if (bind_press_records[i].used && bind_press_records[i].keycode != keycode)
			bind_press_records[i].interrupted = true;
}

static bool is_modifier_sym(const xkb_keysym_t sym) {
	return sym >= XKB_KEY_Shift_L && sym <= XKB_KEY_Hyper_R;
}

typedef struct bind_repeat_state {
	keybind_t kb; // copy, the arrays may be reloaded while repeating
	int rate;
	bool active;
} bind_repeat_state_t;

static bind_repeat_state_t bind_repeat = {0};
static struct wl_event_source *bind_repeat_source = NULL;

static void cancel_long_press(void) {
	if (long_press.source) {
		wl_event_source_remove(long_press.source);
		long_press.source = NULL;
	}
	if (long_press.active)
		keybind_free(&long_press.kb);
	long_press.active = false;
	long_press.keycode = 0;
	long_press.keysym = XKB_KEY_NoSymbol;
}

static int long_press_timer(void *data) {
	(void)data;
	if (!long_press.active)
		return 0;

	execute_keybind(&long_press.kb);
	keybind_free(&long_press.kb);
	long_press.active = false;
	return 0;
}

static void arm_long_press(const keybind_t *kb, const uint32_t keycode, const xkb_keysym_t keysym) {
	cancel_long_press();
	cancel_bind_repeat();

	keybind_copy(&long_press.kb, kb);
	long_press.keycode = keycode;
	long_press.keysym = keysym;
	long_press.active = true;

	if (!long_press.source) {
		struct wl_event_loop *loop = wl_display_get_event_loop(server.wl_display);
		long_press.source = wl_event_loop_add_timer(loop, long_press_timer, NULL);
		if (!long_press.source) {
			wlr_log(WLR_ERROR, "Failed to create long press timer");
			keybind_free(&long_press.kb);
			long_press.active = false;
			return;
		}
	}

	wl_event_source_timer_update(long_press.source, settings.long_press_ms);
}

static bind_press_record_t *find_bind_press_record(const uint32_t keycode) {
	for (int i = 0; i < MAX_BIND_PRESSES; i++)
		if (bind_press_records[i].used && bind_press_records[i].keycode == keycode)
			return &bind_press_records[i];
	return NULL;
}

static void arm_bind_press(const uint32_t keycode, const xkb_keysym_t keysym,
		const uint32_t modifiers, const char *submap_at_press) {
	bind_press_record_t *slot = find_bind_press_record(keycode);
	if (!slot) {
		for (int i = 0; i < MAX_BIND_PRESSES; i++) {
			if (!bind_press_records[i].used) {
				slot = &bind_press_records[i];
				break;
			}
		}
		if (!slot)
			slot = &bind_press_records[0];
	}

	slot->used = true;
	slot->interrupted = false;
	slot->keycode = keycode;
	slot->keysym = keysym;
	slot->modifiers_at_press = modifiers;
	if (submap_at_press)
		snprintf(slot->submap_at_press, sizeof(slot->submap_at_press), "%s", submap_at_press);
	else
		slot->submap_at_press[0] = '\0';
}

static bool bind_may_execute(const keybind_t *kb) {
	return !server.locked || (kb->flags & BINDF_LOCKED);
}

static const char *current_submap_name(void) {
	return active_submap ? active_submap->name : NULL;
}

static keybind_t *find_catchall_bind(submap_t *sm) {
	for (size_t i = 0; i < sm->num_keybinds; i++)
		if (sm->keybinds[i].flags & BINDF_CATCH_ALL)
			return &sm->keybinds[i];

	return NULL;
}

static int bind_repeat_timer(void *data) {
	(void)data;
	if (!bind_repeat.active)
		return 0;

	if (bind_repeat.rate > 0) {
		execute_keybind(&bind_repeat.kb);
		if (bind_repeat_source && bind_repeat.active)
			wl_event_source_timer_update(bind_repeat_source, 1000 / bind_repeat.rate);
	}
	return 0;
}

void cancel_bind_repeat(void) {
	if (bind_repeat_source) {
		wl_event_source_remove(bind_repeat_source);
		bind_repeat_source = NULL;
	}
	bind_repeat.active = false;
	keybind_free(&bind_repeat.kb);
}

static void schedule_bind_repeat(const keybind_t *kb, keyboard_t *keyboard) {
	if (!(kb->flags & BINDF_REPEAT))
		return;

	const int rate = keyboard->wlr_keyboard->repeat_info.rate;
	const int delay = keyboard->wlr_keyboard->repeat_info.delay;
	if (rate <= 0)
		return;

	keybind_copy(&bind_repeat.kb, kb);
	bind_repeat.rate = rate;
	bind_repeat.active = true;

	if (!bind_repeat_source) {
		struct wl_event_loop *loop = wl_display_get_event_loop(server.wl_display);
		bind_repeat_source = wl_event_loop_add_timer(loop, bind_repeat_timer, NULL);
		if (!bind_repeat_source) {
			wlr_log(WLR_ERROR, "Failed to create bind repeat timer");
			bind_repeat.active = false;
			return;
		}
	}

	wl_event_source_timer_update(bind_repeat_source, delay);
}

void bind_state_reset(void) {
	cancel_bind_repeat();
	cancel_long_press();
	memset(bind_press_records, 0, sizeof(bind_press_records));
}

static bind_event_result_t dispatch_bind_press(const uint32_t modifiers, const xkb_keysym_t keysym,
		const uint32_t keycode, const bool prefer_keycode) {
	bind_event_result_t result = {0};

	keybind_t *kb = find_keybind(modifiers, keysym, keycode, prefer_keycode, true);
	if (!kb)
		return result;

	if (!bind_may_execute(kb)) {
		result.consumed = true;
		return result;
	}

	if (kb->flags & BINDF_LONG_PRESS) {
		arm_long_press(kb, keycode, keysym);
		result.consumed = true;
		result.forward = (kb->flags & BINDF_NON_CONSUMING) != 0;
		return result;
	}

	execute_keybind(kb);
	result.consumed = true;
	result.forward = (kb->flags & BINDF_NON_CONSUMING) != 0;
	result.bind = kb;
	return result;
}

bind_event_result_t handle_keybind_raw(const uint32_t modifiers, const uint32_t keycode,
		const bool pressed, const xkb_keysym_t keysym_for_arming) {
	bind_event_result_t result = {0};

	if (pressed) {
		const char *submap_at_press = current_submap_name();

		bind_press_interrupt(keycode);
		arm_bind_press(keycode, keysym_for_arming, modifiers, submap_at_press);

		result = dispatch_bind_press(modifiers, XKB_KEY_NoSymbol, keycode, true);
		if (result.consumed)
			return result;

		keybind_t *rb = find_release_bind(modifiers, keysym_for_arming, keycode, submap_at_press);
		if (!rb)
			return result;

		result.consumed = true;
		result.bind = rb;
		return result;
	}

	// release path
	uint32_t mods_at_press = 0;
	xkb_keysym_t keysym_at_press = XKB_KEY_NoSymbol;
	char submap_at_press[MAXLEN];
	submap_at_press[0] = '\0';

	bind_press_record_t *r = find_bind_press_record(keycode);
	if (!r)
		return result;

	mods_at_press = r->modifiers_at_press;
	keysym_at_press = r->keysym;
	snprintf(submap_at_press, sizeof(submap_at_press), "%s", r->submap_at_press);
	const bool interrupted = r->interrupted;
	r->used = false;

	// a long press bind that is released before its timer does not run
	if (long_press.active && (long_press.keycode == keycode || (long_press.keysym != XKB_KEY_NoSymbol &&
		long_press.keysym == keysym_at_press)))
		cancel_long_press();

	keybind_t *kb = find_release_bind(mods_at_press, keysym_at_press, keycode, submap_at_press);
	if (!kb)
		return result;

	if (!bind_may_execute(kb)) {
		result.consumed = true;
		return result;
	}

	// a modifier that was used for something else was not tapped
	if (!(interrupted && is_modifier_sym(keysym_at_press)))
		execute_keybind(kb);
	result.consumed = true;
	result.forward = (kb->flags & BINDF_NON_CONSUMING) != 0;
	result.bind = kb;
	return result;
}

bind_event_result_t handle_keybind(const uint32_t modifiers, const xkb_keysym_t sym) {
	bind_event_result_t result = {0};

	// handle vt switch
	if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
		if (server.session) {
			wlr_session_change_vt(server.session, (unsigned int)(sym + 1 - XKB_KEY_XF86Switch_VT_1));
			result.consumed = true;
		}
		return result;
	}

	if (active_submap && sym == XKB_KEY_Escape) {
		keybind_t *kb = find_keybind(modifiers, sym, 0, false, false);
		if (kb != NULL) {
			if (!bind_may_execute(kb)) {
				result.consumed = true;
				return result;
			}
			if (kb->flags & BINDF_LONG_PRESS) {
				arm_long_press(kb, 0, sym);
				result.consumed = true;
				return result;
			}
			execute_keybind(kb);
			result.consumed = true;
			result.forward = (kb->flags & BINDF_NON_CONSUMING) != 0;
			result.bind = kb;
			return result;
		}
		exit_submap();
		result.consumed = true;
		return result;
	}

	if (active_submap) {
		wlr_log(WLR_DEBUG, "In submap '%s' with %zu keybinds, looking for keysym=%u mod=%u",
			active_submap->name, active_submap->num_keybinds, sym, modifiers);
	}

	return dispatch_bind_press(modifiers, sym, 0, false);
}

void focus_dir(const direction_t dir) {
	if (output_focused() == NULL || output_focused()->desk == NULL)
		return;

	desktop_t *d = output_focused()->desk;

	if (node_is_invisible(d->focus)) {
		node_t *next = desktop_fallback_focus(d, NULL);
		if (next == NULL || !focus_node(output_focused(), d, next))
			return;
	}

	if (d->focus == NULL)
		return;

	node_t *tab_anc = tabbed_ancestor(d->focus);
	if (tab_anc != NULL) {
		node_t *prev = tab_prev_leaf(tab_anc, d->focus);
		if (prev != NULL && prev != d->focus) {
			focus_node(output_focused(), d, prev);
			arrange(output_focused(), d, true);
		}
		return;
	}

	const layout_impl_t *impl = layout_get_impl(d->layout);
	if (impl && impl->focus)
		impl->focus(d, dir);
}

void swap_dir(const direction_t dir) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;

	node_t *tab = tabbed_ancestor(focused->desk->focus);
	if (tab != NULL && tab->group_locked) {
		wlr_log(WLR_DEBUG, "Swap blocked, tab group is locked");
		return;
	}

	const layout_impl_t *impl = layout_get_impl(focused->desk->layout);
	if (impl && impl->swap)
		impl->swap(focused, focused->desk, dir);
}

void toggle_block_out_from_screenshare(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL) {
		wlr_log(WLR_DEBUG, "output=%p desk=%p focus=%p", (void *)focused,
			focused ? (void *)focused->desk : NULL,
			(focused && focused->desk) ? (void *)focused->desk->focus : NULL);
		return;
	}

	node_t *n = focused->desk->focus;
	if (n->client == NULL) {
		wlr_log(WLR_DEBUG, "No client on focus");
		return;
	}

	n->client->flags.block_out_from_screenshare = !n->client->flags.block_out_from_screenshare;
	wlr_log(WLR_DEBUG, "%s -> %d", n->client->app_id, n->client->flags.block_out_from_screenshare);

	// toggle the scene that screen recorders see
	view_update_image_capture(n->client->view);

	wlr_log(WLR_INFO, "Block out from screenshare: %s",
		n->client->flags.block_out_from_screenshare ? "on" : "off");
}

void toggle_floating(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;

	node_t *n = focused->desk->focus;
	if (n->client == NULL)
		return;

	wlr_log(WLR_INFO, "Node=%u state=%d hidden=%d parent=%u root=%u focus=%u", n->id, n->client->state,
		n->hidden, n->parent ? n->parent->id : 0, focused->desk->root ? focused->desk->root->id : 0,
		focused->desk->focus ? focused->desk->focus->id : 0);

	switch (n->client->state) {
	case STATE_FLOATING:
		if (n->parent != NULL)
			wlr_log(WLR_ERROR, "Floating node %u has non-NULL parent %u, unexpected state", n->id,
				n->parent->id);

		tile_node(focused, focused->desk, n);

		wlr_log(WLR_INFO, "Now tiled, node=%u parent=%u root=%u", n->id, n->parent ? n->parent->id : 0,
			focused->desk->root ? focused->desk->root->id : 0);
		break;
	case STATE_TILED:
		if (n->parent == NULL && focused->desk->root != n)
			wlr_log(WLR_ERROR, "Tiled node %u has no parent and is not root, "
				"already detached", n->id);

		float_node(focused, focused->desk, n, NULL);

		wlr_log(WLR_INFO, "Now floating, node=%u root=%u focus=%u", n->id,
			focused->desk->root ? focused->desk->root->id : 0,
			focused->desk->focus ? focused->desk->focus->id : 0);
		break;
	default:
		break;
	}
}

void tile_focused(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;
	node_t *n = focused->desk->focus;

	if (n->client == NULL)
		return;

	switch (n->client->state) {
	case STATE_FLOATING:
		toggle_floating();
		break;
	case STATE_PSEUDO_TILED:
		toggle_pseudo_tiled();
		break;
	case STATE_TILED:
		// xdd
		break;
	default:
		set_state(focused, focused->desk, n, STATE_TILED);
	}
}

void toggle_fullscreen(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;

	focused->desk->fullscreen_recreate_pending_window_id = 0;
	focused->desk->fullscreen_recreate_pending_pid = 0;
	node_t *n = focused->desk->focus;
	if (n->client == NULL)
		return;

	const bool entering = n->client->state != STATE_FULLSCREEN;
	client_set_fullscreen(focused, focused->desk, n, entering);
	wlr_log(WLR_INFO, "Fullscreen %s", entering ? "enabled" : "disabled");
}

void toggle_maximize(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;

	node_t *n = focused->desk->focus;
	if (n->client == NULL)
		return;

	if (n->client->state == STATE_FULLSCREEN)
		client_set_fullscreen(focused, focused->desk, n, false);

	client_set_maximized(focused, focused->desk, n, !n->client->flags.maximized);
}

void toggle_minimize(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;

	node_t *n = focused->desk->focus;
	if (n->client == NULL)
		return;

	client_set_minimized(focused, focused->desk, n, !n->client->flags.minimized);
}

void restore_minimized(void) {
	if (output_focused() == NULL || output_focused()->desk == NULL)
		return;

	client_restore_last_minimized(output_focused(), output_focused()->desk);
}

void toggle_pseudo_tiled(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;

	node_t *n = focused->desk->focus;
	if (n->client == NULL)
		return;

	if (n->client->state == STATE_PSEUDO_TILED) {
		set_state(focused, focused->desk, n, STATE_TILED);
		wlr_log(WLR_INFO, "Window tiled");
	} else {
		struct wlr_box base_rect = {0};

		const xdg_toplevel_t *xdg = view_to_xdg(n->client ? n->client->view : NULL);
		if (xdg && xdg->xdg_toplevel)
			base_rect = xdg->xdg_toplevel->base->geometry;
		else if (n->client->view)
			base_rect = n->client->view->geometry;
		else
			base_rect = n->rectangle;

		n->client->floating_rectangle = (struct wlr_box){
			.x = 0,
			.y = 0,
			.width = base_rect.width,
			.height = base_rect.height
		};
		set_state(focused, focused->desk, n, STATE_PSEUDO_TILED);
		wlr_log(WLR_INFO, "Window pseudo_tiled");
	}
}

void focus_next_desktop(void) {
	if (!server.focused_output || !server.focused_output->desk)
		return;

	desktop_t *next = desktop_next_normal(server.focused_output->desk, true);
	if (next != NULL)
		workspace_switch_to_desktop(next->name);
}

void focus_prev_desktop(void) {
	if (!server.focused_output || !server.focused_output->desk)
		return;

	desktop_t *prev = desktop_next_normal(server.focused_output->desk, false);
	if (prev != NULL) {
		wlr_log(WLR_DEBUG, "Focus prev desktop - %s", prev->name);
		workspace_switch_to_desktop(prev->name);
	}
}

void focus_last_desktop(void) {
	workspace_switch_to_last_desktop();
}

static void send_focused_node_to_desktop(desktop_t *target, const bool apply_initial_polarity,
		const bool clamp_float, const bool whole_column, const bool follow) {
	if (output_focused() == NULL || target == NULL)
		return;

	if (output_focused()->desk == target)
		return;
	if (output_focused()->desk == NULL || output_focused()->desk->focus == NULL)
		return;

	node_t *focused = output_focused()->desk->focus;
	if (focused == NULL || focused->client == NULL)
		return;

	desktop_t *src_desk = output_focused()->desk;

	output_t *target_mon = find_monitor_for_desktop(target);
	if (target_mon == NULL) {
		wlr_log(WLR_ERROR, "Could not find monitor for desktop: %s", target->name);
		return;
	}

	node_t **column_nodes = NULL;
	int column_count = 0;
	bool use_column = whole_column && src_desk->layout == LAYOUT_SCROLLER &&
		scroller_is_tiled(focused->client) && (column_count = scroller_active_column_nodes(src_desk,
		&column_nodes)) > 0;
	if (use_column) {
		bool has_focused = false;
		for (int i = 0; i < column_count; i++)
			if (column_nodes[i] == focused)
				has_focused = true;
		if (!has_focused) {
			free(column_nodes);
			column_nodes = NULL;
			column_count = 0;
			use_column = false;
		}
	}

	if (use_column)
		src_desk->focus = NULL;

	node_t *single = focused;
	node_t **nodes = use_column ? column_nodes : &single;
	const int count = use_column ? column_count : 1;

	for (int i = 0; i < count; i++) {
		node_t *n = nodes[i];
		if (n == NULL || n->client == NULL)
			continue;

		n->destroying = false;
		n->ntxnrefs = 0;

		client_set_visible(n->client, false);

		// remove from source desktop
		remove_node(src_desk, n);

		// floating toplevels live outside tree
		if (IS_FLOATING(n->client))
			n->desktop = target;
		else
			insert_node(target, n, find_public(target));
		n->output = target_mon;
		client_apply_layer(n->client);
		target->focus = n;

		if (clamp_float)
			float_node_clamp(target_mon, target, n);

		// ensure the moved node respects initial_polarity (only where requested)
		if (apply_initial_polarity && n->parent != NULL) {
			if (settings.initial_polarity == FIRST_CHILD && n->parent->second_child == n) {
				// node is second child but should be first, swap them
				node_t *p = n->parent;
				node_t *sibling = p->first_child;
				p->first_child = n;
				p->second_child = sibling;
				n->parent = p;

				if (sibling != NULL)
					sibling->parent = p;
			} else if (settings.initial_polarity == SECOND_CHILD && n->parent->first_child == n) {
				// node is first child but should be second, swap them
				node_t *p = n->parent;
				node_t *sibling = p->second_child;
				p->second_child = n;
				p->first_child = sibling;
				n->parent = p;

				if (sibling != NULL)
					sibling->parent = p;
			}
		}
	}

	free(column_nodes);
	if (use_column && target->layout == LAYOUT_SCROLLER)
		scroller_transfer_active_column(src_desk, target);
	target->focus = focused;

	// update focus on source desktop
	if (src_desk->root != NULL) {
		node_t *new_focus = first_extrema(src_desk->root);
		if (new_focus != NULL) {
			src_desk->focus = new_focus;
			focus_node(output_focused(), src_desk, new_focus);
		} else {
			src_desk->focus = NULL;
		}
	} else {
		src_desk->focus = NULL;
	}

	output_t *src_mon = output_focused();
	arrange(src_mon, src_desk, true);
	swallow_release(src_desk, focused);
	arrange(target_mon, target, false);
	if (src_mon != NULL && src_mon != target_mon && src_mon->desk != NULL)
		workspace_update_visibility(src_mon, src_mon->desk);
	if (target_mon->desk != NULL)
		workspace_update_visibility(target_mon, target_mon->desk);

	if (follow && target->focus != NULL) {
		workspace_switch_to_desktop(target->name);
		focus_node(target_mon, target, target->focus);
	}

	wlr_log(WLR_INFO, "Sent window to desktop: %s (n->output=%p target_mon=%p)", target->name,
		(void *)target->focus, (void *)target_mon);

	// a special desktop with no windows left goes away
	desktop_special_close_if_empty(src_desk);
}

static bool send_desktop_by_index(const int desktop_index, desktop_t **out) {
	if (output_focused() == NULL)
		return false;

	int idx = 0;
	desktop_t *d;
	wl_list_for_each(d, &output_focused()->desk_list, link) {
		if (d->special)
			continue;
		if (idx == desktop_index) {
			*out = d;
			return true;
		}
		++idx;
	}

	wlr_log(WLR_ERROR, "Desktop not found at index: %d", desktop_index);
	return false;
}

void send_to_desktop(const int desktop_index) {
	desktop_t *target = NULL;
	if (!send_desktop_by_index(desktop_index, &target))
		return;

	send_focused_node_to_desktop(target, false, true, false, false);
}

static void send_to_desktop_by_name_opts_impl(const char *name, const bool whole_column,
		const bool follow) {
	if (output_focused() == NULL)
		return;

	desktop_t *target = find_desktop_by_name(name);
	if (!target) {
		wlr_log(WLR_ERROR, "Desktop not found: %s", name);
		return;
	}

	send_focused_node_to_desktop(target, true, false, whole_column, follow);
}

void send_to_desktop_by_name_opts(const char *name, const bool follow) {
	send_to_desktop_by_name_opts_impl(name, false, follow);
}

void send_to_desktop_by_name(const char *name) {
	send_to_desktop_by_name_opts(name, false);
}

void send_column_to_desktop_by_name(const char *name, const bool follow) {
	send_to_desktop_by_name_opts_impl(name, true, follow);
}

static void send_to_relative_desktop(const bool next, const bool whole_column, const bool follow) {
	const output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL)
		return;

	desktop_t *target = desktop_next_normal(focused->desk, next);
	if (target != NULL) {
		send_to_desktop_by_name_opts_impl(target->name, whole_column, follow);
		wlr_log(WLR_INFO, "Sent window to %s desktop", next ? "next" : "previous");
	}
}

void send_to_next_desktop_opts(const bool follow) {
	send_to_relative_desktop(true, false, follow);
}

void send_to_next_desktop(void) {
	send_to_next_desktop_opts(false);
}

void send_column_to_next_desktop(const bool follow) {
	send_to_relative_desktop(true, true, follow);
}

void send_to_prev_desktop_opts(const bool follow) {
	send_to_relative_desktop(false, false, follow);
}

void send_to_prev_desktop(void) {
	send_to_prev_desktop_opts(false);
}

void send_column_to_prev_desktop(const bool follow) {
	send_to_relative_desktop(false, true, follow);
}

void monocle_toggle(output_t *m, desktop_t *d) {
	if (m == NULL || d == NULL)
		return;

	layout_t target;
	if (!layout_find_by_name("monocle", &target))
		return;

	layout_toggle(d, target);

	arrange(m, d, true);
	ipc_put_status(SUB_MASK_DESKTOP_LAYOUT, "desktop_layout[%s,%c]\n", d->name,
		layout_to_char(d->layout));

	if (d->focus != NULL)
		focus_node(m, d, d->focus);

	// tell clients which window now counts as maximized
	if (d->root != NULL) {
		FOR_EACH_LEAF(n, d->root) {
			client_update_foreign_toplevel_state(n->client);
		}
	}
}

void toggle_monocle(void) {
	if (output_focused() == NULL || output_focused()->desk == NULL)
		return;

	monocle_toggle(output_focused(), output_focused()->desk);
}

void toggle_floating_layout(void) {
	if (output_focused() == NULL || output_focused()->desk == NULL)
		return;

	desktop_t *d = output_focused()->desk;
	const layout_t current = d->layout;

	// the layout places floating toplevels itself, bring them back into the tree
	if (layout_has_floating_placement(current)) {
		layout_set(d, d->user_layout);

		node_t **toplevels = NULL;
		const int count = desktop_toplevels(d, &toplevels);
		for (int i = 0; i < count; i++) {
			if (toplevels[i]->client != NULL && layout_places_floating(current, d, toplevels[i]->client))
				tile_node(output_focused(), d, toplevels[i]);
		}
		free(toplevels);
	} else {
		layout_t target;
		if (!layout_find_by_name("floating", &target))
			return;

		layout_toggle(d, target);
	}

	arrange(output_focused(), d, true);
	ipc_put_status(SUB_MASK_DESKTOP_LAYOUT, "desktop_layout[%s,%c]\n", d->name,
		layout_to_char(d->layout));

	if (d->focus != NULL)
		focus_node(output_focused(), d, d->focus);
}

void rotate_clockwise(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->root == NULL)
		return;

	rotate_tree(focused->desk->root, 90);
	arrange(focused, focused->desk, true);
	wlr_log(WLR_INFO, "Rotated tree clockwise");
}

void rotate_counterclockwise(void) {
	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->root == NULL)
		return;

	rotate_tree(focused->desk->root, 270);
	arrange(focused, focused->desk, true);
	wlr_log(WLR_INFO, "Rotated tree counterclockwise");
}

static direction_t wlr_to_direction(const enum wlr_direction dir) {
	switch (dir) {
	case WLR_DIRECTION_LEFT:
		return DIR_WEST;
	case WLR_DIRECTION_RIGHT:
		return DIR_EAST;
	case WLR_DIRECTION_UP:
		return DIR_NORTH;
	case WLR_DIRECTION_DOWN:
		return DIR_SOUTH;
	}

	return DIR_EAST;
}

static const char *direction_name(const enum wlr_direction dir) {
	switch (dir) {
	case WLR_DIRECTION_LEFT:
		return "left";
	case WLR_DIRECTION_RIGHT:
		return "right";
	case WLR_DIRECTION_UP:
		return "up";
	case WLR_DIRECTION_DOWN:
		return "down";
	}

	return "unknown";
}

static void resize_along_split(const enum wlr_direction dir) {
	const bool horizontal = (dir == WLR_DIRECTION_LEFT || dir == WLR_DIRECTION_RIGHT);
	const double delta = (dir == WLR_DIRECTION_LEFT ||
		dir == WLR_DIRECTION_UP) ? -settings.resize_amount : settings.resize_amount;
	const split_type_t axis = horizontal ? TYPE_VERTICAL : TYPE_HORIZONTAL;
	const char *name = direction_name(dir);

	output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL) {
		wlr_log(WLR_ERROR, "Invalid state output=%p desk=%p focus=%p", (void *)focused,
			focused ? (void *)focused->desk : NULL,
			focused && focused->desk ? (void *)focused->desk->focus : NULL);
		return;
	}
	if (layout_resize(focused, focused->desk, wlr_to_direction(dir), delta))
		return;

	node_t *n = focused->desk->focus;
	if (n->parent == NULL) {
		wlr_log(WLR_ERROR, "No parent for %s resize of node %u", name, n->id);
		return;
	}

	// walk up to the nearest ancestor with a split along the resized axis
	node_t *child = n->parent;
	node_t *p = n->parent;
	for (; p != NULL && p->split_type != axis; p = p->parent)
		child = p;

	wlr_log(WLR_INFO, "Node=%u ancestor=%u split_type=%d is_first=%d ratio_before=%f", n->id,
		p ? p->id : 0, p ? (int)p->split_type : -1, p ? is_first_child(child) : -1,
		p ? p->split_ratio : 0.0f);

	if (p == NULL) {
		wlr_log(WLR_ERROR, "No %s ancestor for %s resize of node %u",
			horizontal ? "vertical" : "horizontal", name, n->id);
		return;
	}

	double ratio = p->split_ratio + delta;
	if (delta < 0 && ratio < 0.1)
		ratio = 0.1;
	if (delta > 0 && ratio > 0.9)
		ratio = 0.9;
	node_set_split_ratio(p, ratio);
	wlr_log(WLR_INFO, "Ratio after=%f for %s resize of node %u", p->split_ratio, name, p->id);
	arrange(focused, focused->desk, true);
	wlr_log(WLR_INFO, "Resized %s", name);
}

void resize_left(void) {
	resize_along_split(WLR_DIRECTION_LEFT);
}

void resize_right(void) {
	resize_along_split(WLR_DIRECTION_RIGHT);
}

void resize_up(void) {
	resize_along_split(WLR_DIRECTION_UP);
}

void resize_down(void) {
	resize_along_split(WLR_DIRECTION_DOWN);
}

void cancel_presel(void) {
	const output_t *focused = output_focused();

	if (focused == NULL || focused->desk == NULL || focused->desk->focus == NULL)
		return;

	presel_cancel(focused->desk->focus);
	wlr_log(WLR_INFO, "Cancelled preselection");
}

static bool repeat_info_match(struct wlr_keyboard *a, struct wlr_keyboard *b) {
	return a->repeat_info.rate == b->repeat_info.rate && a->repeat_info.delay == b->repeat_info.delay;
}

// remove a keyboard from its group (if any)
void keyboard_group_remove(keyboard_t *keyboard) {
	if (!keyboard->group)
		return;

	keyboard_group_t *group = keyboard->group;
	struct wlr_keyboard_group *wlr_group = group->wlr_group;

	wlr_log(WLR_DEBUG, "Removing keyboard %p from group %p", (void *)keyboard, (void *)wlr_group);

	wlr_keyboard_group_remove_keyboard(wlr_group, keyboard->wlr_keyboard);
	keyboard->group = NULL;

	if (wl_list_empty(&wlr_group->devices)) {
		wlr_log(WLR_DEBUG, "Destroying empty keyboard group %p", (void *)wlr_group);

		// the seat may already be gone, devices can outlive it during shutdown
		if (!wl_list_empty(&server.seats) && group->representative &&
			server.seat->keyboard_state.keyboard == group->representative->wlr_keyboard)
			wlr_seat_set_keyboard(server.seat, NULL);

		if (group->representative) {
			wl_list_remove(&group->representative->active_link);
			wl_list_remove(&group->representative->modifiers.link);
			wl_list_remove(&group->representative->key.link);
			free(group->representative);
			group->representative = NULL;
		}

		wl_list_remove(&group->link);

		struct wl_event_loop *event_loop = wl_display_get_event_loop(server.wl_display);
		wl_event_loop_add_idle(event_loop, destroy_empty_wlr_keyboard_group, group);
	}
}

void keyboard_group_remove_invalid(keyboard_t *keyboard) {
	if (!keyboard->group)
		return;

	const keyboard_group_t *group = keyboard->group;
	const keyboard_grouping_t grouping = get_keyboard_grouping();

	bool should_remove = false;
	switch (grouping) {
	case KEYBOARD_GROUP_NONE:
		should_remove = true;
		break;
	case KEYBOARD_GROUP_DEFAULT:
		fallthrough;
	case KEYBOARD_GROUP_SMART: {
		if (!wlr_keyboard_keymaps_match(keyboard->wlr_keyboard->keymap,
				group->wlr_group->keyboard.keymap) || !repeat_info_match(keyboard->wlr_keyboard,
				&group->wlr_group->keyboard)) {
			should_remove = true;
		}
		break;
	}
	}

	if (should_remove)
		keyboard_group_remove(keyboard);
}

void keyboard_group_add(keyboard_t *keyboard) {
	const keyboard_grouping_t grouping = get_keyboard_grouping();

	if (grouping == KEYBOARD_GROUP_NONE) {
		keyboard->modifiers.notify = keyboard_modifiers;
		wl_signal_add(&keyboard->wlr_keyboard->events.modifiers, &keyboard->modifiers);
		keyboard->key.notify = keyboard_key;
		wl_signal_add(&keyboard->wlr_keyboard->events.key, &keyboard->key);
		wl_list_insert(&server.keyboards, &keyboard->active_link);
		return;
	}

	keyboard_group_t *group;
	wl_list_for_each(group, &server.keyboard_groups, link) {
		if (wlr_keyboard_keymaps_match(keyboard->wlr_keyboard->keymap,
				group->wlr_group->keyboard.keymap) && repeat_info_match(keyboard->wlr_keyboard,
				&group->wlr_group->keyboard)) {
			wlr_log(WLR_DEBUG, "Adding keyboard %p to existing group %p", (void *)keyboard,
				(void *)group->wlr_group);
			wlr_keyboard_group_add_keyboard(group->wlr_group, keyboard->wlr_keyboard);
			keyboard->group = group;
			if (server.seat->keyboard_state.keyboard == keyboard->wlr_keyboard)
				wlr_seat_set_keyboard(server.seat, group->representative->wlr_keyboard);
			return;
		}
	}

	keyboard_group_t *new_group = calloc(1, sizeof(*new_group));
	if (!new_group) {
		wlr_log(WLR_ERROR, "Failed to allocate keyboard group");
		return;
	}

	new_group->wlr_group = wlr_keyboard_group_create();
	if (!new_group->wlr_group) {
		wlr_log(WLR_ERROR, "Failed to create wlr_keyboard_group");
		free(new_group);
		return;
	}
	new_group->wlr_group->data = new_group;

	wlr_keyboard_set_keymap(&new_group->wlr_group->keyboard, keyboard->wlr_keyboard->keymap);
	wlr_keyboard_set_repeat_info(&new_group->wlr_group->keyboard,
		keyboard->wlr_keyboard->repeat_info.rate, keyboard->wlr_keyboard->repeat_info.delay);

	keyboard_t *rep = calloc(1, sizeof(*rep));
	if (!rep) {
		wlr_log(WLR_ERROR, "Failed to allocate group representative keyboard");
		wlr_keyboard_group_destroy(new_group->wlr_group);
		free(new_group);
		return;
	}
	rep->wlr_keyboard = &new_group->wlr_group->keyboard;
	rep->group = NULL;
	rep->is_representative = true;
	rep->seat = seat_default();

	// listeners
	rep->modifiers.notify = keyboard_modifiers;
	wl_signal_add(&rep->wlr_keyboard->events.modifiers, &rep->modifiers);
	rep->key.notify = keyboard_key;
	wl_signal_add(&rep->wlr_keyboard->events.key, &rep->key);

	// add to list
	wl_list_insert(&server.keyboards, &rep->active_link);

	new_group->representative = rep;

	wl_list_insert(&server.keyboard_groups, &new_group->link);

	wlr_keyboard_group_add_keyboard(new_group->wlr_group, keyboard->wlr_keyboard);
	keyboard->group = new_group;

	if (server.seat->keyboard_state.keyboard == keyboard->wlr_keyboard)
		wlr_seat_set_keyboard(server.seat, new_group->representative->wlr_keyboard);

	wlr_log(WLR_DEBUG, "Created new keyboard group %p for keyboard %p", (void *)new_group,
		(void *)keyboard);
}

void keyboard_reapply_grouping(void) {
	keyboard_t *keyboard, *tmp;
	wl_list_for_each_safe(keyboard, tmp, &server.physical_keyboards, all_link) {
		if (keyboard->group) {
			keyboard_group_remove(keyboard);
		} else if (!keyboard->is_representative) {
			if (keyboard->active_link.next || keyboard->active_link.prev)
				wl_list_remove(&keyboard->active_link);
			if (keyboard->modifiers.link.next)
				wl_list_remove(&keyboard->modifiers.link);
			if (keyboard->key.link.next)
				wl_list_remove(&keyboard->key.link);
		}
		keyboard_group_add(keyboard);
	}

	if (!server.seat->keyboard_state.keyboard && !wl_list_empty(&server.keyboards)) {
		keyboard_t *first = wl_container_of(server.keyboards.next, first, active_link);
		if (first)
			wlr_seat_set_keyboard(server.seat, first->wlr_keyboard);
	}
}
