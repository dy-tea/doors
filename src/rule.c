#include "borders.h"
#include "client.h"
#include "dim.h"
#include "ipc/args.h"
#include "layout/floating.h"
#include "layout/layout.h"
#include "layout/tree.h"
#include "macros.h"
#include "output/output.h"
#include "rule.h"
#include "server.h"
#include "str.h"
#include "settings/settings.h"
#include "surface.h"
#include "tabs.h"
#include "transaction.h"
#include "tree.h"
#include "types.h"
#include "view.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#define RULE_MATCH_LIMIT 100000
#define RULE_MATCH_DEPTH_LIMIT 10000

struct wl_list rule_list;

static const struct {
	const char *name;
	rule_match_mode_t mode;
} rule_mode_names[] = {
	{"exact", RULE_MATCH_EXACT},
	{"glob", RULE_MATCH_GLOB},
	{"regex", RULE_MATCH_REGEX},
};

static void format_color_hex(const float rgba[4], char *out, size_t outsz) {
	int c[4];
	for (int i = 0; i < 4; i++) {
		float v = CLAMP(rgba[i], 0.0, 1.0);
		c[i] = (int)(v * 255.0f + 0.5f);
	}
	snprintf(out, outsz, "%02x%02x%02x%02x", c[0], c[1], c[2], c[3]);
}

static const struct {
	uint64_t bit;
	const char *name;
} rule_bool_names[] = {
	{RULE_MATCH_XWAYLAND, "xwayland"},
	{RULE_MATCH_FLOATING, "floating"},
	{RULE_MATCH_FULLSCREEN, "fullscreen"},
	{RULE_MATCH_PINNED, "pinned"},
	{RULE_MATCH_GROUPED, "grouped"},
	{RULE_MATCH_MODAL, "modal"},
};

rule_t *make_rule(void) {
	rule_t *r = calloc(1, sizeof(rule_t));
	if (r) {
		r->match.app_id.mode = RULE_MATCH_EXACT;
		r->match.title.mode = RULE_MATCH_EXACT;
		r->match.tag.mode = RULE_MATCH_EXACT;
		r->match.one_shot = false;
		wl_list_init(&r->link);
	}
	return r;
}

void add_rule(rule_t *r) {
	wl_list_insert(rule_list.prev, &r->link);
}

size_t rule_count(void) {
	size_t n = 0;
	rule_t *r;
	wl_list_for_each(r, &rule_list, link)
		n++;
	return n;
}

void free_rule(rule_t *r) {
	if (r == NULL)
		return;

	rule_pattern_clear(&r->match.app_id);
	rule_pattern_clear(&r->match.title);
	rule_pattern_clear(&r->match.tag);
	free(r);
}

void remove_rule(rule_t *r) {
	if (r == NULL)
		return;

	wl_list_remove(&r->link);
	free_rule(r);
}

bool remove_rule_by_index(const int idx) {
	int i = 0;
	rule_t *r, *tmp;
	wl_list_for_each_safe(r, tmp, &rule_list, link) {
		if (i == idx) {
			remove_rule(r);
			rule_reapply_all();
			return true;
		}
		i++;
	}
	return false;
}

// format the pattern back as a spec that rule -a accepts, so -l round-trips
void rule_pattern_spec(const rule_pattern_t *p, char *out, size_t outsz) {
	const char *mode = "";
	if (p->mode == RULE_MATCH_GLOB)
		mode = "glob:";
	else if (p->mode == RULE_MATCH_REGEX)
		mode = "regex:";

	snprintf(out, outsz, "%s%s%s", mode, p->caseless ? "i:" : "", p->pattern);
}

