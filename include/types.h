#pragma once

#include "decoration.h"
#include "desktop/scene.h"
#include "fwd.h"
#include "macros.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

// enums
typedef enum {
	TYPE_HORIZONTAL,
	TYPE_VERTICAL,
	TYPE_TABBED
} split_type_t;

typedef enum {
	STATE_TILED,
	STATE_PSEUDO_TILED,
	STATE_FLOATING,
	STATE_FULLSCREEN
} client_state_t;

typedef enum {
	LAYOUT_TILED,
	LAYOUT_MONOCLE,
	LAYOUT_SCROLLER,
	LAYOUT_MASTER_STACK,
	LAYOUT_FLOATING,
	LAYOUT_BUILTIN_COUNT
} layout_t;

// status char of `l`, '?' when it is not registered
char layout_to_char(layout_t l);

typedef enum {
	DIR_NORTH,
	DIR_WEST,
	DIR_SOUTH,
	DIR_EAST
} direction_t;

typedef enum {
	CLIENT_LAYER_NORMAL,
	CLIENT_LAYER_BELOW,
	CLIENT_LAYER_ABOVE,
} client_layer_t;

// structures
typedef struct {
	uint16_t min_width, min_height;
} constraints_t;

typedef struct {
	double split_ratio;
	direction_t split_dir;
	bool freed;
} presel_t;

typedef struct {
	uint32_t urgent : 1;
	uint32_t shown : 1;
	uint32_t suspended : 1;
	uint32_t freed : 1;
	uint32_t maximized : 1;
	uint32_t minimized : 1;
	uint32_t blur : 1;
	uint32_t blur_from_rule : 1;
	uint32_t mica : 1;
	uint32_t acrylic : 1;
	uint32_t shadow : 1;
	uint32_t glow : 1;
	uint32_t block_out_from_screenshare : 1;
	uint32_t allow_tearing : 1;
	uint32_t allow_tearing_from_rule : 1;
	uint32_t anim_disabled : 1;
	uint32_t no_dim : 1;
	uint32_t no_initial_focus : 1;
	uint32_t stay_focused : 1;
	uint32_t idle_inhibit : 1;
	uint32_t swallow : 1;
	uint32_t swallow_from_rule : 1;
	uint32_t border_radius_from_rule : 1;
	uint32_t deny_group : 1;
	uint32_t border_size_from_rule : 1;
	uint32_t center : 1;
	uint32_t keep_aspect_ratio : 1;
	uint32_t nearest_neighbor : 1;
	uint32_t decorate : 1;
	uint32_t decorate_from_rule : 1;
	uint32_t decorate_from_one_shot : 1;
	uint32_t modal : 1;
	uint32_t no_max_size : 1;
	uint32_t active_opacity_from_rule : 1;
	uint32_t inactive_opacity_from_rule : 1;
	uint32_t fullscreen_opacity_from_rule : 1;
	uint32_t border_color_from_rule : 1;
	uint32_t border_color_inactive_from_rule : 1;
	uint32_t move_from_rule : 1;
	uint32_t size_from_rule : 1;
} client_flags_t;

struct client_t {
	char app_id[MAXLEN];
	char title[MAXLEN];
	char tag[SMALEN];
	pid_t pid;
	client_state_t state, last_state;
	struct wlr_box floating_rectangle, tiled_rectangle, committed_tiled_rectangle, arranged_rectangle;
	struct wlr_box pre_maximize_rectangle;
	struct view_t *view;

	// per-layout client state
	struct wl_list layout_states;

	struct {
		struct wl_listener activate;
		struct wl_listener fullscreen;
		struct wl_listener close;
		struct wl_listener destroy;
	} foreign;

	// Visual effects
	float border_radius;
	float opacity;
	int render_unfocused_fps;
	float shadow_size, shadow_offset_x, shadow_offset_y;
	float shadow_color[4];

	client_flags_t flags;
	client_layer_t layer;

	int close_block_ms;
	uint64_t close_block_until_ms;

	// RULE_TYPE_MIN_SIZE / RULE_TYPE_MAX_SIZE
	uint16_t rule_min_width, rule_min_height;
	uint16_t rule_max_width, rule_max_height;

	// RULE_TYPE_BORDER_SIZE
	int border_size;

	// RULE_TYPE_MOVE / RULE_TYPE_SIZE
	int rule_move_x, rule_move_y;
	int rule_size_width, rule_size_height;

	// per-state opacity rules
	float rule_active_opacity, rule_inactive_opacity, rule_fullscreen_opacity;

	// RULE_TYPE_BORDER_COLOR / RULE_TYPE_BORDER_COLOR_INACTIVE
	float rule_border_color[4], rule_border_color_inactive[4];

	struct wlr_box content_rectangle;
};

struct node_t {
	uint32_t id;
	split_type_t split_type;
	double split_ratio;
	presel_t *presel;
	struct wlr_box rectangle;
	constraints_t constraints;
	bool vacant, hidden, sticky, scratchpad, private_node, locked, group_locked, marked;
	struct node_t *first_child, *second_child, *parent;
	client_t *client;
	struct output_t *output;
	struct desktop_t *desktop;

	struct wl_list minimize_link;

	// transaction support
	struct transaction_inst_t *instruction, *pending_inst;
	size_t ntxnrefs;
	bool dirty;
	bool destroying;
	bool freed;

	// current and pending state
	struct {
		struct wlr_box rectangle;
		double split_ratio;
		split_type_t split_type;
		bool hidden;
	} current, pending;

	struct tab_bar_t *tab_bar;
};

struct desktop_t {
	char name[SMALEN];
	uint32_t id;
	desktop_scene_t scene;
	layout_t layout, user_layout;
	node_t *root, *focus;
	struct wl_list layout_states;
	struct wl_list link;
	output_t *output;

	int window_gap;
	int border_size;
	bool border_size_from_rule;
	bool decorate_from_rule;
	bool decorate;
	bool decoration_from_rule;
	decoration_t decoration;
	bool special;
	uint32_t fullscreen_recreate_pending_window_id;
	pid_t fullscreen_recreate_pending_pid;

	// minimize history
	struct wl_list minimized;
};
