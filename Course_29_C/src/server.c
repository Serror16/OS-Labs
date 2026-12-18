#include "database.h"
#include "protocol.h"

#include <zmq.h>

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct SentId {
    int64_t value;
    struct SentId *next;
} SentId;

typedef struct Session {
    Frame route;
    char login[33];
    SentId *sent_ids;
    struct Session *next;
} Session;

typedef struct {
    Database database;
    void *context;
    void *socket;
    Session *sessions;
} Server;

static volatile sig_atomic_t running = 1;

static void stop_server(int signal_number) {
    (void)signal_number;
    running = 0;
}

static void free_sent_ids(SentId *ids) {
    while (ids) {
        SentId *next = ids->next;
        free(ids);
        ids = next;
    }
}

static void free_session(Session *session) {
    free(session->route.data);
    free_sent_ids(session->sent_ids);
    free(session);
}

static int same_route(const Frame *left, const Frame *right) {
    return left->len == right->len && memcmp(left->data, right->data, left->len) == 0;
}

static Session *find_route(Server *server, const Frame *route) {
    for (Session *session = server->sessions; session; session = session->next)
        if (same_route(&session->route, route)) return session;
    return NULL;
}

static Session *find_login(Server *server, const char *login) {
    for (Session *session = server->sessions; session; session = session->next)
        if (strcmp(session->login, login) == 0) return session;
    return NULL;
}