bool list_rules(char *buf, size_t buf_size) {
	ipc_buf_t b;
	ipc_buf_init(&b, buf, buf_size);
	int idx = 0;

	rule_t *r;
	wl_list_for_each(r, &rule_list, link) {
		ipc_buff(&b, "%d: ", idx);

		char spec[RULE_RE_MAX + 16];
		if (r->match.app_id.pattern[0] != '\0') {
			rule_pattern_spec(&r->match.app_id, spec, sizeof(spec));
			ipc_buff(&b, "app_id=%s ", spec);
		}
		if (r->match.title.pattern[0] != '\0') {
			rule_pattern_spec(&r->match.title, spec, sizeof(spec));
			ipc_buff(&b, "title=%s ", spec);
		}
		if (r->match.tag.pattern[0] != '\0') {
			rule_pattern_spec(&r->match.tag, spec, sizeof(spec));
			ipc_buff(&b, "tag=%s ", spec);
		}

		for (size_t i = 0; i < sizeof(rule_bool_names) / sizeof(rule_bool_names[0]); i++) {
			if (!(r->match.has & rule_bool_names[i].bit))
				continue;
			ipc_buff(&b, "%s=%s ", rule_bool_names[i].name,
				r->match.flags & rule_bool_names[i].bit ? "on" : "off");
		}

		if (r->match.one_shot)
			ipc_buff(&b, "one_shot ");

		ipc_buff(&b, "-> ");

		if (r->consequence.has & RULE_TYPE_DESKTOP)
			ipc_buff(&b, "desktop=%s ", r->consequence.desktop);
		if (r->consequence.has & RULE_TYPE_MONITOR)
			ipc_buff(&b, "monitor=%s ", r->consequence.monitor);
		if (r->consequence.has & RULE_TYPE_STATE) {
			const char *state_str;
			switch (r->consequence.state) {
			case STATE_TILED:
				state_str = "tiled";
				break;
			case STATE_FLOATING:
				state_str = "floating";
				break;
			case STATE_FULLSCREEN:
				state_str = "fullscreen";
				break;
			case STATE_PSEUDO_TILED:
				state_str = "pseudo_tiled";
				break;
			default:
				state_str = "unknown";
				break;
			}
			ipc_buff(&b, "state=%s ", state_str);
		}
		if (r->consequence.has & RULE_TYPE_FOLLOW)
			ipc_buff(&b, "follow=%s ", r->consequence.flags & RULE_TYPE_FOLLOW ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_FOCUS)
			ipc_buff(&b, "focus=%s ", r->consequence.flags & RULE_TYPE_FOCUS ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_MANAGE)
			ipc_buff(&b, "manage=%s ", r->consequence.flags & RULE_TYPE_MANAGE ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_LOCKED)
			ipc_buff(&b, "locked=%s ", r->consequence.flags & RULE_TYPE_LOCKED ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_HIDDEN)
			ipc_buff(&b, "hidden=%s ", r->consequence.flags & RULE_TYPE_HIDDEN ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_MAXIMIZED)
			ipc_buff(&b, "maximized=%s ", r->consequence.flags & RULE_TYPE_MAXIMIZED ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_MINIMIZED)
			ipc_buff(&b, "minimized=%s ", r->consequence.flags & RULE_TYPE_MINIMIZED ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_STICKY)
			ipc_buff(&b, "sticky=%s ", r->consequence.flags & RULE_TYPE_STICKY ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_SCROLLER_PROPORTION)
			ipc_buff(&b, "scroller_proportion=%.2f ", r->consequence.scroller_proportion);
		if (r->consequence.has & RULE_TYPE_SCROLLER_PROPORTION_SINGLE)
			ipc_buff(&b, "scroller_proportion_single=%.2f ", r->consequence.scroller_proportion_single);
		if (r->consequence.has & RULE_TYPE_BLUR)
			ipc_buff(&b, "blur=%s ", r->consequence.flags & RULE_TYPE_BLUR ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_MICA)
			ipc_buff(&b, "mica=%s ", r->consequence.flags & RULE_TYPE_MICA ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_ACRYLIC)
			ipc_buff(&b, "acrylic=%s ", r->consequence.flags & RULE_TYPE_ACRYLIC ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_BORDER_RADIUS)
			ipc_buff(&b, "border_radius=%.1f ", r->consequence.border_radius);
		if (r->consequence.has & RULE_TYPE_SHADOW)
			ipc_buff(&b, "shadow=%s ", r->consequence.flags & RULE_TYPE_SHADOW ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_GLOW)
			ipc_buff(&b, "glow=%s ", r->consequence.flags & RULE_TYPE_GLOW ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_ANIM_DISABLE)
			ipc_buff(&b, "animations_disable=%s ",
				r->consequence.flags & RULE_TYPE_ANIM_DISABLE ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_NO_DIM)
			ipc_buff(&b, "no_dim=%s ", r->consequence.flags & RULE_TYPE_NO_DIM ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_NO_INITIAL_FOCUS)
			ipc_buff(&b, "no_initial_focus=%s ",
				r->consequence.flags & RULE_TYPE_NO_INITIAL_FOCUS ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_STAY_FOCUSED)
			ipc_buff(&b, "stay_focused=%s ", r->consequence.flags & RULE_TYPE_STAY_FOCUSED ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_IDLE_INHIBIT)
			ipc_buff(&b, "idle_inhibit=%s ", r->consequence.flags & RULE_TYPE_IDLE_INHIBIT ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_NO_CLOSE_FOR)
			ipc_buff(&b, "no_close_for=%d ", r->consequence.close_block_ms);
		if (r->consequence.has & RULE_TYPE_MIN_SIZE)
			ipc_buff(&b, "min_size=%dx%d ", r->consequence.min_width, r->consequence.min_height);
		if (r->consequence.has & RULE_TYPE_MAX_SIZE)
			ipc_buff(&b, "max_size=%dx%d ", r->consequence.max_width, r->consequence.max_height);
		if (r->consequence.has & RULE_TYPE_BLOCK_OUT_FROM_SCREENSHARE)
			ipc_buff(&b, "block_out_from_screenshare=%s ",
				r->consequence.flags & RULE_TYPE_BLOCK_OUT_FROM_SCREENSHARE ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_ALLOW_TEARING)
			ipc_buff(&b, "allow_tearing=%s ", r->consequence.flags & RULE_TYPE_ALLOW_TEARING ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_SHORTCUTS_INHIBITOR)
			ipc_buff(&b, "shortcuts_inhibitor=%s ",
				r->consequence.flags & RULE_TYPE_SHORTCUTS_INHIBITOR ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_RENDER_UNFOCUSED_FPS)
			ipc_buff(&b, "render_unfocused_fps=%d ", r->consequence.render_unfocused_fps);
		if (r->consequence.has & RULE_TYPE_OPACITY)
			ipc_buff(&b, "opacity=%.1f ", r->consequence.opacity);
		if (r->consequence.has & RULE_TYPE_MOVE)
			ipc_buff(&b, "move=%d,%d ", r->consequence.move_x, r->consequence.move_y);
		if (r->consequence.has & RULE_TYPE_SIZE)
			ipc_buff(&b, "size=%dx%d ", r->consequence.size_width, r->consequence.size_height);
		if (r->consequence.has & RULE_TYPE_ACTIVE_OPACITY)
			ipc_buff(&b, "active_opacity=%.2f ", r->consequence.active_opacity);
		if (r->consequence.has & RULE_TYPE_INACTIVE_OPACITY)
			ipc_buff(&b, "inactive_opacity=%.2f ", r->consequence.inactive_opacity);
		if (r->consequence.has & RULE_TYPE_FULLSCREEN_OPACITY)
			ipc_buff(&b, "fullscreen_opacity=%.2f ", r->consequence.fullscreen_opacity);
		if (r->consequence.has & RULE_TYPE_NO_MAX_SIZE)
			ipc_buff(&b, "no_max_size=%s ", r->consequence.flags & RULE_TYPE_NO_MAX_SIZE ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_BORDER_COLOR) {
			char hex[16];
			format_color_hex(r->consequence.border_color, hex, sizeof(hex));
			ipc_buff(&b, "border_color=%s ", hex);
		}
		if (r->consequence.has & RULE_TYPE_BORDER_COLOR_INACTIVE) {
			char hex[16];
			format_color_hex(r->consequence.border_color_inactive, hex, sizeof(hex));
			ipc_buff(&b, "border_color_inactive=%s ", hex);
		}
		if (r->consequence.has & RULE_TYPE_SWALLOW)
			ipc_buff(&b, "swallow=%s ", r->consequence.flags & RULE_TYPE_SWALLOW ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_GROUP)
			ipc_buff(&b, "group=%s ", r->consequence.flags & RULE_TYPE_GROUP ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_CENTER)
			ipc_buff(&b, "center=%s ", r->consequence.flags & RULE_TYPE_CENTER ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_BORDER_SIZE)
			ipc_buff(&b, "border_size=%d ", r->consequence.border_size);
		if (r->consequence.has & RULE_TYPE_KEEP_ASPECT_RATIO)
			ipc_buff(&b, "keep_aspect_ratio=%s ",
				r->consequence.flags & RULE_TYPE_KEEP_ASPECT_RATIO ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_NEAREST_NEIGHBOR)
			ipc_buff(&b, "nearest_neighbor=%s ",
				r->consequence.flags & RULE_TYPE_NEAREST_NEIGHBOR ? "on" : "off");
		if (r->consequence.has & RULE_TYPE_DECORATE)
			ipc_buff(&b, "decorate=%s ", r->consequence.flags & RULE_TYPE_DECORATE ? "on" : "off");

		ipc_buff(&b, "\n");

		idx++;
	}

	if (idx == 0)
		ipc_buff(&b, "No rules defined\n");

	return !b.truncated;
}

