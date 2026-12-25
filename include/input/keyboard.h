#pragma once

#include "config.h"
#include "types.h"
#include <stdbool.h>
#include <stdint.h>
#include <wlr/types/wlr_input_device.h>
#include <xkbcommon/xkbcommon.h>

struct seat_t;

typedef struct keyboard_t {
	struct seat_t *seat;
	struct wl_list all_link;
	struct wl_list active_link;
	struct wlr_keyboard *wlr_keyboard;

	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;

	struct keyboard_group_t *group;
	bool is_representative;
} keyboard_t;

typedef struct keyboard_group_t {
	struct wlr_keyboard_group *wlr_group;
	keyboard_t *representative;
	struct wl_list link;
	struct wl_listener enter;
	struct wl_listener leave;
} keyboard_group_t;

// keyboard lifecycle
keyboard_t *keyboard_create(struct wlr_input_device *device);
void keyboard_modifiers(struct wl_listener *listener, void *data);
void keyboard_key(struct wl_listener *listener, void *data);
void keyboard_destroy(struct wl_listener *listener, void *data);
void keyboard_detach_seat(const struct seat_t *seat);

// keyboard grouping
void keyboard_reapply_grouping(void);
void keyboard_group_add(keyboard_t *keyboard);
void keyboard_group_remove(keyboard_t *keyboard);
void keyboard_group_remove_invalid(keyboard_t *keyboard);

// window navigation
void focus_dir(direction_t dir);

// window manipulation
void toggle_floating(void);
void tile_focused(void);
void toggle_fullscreen(void);
void toggle_maximize(void);
void toggle_minimize(void);
void restore_minimized(void);
void toggle_pseudo_tiled(void);
void toggle_block_out_from_screenshare(void);

// window swapping
void swap_dir(direction_t dir);

// desktop/monitor
void focus_next_desktop(void);
void focus_prev_desktop(void);
void focus_last_desktop(void);
void send_to_desktop(int desktop_index);
void send_to_desktop_by_name(const char *name);
void send_to_desktop_by_name_opts(const char *name, bool follow);
void send_to_next_desktop(void);
void send_to_next_desktop_opts(bool follow);
void send_to_prev_desktop(void);
void send_to_prev_desktop_opts(bool follow);
void send_column_to_desktop_by_name(const char *name, bool follow);
void send_column_to_next_desktop(bool follow);
void send_column_to_prev_desktop(bool follow);
void toggle_monocle(void);
void monocle_toggle(struct output_t *m, desktop_t *d);
void toggle_floating_layout(void);

// layout
void rotate_clockwise(void);
void rotate_counterclockwise(void);

// resizing
void resize_left(void);
void resize_right(void);
void resize_up(void);
void resize_down(void);

// presel
void cancel_presel(void);

// keybind processing
bind_event_result_t handle_keybind(uint32_t modifiers, xkb_keysym_t sym);
bind_event_result_t handle_keybind_raw(uint32_t modifiers, uint32_t keycode, bool pressed,
	xkb_keysym_t keysym_for_arming);

void bind_state_reset(void);
void cancel_bind_repeat(void);

// keys held right now, other than keycode, were used in a combination
void bind_press_interrupt(uint32_t keycode);
