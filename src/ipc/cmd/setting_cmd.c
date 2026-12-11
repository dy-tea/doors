#include "setting_cmd.h"
#include "str.h"
#include <stdlib.h>
#include <string.h>

static size_t command_count(const command_t *commands) {
	size_t count = 0;
	if (commands != NULL) {
		for (const command_t *c = commands; c->name != NULL; c++)
			count++;
	}
	return count;
}

static size_t setting_capacity(const setting_t *s) {
	return s->type == SETTING_STR && s->size > 512 ? s->size : 512;
}

// <cmd> -l
static void list_all(ipc_args_t *a, const ipc_setting_ops_t *ops) {
	IPC_REPLY_GROWING(b);

	for (size_t i = 0; i < ops->count(); i++) {
		setting_target_t impl;
		if (!ops->target((uint32_t)i, &impl))
			continue;

		const size_t commands = command_count(impl.commands);
		ipc_buff(&b, "%-16s %zu %s, %zu %s\n", impl.name, impl.settings_count,
			impl.settings_count == 1 ? "setting" : "settings", commands,
			commands == 1 ? "command" : "commands");
	}

	ipc_buf_send(a, &b);
}

// <cmd> <name> reset [<setting>...]
static void reset(ipc_args_t *a, const ipc_setting_ops_t *ops, const uint32_t id,
		const setting_target_t *impl) {
	const bool named = ipc_left(a) > 0;
	const setting_t **targets = NULL;
	size_t total = 0;
	char *dflt = NULL, *before = NULL;
	ipc_buf_t detail;
	ipc_buf_growable(&detail);
	size_t changed = 0;
	bool impl_state = false;

	if (named) {
		targets = calloc((size_t)ipc_left(a), sizeof(*targets));
		if (targets == NULL) {
			ipc_fail(a, "Out of memory\n");
			goto out;
		}

		ipc_foreach(a, arg) {
			const setting_t *s = ops->setting_find(id, arg);
			if (s == NULL) {
				if (ops->command_find(id, arg) != NULL)
					ipc_fail(a, "\"%s\" is a command, not a setting; \"%s %s reset\" "
						"restores its default\n", arg, ops->cmd, impl->name);
				else
					ipc_fail(a, "Unknown setting \"%s\" for %s \"%s\"\n", arg, ops->cmd, impl->name);
				goto out;
			}

			targets[total++] = s;
		}
	} else {
		if (impl->settings_count == 0 && impl->reset == NULL) {
			ipc_okf(a, "%s has no settings to reset\n", impl->name);
			goto out;
		}

		total = impl->settings_count;
	}

	size_t cap = 512;
	for (size_t i = 0; i < total; i++) {
		const setting_t *s = named ? targets[i] : &impl->settings[i];
		if (setting_capacity(s) > cap)
			cap = setting_capacity(s);
	}

	dflt = calloc(1, cap);
	before = calloc(1, cap);
	if (dflt == NULL || before == NULL) {
		ipc_fail(a, "Out of memory\n");
		goto out;
	}

	for (size_t i = 0; i < total; i++) {
		const setting_t *s = named ? targets[i] : &impl->settings[i];

		if (!ops->setting_default(id, s->name, dflt, cap)) {
			ipc_fail(a, "%s: no recorded default\n", s->name);
			goto out;
		}
		str_rtrim(dflt);

		setting_format(s, before, cap);
		str_rtrim(before);

		const bool same = streq(before, dflt);
		if (!same) {
			char err[256];
			if (!ops->setting_reset(id, s->name, err, sizeof(err), a->dry_run)) {
				ipc_fail(a, "%s", err);
				goto out;
			}
			changed++;
		}

		if (!named && same)
			continue;

		if (same)
			ipc_buff(&detail, "  %s %s (unchanged)\n", s->name, dflt);
		else
			ipc_buff(&detail, "  %s %s -> %s\n", s->name, before, dflt);
	}

	impl_state = !named && !a->dry_run && impl->reset != NULL;
	if (impl_state)
		impl->reset();

	IPC_REPLY_GROWING(b);

	if (changed == 0 && !impl_state) {
		ipc_buff(&b, "no change: %zu %s already at %s default\n", total,
			total == 1 ? "setting" : "settings", total == 1 ? "its" : "their");
	} else {
		ipc_buff(&b, "%s %zu of %zu %s to %s\n", a->dry_run ? "would reset" : "reset", changed, total,
			total == 1 ? "setting" : "settings", total == 1 ? "its default" : "their defaults");
	}

	ipc_buff(&b, "%s", detail.buf != NULL ? detail.buf : "");
	if (impl_state)
		ipc_buff(&b, "  %s state reset\n", ops->cmd);

	if (detail.truncated) {
		ipc_buf_free(&b);
		ipc_fail(a, "Out of memory\n");
		goto out;
	}

	ipc_buf_send(a, &b);

out:
	ipc_buf_free(&detail);
	free(dflt);
	free(before);
	free(targets);
}