static void remove_route(Server *server, const Frame *route) {
    Session **cursor = &server->sessions;
    while (*cursor) {
        if (same_route(&(*cursor)->route, route)) {
            Session *removed = *cursor;
            *cursor = removed->next;
            free_session(removed);
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static int add_session(Server *server, const Frame *route, const Frame *login) {
    Session *session = calloc(1, sizeof(*session));
    if (!session) return -1;
    if (wire_copy(&session->route, route) != 0) {
        free(session);
        return -1;
    }
    memcpy(session->login, login->data, login->len);
    session->login[login->len] = '\0';
    session->next = server->sessions;
    server->sessions = session;
    return 0;
}

static int id_was_sent(const Session *session, int64_t id) {
    for (const SentId *item = session->sent_ids; item; item = item->next)
        if (item->value == id) return 1;
    return 0;
}

static int remember_id(Session *session, int64_t id) {
    SentId *item = malloc(sizeof(*item));
    if (!item) return -1;
    item->value = id;
    item->next = session->sent_ids;
    session->sent_ids = item;
    return 0;
}

static void forget_id(Session *session, int64_t id) {
    SentId **cursor = &session->sent_ids;
    while (*cursor) {
        if ((*cursor)->value == id) {
            SentId *removed = *cursor;
            *cursor = removed->next;
            free(removed);
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static int reply(Server *server, const Frame *route, const Frame *parts, size_t count) {
    Frame frames[WIRE_MAX_FRAMES];
    if (count + 1 > WIRE_MAX_FRAMES) return -1;
    frames[0] = *route;
    for (size_t i = 0; i < count; ++i) frames[i + 1] = parts[i];
    return wire_send(server->socket, frames, count + 1);
}

static int reply_text(Server *server, const Frame *route, const char *kind, const char *text) {
    Frame parts[] = {wire_text(kind), wire_text(text)};
    return reply(server, route, parts, 2);
}

static int handle(Server *server, const Frames *frames) {
    if (frames->count < 2) return 0;
    const Frame *route = &frames->items[0];
    const Frame *type = &frames->items[1];

    if (wire_equal(type, "HELLO")) {
        if (frames->count != 3 || !wire_valid_login(&frames->items[2]))
            return reply_text(server, route, "ERROR", "Login must contain 1-32 ASCII letters, digits or _");
        const Frame *login = &frames->items[2];
        remove_route(server, route);
        Session *prior = find_login(server, login->data);
        if (prior) {
            if (reply_text(server, &prior->route, "REPLACED", "Another client used this login") != 0)
                return -1;
            remove_route(server, &prior->route);
        }
        if (add_session(server, route, login) != 0) return -1;
        if (reply_text(server, route, "HELLO_OK", login->data) != 0) return -1;
        printf("Login: %s\n", login->data);
        fflush(stdout);
        return 0;
    }

    Session *session = find_route(server, route);
    if (!session) return reply_text(server, route, "ERROR", "Log in first");

    if (wire_equal(type, "BYE")) {
        if (reply_text(server, route, "OK", "Disconnected") != 0) return -1;
        remove_route(server, route);
        return 0;
    }

    if (wire_equal(type, "ACK")) {
        int64_t id;
        if (frames->count != 3 || !wire_parse_positive(&frames->items[2], &id))
            return reply_text(server, route, "ERROR", "Invalid message ID");
        if (database_acknowledge(&server->database, id, session->login, wire_now_ms()) != 0)
            return -1;
        forget_id(session, id);
        return 0;
    }

    int scheduled = wire_equal(type, "SCHEDULE");
    if (!scheduled && !wire_equal(type, "SEND"))
        return reply_text(server, route, "ERROR", "Unknown command");
    if (frames->count != (scheduled ? 5u : 4u))
        return reply_text(server, route, "ERROR", "Invalid recipient or message (1-4096 bytes)");
    const Frame *recipient = &frames->items[2];
    const Frame *body = &frames->items[scheduled ? 4 : 3];
    if (!wire_valid_login(recipient) || body->len == 0 || body->len > 4096)
        return reply_text(server, route, "ERROR", "Invalid recipient or message (1-4096 bytes)");

    int64_t now = wire_now_ms();
    if (now < 0) return -1;
    int64_t due = now;
    if (scheduled) {
        if (!wire_parse_positive(&frames->items[3], &due))
            return reply_text(server, route, "ERROR", "Invalid delivery time");
        if (due <= now)
            return reply_text(server, route, "ERROR", "Delivery time must be in the future");
    }
    int64_t id;
    if (database_insert(&server->database, session->login, recipient->data,
                        body, due, now, &id) != 0) return -1;
    char answer[64];
    snprintf(answer, sizeof(answer), "Saved message #%" PRId64, id);
    return reply_text(server, route, "OK", answer);
}

static int dispatch_due(Server *server) {
    int64_t now = wire_now_ms();
    if (now < 0) return -1;
    for (Session *session = server->sessions; session; session = session->next) {
        Message *messages = NULL;
        if (database_due_for(&server->database, session->login, now, &messages) != 0)
            return -1;
        for (Message *message = messages; message; message = message->next) {
            if (id_was_sent(session, message->id)) continue;
            if (remember_id(session, message->id) != 0) {
                database_free_messages(messages);
                return -1;
            }
            char id_text[32], due_text[32];
            snprintf(id_text, sizeof(id_text), "%" PRId64, message->id);
            snprintf(due_text, sizeof(due_text), "%" PRId64, message->due_at_ms);
            Frame parts[] = {wire_text("MESSAGE"), wire_text(id_text),
                             wire_text(message->sender), wire_text(due_text),
                             {message->body, message->body_len}};
            if (reply(server, &session->route, parts, 5) != 0) {
                database_free_messages(messages);
                return -1;
            }
        }
        database_free_messages(messages);
    }
    return 0;
}

static int destroy_server(Server *server) {
    while (server->sessions) {
        Session *next = server->sessions->next;
        free_session(server->sessions);
        server->sessions = next;
    }
    if (server->socket) zmq_close(server->socket);
    if (server->context) zmq_ctx_term(server->context);
    return database_close(&server->database);
}

static int init_server(Server *server, const char *endpoint, const char *path) {
    memset(server, 0, sizeof(*server));
    if (database_open(&server->database, path) != 0) return -1;
    server->context = zmq_ctx_new();
    if (!server->context) goto fail;
    server->socket = zmq_socket(server->context, ZMQ_ROUTER);
    if (!server->socket) goto fail;
    int linger = 0;
    if (zmq_setsockopt(server->socket, ZMQ_LINGER, &linger, sizeof(linger)) == -1 ||
        zmq_bind(server->socket, endpoint) == -1) goto fail;
    printf("Server listening at %s\n", endpoint);
    fflush(stdout);
    return 0;
fail:
    fprintf(stderr, "ZeroMQ: %s\n", zmq_strerror(zmq_errno()));
    (void)destroy_server(server);
    return -1;
}

static int run_server(Server *server) {
    while (running) {
        zmq_pollitem_t item = {server->socket, 0, ZMQ_POLLIN, 0};
        int rc = zmq_poll(&item, 1, 100);
        if (rc == -1) {
            if (!running && zmq_errno() == EINTR) break;
            fprintf(stderr, "zmq_poll: %s\n", zmq_strerror(zmq_errno()));
            return -1;
        }
        if (item.revents & ZMQ_POLLIN) {
            Frames frames;
            if (wire_receive(server->socket, &frames) != 0) {
                fprintf(stderr, "zmq receive: %s\n", zmq_strerror(zmq_errno()));
                return -1;
            }
            rc = handle(server, &frames);
            wire_frames_free(&frames);
            if (rc != 0) return -1;
        }
        if (dispatch_due(server) != 0) return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *endpoint = "tcp://127.0.0.1:5555";
    const char *path = "messages.sqlite3";
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) endpoint = argv[++i];
        else if (strcmp(argv[i], "--db") == 0 && i + 1 < argc) path = argv[++i];
        else {
            fprintf(stderr, "Usage: messenger_server [--bind tcp://*:5555] [--db path]\n");
            return 2;
        }
    }
    if (!path[0] || strcmp(path, ":memory:") == 0 || strncmp(path, "file:", 5) == 0) {
        fprintf(stderr, "--db must name a persistent SQLite file, not memory or a URI\n");
        return 2;
    }
    signal(SIGINT, stop_server);
    signal(SIGTERM, stop_server);
    Server server;
    if (init_server(&server, endpoint, path) != 0) return 1;
    int result = run_server(&server);
    int close_result = destroy_server(&server);
    return result == 0 && close_result == 0 ? 0 : 1;
}
