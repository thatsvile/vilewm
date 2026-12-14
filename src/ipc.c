#define _GNU_SOURCE
#include "vile.h"

#include <errno.h>
#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/util/log.h>

struct ipc {
	struct server *server;
	int fd;
	struct wl_event_source *listener, *update;
	struct wl_list clients;
	char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
};

struct client {
	struct ipc *ipc;
	int fd;
	struct wl_event_source *source;
	struct wl_list link;
	bool watch;
	char command[128];
	size_t input, sent, length;
	char *reply;
};

static void client_close(struct client *client) {
	wl_event_source_remove(client->source);
	close(client->fd);
	wl_list_remove(&client->link);
	free(client->reply);
	free(client);
}

static void send_line(struct client *client, const char *line) {
	size_t length = strlen(line);
	if (client->reply || length > 1024 * 1024 ||
			!(client->reply = malloc(length + 1))) {
		client_close(client);
		return;
	}
	memcpy(client->reply, line, length);
	client->reply[length] = '\n';
	client->sent = 0;
	client->length = length + 1;
	wl_event_source_fd_update(client->source, WL_EVENT_WRITABLE);
}

static struct json_object *snapshot(struct server *server) {
	struct json_object *state = json_object_new_object();
	struct json_object *outputs = json_object_new_array();
	struct json_object *windows = json_object_new_array();
	struct output *active = active_output(server), *pointer = pointer_output(server), *output;
	json_object_object_add(state, "version", json_object_new_int(1));
	json_object_object_add(state, "dismiss_serial", json_object_new_uint64(server->dismiss_serial));
	json_object_object_add(state, "outputs", outputs);
	json_object_object_add(state, "windows", windows);
	json_object_object_add(state, "focused_output", active ? json_object_new_string(active->wlr->name) : NULL);
	json_object_object_add(state, "pointer_output", pointer ? json_object_new_string(pointer->wlr->name) : NULL);
	json_object_object_add(state, "focused_window", server->focused ? json_object_new_uint64(server->focused->id) : NULL);
	json_object_object_add(state, "keyboard_layer", server->layer_focus ?
		json_object_new_string(server->layer_focus->wlr->namespace) : NULL);
	wl_list_for_each(output, &server->outputs, link) {
		struct json_object *item = json_object_new_object();
		struct json_object *workspaces = json_object_new_array();
		json_object_object_add(item, "name", json_object_new_string(output->wlr->name));
		json_object_object_add(item, "workspaces", workspaces);
		struct json_object *area = json_object_new_array();
		json_object_array_add(area, json_object_new_int(output->usable.x));
		json_object_array_add(area, json_object_new_int(output->usable.y));
		json_object_array_add(area, json_object_new_int(output->usable.width));
		json_object_array_add(area, json_object_new_int(output->usable.height));
		json_object_object_add(item, "work_area", area);
		json_object_array_add(outputs, item);
		struct workspace *workspace;
		wl_list_for_each(workspace, &output->workspaces, link) {
			struct json_object *entry = json_object_new_object();
			json_object_object_add(entry, "id", json_object_new_uint64(workspace->id));
			json_object_object_add(entry, "active", json_object_new_boolean(workspace == output->workspace));
			json_object_object_add(entry, "selected_window", workspace->focused ?
				json_object_new_uint64(workspace->focused->id) : NULL);
			json_object_array_add(workspaces, entry);
		}
	}
	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!view->mapped) continue;
		struct json_object *item = json_object_new_object();
		json_object_object_add(item, "id", json_object_new_uint64(view->id));
		json_object_object_add(item, "workspace", view->workspace ? json_object_new_uint64(view->workspace->id) : NULL);
		json_object_object_add(item, "app_id", view_app_id(view) ? json_object_new_string(view_app_id(view)) : NULL);
		json_object_object_add(item, "title", view_title(view) ? json_object_new_string(view_title(view)) : NULL);
		pid_t pid = view->x11 ? view->x11->pid : 0;
		if (!view->x11) wl_client_get_credentials(wl_resource_get_client(view_surface(view)->resource),
			&pid, NULL, NULL);
		json_object_object_add(item, "pid", pid > 0 ? json_object_new_int(pid) : NULL);
		json_object_array_add(windows, item);
	}
	return state;
}

static bool activate(struct server *server, uint64_t id, bool window) {
	if (window) {
		struct view *view;
		wl_list_for_each(view, &server->views, link) {
			if (view->id != id || !view->mapped || !view->workspace) continue;
			if (!workspace_activate(view->output, view->workspace, NULL)) return false;
			focus_view(server, view);
			return true;
		}
		return false;
	}
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		struct workspace *workspace;
		wl_list_for_each(workspace, &output->workspaces, link) {
			if (workspace->id == id) return workspace_activate(output, workspace, NULL);
		}
	}
	return false;
}

static void command(struct client *client) {
	struct server *server = client->ipc->server;
	char *request = client->command;
	if (!strcmp(request, "state") || !strcmp(request, "watch")) {
		client->watch = !strcmp(request, "watch");
		struct json_object *state = snapshot(server);
		send_line(client, json_object_to_json_string_ext(state, JSON_C_TO_STRING_PLAIN));
		json_object_put(state);
		return;
	}
	bool window = !strncmp(request, "focus-window ", 13);
	if (window || !strncmp(request, "focus-workspace ", 16)) {
		char *number = request + (window ? 13 : 16), *end;
		errno = 0;
		uint64_t id = strtoull(number, &end, 10);
		if (*number >= '0' && *number <= '9' && !*end && !errno && id) {
			send_line(client, activate(server, id, window) ? "{\"ok\":true}" :
				"{\"ok\":false,\"error\":\"target unavailable\"}");
			return;
		}
	}
	send_line(client, "{\"ok\":false,\"error\":\"invalid command\"}");
}

