#pragma once

#include "fwd.h"
#include "settings/settings.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wlr/util/edges.h>

typedef uint32_t decoration_t;
#define DECORATION_INVALID ((decoration_t)-1)
#define DECORATION_NONE_ID ((decoration_t)0)
#define DECORATION_BUILTIN_COUNT 2

typedef struct {
	int top, right, bottom, left;
} decoration_insets_t;

typedef enum {
	DECORATION_REGION_NONE,
	DECORATION_REGION_CONTENT,
	DECORATION_REGION_TITLE,
	DECORATION_REGION_MINIMIZE,
	DECORATION_REGION_MAXIMIZE,
	DECORATION_REGION_CLOSE,
	DECORATION_REGION_BUTTON,
	DECORATION_REGION_RESIZE,
} decoration_region_t;

typedef struct decoration_impl_t {
	const char *name;

	// space frame needs inside tile
	decoration_insets_t (*insets)(const view_t *view);

	bool (*create)(view_t *view);
	void (*destroy)(view_t *view);

	// lay out frame in view-local coordinates
	void (*arrange)(view_t *view, struct wlr_box frame);

	// title, app_id, focus, state, maximize or tab membership changed
	void (*update)(view_t *view);

	// returns true if point his frame, in view-local coordinates
	// `region` specifies type of content under point
	// when `region` is DECORATION_REGION_RESIZE, `edges` is a bitmap of wlr_edges
	// returning false or setting CONTENT region passes to client surface
	bool (*hit_test)(const view_t *view, int lx, int ly, decoration_region_t *region, uint32_t *edges);

	// optional hook called before default action of `region`
	// if true, consumes event
	bool (*button)(view_t *view, int lx, int ly, decoration_region_t region, uint32_t button,
		bool pressed);

	// cursor name while over region, or NULL for defaults:
	// "pointer" for buttons, "move" for TITLE, resize cursors.
	const char *(*cursor)(const view_t *view, int lx, int ly, decoration_region_t region);

	// optional per-decoration settings and commands, exposed through `doorsctl decoration <name> ...`.
	const setting_t *settings;
	size_t settings_count;
	const command_t *commands;
	void (*reset)(void);
} decoration_impl_t;

extern const decoration_impl_t decoration_none_impl;
extern const decoration_impl_t decoration_titlebar_impl;

void decoration_init(void);

size_t decoration_count(void);
const char *decoration_name(decoration_t id);
const decoration_impl_t *decoration_get_impl(decoration_t id);
decoration_t decoration_register(const decoration_impl_t *impl);
bool decoration_find_by_name(const char *name, decoration_t *out);
const str_pair_t *decoration_ipc_values(void);

// decoration currently selected for new frames
decoration_t decoration_active_id(void);
void decoration_set_active_id(decoration_t id);
const char *decoration_active_name(void);
bool decoration_set_active_name(const char *name, char *err, size_t errsz);
const decoration_impl_t *decoration_active(void);

// per-view lifecycle
void decoration_view_sync(view_t *view);
void decoration_view_update(const view_t *view);
bool decoration_titlebar_appearance(const view_t *view, int *height, float color[4]);
void decoration_arrange(view_t *view, struct wlr_box frame);
void decoration_update_all(void);
void decoration_reflow_all(void);

// settings
const setting_t *decoration_setting_find(decoration_t id, const char *name);
const command_t *decoration_command_find(decoration_t id, const char *name);
bool decoration_setting_format(decoration_t id, const char *name, char *buf, size_t bufsz);
bool decoration_setting_set(decoration_t id, const char *name, const char *value, char *err,
	size_t errsz, bool dry_run);
bool decoration_setting_default(decoration_t id, const char *name, char *buf, size_t bufsz);
bool decoration_setting_reset(decoration_t id, const char *name, char *err, size_t errsz,
	bool dry_run);

// active decoration insets for view
decoration_insets_t decoration_insets_for(const view_t *view);

// pointer input for decorations
typedef struct {
	view_t *view;
	decoration_region_t region;
	uint32_t edges;
	int lx, ly;
} decoration_hit_t;

// hit-test view at view-local coordinates
bool decoration_hit_local(const view_t *view, int lx, int ly, decoration_hit_t *out);

// default hit test for shared parts of a frame, in view-local coordinates
bool decoration_hit_frame(struct wlr_box frame, decoration_insets_t insets, int border, int lx,
	int ly, decoration_region_t *region, uint32_t *edges);

// find decorated view under pointer at layout coordinates
bool decoration_hit_at(double lx, double ly, decoration_hit_t *out);

// cursor name for hit
const char *decoration_pointer_cursor(const decoration_hit_t *hit);

// run decoration's button callback, then default action for region
// (close, minimize, maximize, title drag, resize)
// true if event was consumed
bool decoration_pointer_button(view_t *view, const decoration_hit_t *hit, uint32_t button,
	bool pressed);

struct wlr_box view_frame_to_content(struct wlr_box frame, decoration_insets_t insets);
struct wlr_box view_content_rectangle(view_t *view, struct wlr_box frame);
void decoration_view_destroyed(view_t *view);
