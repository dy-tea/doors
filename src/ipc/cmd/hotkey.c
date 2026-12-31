#include "config.h"
#include "ipc/args.h"
#include "ipc/registry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_keyboard.h>
#include <xkbcommon/xkbcommon.h>

static void keybind_key_name(const keybind_t *kb, char *buf, size_t size) {
	const char *pointer_name = parse_keycode_name(kb->keycode);
	if (pointer_name != NULL) {
		str_copy(buf, size, pointer_name);
		return;
	}

	if (kb->use_keycode) {
		snprintf(buf, size, "keycode_%u", kb->keycode);
		return;
	}

	xkb_keysym_get_name(kb->keysym, buf, size);
}

static void hotkey_list(ipc_args_t *a) {
	IPC_REPLY_GROWING(b);
	for (size_t i = 0; i < num_keybinds; i++) {
		keybind_t *kb = &keybinds[i];

		char mods[64] = {0};
		if (kb->modifiers & WLR_MODIFIER_LOGO)
			str_append_sep(mods, sizeof(mods), "+", "super");
		if (kb->modifiers & WLR_MODIFIER_ALT)
			str_append_sep(mods, sizeof(mods), "+", "alt");
		if (kb->modifiers & WLR_MODIFIER_CTRL)
			str_append_sep(mods, sizeof(mods), "+", "ctrl");
		if (kb->modifiers & WLR_MODIFIER_SHIFT)
			str_append_sep(mods, sizeof(mods), "+", "shift");

		char key_name[64] = {0};
		keybind_key_name(kb, key_name, sizeof(key_name));

		char action_buf[MAXLEN * 2 + 32];
		if (kb->submap_name)
			snprintf(action_buf, sizeof(action_buf), "%s [submap: %s]", kb->cmd ? kb->cmd : "",
				kb->submap_name);
		else
			snprintf(action_buf, sizeof(action_buf), "%s", kb->cmd ? kb->cmd : "");

		char flags_buf[64];
		bind_flags_text(kb->flags, flags_buf, sizeof(flags_buf));
		if (flags_buf[0]) {
			char flag_part[80];
			snprintf(flag_part, sizeof(flag_part), " [flags: %s]", flags_buf);
			str_append(action_buf, sizeof(action_buf), flag_part);
		}

		if (kb->description) {
			char desc_part[MAXLEN + 16];
			snprintf(desc_part, sizeof(desc_part), " [desc: %s]", kb->description);
			str_append(action_buf, sizeof(action_buf), desc_part);
		}

		ipc_buff(&b, "%zu\t%s\t%s\t%s\n", i, mods[0] ? mods : "(none)", key_name, action_buf);
	}
	ipc_buff(&b, "Total: %zu keybinds\n", num_keybinds);
	ipc_buf_send(a, &b);
}

// appends an argument to a command line, quoting it when it needs to survive
// being parsed back into arguments
static bool append_cmd_arg(char *cmd, size_t size, const char *arg) {
	if (!strpbrk(arg, " \t\"'\\"))
		return str_append_sep(cmd, size, " ", arg);

	char quoted[MAXLEN];
	size_t len = 0;
	quoted[len++] = '"';
	for (const char *p = arg; *p && len + 2 < sizeof(quoted); p++) {
		if (*p == '"' || *p == '\\')
			quoted[len++] = '\\';
		quoted[len++] = *p;
	}
	quoted[len++] = '"';
	quoted[len] = '\0';

	return str_append_sep(cmd, size, " ", quoted);
}

static void hotkey_add(ipc_args_t *a) {
	const char *spec;
	if (!ipc_need(a, "<modifiers+key>", &spec))
		return;

	uint32_t modifiers = 0;
	xkb_keysym_t keysym = XKB_KEY_NoSymbol;
	uint32_t keycode = 0;
	bool use_keycode = false;
	uint32_t flags = 0;

	const char *error = parse_hotkey_spec(spec, &modifiers, &keysym, &keycode, &use_keycode, &flags);
	if (error) {
		ipc_fail(a, "Invalid hotkey '%s': %s\n", spec, error);
		return;
	}

	if (flags & BINDF_CATCH_ALL) {
		ipc_fail(a, "Catch-all binds are only allowed inside a submap\n");
		return;
	}

	const char *command;
	if (!ipc_need(a, "<command>", &command))
		return;

	// the rest of the line is the external command to run
	char cmd[MAXLEN] = {0};
	str_copy(cmd, sizeof(cmd), command);
	ipc_foreach(a, rest) {
		if (!append_cmd_arg(cmd, sizeof(cmd), rest))
			break;
	}

	char submap_name[MAXLEN];
	const bind_kind_t kind = parse_bind_kind(cmd, submap_name);

	char description[MAXLEN];
	parse_bind_description(spec, description, sizeof(description));

	keybind_t *existing = keybind_conflict(modifiers, keysym, keycode, use_keycode, flags);
	if (existing != NULL) {
		ipc_fail(a, "Keybind conflict: \"%s\" is already bound\n",
			existing->cmd ? existing->cmd : "(no command)");
		return;
	}

	if (a->dry_run) {
		ipc_ok(a, "hotkey would be added\n");
		return;
	}

	add_keybind(modifiers, keysym, keycode, use_keycode, flags, kind,
		submap_name[0] ? submap_name : NULL, cmd, description[0] ? description : NULL);

	ipc_ok(a, "Hotkey added\n");
}

const ipc_sub_t hotkey_subs[] = {
	IPC_SUB("list", NULL, "hotkey list", hotkey_list),
	IPC_SUB("add", NULL, "hotkey add <modifiers+key>[flags] <command>", hotkey_add),
	IPC_SUB_END,
};

void ipc_cmd_hotkey(ipc_args_t *a) {
	const char *first = ipc_peek(a);
	if (first && streq(first, "list") && ipc_left(a) == 1) {
		ipc_take(a);
		hotkey_list(a);
		return;
	}

	if (first && streq(first, "add"))
		ipc_take(a);

	if (!ipc_peek(a)) {
		ipc_fail_unknown(a, hotkey_subs);
		return;
	}

	hotkey_add(a);
}
