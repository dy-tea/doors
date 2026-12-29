#include "client.h"
#include "ipc/ipc.h"
#include "macros.h"
#include "output/output.h"
#include "server.h"
#include "settings/settings.h"
#include "tree.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define IPC_MAX_MESSAGE (1 << 20)

static int ipc_socket_fd = -1;
static char socket_path[256];

struct wl_list subscriber_list = {
	&subscriber_list,
	&subscriber_list
};

void remove_subscriber(subscriber_t *sb);

static bool ipc_write_all(int fd, const void *data, size_t len) {
	const char *buf = data;
	size_t written = 0;

	while (written < len) {
		ssize_t n = write(fd, buf + written, len - written);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		written += (size_t)n;
	}

	return true;
}

static bool desktop_has_urgent(desktop_t *d) {
	if (d == NULL)
		return false;

	node_t **toplevels = NULL;
	int count = desktop_toplevels(d, &toplevels);
	if (toplevels == NULL)
		return false;

	bool found = false;
	for (int i = 0; i < count && !found; i++) {
		if (toplevels[i] != NULL && toplevels[i]->client != NULL && toplevels[i]->client->flags.urgent)
			found = true;
	}

	free(toplevels);
	return found;
}

int ipc_get_socket_fd(void) {
	return ipc_socket_fd;
}

static void send_response(int client_fd, bool success, const char *msg) {
	if (client_fd < 0) {
		if (!success)
			wlr_log(WLR_ERROR, "%s", msg ? msg : "");
		return;
	}

	char status = success ? '\0' : '\x01';
	wlr_log(WLR_DEBUG, "Sending response: %s", msg ? msg : "");
	ipc_write_all(client_fd, &status, 1);

	if (msg && *msg)
		ipc_write_all(client_fd, msg, strlen(msg));
}

void send_success(int client_fd, const char *msg) {
	send_response(client_fd, true, msg);
}

void send_failure(int client_fd, const char *msg) {
	send_response(client_fd, false, msg);
}

static char *ipc_read_message(int client_fd, size_t *msg_len) {
	const int fd_status = fcntl(client_fd, F_GETFL);
	size_t cap = DOORS_BUFSIZ;
	size_t used = 0;
	char *buf = malloc(cap);

	if (buf == NULL)
		return NULL;

	for (; ; ) {
		// one byte stays free for the terminator
		if (used + 1 >= cap) {
			if (cap >= IPC_MAX_MESSAGE) {
				wlr_log(WLR_ERROR, "IPC message is too long, closing the connection");
				free(buf);
				return NULL;
			}

			char *grown = realloc(buf, cap * 2);
			if (grown == NULL) {
				free(buf);
				return NULL;
			}

			buf = grown;
			cap *= 2;
		}

		ssize_t n = recv(client_fd, buf + used, cap - used - 1, 0);

		if (n > 0) {
			used += (size_t)n;
			buf[used] = '\0';

			// later reads must not wait for bytes the peer will not send
			if (fd_status != -1)
				fcntl(client_fd, F_SETFL, fd_status | O_NONBLOCK);
			continue;
		}

		if (n == 0)
			break; // the peer closed its write side
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			break; // nothing more is waiting

		free(buf);
		return NULL;
	}

	if (fd_status != -1)
		fcntl(client_fd, F_SETFL, fd_status);

	buf[used] = '\0';
	*msg_len = used;
	return buf;
}

void ipc_handle_incoming(int client_fd) {
	wlr_log(WLR_DEBUG, "Handling incoming connection");

	size_t len = 0;
	char *msg = ipc_read_message(client_fd, &len);
	if (msg == NULL) {
		wlr_log(WLR_DEBUG, "Failed to read the message, closing");
		close(client_fd);
		return;
	}

	wlr_log(WLR_DEBUG, "Received %zu bytes", len);

	if (len == 0 || !process_ipc_message(msg, (int)len, client_fd))
		close(client_fd);

	free(msg);
}

