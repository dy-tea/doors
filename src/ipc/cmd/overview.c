#include "ipc/args.h"
#include "ipc/helpers.h"
#include "ipc/registry.h"
#include "overview.h"

static void overview_cmd_open(ipc_args_t *a) {
	if (a->dry_run) {
		ipc_ok(a, "overview would open\n");
		return;
	}
	if (overview_open())
		ipc_ok(a, "overview open\n");
	else
		ipc_fail(a, "No focused desktop\n");
}

static void overview_cmd_close(ipc_args_t *a) {
	if (a->dry_run) {
		ipc_ok(a, "overview would close\n");
		return;
	}
	if (overview_close())
		ipc_ok(a, "overview closed\n");
	else
		ipc_ok(a, "overview already closed\n");
}

static void overview_cmd_toggle(ipc_args_t *a) {
	if (a->dry_run) {
		ipc_ok(a, "overview would toggle\n");
		return;
	}
	overview_toggle();
	ipc_okf(a, "overview %s\n", overview_is_open() ? "open" : "closed");
}

static void overview_cmd_status(ipc_args_t *a) {
	IPC_REPLY_GROWING(b);
	ipc_buff(&b, "{\"open\": %s, \"progress\": %.3f, \"zoom\": %.3f, \"rows\": %zu, \"output\": ",
		overview_is_open() ? "true" : "false", overview_get_progress(), overview_get_zoom(),
		overview_get_row_count());
	const char *name = overview_get_output_name();
	if (name != NULL && name[0] != '\0')
		ipc_json_string(&b, name);
	else
		ipc_buff(&b, "null");
	ipc_buff(&b, "}\n");
	ipc_buf_send(a, &b);
}

const ipc_sub_t overview_subs[] = {
	IPC_SUB("open", NULL, "overview open", overview_cmd_open),
	IPC_SUB("close", NULL, "overview close", overview_cmd_close),
	IPC_SUB("toggle", NULL, "overview toggle", overview_cmd_toggle),
	IPC_SUB("status", NULL, "overview status", overview_cmd_status),
	IPC_SUB_END,
};

void ipc_cmd_overview(ipc_args_t *a) {
	if (!ipc_sub_dispatch(a, overview_subs))
		ipc_fail_unknown(a, overview_subs);
}