static bool glob_to_regex(const char *glob, char *out, size_t outsz) {
	size_t o = 0;

#define EMIT(...) \
	do { \
		int _n = snprintf(out + o, outsz - o, __VA_ARGS__); \
		if (_n < 0 || (size_t)_n >= outsz - o) \
			return false; \
		o += _n; \
	} while (0)

	EMIT("(?s)^");

	for (const char *p = glob; *p; p++) {
		switch (*p) {
		case '*':
			EMIT(".*");
			break;
		case '?':
			EMIT(".");
			break;
		case '[': {
			const char *body = p + 1;
			bool negate = false;
			if (*body == '!' || *body == '^') {
				negate = true;
				body++;
			}
			if (*body == ']')
				body++;
			const char *end = strchr(body, ']');
			if (!end)
				return false;

			EMIT("[");
			if (negate)
				EMIT("^");
			for (const char *r = body; r < end; r++) {
				if (*r == '\\')
					EMIT("\\\\");
				EMIT("%c", *r);
			}
			EMIT("]");
			p = end;
			break;
		}
		case '{': {
			const char *end = strchr(p, '}');
			if (!end)
				return false;

			EMIT("(?:");
			for (const char *r = p + 1; r < end; r++) {
				if (*r == '\\')
					EMIT("\\\\");
				EMIT("%c", *r == ',' ? '|' : *r);
			}
			EMIT(")");
			p = end;
			break;
		}
		default:
			if (strchr(".^$+()|\\{}", *p))
				EMIT("\\%c", *p);
			else
				EMIT("%c", *p);
			break;
		}
	}

	EMIT("$");

#undef EMIT

	return true;
}

static void pattern_error(char *errbuf, size_t errsz, const char *src, int code, size_t offset) {
	PCRE2_UCHAR msg[256];
	int rc = pcre2_get_error_message(code, msg, sizeof(msg));
	snprintf(errbuf, errsz, "invalid pattern at offset %zu: %s (%s)", offset,
		rc < 0 ? "unknown error" : (const char *)msg, src);
}

static bool pattern_compile(rule_pattern_t *p, char *errbuf, size_t errsz) {
	p->code = NULL;

	if (p->mode == RULE_MATCH_EXACT)
		return true;

	char src[RULE_RE_MAX * 2 + 32];
	if (p->mode == RULE_MATCH_GLOB) {
		if (!glob_to_regex(p->pattern, src, sizeof(src))) {
			snprintf(errbuf, errsz, "invalid glob: %s", p->pattern);
			return false;
		}
	} else {
		snprintf(src, sizeof(src), "%s", p->pattern);
	}

	int code = 0;
	PCRE2_SIZE offset = 0;
	uint32_t options = PCRE2_UTF;
	if (p->caseless)
		options |= PCRE2_CASELESS;

	pcre2_code *re = pcre2_compile((PCRE2_SPTR)src, PCRE2_ZERO_TERMINATED, options, &code, &offset,
		NULL);
	if (!re) {
		pattern_error(errbuf, errsz, p->pattern, code, offset);
		return false;
	}

	p->code = re;
	return true;
}

bool rule_pattern_set(rule_pattern_t *p, const char *spec, char *errbuf, size_t errsz) {
	rule_pattern_clear(p);
	p->mode = RULE_MATCH_EXACT;

	const char *pat = spec != NULL ? spec : "";
	bool have_mode = false;

	if (spec) {
		const char *colon = strchr(spec, ':');
		if (colon && colon != spec) {
			for (size_t i = 0; i < sizeof(rule_mode_names) / sizeof(rule_mode_names[0]); i++) {
				size_t len = strlen(rule_mode_names[i].name);
				if ((size_t)(colon - spec) != len || strncmp(spec, rule_mode_names[i].name, len) != 0)
					continue;

				p->mode = rule_mode_names[i].mode;
				pat = colon + 1;
				have_mode = true;
				break;
			}
		}
	}

	if (have_mode && pat[0] == 'i' && pat[1] == ':') {
		p->caseless = true;
		pat += 2;
	}

	if (strlen(pat) >= sizeof(p->pattern)) {
		snprintf(errbuf, errsz, "pattern is too long, the limit is %zu characters",
			sizeof(p->pattern) - 1);
		return false;
	}

	snprintf(p->pattern, sizeof(p->pattern), "%s", pat);

	if (!pattern_compile(p, errbuf, errsz)) {
		p->pattern[0] = '\0';
		p->mode = RULE_MATCH_EXACT;
		p->caseless = false;
		return false;
	}

	return true;
}

