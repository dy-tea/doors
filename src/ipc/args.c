#include "ipc/args.h"
#include "ipc/ipc.h"
#include "parse.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ipc_args_init(ipc_args_t *a, char **v, int n, int fd, const char *cmd) {
	a->v = v;
	a->n = n;
	a->fd = fd;
	a->cmd = cmd;
	a->ctx = NULL;
	a->dry_run = false;
}

int ipc_left(const ipc_args_t *a) {
	return a->n;
}

const char *ipc_peek(const ipc_args_t *a) {
	return a->n > 0 ? a->v[0] : NULL;
}

const char *ipc_take(ipc_args_t *a) {
	if (a->n <= 0)
		return NULL;
	a->v++;
	a->n--;
	return a->v[-1];
}

const char *ipc_next(ipc_args_t *a) {
	ipc_take(a);
	return ipc_peek(a);
}

bool ipc_need(ipc_args_t *a, const char *what, const char **out) {
	const char *arg = ipc_take(a);
	if (!arg) {
		ipc_fail(a, "Missing %s\n", what);
		return false;
	}
	*out = arg;
	return true;
}

bool ipc_end(ipc_args_t *a) {
	const char *extra = ipc_peek(a);
	if (!extra)
		return true;
	ipc_fail(a, "Unexpected argument \"%s\"\n", extra);
	return false;
}

static void ipc_buffv(ipc_buf_t *b, const char *fmt, va_list ap);

void ipc_ok(ipc_args_t *a, const char *msg) {
	send_success(a->fd, msg);
}

void ipc_okf(ipc_args_t * a, const char *fmt, ...) {
	IPC_REPLY_GROWING(b);

	va_list ap;
	va_start(ap, fmt);
	ipc_buffv(&b, fmt, ap);
	va_end(ap);

	send_success(a->fd, b.buf != NULL ? b.buf : "");
	ipc_buf_free(&b);
}

void ipc_fail(ipc_args_t * a, const char *fmt, ...) {
	IPC_REPLY_GROWING(b);
	ipc_buff(&b, "%s: ", a->cmd ? a->cmd : "ipc");

	va_list ap;
	va_start(ap, fmt);
	ipc_buffv(&b, fmt, ap);
	va_end(ap);

	send_failure(a->fd, b.buf != NULL ? b.buf : "");
	ipc_buf_free(&b);
}

static void fail_range(ipc_args_t *a, const char *what, double min, double max) {
	if (min == max)
		ipc_fail(a, "%s must be %g\n", what, min);
	else
		ipc_fail(a, "%s must be between %g and %g\n", what, min, max);
}

bool ipc_int(ipc_args_t *a, const char *what, long min, long max, int *out) {
	const char *arg;
	if (!ipc_need(a, what, &arg))
		return false;

	return ipc_int_str(a, arg, what, min, max, out);
}

bool ipc_int_str(ipc_args_t *a, const char *arg, const char *what, long min, long max, int *out) {
	long v;
	if (!parse_long(arg, &v)) {
		ipc_fail(a, "Invalid %s \"%s\"\n", what, arg);
		return false;
	}
	if (v < min || v > max) {
		if (min == max)
			ipc_fail(a, "%s must be %ld\n", what, min);
		else
			ipc_fail(a, "%s must be between %ld and %ld\n", what, min, max);
		return false;
	}

	*out = (int)v;
	return true;
}

bool ipc_double(ipc_args_t *a, const char *what, double min, double max, double *out) {
	const char *arg;
	if (!ipc_need(a, what, &arg))
		return false;

	return ipc_double_str(a, arg, what, min, max, out);
}

bool ipc_double_str(ipc_args_t *a, const char *arg, const char *what, double min, double max,
		double *out) {
	double v;
	if (!parse_double(arg, &v)) {
		ipc_fail(a, "Invalid %s \"%s\"\n", what, arg);
		return false;
	}
	if (v < min || v > max) {
		fail_range(a, what, min, max);
		return false;
	}

	*out = v;
	return true;
}

bool ipc_float(ipc_args_t *a, const char *what, float min, float max, float *out) {
	const char *arg;
	if (!ipc_need(a, what, &arg))
		return false;

	return ipc_float_str(a, arg, what, min, max, out);
}

bool ipc_float_str(ipc_args_t *a, const char *arg, const char *what, float min, float max,
		float *out) {
	double v;
	if (!parse_double(arg, &v)) {
		ipc_fail(a, "Invalid %s \"%s\"\n", what, arg);
		return false;
	}
	if (v < min || v > max) {
		fail_range(a, what, min, max);
		return false;
	}

	*out = (float)v;
	return true;
}

