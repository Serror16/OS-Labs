#include "protocol.h"

#include <zmq.h>

#include <ctype.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

typedef struct Outgoing {
    Frames frames;
    struct Outgoing *next;
} Outgoing;

typedef struct {
    pthread_mutex_t mutex;
    Outgoing *head;
    Outgoing *tail;
    atomic_bool running;
} State;

typedef struct {
    State *state;
    const char *endpoint;
} NetworkArgs;

static void free_outgoing(Outgoing *item) {
    while (item) {
        Outgoing *next = item->next;
        wire_frames_free(&item->frames);
        free(item);
        item = next;
    }
}

static int enqueue(State *state, const Frame *parts, size_t count) {
    if (count == 0 || count > WIRE_MAX_FRAMES) return -1;
    Outgoing *item = calloc(1, sizeof(*item));
    if (!item) return -1;
    for (size_t i = 0; i < count; ++i) {
        if (wire_copy(&item->frames.items[i], &parts[i]) != 0) {
            free_outgoing(item);
            return -1;
        }
        ++item->frames.count;
    }
    if (pthread_mutex_lock(&state->mutex) != 0) {
        free_outgoing(item);
        return -1;
    }
    if (state->tail) state->tail->next = item;
    else state->head = item;
    state->tail = item;
    pthread_mutex_unlock(&state->mutex);
    return 0;
}

static Outgoing *take_outgoing(State *state) {
    pthread_mutex_lock(&state->mutex);
    Outgoing *items = state->head;
    state->head = NULL;
    state->tail = NULL;
    pthread_mutex_unlock(&state->mutex);
    return items;
}

static int send_pending(State *state, void *socket) {
    Outgoing *item = take_outgoing(state);
    while (item) {
        Outgoing *next = item->next;
        int rc = wire_send(socket, item->frames.items, item->frames.count);
        item->next = NULL;
        free_outgoing(item);
        if (rc != 0) {
            free_outgoing(next);
            return -1;
        }
        item = next;
    }
    return 0;
}

static void print_help(void) {
    puts("Commands:");
    puts("  send <login> <message>");
    puts("  schedule <login> <+seconds|YYYY-MM-DDTHH:MM:SS> <message>");
    puts("  help");
    puts("  quit");
}

static int digits(const char *text, int start, int count) {
    int number = 0;
    for (int i = 0; i < count; ++i) {
        char ch = text[start + i];
        if (ch < '0' || ch > '9') return -1;
        number = number * 10 + ch - '0';
    }
    return number;
}

static int delivery_time(const char *value, int64_t *result) {
    if (value[0] == '+') {
        Frame amount = wire_text(value + 1);
        int64_t seconds;
        if (!wire_parse_positive(&amount, &seconds) ||
            seconds < 1 || seconds > 31536000) return -1;
        *result = wire_now_ms() + seconds * 1000;
        return *result >= 0 ? 0 : -1;
    }
    if (strlen(value) != 19 || value[4] != '-' || value[7] != '-' ||
        value[10] != 'T' || value[13] != ':' || value[16] != ':') return -1;
    int year = digits(value, 0, 4), month = digits(value, 5, 2);
    int day = digits(value, 8, 2), hour = digits(value, 11, 2);
    int minute = digits(value, 14, 2), second = digits(value, 17, 2);
    if (year < 0 || month < 0 || day < 0 || hour < 0 || minute < 0 || second < 0)
        return -1;
    struct tm local = {0};
    local.tm_year = year - 1900;
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = second;
    local.tm_isdst = -1;
    time_t timestamp = mktime(&local);
    if (timestamp == (time_t)-1 || local.tm_year != year - 1900 ||
        local.tm_mon != month - 1 || local.tm_mday != day ||
        local.tm_hour != hour || local.tm_min != minute || local.tm_sec != second)
        return -1;
    *result = (int64_t)timestamp * 1000;
    return 0;
}

static void print_frame(const Frame *frame) {
    fwrite(frame->data, 1, frame->len, stdout);
}

static void *network_loop(void *argument) {
    NetworkArgs *args = argument;
    State *state = args->state;
    void *context = zmq_ctx_new();
    if (!context) {
        fprintf(stderr, "ZeroMQ context error\n");
        atomic_store(&state->running, false);
        return NULL;
    }
    void *socket = zmq_socket(context, ZMQ_DEALER);
    if (!socket) {
        fprintf(stderr, "ZeroMQ socket error\n");
        zmq_ctx_term(context);
        atomic_store(&state->running, false);
        return NULL;
    }
    int linger = 1000;
    if (zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof(linger)) == -1 ||
        zmq_connect(socket, args->endpoint) == -1) goto error;
    while (atomic_load(&state->running)) {
        if (send_pending(state, socket) != 0) goto error;
        zmq_pollitem_t item = {socket, 0, ZMQ_POLLIN, 0};
        if (zmq_poll(&item, 1, 50) == -1) goto error;
        if (!(item.revents & ZMQ_POLLIN)) continue;
        Frames frames;
        if (wire_receive(socket, &frames) != 0) goto error;
        if (frames.count == 5 && wire_equal(&frames.items[0], "MESSAGE")) {
            printf("\n[#");
            print_frame(&frames.items[1]);
            printf("] ");
            print_frame(&frames.items[2]);
            printf(": ");
            print_frame(&frames.items[4]);
            putchar('\n');
            fflush(stdout);
            Frame ack[] = {wire_text("ACK"), frames.items[1]};
            if (wire_send(socket, ack, 2) != 0) {
                wire_frames_free(&frames);
                goto error;
            }
        } else if (frames.count == 2 && wire_equal(&frames.items[0], "HELLO_OK")) {
            printf("Connected as ");
            print_frame(&frames.items[1]);
            putchar('\n');
            fflush(stdout);
        } else if (frames.count >= 2) {
            print_frame(&frames.items[0]);
            printf(": ");
            print_frame(&frames.items[1]);
            putchar('\n');
            fflush(stdout);
            if (wire_equal(&frames.items[0], "REPLACED"))
                atomic_store(&state->running, false);
        }
        wire_frames_free(&frames);
    }
    if (send_pending(state, socket) != 0) goto error;
    zmq_close(socket);
    zmq_ctx_term(context);
    return NULL;