bool rule_pattern_match(const rule_pattern_t *p, const char *value) {
	if (p->pattern[0] == '\0')
		return true;
	if (value == NULL || value[0] == '\0')
		return false;

	if (p->mode == RULE_MATCH_EXACT)
		return p->caseless ? streqi(p->pattern, value) : streq(p->pattern, value);

	pcre2_code *re = p->code;
	if (!re)
		return false;

	pcre2_match_data *md = pcre2_match_data_create_from_pattern(re, NULL);
	if (!md)
		return false;

	static pcre2_match_context *mc;
	if (!mc) {
		mc = pcre2_match_context_create(NULL);
		if (mc) {
			pcre2_set_match_limit(mc, RULE_MATCH_LIMIT);
			pcre2_set_depth_limit(mc, RULE_MATCH_DEPTH_LIMIT);
		}
	}

	int rc = pcre2_match(re, (PCRE2_SPTR)value, strlen(value), 0, PCRE2_NO_UTF_CHECK, md, mc);
	pcre2_match_data_free(md);

	if (rc >= 0)
		return true;

	if (rc == PCRE2_ERROR_MATCHLIMIT || rc == PCRE2_ERROR_DEPTHLIMIT)
		wlr_log(WLR_ERROR, "Rule pattern hit the match limit, treating as no match: %s", p->pattern);

	return false;
}

void rule_pattern_clear(rule_pattern_t *p) {
	if (p->code)
		pcre2_code_free(p->code);
	p->code = NULL;
	p->pattern[0] = '\0';
	p->mode = RULE_MATCH_EXACT;
	p->caseless = false;
}

// a later rule overrides the fields an earlier rule already set
static void rule_merge(rule_consequence_t *dst, const rule_consequence_t *src) {
	const uint64_t bits = src->has;
	dst->has |= bits;
	dst->flags = (dst->flags & ~bits) | (src->flags & bits);

	if (bits & RULE_TYPE_DESKTOP)
		strncpy(dst->desktop, src->desktop, SMALEN);
	if (bits & RULE_TYPE_MONITOR)
		strncpy(dst->monitor, src->monitor, SMALEN);
	if (bits & RULE_TYPE_STATE)
		dst->state = src->state;
	if (bits & RULE_TYPE_SCROLLER_PROPORTION)
		dst->scroller_proportion = src->scroller_proportion;
	if (bits & RULE_TYPE_SCROLLER_PROPORTION_SINGLE)
		dst->scroller_proportion_single = src->scroller_proportion_single;
	if (bits & RULE_TYPE_BORDER_RADIUS)
		dst->border_radius = src->border_radius;
	if (bits & RULE_TYPE_OPACITY)
		dst->opacity = src->opacity;
	if (bits & RULE_TYPE_RENDER_UNFOCUSED_FPS)
		dst->render_unfocused_fps = src->render_unfocused_fps;
	if (bits & RULE_TYPE_NO_CLOSE_FOR)
		dst->close_block_ms = src->close_block_ms;
	if (bits & RULE_TYPE_MIN_SIZE) {
		dst->min_width = src->min_width;
		dst->min_height = src->min_height;
	}
	if (bits & RULE_TYPE_MAX_SIZE) {
		dst->max_width = src->max_width;
		dst->max_height = src->max_height;
	}
	if (bits & RULE_TYPE_BORDER_SIZE)
		dst->border_size = src->border_size;
	if (bits & RULE_TYPE_MOVE) {
		dst->move_x = src->move_x;
		dst->move_y = src->move_y;
	}
	if (bits & RULE_TYPE_SIZE) {
		dst->size_width = src->size_width;
		dst->size_height = src->size_height;
	}
	if (bits & RULE_TYPE_ACTIVE_OPACITY)
		dst->active_opacity = src->active_opacity;
	if (bits & RULE_TYPE_INACTIVE_OPACITY)
		dst->inactive_opacity = src->inactive_opacity;
	if (bits & RULE_TYPE_FULLSCREEN_OPACITY)
		dst->fullscreen_opacity = src->fullscreen_opacity;
	if (bits & RULE_TYPE_BORDER_COLOR)
		memcpy(dst->border_color, src->border_color, sizeof(dst->border_color));
	if (bits & RULE_TYPE_BORDER_COLOR_INACTIVE)
		memcpy(dst->border_color_inactive, src->border_color_inactive,
			sizeof(dst->border_color_inactive));
}

void rule_query_init(rule_query_t *query, const char *app_id, const char *title, const char *tag) {
	memset(query, 0, sizeof(*query));
	query->app_id = app_id;
	query->title = title;
	query->tag = tag;
}

static bool rule_bools_match(const rule_match_t *match, const rule_query_t *query) {
	if (match->has == 0)
		return true;
	if ((query->known & match->has) != match->has)
		return false;
	return (query->flags & match->has) == (match->flags & match->has);
}

static rule_consequence_t *find_matching_rule_impl(const rule_query_t *query,
		const bool consume_one_shot) {
	static rule_consequence_t merged;
	memset(&merged, 0, sizeof(merged));

	if (query == NULL)
		return NULL;

	bool decorate_one_shot = false;
	rule_t *r, *tmp;
	wl_list_for_each_safe(r, tmp, &rule_list, link) {
		if (!consume_one_shot && r->match.one_shot)
			continue;

		const bool app_id_matches = rule_pattern_match(&r->match.app_id, query->app_id);
		const bool title_matches = rule_pattern_match(&r->match.title, query->title);
		const bool tag_matches = rule_pattern_match(&r->match.tag, query->tag);

		if (app_id_matches && title_matches && tag_matches && rule_bools_match(&r->match, query)) {
			rule_merge(&merged, &r->consequence);
			if (r->consequence.has & RULE_TYPE_DECORATE)
				decorate_one_shot = r->match.one_shot;

			if (consume_one_shot && r->match.one_shot)
				remove_rule(r);
		}
	}

	merged.decorate_one_shot = decorate_one_shot;
	return merged.has ? &merged : NULL;
}

rule_consequence_t *find_matching_rule(const rule_query_t *query) {
	return find_matching_rule_impl(query, true);
}