bool ipc_str(ipc_args_t *a, const char *what, char *dst, size_t dstsz) {
	const char *arg;
	if (!ipc_need(a, what, &arg))
		return false;

	snprintf(dst, dstsz, "%s", arg);
	return true;
}

bool ipc_bool(ipc_args_t *a, const char *what, bool *out) {
	const char *arg;
	if (!ipc_need(a, what, &arg))
		return false;

	return ipc_bool_str(a, arg, what, out);
}

bool ipc_bool_str(ipc_args_t *a, const char *arg, const char *what, bool *out) {
	if (!parse_bool(arg, out)) {
		ipc_fail(a, "Expected true or false for %s, got \"%s\"\n", what, arg);
		return false;
	}
	return true;
}

bool ipc_delta_str(ipc_args_t *a, const char *what, const char *arg, double *out) {
	if (arg[0] != '+' && arg[0] != '-') {
		ipc_fail(a, "%s must start with '+' or '-'\n", what);
		return false;
	}

	double v;
	if (!parse_double(arg, &v)) {
		ipc_fail(a, "Invalid %s \"%s\"\n", what, arg);
		return false;
	}

	*out = v;
	return true;
}

bool ipc_toggle(ipc_args_t *a, bool *cur) {
	const char *arg = ipc_peek(a);
	if (!arg) {
		*cur = !*cur;
		return true;
	}

	bool v;
	if (!parse_bool(arg, &v)) {
		ipc_fail(a, "Expected true or false, got \"%s\"\n", arg);
		return false;
	}

	ipc_take(a);
	*cur = v;
	return true;
}

bool ipc_enum(ipc_args_t *a, const char *what, const str_pair_t *tbl, long *out) {
	const char *arg;
	if (!ipc_need(a, what, &arg))
		return false;

	return ipc_enum_names(a, what, arg, tbl, out);
}

bool ipc_enum_names(ipc_args_t *a, const char *what, const char *arg, const str_pair_t *tbl,
		long *out) {
	const str_pair_t *e = str_table_find(tbl, arg);
	if (e) {
		*out = e->value;
		return true;
	}

	IPC_REPLY_GROWING(b);
	for (e = tbl; e->name; e++)
		ipc_buff_sep(&b, ", ", "\"%s\"", e->name);

	ipc_fail(a, "Expected %s to be one of: %s\n", what, b.buf != NULL ? b.buf : "");
	ipc_buf_free(&b);
	return false;
}

bool ipc_kv_bool_flag(ipc_args_t *a, const char *arg, const str_pair_t *tbl, bool invert,
		uint64_t *flags, uint64_t *has, bool *ok) {
	*ok = true;

	for (const str_pair_t *e = tbl; e->name; e++) {
		const char *value;
		if (!parse_kv_named(arg, e->name, &value))
			continue;

		long on;
		if (!ipc_enum_names(a, e->name, value, parse_bool_values, &on)) {
			*ok = false;
			return true;
		}

		const uint64_t bit = (uint64_t)e->value;
		if (invert ? !on : on)
			*flags |= bit;
		else
			*flags &= ~bit;
		*has |= bit;
		return true;
	}
	return false;
}

bool ipc_enum_opt(ipc_args_t *a, const char *what, const str_pair_t *tbl, long *out) {
	if (!ipc_peek(a))
		return false;

	return ipc_enum(a, what, tbl, out);
}

const char *ipc_enum_name(const str_pair_t *tbl, long value) {
	const str_pair_t *e = str_table_find_value(tbl, value);
	return e ? e->name : NULL;
}

void ipc_buf_init(ipc_buf_t *b, char *buf, size_t cap) {
	b->buf = buf;
	b->cap = cap;
	b->len = 0;
	b->truncated = false;
	b->owned = false;

	if (cap > 0)
		buf[0] = '\0';
}

void ipc_buf_growable(ipc_buf_t *b) {
	b->buf = NULL;
	b->cap = 0;
	b->len = 0;
	b->truncated = false;
	b->owned = true;
}

void ipc_buf_free(ipc_buf_t *b) {
	if (b->owned)
		free(b->buf);

	b->buf = NULL;
	b->cap = 0;
	b->len = 0;
	b->truncated = false;
	b->owned = false;
}

