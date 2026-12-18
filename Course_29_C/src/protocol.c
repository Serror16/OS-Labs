#include "protocol.h"

#include <zmq.h>

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

Frame wire_text(const char *text) {
    Frame frame = {(char *)text, strlen(text)};
    return frame;
}

bool wire_equal(const Frame *frame, const char *text) {
    size_t len = strlen(text);
    return frame->len == len && memcmp(frame->data, text, len) == 0;
}

int wire_copy(Frame *dest, const Frame *source) {
    dest->data = malloc(source->len + 1);
    if (!dest->data) return -1;
    memcpy(dest->data, source->data, source->len);
    dest->data[source->len] = '\0';
    dest->len = source->len;
    return 0;
}

void wire_frames_free(Frames *frames) {
    for (size_t i = 0; i < frames->count; ++i) free(frames->items[i].data);
    frames->count = 0;
}

int wire_send(void *socket, const Frame *frames, size_t count) {
    if (count == 0 || count > WIRE_MAX_FRAMES) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        int flags = i + 1 < count ? ZMQ_SNDMORE : 0;
        if (zmq_send(socket, frames[i].data, frames[i].len, flags) == -1) return -1;
    }
    return 0;
}

int wire_receive(void *socket, Frames *frames) {
    frames->count = 0;
    for (;;) {
        zmq_msg_t message;
        if (zmq_msg_init(&message) == -1) goto fail;
        if (zmq_msg_recv(&message, socket, 0) == -1) {
            zmq_msg_close(&message);
            goto fail;
        }
        size_t size = zmq_msg_size(&message);
        if (size > WIRE_MAX_FRAME_SIZE || frames->count == WIRE_MAX_FRAMES) {
            zmq_msg_close(&message);
            errno = EMSGSIZE;
            goto fail;
        }
        Frame *frame = &frames->items[frames->count];
        frame->data = malloc(size + 1);
        if (!frame->data) {
            zmq_msg_close(&message);
            goto fail;
        }
        memcpy(frame->data, zmq_msg_data(&message), size);
        frame->data[size] = '\0';
        frame->len = size;
        ++frames->count;
        int more = zmq_msg_more(&message);
        zmq_msg_close(&message);
        if (!more) return 0;
    }
fail:
    wire_frames_free(frames);
    return -1;
}

int64_t wire_now_ms(void) {
    struct timespec now;
    if (timespec_get(&now, TIME_UTC) != TIME_UTC) return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

bool wire_valid_login(const Frame *frame) {
    if (frame->len == 0 || frame->len > 32) return false;
    for (size_t i = 0; i < frame->len; ++i) {
        unsigned char ch = (unsigned char)frame->data[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_')) return false;
    }
    return true;
}

bool wire_parse_positive(const Frame *frame, int64_t *result) {
    if (frame->len == 0) return false;
    int64_t value = 0;
    for (size_t i = 0; i < frame->len; ++i) {
        char ch = frame->data[i];
        if (ch < '0' || ch > '9') return false;
        int digit = ch - '0';
        if (value > (INT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *result = value;
    return true;
}