void rule_apply_consequence(node_t *node, client_t *client, const rule_consequence_t *rule) {
	if (!rule)
		return;

	if (rule->has & RULE_TYPE_STATE)
		client->state = rule->state;

	if (rule->has & RULE_TYPE_HIDDEN)
		node_set_hidden(node, rule_flag(rule, RULE_TYPE_HIDDEN));
	if (rule->has & RULE_TYPE_MAXIMIZED)
		client->flags.maximized = rule_flag(rule, RULE_TYPE_MAXIMIZED);
	if (rule->has & RULE_TYPE_MINIMIZED)
		client->flags.minimized = rule_flag(rule, RULE_TYPE_MINIMIZED);
	if (rule->has & RULE_TYPE_STICKY)
		node->sticky = rule_flag(rule, RULE_TYPE_STICKY);
	if (rule->has & RULE_TYPE_LOCKED)
		node->locked = rule_flag(rule, RULE_TYPE_LOCKED);

	if (rule->has & RULE_TYPE_BLOCK_OUT_FROM_SCREENSHARE)
		client->flags.block_out_from_screenshare = rule_flag(rule, RULE_TYPE_BLOCK_OUT_FROM_SCREENSHARE);

	if (rule->has & RULE_TYPE_ALLOW_TEARING) {
		client->flags.allow_tearing = rule_flag(rule, RULE_TYPE_ALLOW_TEARING);
		client->flags.allow_tearing_from_rule = true;
	}

	if (rule->has & RULE_TYPE_GROUP)
		client->flags.deny_group = !rule_flag(rule, RULE_TYPE_GROUP);

	if (rule->has & RULE_TYPE_CENTER)
		client->flags.center = rule_flag(rule, RULE_TYPE_CENTER);

	if (rule->has & RULE_TYPE_KEEP_ASPECT_RATIO)
		client->flags.keep_aspect_ratio = rule_flag(rule, RULE_TYPE_KEEP_ASPECT_RATIO);

	if (rule->has & RULE_TYPE_NEAREST_NEIGHBOR)
		client->flags.nearest_neighbor = rule_flag(rule, RULE_TYPE_NEAREST_NEIGHBOR);

	if (rule->has & RULE_TYPE_DECORATE) {
		client->flags.decorate = rule_flag(rule, RULE_TYPE_DECORATE);
		client->flags.decorate_from_rule = true;
		client->flags.decorate_from_one_shot = rule->decorate_one_shot;
	}

	if (rule->has & RULE_TYPE_BORDER_SIZE) {
		client->border_size = rule->border_size;
		client->flags.border_size_from_rule = true;
	}

	if (rule->has & RULE_TYPE_RENDER_UNFOCUSED_FPS)
		client->render_unfocused_fps = rule->render_unfocused_fps;

	if (rule->has & RULE_TYPE_BLUR) {
		client->flags.blur = rule_flag(rule, RULE_TYPE_BLUR);
		client->flags.blur_from_rule = true;
	}

	if (rule->has & RULE_TYPE_MICA)
		client->flags.mica = rule_flag(rule, RULE_TYPE_MICA);

	if (rule->has & RULE_TYPE_ACRYLIC)
		client->flags.acrylic = rule_flag(rule, RULE_TYPE_ACRYLIC);

	if (rule->has & RULE_TYPE_BORDER_RADIUS) {
		client->border_radius = rule->border_radius;
		client->flags.border_radius_from_rule = true;
	}

	if (rule->has & RULE_TYPE_OPACITY)
		client->opacity = rule->opacity;

	if (rule->has & RULE_TYPE_ACTIVE_OPACITY) {
		client->rule_active_opacity = rule->active_opacity;
		client->flags.active_opacity_from_rule = true;
	}
	if (rule->has & RULE_TYPE_INACTIVE_OPACITY) {
		client->rule_inactive_opacity = rule->inactive_opacity;
		client->flags.inactive_opacity_from_rule = true;
	}
	if (rule->has & RULE_TYPE_FULLSCREEN_OPACITY) {
		client->rule_fullscreen_opacity = rule->fullscreen_opacity;
		client->flags.fullscreen_opacity_from_rule = true;
	}

	if (rule->has & RULE_TYPE_MOVE) {
		client->rule_move_x = rule->move_x;
		client->rule_move_y = rule->move_y;
		client->flags.move_from_rule = true;
	}
	if (rule->has & RULE_TYPE_SIZE) {
		client->rule_size_width = rule->size_width;
		client->rule_size_height = rule->size_height;
		client->flags.size_from_rule = true;
	}

	if (rule->has & RULE_TYPE_NO_MAX_SIZE)
		client->flags.no_max_size = rule_flag(rule, RULE_TYPE_NO_MAX_SIZE);

	if (rule->has & RULE_TYPE_BORDER_COLOR) {
		memcpy(client->rule_border_color, rule->border_color, sizeof(client->rule_border_color));
		client->flags.border_color_from_rule = true;
	}
	if (rule->has & RULE_TYPE_BORDER_COLOR_INACTIVE) {
		memcpy(client->rule_border_color_inactive, rule->border_color_inactive,
			sizeof(client->rule_border_color_inactive));
		client->flags.border_color_inactive_from_rule = true;
	}

	if (rule->has & RULE_TYPE_ANIM_DISABLE)
		client->flags.anim_disabled = rule_flag(rule, RULE_TYPE_ANIM_DISABLE);

	if (rule->has & RULE_TYPE_NO_DIM)
		client->flags.no_dim = rule_flag(rule, RULE_TYPE_NO_DIM);

	if (rule->has & RULE_TYPE_NO_INITIAL_FOCUS)
		client->flags.no_initial_focus = rule_flag(rule, RULE_TYPE_NO_INITIAL_FOCUS);

	if (rule->has & RULE_TYPE_STAY_FOCUSED)
		client->flags.stay_focused = rule_flag(rule, RULE_TYPE_STAY_FOCUSED);

	if (rule->has & RULE_TYPE_IDLE_INHIBIT)
		client->flags.idle_inhibit = rule_flag(rule, RULE_TYPE_IDLE_INHIBIT);

	if (rule->has & RULE_TYPE_SWALLOW) {
		client->flags.swallow = rule_flag(rule, RULE_TYPE_SWALLOW);
		client->flags.swallow_from_rule = true;
	}

	if (rule->has & RULE_TYPE_NO_CLOSE_FOR) {
		client->close_block_ms = rule->close_block_ms;
		client->close_block_until_ms = rule->close_block_ms > 0 ? client_now_ms() +
			(uint64_t)rule->close_block_ms : 0;
	}

	if (rule->has & RULE_TYPE_MIN_SIZE) {
		client->rule_min_width = (uint16_t)rule->min_width;
		client->rule_min_height = (uint16_t)rule->min_height;
	}

	if (rule->has & RULE_TYPE_MAX_SIZE) {
		client->rule_max_width = (uint16_t)rule->max_width;
		client->rule_max_height = (uint16_t)rule->max_height;
	}

	if (rule->has & RULE_TYPE_GLOW)
		client->flags.glow = rule_flag(rule, RULE_TYPE_GLOW);

	if (rule->has & RULE_TYPE_SHADOW) {
		client->flags.shadow = rule_flag(rule, RULE_TYPE_SHADOW);
		client->shadow_size = settings.shadow_size;
		client->shadow_offset_x = settings.shadow_offset_x;
		client->shadow_offset_y = settings.shadow_offset_y;
		memcpy(client->shadow_color, settings.shadow_color, sizeof(settings.shadow_color));
	}

	// the layouts consume the rule fields the core does not know about
	layout_apply_client_rules(client, rule);
}

