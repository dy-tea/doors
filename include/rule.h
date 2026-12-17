#pragma once

#include "types.h"

#include <stdbool.h>
#include <stddef.h>
#include <wayland-server-core.h>

// rule types
#define RULE_TYPE_DESKTOP (1ull << 0)
#define RULE_TYPE_MONITOR (1ull << 1)
#define RULE_TYPE_STATE (1ull << 2)
#define RULE_TYPE_FOLLOW (1ull << 3)
#define RULE_TYPE_FOCUS (1ull << 4)
#define RULE_TYPE_MANAGE (1ull << 5)
#define RULE_TYPE_LOCKED (1ull << 6)
#define RULE_TYPE_HIDDEN (1ull << 7)
#define RULE_TYPE_STICKY (1ull << 8)
#define RULE_TYPE_SCROLLER_PROPORTION (1ull << 9)
#define RULE_TYPE_SCROLLER_PROPORTION_SINGLE (1ull << 10)
#define RULE_TYPE_BLUR (1ull << 11)
#define RULE_TYPE_MICA (1ull << 12)
#define RULE_TYPE_ACRYLIC (1ull << 13)
#define RULE_TYPE_BORDER_RADIUS (1ull << 14)
#define RULE_TYPE_SHADOW (1ull << 15)
#define RULE_TYPE_BLOCK_OUT_FROM_SCREENSHARE (1ull << 16)
#define RULE_TYPE_ALLOW_TEARING (1ull << 17)
#define RULE_TYPE_SHORTCUTS_INHIBITOR (1ull << 18)
#define RULE_TYPE_RENDER_UNFOCUSED_FPS (1ull << 19)
#define RULE_TYPE_OPACITY (1ull << 20)
#define RULE_TYPE_ANIM_DISABLE (1ull << 21)
#define RULE_TYPE_MAXIMIZED (1ull << 22)
#define RULE_TYPE_MINIMIZED (1ull << 23)
#define RULE_TYPE_NO_DIM (1ull << 24)
#define RULE_TYPE_NO_INITIAL_FOCUS (1ull << 25)
#define RULE_TYPE_STAY_FOCUSED (1ull << 26)
#define RULE_TYPE_IDLE_INHIBIT (1ull << 27)
#define RULE_TYPE_NO_CLOSE_FOR (1ull << 28)
#define RULE_TYPE_MIN_SIZE (1ull << 29)
#define RULE_TYPE_MAX_SIZE (1ull << 30)
#define RULE_TYPE_SWALLOW (1ull << 31)
#define RULE_TYPE_GLOW (1ull << 32)
#define RULE_TYPE_GROUP (1ull << 33)
#define RULE_TYPE_CENTER (1ull << 34)
#define RULE_TYPE_BORDER_SIZE (1ull << 35)
#define RULE_TYPE_KEEP_ASPECT_RATIO (1ull << 36)
#define RULE_TYPE_NEAREST_NEIGHBOR (1ull << 37)
#define RULE_TYPE_DECORATE (1ull << 38)
#define RULE_TYPE_MOVE (1ull << 39)
#define RULE_TYPE_SIZE (1ull << 40)
#define RULE_TYPE_ACTIVE_OPACITY (1ull << 41)
#define RULE_TYPE_INACTIVE_OPACITY (1ull << 42)
#define RULE_TYPE_FULLSCREEN_OPACITY (1ull << 43)
#define RULE_TYPE_NO_MAX_SIZE (1ull << 44)
#define RULE_TYPE_BORDER_COLOR (1ull << 45)
#define RULE_TYPE_BORDER_COLOR_INACTIVE (1ull << 46)

// match kinds
#define RULE_MATCH_XWAYLAND (1ull << 0)
#define RULE_MATCH_FLOATING (1ull << 1)
#define RULE_MATCH_FULLSCREEN (1ull << 2)
#define RULE_MATCH_PINNED (1ull << 3)
#define RULE_MATCH_GROUPED (1ull << 4)
#define RULE_MATCH_MODAL (1ull << 5)

typedef enum {
	RULE_MATCH_EXACT,
	RULE_MATCH_GLOB,
	RULE_MATCH_REGEX,
} rule_match_mode_t;

#define RULE_RE_MAX 512 // PCRE2 pattern length limit

typedef struct rule_pattern {
	char pattern[RULE_RE_MAX]; // as written by the user
	uint8_t mode; // rule_match_mode_t
	bool caseless;
	void *code; // compiled pcre2_code, NULL unless mode is GLOB or REGEX
} rule_pattern_t;

typedef struct {
	rule_pattern_t app_id, title, tag;
	uint64_t has; // fields set of RULE_MATCH_*
	uint64_t flags; // boolean field values of RULE_MATCH_*
	bool one_shot;
} rule_match_t;

typedef struct {
	const char *app_id, *title, *tag;
	uint64_t known, flags;
} rule_query_t;

typedef struct {
	uint64_t has; // what fields are set in this rule
	uint64_t flags; // value of boolean fields

	// non-boolean fields
	char desktop[SMALEN];
	char monitor[SMALEN];
	client_state_t state;
	float scroller_proportion;
	float scroller_proportion_single;
	float border_radius;
	float opacity;
	int render_unfocused_fps;
	int close_block_ms; // RULE_TYPE_NO_CLOSE_FOR, 0 disables the block
	int min_width, min_height; // RULE_TYPE_MIN_SIZE
	int max_width, max_height; // RULE_TYPE_MAX_SIZE
	int border_size; // RULE_TYPE_BORDER_SIZE
	int move_x, move_y; // RULE_TYPE_MOVE
	int size_width, size_height; // RULE_TYPE_SIZE
	float active_opacity, inactive_opacity, fullscreen_opacity; // per-state opacity rules
	float border_color[4], border_color_inactive[4]; // RULE_TYPE_BORDER_COLOR*
	bool decorate_one_shot; // merged decorate came from a one-shot rule
} rule_consequence_t;

static inline bool rule_flag(const rule_consequence_t *rule, uint64_t flag) {
	return (rule->flags & flag) != 0;
}

bool rule_pattern_set(rule_pattern_t *p, const char *spec, char *errbuf, size_t errsz);
bool rule_pattern_match(const rule_pattern_t *p, const char *value);
void rule_pattern_clear(rule_pattern_t *p);
// format a stored pattern back as a spec that rule_pattern_set accepts
void rule_pattern_spec(const rule_pattern_t *p, char *out, size_t outsz);
size_t rule_count(void);

typedef struct rule_t {
	rule_match_t match;
	rule_consequence_t consequence;
	struct wl_list link;
} rule_t;

extern struct wl_list rule_list;

void rule_init(void);
void rule_fini(void);

rule_t *make_rule(void);
void add_rule(rule_t *r);
void remove_rule(rule_t *r);
void free_rule(rule_t *r);
bool remove_rule_by_index(int idx);
bool list_rules(char *buf, size_t buf_size);

void rule_query_init(rule_query_t *query, const char *app_id, const char *title, const char *tag);

rule_consequence_t *find_matching_rule(const rule_query_t *query);
void rule_apply_consequence(node_t *node, client_t *client, const rule_consequence_t *rule);
void rule_apply_view_consequence(view_t *view, const rule_consequence_t *rule);

bool rule_should_focus(const rule_consequence_t *rule);
void view_apply_rule(view_t *view, const rule_consequence_t *rule);

void rule_apply_center(node_t *node);
void rule_apply_geometry(node_t *node);
bool rule_reapply_client(node_t *node);
void rule_reapply_all(void);