static bool ipc_buf_reserve(ipc_buf_t *b, const size_t extra) {
	const size_t need = b->len + extra + 1;
	if (need <= b->cap)
		return true;

	size_t cap = b->cap > 0 ? b->cap : 256;
	while (cap < need)
		cap *= 2;

	char *grown = realloc(b->buf, cap);
	if (grown == NULL)
		return false;

	b->buf = grown;
	b->cap = cap;
	return true;
}

static void ipc_buffv(ipc_buf_t *b, const char *fmt, va_list ap) {
	if (b->cap == 0 && !b->owned)
		return;

	if (b->owned) {
		va_list probe;
		va_copy(probe, ap);
		const int need = vsnprintf(NULL, 0, fmt, probe);
		va_end(probe);

		if (need < 0 || !ipc_buf_reserve(b, (size_t)need)) {
			b->truncated = true;
			return;
		}

		vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap);
		b->len += (size_t)need;
		return;
	}

	// one byte is reserved for the terminator
	size_t room = b->cap - b->len - 1;
	if (room == 0) {
		b->truncated = true;
		return;
	}

	int n = vsnprintf(b->buf + b->len, room + 1, fmt, ap);

	if (n < 0) {
		b->truncated = true;
		return;
	}
	if ((size_t)n > room) {
		b->len += room;
		b->truncated = true;
	} else {
		b->len += (size_t)n;
	}
}

void ipc_buff(ipc_buf_t * b, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	ipc_buffv(b, fmt, ap);
	va_end(ap);
}

void ipc_buff_sep(ipc_buf_t * b, const char *sep, const char *fmt, ...) {
	if (b->len > 0 && sep)
		ipc_buff(b, "%s", sep);

	va_list ap;
	va_start(ap, fmt);
	ipc_buffv(b, fmt, ap);
	va_end(ap);
}

void ipc_buf_send(ipc_args_t *a, ipc_buf_t *b) {
	if (b->truncated) {
		ipc_fail(a, "Reply did not fit in memory\n");
		ipc_buf_free(b);
		return;
	}

	send_success(a->fd, b->buf != NULL ? b->buf : "");
	ipc_buf_free(b);
}

void ipc_list_send(ipc_args_t *a, ipc_list_fn write) {
	size_t cap = DOORS_BUFSIZ;

	while (cap <= 64 * 1024 * 1024) {
		char *buf = malloc(cap);
		if (buf == NULL) {
			ipc_fail(a, "Memory allocation failed\n");
			return;
		}

		if (write(buf, cap)) {
			send_success(a->fd, buf);
			free(buf);
			return;
		}

		free(buf);
		cap *= 2;
	}

	ipc_fail(a, "Listing is too large to send\n");
}

static bool sub_matches(const ipc_sub_t *sub, const char *arg) {
	if (sub->match && sub->match(arg, sub))
		return true;

	if (sub->flag && streq(arg, sub->flag))
		return true;
	if (sub->lname && streq(arg, sub->lname))
		return true;

	for (const char *alias = sub->aliases; alias && *alias; alias += strlen(alias) + 1) {
		if (streq(arg, alias))
			return true;
	}
	return false;
}

void ipc_sub_usage(ipc_buf_t *b, const ipc_sub_t *subs) {
	for (const ipc_sub_t *s = subs; s->flag; s++) {
		if (s->usage)
			ipc_buff(b, "\n  %s", s->usage);
	}
}

void ipc_fail_unknown(ipc_args_t *a, const ipc_sub_t *subs) {
	IPC_REPLY_GROWING(b);

	const char *arg = ipc_peek(a);
	if (arg)
		ipc_buff(&b, "%s: unknown command \"%s\", expected one of:", a->cmd ? a->cmd : "ipc", arg);
	else
		ipc_buff(&b, "%s: missing command, expected one of:", a->cmd ? a->cmd : "ipc");
	ipc_sub_usage(&b, subs);
	ipc_buff(&b, "\n");
	send_failure(a->fd, b.buf != NULL ? b.buf : "");
	ipc_buf_free(&b);
}

bool ipc_sub_dispatch(ipc_args_t *a, const ipc_sub_t *subs) {
	const char *arg = ipc_peek(a);
	if (!arg)
		return false;

	for (const ipc_sub_t *s = subs; s->flag; s++) {
		if (!sub_matches(s, arg))
			continue;

		ipc_take(a);
		s->fn(a);
		return true;
	}
	return false;
}