// build the shader/region nodes a rule asks for, on top of the flags
// rule_apply_consequence already set on the client
static void view_set_nearest_neighbor(view_t *view, bool nearest);

void rule_apply_view_consequence(view_t *view, const rule_consequence_t *rule) {
	if (view == NULL || view->client == NULL)
		return;

	surface_client_set_border_radius(view->client,
		rule != NULL &&
		(rule->has & RULE_TYPE_BORDER_RADIUS) ? rule->border_radius : view->client->border_radius);

	if (rule == NULL)
		return;

	if (rule->has & RULE_TYPE_BLUR)
		surface_client_set_effect(view->client, EFFECT_BLUR, rule_flag(rule, RULE_TYPE_BLUR));
	if (rule->has & RULE_TYPE_MICA)
		surface_client_set_effect(view->client, EFFECT_MICA, rule_flag(rule, RULE_TYPE_MICA));
	if (rule->has & RULE_TYPE_ACRYLIC)
		surface_client_set_effect(view->client, EFFECT_ACRYLIC, rule_flag(rule, RULE_TYPE_ACRYLIC));
	if (rule->has & RULE_TYPE_SHADOW)
		surface_client_set_shadow(view->client, rule_flag(rule, RULE_TYPE_SHADOW));
	if (rule->has & RULE_TYPE_GLOW)
		surface_client_set_glow(view->client, rule_flag(rule, RULE_TYPE_GLOW));
	if (rule->has & (RULE_TYPE_OPACITY | RULE_TYPE_ACTIVE_OPACITY | RULE_TYPE_INACTIVE_OPACITY |
		RULE_TYPE_FULLSCREEN_OPACITY))
		surface_set_opacity(&view->scene_tree->node, client_effective_opacity(view->client));
	if (rule->has & (RULE_TYPE_BORDER_COLOR | RULE_TYPE_BORDER_COLOR_INACTIVE))
		update_border_colors(view->client);
	if (rule->has & RULE_TYPE_NEAREST_NEIGHBOR)
		view_set_nearest_neighbor(view, rule_flag(rule, RULE_TYPE_NEAREST_NEIGHBOR));
	if ((rule->has & RULE_TYPE_DECORATE) && view->impl != NULL && view->impl->set_decorations != NULL)
		view->impl->set_decorations(view);
}

bool rule_should_focus(const rule_consequence_t *rule) {
	if (rule == NULL)
		return true;
	if ((rule->has & RULE_TYPE_FOCUS) && !rule_flag(rule, RULE_TYPE_FOCUS))
		return false;
	if ((rule->has & RULE_TYPE_NO_INITIAL_FOCUS) && rule_flag(rule, RULE_TYPE_NO_INITIAL_FOCUS))
		return false;
	return true;
}

void view_apply_rule(view_t *view, const rule_consequence_t *rule) {
	if (view == NULL || view->client == NULL || view->node == NULL)
		return;

	rule_apply_consequence(view->node, view->client, rule);
	rule_apply_view_consequence(view, rule);
	dim_update_view(view);
}

static void set_buffer_filter(struct wlr_scene_buffer *buffer, int sx, int sy, void *data) {
	(void)sx;
	(void)sy;
	const bool nearest = *(const bool *)data;
	wlr_scene_buffer_set_filter_mode(buffer,
		nearest ? WLR_SCALE_FILTER_NEAREST : WLR_SCALE_FILTER_BILINEAR);
}

void rule_apply_center(node_t *node) {
	if (node == NULL || node->client == NULL || !node->client->flags.center)
		return;
	if (!IS_FLOATING(node->client))
		return;

	output_t *m = node->output != NULL ? node->output : output_focused();
	desktop_t *d = node->desktop != NULL ? node->desktop : (m != NULL ? m->desk : NULL);
	if (m == NULL || d == NULL)
		return;

	struct wlr_box area = desktop_usable_area(m, d);
	if (area.width <= 0 || area.height <= 0)
		area = m->rectangle;

	struct wlr_box rect = node->client->floating_rectangle;
	rect.x = area.x + (area.width - rect.width) / 2;
	rect.y = area.y + (area.height - rect.height) / 2;
	node->client->floating_rectangle = rect;
	node->client->arranged_rectangle = rect;
	node->pending.rectangle = rect;
	node_set_dirty(node);
}

void rule_apply_geometry(node_t *node) {
	if (node == NULL || node->client == NULL)
		return;

	client_t *c = node->client;
	if (c->state != STATE_FLOATING || client_is_maximized(c))
		return;
	if (!c->flags.move_from_rule && !c->flags.size_from_rule)
		return;

	struct wlr_box r = c->floating_rectangle;
	if (c->flags.size_from_rule) {
		const struct wlr_box frame = float_frame_add_decoration(c, (struct wlr_box){
			.width = c->rule_size_width,
			.height = c->rule_size_height,
		});
		const int cx = r.x + r.width / 2;
		const int cy = r.y + r.height / 2;
		r.width = frame.width;
		r.height = frame.height;
		if (!c->flags.move_from_rule) {
			r.x = cx - frame.width / 2;
			r.y = cy - frame.height / 2;
		}
	}
	if (c->flags.move_from_rule) {
		r.x = c->rule_move_x;
		r.y = c->rule_move_y;
	}

	r = float_frame_apply_limits(node, r);
	c->floating_rectangle = r;
	c->arranged_rectangle = r;
	node->pending.rectangle = r;

	if (c->view != NULL && c->view->scene_tree != NULL)
		wlr_scene_node_set_position(&c->view->scene_tree->node, r.x, r.y);

	if (c->view != NULL)
		view_center_and_clip_surface(c->view);

	node_set_dirty(node);
}

