#pragma once

#include "../rule.h"
#include "decoration.h"
#include "types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server-core.h>

typedef enum {
	DESKTOP_RULE_NONE = 0,
	DESKTOP_RULE_LAYOUT = 1 << 0,
	DESKTOP_RULE_WINDOW_GAP = 1 << 1,
	DESKTOP_RULE_MONITOR = 1 << 2,
	DESKTOP_RULE_BORDER_SIZE = 1 << 3,
	DESKTOP_RULE_DECORATION = 1 << 4,
	DESKTOP_RULE_DECORATE = 1 << 5,
} desktop_rule_type_t;

typedef struct {
	uint32_t has; // fields set in this rule
	uint32_t flags; // boolean fields
	layout_t layout;
	int window_gap;
	int border_size;
	char monitor[SMALEN];
	decoration_t decoration;
} desktop_rule_consequence_t;

typedef struct desktop_rule_t {
	rule_pattern_t match; // full desktop name, including the special: prefix
	desktop_rule_consequence_t consequence;
	struct wl_list link;
} desktop_rule_t;

extern struct wl_list desktop_rule_list;

void desktop_rule_init(void);
void desktop_rule_fini(void);
desktop_rule_t *make_desktop_rule(void);
void add_desktop_rule(desktop_rule_t *r);
void remove_desktop_rule(desktop_rule_t *r);
void free_desktop_rule(desktop_rule_t *r);
bool remove_desktop_rule_by_index(int idx);
size_t desktop_rule_count(void);
bool list_desktop_rules(char *buf, size_t buf_size);

desktop_rule_consequence_t *find_matching_desktop_rule(const char *name);

// true when a rule sets the window gap of `name`
bool desktop_rule_window_gap(const char *name, int *out);

// true when a rule sets the monitor of `name`
bool desktop_rule_monitor(const char *name, char *out, size_t outsz);

// applies matching rule to `d`
bool desktop_rule_apply(desktop_t *d, bool arrange_now);

// applies matching rules to every desktop of every output
void desktop_rule_apply_all(void);