// <cmd> <name> -l
static void list_one(ipc_args_t *a, const ipc_setting_ops_t *ops, const setting_target_t *impl) {
	IPC_REPLY_GROWING(b);
	bool ok = true;

	ipc_buff(&b, "%s settings:\n", impl->name);
	for (size_t i = 0; i < impl->settings_count; i++) {
		const setting_t *s = &impl->settings[i];
		const size_t cap = setting_capacity(s);

		char *value = calloc(1, cap), *range = calloc(1, cap);
		if (value == NULL || range == NULL) {
			ok = false;
		} else {
			setting_format(s, value, cap);
			str_rtrim(value);
			setting_range(s, range, cap);

			ipc_buff(&b, "  %-28s %-7s %-22s %s\n", s->name, setting_type_name(s->type), value, range);
		}

		free(value);
		free(range);

		if (!ok)
			break;
	}

	if (!ok) {
		ipc_buf_free(&b);
		ipc_fail(a, "Out of memory\n");
		return;
	}

	ipc_buff(&b, "%s commands:\n", impl->name);
	ipc_buff(&b, "  %s %s reset [<setting>...]\n", ops->cmd, impl->name);
	if (impl->commands != NULL) {
		for (const command_t *c = impl->commands; c->name != NULL; c++)
			ipc_buff(&b, "  %s\n", c->usage != NULL ? c->usage : c->name);
	}

	ipc_buf_send(a, &b);
}

static bool by_name(ipc_args_t *a, const ipc_setting_ops_t *ops, const char *name, uint32_t *out) {
	if (!ops->find_by_name(name, out)) {
		ipc_fail(a, "Unknown %s \"%s\", try \"%s -l\"\n", ops->cmd, name, ops->cmd);
		return false;
	}
	return true;
}

// runs `<cmd> <name> ...`
void ipc_setting_run(ipc_args_t *a, const ipc_setting_ops_t *ops, const char *name) {
	uint32_t id;
	if (!by_name(a, ops, name, &id))
		return;

	setting_target_t impl;
	if (!ops->target(id, &impl)) {
		ipc_fail(a, "Unknown %s \"%s\"\n", ops->cmd, name);
		return;
	}

	const char *what = ipc_peek(a);
	if (what == NULL || streq(what, "-l") || streq(what, "--list")) {
		if (what != NULL)
			ipc_take(a);

		list_one(a, ops, &impl);
		return;
	}

	const setting_t *s = ops->setting_find(id, what);
	if (s != NULL) {
		ipc_take(a);

		if (ipc_peek(a) == NULL) {
			const size_t cap = setting_capacity(s);
			char *buf = calloc(1, cap);
			if (buf == NULL) {
				ipc_fail(a, "Out of memory\n");
				return;
			}

			setting_format(s, buf, cap);

			const size_t len = strlen(buf);
			if (len > 0 && buf[len - 1] != '\n' && len + 2 < cap) {
				buf[len] = '\n';
				buf[len + 1] = '\0';
			}

			ipc_ok(a, buf);
			free(buf);
			return;
		}

		const char *value = ipc_take(a);
		char err[256];
		if (!setting_apply(s, value, err, sizeof(err), a->dry_run)) {
			ipc_fail(a, "%s", err);
			return;
		}

		ipc_okf(a, "%s %s\n", s->name, a->dry_run ? "would be set" : "set");
		return;
	}

	if (streq(what, "reset") || streq(what, "-r") || streq(what, "--reset")) {
		ipc_take(a);
		reset(a, ops, id, &impl);
		return;
	}

	const command_t *c = ops->command_find(id, what);
	if (c != NULL) {
		ipc_take(a);

		if (a->dry_run) {
			ipc_fail(a, "--dry-run is not supported by \"%s\"\n", what);
			return;
		}

		c->run(a);
		return;
	}

	ipc_fail(a, "Unknown setting or command \"%s\" for %s \"%s\", try \"%s %s -l\"\n", what, ops->cmd,
		impl.name, ops->cmd, impl.name);
}

void ipc_setting_cmd(ipc_args_t *a, const ipc_setting_ops_t *ops) {
	const char *name = ipc_peek(a);
	if (name == NULL) {
		ipc_fail(a, "Missing %s name, see \"%s -l\"\n", ops->cmd, ops->cmd);
		return;
	}

	if (streq(name, "-l") || streq(name, "--list")) {
		ipc_take(a);

		const char *only = ipc_peek(a);
		if (only == NULL) {
			list_all(a, ops);
			return;
		}

		ipc_take(a);
		uint32_t id;
		if (by_name(a, ops, only, &id)) {
			setting_target_t impl;
			if (ops->target(id, &impl))
				list_one(a, ops, &impl);
		}
		return;
	}

	ipc_take(a);
	ipc_setting_run(a, ops, name);
}