static void view_set_nearest_neighbor(view_t *view, bool nearest) {
	if (view == NULL || view->content_tree == NULL)
		return;

	wlr_scene_node_for_each_buffer(&view->content_tree->node, set_buffer_filter, &nearest);
}

static void rule_clear_decorate(node_t *node) {
	client_t *client = node->client;
	if (client == NULL || !client->flags.decorate_from_rule || client->flags.decorate_from_one_shot)
		return;

	client->flags.decorate_from_rule = false;
	client->flags.decorate = false;
	if (client->view != NULL && client->view->impl != NULL &&
		client->view->impl->set_decorations != NULL)
		client->view->impl->set_decorations(client->view);
}

static void rule_query_for_node(node_t *node, rule_query_t *query) {
	client_t *client = node->client;
	rule_query_init(query, client->app_id, client->title, client->tag);
	query->known = RULE_MATCH_XWAYLAND | RULE_MATCH_FLOATING | RULE_MATCH_FULLSCREEN |
		RULE_MATCH_PINNED | RULE_MATCH_GROUPED | RULE_MATCH_MODAL;
	query->flags = (client->view != NULL &&
		client->view->type == VIEW_XWAYLAND ? RULE_MATCH_XWAYLAND : 0) | (IS_FLOATING(client) ?
		RULE_MATCH_FLOATING : 0) | (client->state == STATE_FULLSCREEN ? RULE_MATCH_FULLSCREEN : 0) |
		(node->sticky ? RULE_MATCH_PINNED : 0) | (tabbed_ancestor(node) != NULL ? RULE_MATCH_GROUPED : 0)
		| (client->flags.modal ? RULE_MATCH_MODAL : 0);
}

static bool rule_reconcile_opacity(client_t *client, const rule_consequence_t *rule) {
	bool changed = false;

	const bool has_active = rule != NULL && (rule->has & RULE_TYPE_ACTIVE_OPACITY);
	if (has_active) {
		if (!client->flags.active_opacity_from_rule ||
				client->rule_active_opacity != rule->active_opacity) {
			client->rule_active_opacity = rule->active_opacity;
			client->flags.active_opacity_from_rule = true;
			changed = true;
		}
	} else if (client->flags.active_opacity_from_rule) {
		client->flags.active_opacity_from_rule = false;
		changed = true;
	}

	const bool has_inactive = rule != NULL && (rule->has & RULE_TYPE_INACTIVE_OPACITY);
	if (has_inactive) {
		if (!client->flags.inactive_opacity_from_rule ||
				client->rule_inactive_opacity != rule->inactive_opacity) {
			client->rule_inactive_opacity = rule->inactive_opacity;
			client->flags.inactive_opacity_from_rule = true;
			changed = true;
		}
	} else if (client->flags.inactive_opacity_from_rule) {
		client->flags.inactive_opacity_from_rule = false;
		changed = true;
	}

	const bool has_fullscreen = rule != NULL && (rule->has & RULE_TYPE_FULLSCREEN_OPACITY);
	if (has_fullscreen) {
		if (!client->flags.fullscreen_opacity_from_rule ||
				client->rule_fullscreen_opacity != rule->fullscreen_opacity) {
			client->rule_fullscreen_opacity = rule->fullscreen_opacity;
			client->flags.fullscreen_opacity_from_rule = true;
			changed = true;
		}
	} else if (client->flags.fullscreen_opacity_from_rule) {
		client->flags.fullscreen_opacity_from_rule = false;
		changed = true;
	}

	if (changed && client->view != NULL && client->view->scene_tree != NULL)
		surface_set_opacity(&client->view->scene_tree->node, client_effective_opacity(client));

	return changed;
}

static bool rule_reconcile_border_colors(client_t *client, const rule_consequence_t *rule) {
	bool changed = false;

	const bool has_color = rule != NULL && (rule->has & RULE_TYPE_BORDER_COLOR);
	if (has_color) {
		if (!client->flags.border_color_from_rule || memcmp(client->rule_border_color, rule->border_color,
				sizeof(client->rule_border_color)) != 0) {
			memcpy(client->rule_border_color, rule->border_color, sizeof(client->rule_border_color));
			client->flags.border_color_from_rule = true;
			changed = true;
		}
	} else if (client->flags.border_color_from_rule) {
		client->flags.border_color_from_rule = false;
		changed = true;
	}

	const bool has_inactive = rule != NULL && (rule->has & RULE_TYPE_BORDER_COLOR_INACTIVE);
	if (has_inactive) {
		if (!client->flags.border_color_inactive_from_rule || memcmp(client->rule_border_color_inactive,
				rule->border_color_inactive, sizeof(client->rule_border_color_inactive)) != 0) {
			memcpy(client->rule_border_color_inactive, rule->border_color_inactive,
				sizeof(client->rule_border_color_inactive));
			client->flags.border_color_inactive_from_rule = true;
			changed = true;
		}
	} else if (client->flags.border_color_inactive_from_rule) {
		client->flags.border_color_inactive_from_rule = false;
		changed = true;
	}

	if (changed)
		update_border_colors(client);

	return changed;
}

static bool rule_reconcile_border_size(client_t *client, const rule_consequence_t *rule) {
	const bool has = rule != NULL && (rule->has & RULE_TYPE_BORDER_SIZE);
	if (has) {
		if (!client->flags.border_size_from_rule || client->border_size != rule->border_size) {
			client->border_size = rule->border_size;
			client->flags.border_size_from_rule = true;
			return true;
		}
	} else if (client->flags.border_size_from_rule) {
		client->flags.border_size_from_rule = false;
		return true;
	}
	return false;
}

static bool rule_reconcile_no_max_size(client_t *client, const rule_consequence_t *rule) {
	const bool has = rule != NULL && (rule->has & RULE_TYPE_NO_MAX_SIZE);
	if (has) {
		const bool enabled = rule_flag(rule, RULE_TYPE_NO_MAX_SIZE);
		if (client->flags.no_max_size != enabled) {
			client->flags.no_max_size = enabled;
			return true;
		}
	} else if (client->flags.no_max_size) {
		client->flags.no_max_size = false;
		return true;
	}
	return false;
}