error:
    fprintf(stderr, "Connection error: %s\n", zmq_strerror(zmq_errno()));
    atomic_store(&state->running, false);
    zmq_close(socket);
    zmq_ctx_term(context);
    return NULL;
}

static char *skip_spaces(char *text) {
    while (*text && isspace((unsigned char)*text)) ++text;
    return text;
}

static char *next_token(char **cursor) {
    char *start = skip_spaces(*cursor);
    char *end = start;
    while (*end && !isspace((unsigned char)*end)) ++end;
    if (*end) *end++ = '\0';
    *cursor = end;
    return start;
}

static int handle_command(char *line, State *state) {
    char *cursor = line;
    char *command = next_token(&cursor);
    if (!*command) return 1;
    if (strcmp(command, "quit") == 0 || strcmp(command, "exit") == 0) {
        Frame bye[] = {wire_text("BYE")};
        if (enqueue(state, bye, 1) != 0) return -1;
        return 0;
    }
    if (strcmp(command, "help") == 0) {
        print_help();
        return 1;
    }
    int scheduled = strcmp(command, "schedule") == 0;
    if (!scheduled && strcmp(command, "send") != 0) {
        puts("Unknown command. Type help.");
        return 1;
    }
    char *recipient = next_token(&cursor);
    char *when = scheduled ? next_token(&cursor) : NULL;
    char *body = skip_spaces(cursor);
    Frame recipient_frame = wire_text(recipient);
    size_t body_len = strlen(body);
    if (!wire_valid_login(&recipient_frame) || body_len == 0 || body_len > 4096 ||
        (scheduled && !*when)) {
        puts("Invalid recipient, time or message. Type help.");
        return 1;
    }
    if (!scheduled) {
        Frame parts[] = {wire_text("SEND"), recipient_frame, wire_text(body)};
        return enqueue(state, parts, 3) == 0 ? 1 : -1;
    }
    int64_t when_ms;
    if (delivery_time(when, &when_ms) != 0 || when_ms <= wire_now_ms()) {
        puts("Invalid time: use a future +seconds or YYYY-MM-DDTHH:MM:SS");
        return 1;
    }
    char time_text[32];
    snprintf(time_text, sizeof(time_text), "%" PRId64, when_ms);
    Frame parts[] = {wire_text("SCHEDULE"), recipient_frame,
                     wire_text(time_text), wire_text(body)};
    return enqueue(state, parts, 4) == 0 ? 1 : -1;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
    const char *endpoint = "tcp://127.0.0.1:5555";
    const char *login = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--connect") == 0 && i + 1 < argc)
            endpoint = argv[++i];
        else if (strcmp(argv[i], "--login") == 0 && i + 1 < argc)
            login = argv[++i];
        else {
            fprintf(stderr, "Usage: messenger_client [--connect tcp://host:5555] [--login name]\n");
            return 2;
        }
    }
    char login_input[128];
    if (!login) {
        printf("Login: ");
        fflush(stdout);
        if (!fgets(login_input, sizeof(login_input), stdin)) return 0;
        login_input[strcspn(login_input, "\r\n")] = '\0';
        login = login_input;
    }
    Frame login_frame = wire_text(login);
    if (!wire_valid_login(&login_frame)) {
        fprintf(stderr, "Login must contain 1-32 ASCII letters, digits or _\n");
        return 2;
    }

    State state = {0};
    if (pthread_mutex_init(&state.mutex, NULL) != 0) return 1;
    atomic_init(&state.running, true);
    Frame hello[] = {wire_text("HELLO"), login_frame};
    if (enqueue(&state, hello, 2) != 0) {
        pthread_mutex_destroy(&state.mutex);
        return 1;
    }
    NetworkArgs args = {&state, endpoint};
    pthread_t network;
    if (pthread_create(&network, NULL, network_loop, &args) != 0) {
        free_outgoing(take_outgoing(&state));
        pthread_mutex_destroy(&state.mutex);
        return 1;
    }
    print_help();
    char line[8192];
    int result = 0;
    while (atomic_load(&state.running) && fgets(line, sizeof(line), stdin)) {
        if (!strchr(line, '\n') && !feof(stdin)) {
            int ch;
            while ((ch = getchar()) != '\n' && ch != EOF) {}
            puts("Input line is too long.");
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';
        int command_result = handle_command(line, &state);
        if (command_result < 0) {
            fprintf(stderr, "Out of memory while queuing command\n");
            result = 1;
            break;
        }
        if (command_result == 0) break;
    }
    atomic_store(&state.running, false);
    pthread_join(network, NULL);
    free_outgoing(take_outgoing(&state));
    pthread_mutex_destroy(&state.mutex);
    return result;
}