static int client_event(int fd, uint32_t mask, void *data) {
	struct client *client = data;
	if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
		client_close(client);
		return 0;
	}
	if (mask & WL_EVENT_READABLE) {
		ssize_t bytes = recv(fd, client->command + client->input,
			sizeof(client->command) - client->input - 1, 0);
		if (bytes < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
		if (bytes <= 0) {
			client_close(client);
			return 0;
		}
		client->input += bytes;
		char *line = memchr(client->command, '\n', client->input);
		if (line && !memchr(client->command, 0, client->input)) {
			*line = 0;
			command(client);
		} else if (line || client->input == sizeof(client->command) - 1) {
			send_line(client, "{\"ok\":false,\"error\":\"invalid command\"}");
		}
		return 0;
	}
	if (mask & WL_EVENT_WRITABLE) {
		ssize_t bytes = send(fd, client->reply + client->sent, client->length - client->sent, MSG_NOSIGNAL);
		if (bytes < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
		if (bytes <= 0) {
			client_close(client);
			return 0;
		}
		client->sent += bytes;
		if (client->sent < client->length) return 0;
		if (!client->watch) {
			client_close(client);
			return 0;
		}
		free(client->reply);
		client->reply = NULL;
		wl_event_source_fd_update(client->source, 0);
	}
	return 0;
}

static int accept_client(int fd, uint32_t mask, void *data) {
	struct ipc *ipc = data;
	if (!(mask & WL_EVENT_READABLE)) return 0;
	int peer = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (peer < 0) return 0;
	struct ucred cred;
	socklen_t length = sizeof(cred);
	if (wl_list_length(&ipc->clients) >= 32 ||
			getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &cred, &length) < 0 || cred.uid != getuid()) {
		close(peer);
		return 0;
	}
	struct client *client = calloc(1, sizeof(*client));
	if (!client) {
		close(peer);
		return 0;
	}
	client->fd = peer;
	client->ipc = ipc;
	client->source = wl_event_loop_add_fd(wl_display_get_event_loop(ipc->server->display),
		peer, WL_EVENT_READABLE, client_event, client);
	if (!client->source) {
		close(peer);
		free(client);
		return 0;
	}
	wl_list_insert(&ipc->clients, &client->link);
	return 0;
}

static void publish(void *data) {
	struct ipc *ipc = data;
	ipc->update = NULL;
	struct json_object *state = snapshot(ipc->server);
	const char *line = json_object_to_json_string_ext(state, JSON_C_TO_STRING_PLAIN);
	struct client *client, *next;
	wl_list_for_each_safe(client, next, &ipc->clients, link) {
		if (client->watch) {
			/* A snapshot waiting to be written can be superseded atomically. */
			if (client->reply && !client->sent) {
				free(client->reply);
				client->reply = NULL;
			}
			send_line(client, line);
		}
	}
	json_object_put(state);
}

void ipc_changed(struct server *server) {
	struct ipc *ipc = server->ipc;
	if (ipc && !ipc->update && !wl_list_empty(&ipc->clients)) {
		ipc->update = wl_event_loop_add_idle(wl_display_get_event_loop(server->display), publish, ipc);
	}
}

void ipc_init(struct server *server, const char *wayland_socket) {
	struct sockaddr_un address = {.sun_family = AF_UNIX};
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (!runtime) return;
	int length = snprintf(address.sun_path, sizeof(address.sun_path),
		"%s/%s.vilewm.sock", runtime, wayland_socket);
	if (length < 0 || (size_t)length >= sizeof(address.sun_path)) {
		wlr_log(WLR_ERROR, "%s", "VileWM IPC socket path is too long");
		return;
	}
	struct ipc *ipc = calloc(1, sizeof(*ipc));
	if (!ipc) return;
	ipc->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (ipc->fd < 0) goto fail;
	/* The matching Wayland Display lock is held until IPC cleanup. */
	struct stat old;
	if (lstat(address.sun_path, &old) == 0 && S_ISSOCK(old.st_mode) && old.st_uid == getuid())
		unlink(address.sun_path);
	mode_t previous = umask(0077);
	int result = bind(ipc->fd, (struct sockaddr *)&address, sizeof(address));
	umask(previous);
	if (result < 0) goto fail;
	strcpy(ipc->path, address.sun_path);
	if (listen(ipc->fd, 16) < 0) goto fail;
	ipc->server = server;
	wl_list_init(&ipc->clients);
	ipc->listener = wl_event_loop_add_fd(wl_display_get_event_loop(server->display),
		ipc->fd, WL_EVENT_READABLE, accept_client, ipc);
	if (!ipc->listener) goto fail;
	server->ipc = ipc;
	setenv("VILEWM_SOCKET", ipc->path, 1);
	wlr_log(WLR_INFO, "VileWM IPC listening on %s", ipc->path);
	return;

fail:
	wlr_log_errno(WLR_ERROR, "%s", "Cannot start VileWM IPC");
	if (*ipc->path) unlink(ipc->path);
	if (ipc->fd >= 0) close(ipc->fd);
	free(ipc);
}

void ipc_finish(struct server *server) {
	struct ipc *ipc = server->ipc;
	if (!ipc) return;
	server->ipc = NULL;
	if (ipc->update) wl_event_source_remove(ipc->update);
	struct client *client, *next;
	wl_list_for_each_safe(client, next, &ipc->clients, link) client_close(client);
	wl_event_source_remove(ipc->listener);
	close(ipc->fd);
	unlink(ipc->path);
	free(ipc);
}
