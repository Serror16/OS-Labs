#ifndef COURSE29_PROTOCOL_H
#define COURSE29_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WIRE_MAX_FRAMES 8
#define WIRE_MAX_FRAME_SIZE 65536

typedef struct {
    char *data;
    size_t len;
} Frame;

typedef struct {
    Frame items[WIRE_MAX_FRAMES];
    size_t count;
} Frames;

Frame wire_text(const char *text);
bool wire_equal(const Frame *frame, const char *text);
int wire_copy(Frame *dest, const Frame *source);
void wire_frames_free(Frames *frames);
int wire_send(void *socket, const Frame *frames, size_t count);
int wire_receive(void *socket, Frames *frames);
int64_t wire_now_ms(void);
bool wire_valid_login(const Frame *frame);
bool wire_parse_positive(const Frame *frame, int64_t *result);

#endif