static bool rule_reconcile_geometry(node_t *node, const rule_consequence_t *rule) {
	client_t *client = node->client;
	bool changed = false;

	const bool has_move = rule != NULL && (rule->has & RULE_TYPE_MOVE);
	if (has_move) {
		if (!client->flags.move_from_rule || client->rule_move_x != rule->move_x ||
				client->rule_move_y != rule->move_y) {
			client->rule_move_x = rule->move_x;
			client->rule_move_y = rule->move_y;
			client->flags.move_from_rule = true;
			changed = true;
		}
	} else if (client->flags.move_from_rule) {
		client->flags.move_from_rule = false;
		changed = true;
	}

	const bool has_size = rule != NULL && (rule->has & RULE_TYPE_SIZE);
	if (has_size) {
		if (!client->flags.size_from_rule || client->rule_size_width != rule->size_width ||
				client->rule_size_height != rule->size_height) {
			client->rule_size_width = rule->size_width;
			client->rule_size_height = rule->size_height;
			client->flags.size_from_rule = true;
			changed = true;
		}
	} else if (client->flags.size_from_rule) {
		client->flags.size_from_rule = false;
		changed = true;
	}

	if (changed)
		rule_apply_geometry(node);

	return changed;
}

static bool rule_reconcile_tearing(client_t *client, const rule_consequence_t *rule) {
	const bool has = rule != NULL && (rule->has & RULE_TYPE_ALLOW_TEARING);
	if (has) {
		const bool allow = rule_flag(rule, RULE_TYPE_ALLOW_TEARING);
		if (!client->flags.allow_tearing_from_rule || client->flags.allow_tearing != allow) {
			client->flags.allow_tearing = allow;
			client->flags.allow_tearing_from_rule = true;
			return true;
		}
		return false;
	}
	if (client->flags.allow_tearing_from_rule) {
		client->flags.allow_tearing = 0;
		client->flags.allow_tearing_from_rule = 0;
		return true;
	}
	return false;
}

static bool rule_reconcile_effects(node_t *node, const rule_consequence_t *rule) {
	client_t *client = node->client;
	if (client == NULL)
		return false;

	bool changed = false;
	changed |= rule_reconcile_tearing(client, rule);
	changed |= rule_reconcile_opacity(client, rule);
	changed |= rule_reconcile_border_colors(client, rule);
	changed |= rule_reconcile_border_size(client, rule);
	changed |= rule_reconcile_no_max_size(client, rule);
	changed |= rule_reconcile_geometry(node, rule);
	return changed;
}

static void rule_ensure_borders(node_t *node) {
	client_t *client = node->client;
	if (client == NULL || client->view == NULL || client->view->border_tree != NULL)
		return;

	const int width = node_border_width(node);
	if (width > 0)
		create_borders(client->view->scene_tree, &client->view->border_tree, client->view->border_rects,
			width);
}

void rule_reapply_all(void) {
	if (server.views.next == NULL)
		return;

	view_t *view;
	wl_list_for_each(view, &server.views, link) {
		node_t *node = view->node;
		if (node == NULL || node->client == NULL)
			continue;

		client_t *client = node->client;
		rule_query_t query;
		rule_query_for_node(node, &query);
		rule_consequence_t *rule = find_matching_rule_impl(&query, false);
		bool changed = rule_reconcile_effects(node, rule);

		const bool has_decorate = rule != NULL && (rule->has & RULE_TYPE_DECORATE);
		if (!has_decorate) {
			if (client->flags.decorate_from_rule && !client->flags.decorate_from_one_shot) {
				rule_clear_decorate(node);
				changed = true;
			}
		} else {
			const bool decorate = rule_flag(rule, RULE_TYPE_DECORATE);
			if (!client->flags.decorate_from_rule || client->flags.decorate_from_one_shot ||
					client->flags.decorate != decorate) {
				client->flags.decorate = decorate;
				client->flags.decorate_from_rule = true;
				client->flags.decorate_from_one_shot = false;
				if (view->impl != NULL && view->impl->set_decorations != NULL)
					view->impl->set_decorations(view);
				changed = true;
			}
		}

		if (!changed)
			continue;

		rule_ensure_borders(node);
		if (IS_FLOATING(client))
			float_node_sync_decoration(node);
		if (node->output != NULL && node->desktop != NULL)
			arrange(node->output, node->desktop, true);
		transaction_commit_dirty();
	}
}

bool rule_reapply_client(node_t *node) {
	if (node == NULL || node->client == NULL)
		return false;

	client_t *client = node->client;

	rule_query_t query;
	rule_query_for_node(node, &query);
	rule_consequence_t *rule = find_matching_rule(&query);

	rule_consequence_t live;
	const rule_consequence_t *live_rule = NULL;
	if (rule != NULL) {
		// skip consequences that only make sense while a window opens
		live = *rule;
		live.has &= ~(RULE_TYPE_STATE | RULE_TYPE_MINIMIZED | RULE_TYPE_MAXIMIZED);
		live_rule = &live;
	}

	bool changed = rule_reconcile_effects(node, live_rule);

	if (live_rule == NULL || !(live.has & RULE_TYPE_DECORATE)) {
		if (client->flags.decorate_from_rule && !client->flags.decorate_from_one_shot) {
			rule_clear_decorate(node);
			changed = true;
		}
	}

	if (live_rule != NULL) {
		rule_apply_consequence(node, client, &live);
		rule_apply_view_consequence(client->view, &live);
		rule_apply_center(node);
		changed = true;
	}

	if (!changed)
		return false;

	rule_ensure_borders(node);
	if (client->view != NULL && IS_FLOATING(client))
		float_node_sync_decoration(node);

	if (node->output != NULL && node->desktop != NULL)
		arrange(node->output, node->desktop, true);
	transaction_commit_dirty();
	return rule != NULL;
}

void rule_init(void) {
	ONCE();
	wl_list_init(&rule_list);
}

void rule_fini(void) {
	ONCE();
	rule_t *r, *tmp;
	wl_list_for_each_safe(r, tmp, &rule_list, link)
		remove_rule(r);

	wl_list_init(&rule_list);
}