bool ipc_print_report(int fd) {
	char buf[DOORS_BUFSIZ];
	size_t offset = 0;

	output_t *m;
	wl_list_for_each(m, &mon_list, link) {
		char mon_flag = (server.focused_output == m) ? 'M' : 'm';
		offset = ipc_buf_append(buf, sizeof(buf), offset, "%c%s", mon_flag, m->name);

		desktop_t *d;
		wl_list_for_each(d, &m->desk_list, link) {
			char desk_flag;
			if (m->desk == d)
				desk_flag = d->focus ? 'O' : 'F';
			else
				desk_flag = d->focus ? 'o' : 'f';

			offset = ipc_buf_append(buf, sizeof(buf), offset, ":%c%s", desk_flag, d->name);
			if (desktop_has_urgent(d))
				offset = ipc_buf_append(buf, sizeof(buf), offset, ":U%s", d->name);
		}

		if (m->desk) {
			offset = ipc_buf_append(buf, sizeof(buf), offset, ":L%c", layout_to_char(m->desk->layout));

			if (m->desk->focus) {
				char state_char = client_state_to_char(m->desk->focus->client);

				offset = ipc_buf_append(buf, sizeof(buf), offset, ":T%c", state_char);

				int i = 0;
				char flags[6] = {0};
				if (m->desk->focus->sticky)
					flags[i++] = 'S';
				if (m->desk->focus->private_node)
					flags[i++] = 'P';
				if (m->desk->focus->locked)
					flags[i++] = 'L';
				if (m->desk->focus->marked)
					flags[i++] = 'M';
				if (m->desk->focus->hidden)
					flags[i++] = 'H';
				if (i > 0)
					offset = ipc_buf_append(buf, sizeof(buf), offset, ":G%s", flags);
			}
		}

		if (m->link.next != &mon_list)
			offset = ipc_buf_append(buf, sizeof(buf), offset, "%s", ":");
	}

	offset = ipc_buf_append(buf, sizeof(buf), offset, "%s", "\n");
	return ipc_write_all(fd, buf, offset);
}

void ipc_put_status(subscriber_mask_t mask, const char *fmt, ...) {
	subscriber_t *sb, *tmp;
	char buf[DOORS_BUFSIZ];
	size_t len = 0;

	if (fmt) {
		va_list args;
		va_start(args, fmt);
		int n = vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		if (n > 0)
			len = ((size_t)n < sizeof(buf)) ? (size_t)n : sizeof(buf) - 1;
	}

	wl_list_for_each_safe(sb, tmp, &subscriber_list, link) {
		if (sb->mask & mask) {
			if (sb->count > 0)
				sb->count--;

			bool ok = true;
			if (mask == SUB_MASK_REPORT) {
				ok = ipc_print_report(sb->client_fd);
			} else if (len > 0) {
				ok = ipc_write_all(sb->client_fd, buf, len);
			}

			if (!ok || sb->count == 0)
				remove_subscriber(sb);
		}
	}
}

void ipc_init(void) {
	ONCE();
	wl_list_init(&subscriber_list);

	struct sockaddr_un addr;
	socklen_t len;

	ipc_socket_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (ipc_socket_fd == -1) {
		wlr_log(WLR_ERROR, "Failed to create IPC socket");
		return;
	}

	fcntl(ipc_socket_fd, F_SETFD, FD_CLOEXEC);

	addr.sun_family = AF_UNIX;
	snprintf(socket_path, sizeof(socket_path), DOORS_SOCKET_PATH_TEMPLATE, getuid(), getpid());

	char *last_slash = strrchr(socket_path, '/');
	if (last_slash != NULL) {
		*last_slash = '\0';
		mkdir(socket_path, 0700);
		*last_slash = '/';
	}

	unlink(socket_path);

	size_t path_len = strlen(socket_path);
	if (path_len >= sizeof(addr.sun_path)) {
		wlr_log(WLR_ERROR, "Socket path too long");
		close(ipc_socket_fd);
		ipc_socket_fd = -1;
		return;
	}
	strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);
	addr.sun_path[sizeof(addr.sun_path) - 1] = '\0';

	len = sizeof(addr.sun_family) + path_len + 1;
	if (bind(ipc_socket_fd, (struct sockaddr *)&addr, len) == -1) {
		wlr_log(WLR_ERROR, "Failed to bind IPC socket: %s", socket_path);
		close(ipc_socket_fd);
		ipc_socket_fd = -1;
		return;
	}

	if (listen(ipc_socket_fd, SOMAXCONN) == -1) {
		wlr_log(WLR_ERROR, "Failed to listen on IPC socket");
		close(ipc_socket_fd);
		ipc_socket_fd = -1;
		return;
	}

	setenv(DOORS_SOCKET_ENV, socket_path, true);
	wlr_log(WLR_INFO, "IPC socket: %s", socket_path);
}

void ipc_fini(void) {
	ONCE();
	if (server.ipc_event_source) {
		wl_event_source_remove(server.ipc_event_source);
		server.ipc_event_source = NULL;
	}

	if (ipc_socket_fd != -1) {
		close(ipc_socket_fd);
		unlink(socket_path);
		ipc_socket_fd = -1;
	}

	subscriber_t *sb, *tmp;
	wl_list_for_each_safe(sb, tmp, &subscriber_list, link) {
		wl_list_remove(&sb->link);
		if (sb->event_source)
			wl_event_source_remove(sb->event_source);
		close(sb->client_fd);
		if (sb->fifo_path) {
			unlink(sb->fifo_path);
			free(sb->fifo_path);
		}
		free(sb);
	}
	wl_list_init(&subscriber_list);
}
