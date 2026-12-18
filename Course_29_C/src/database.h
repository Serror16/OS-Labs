#ifndef COURSE29_DATABASE_H
#define COURSE29_DATABASE_H

#include "protocol.h"

#include <sqlite3.h>

typedef struct {
    sqlite3 *handle;
} Database;

typedef struct Message {
    int64_t id;
    char *sender;
    char *body;
    size_t body_len;
    int64_t due_at_ms;
    struct Message *next;
} Message;

int database_open(Database *db, const char *path);
int database_close(Database *db);
int database_insert(Database *db, const char *sender, const char *recipient,
                    const Frame *body, int64_t due_at_ms, int64_t created_at_ms,
                    int64_t *id);
int database_due_for(Database *db, const char *recipient, int64_t now_ms,
                     Message **result);
int database_acknowledge(Database *db, int64_t id, const char *recipient,
                         int64_t now_ms);
void database_free_messages(Message *messages);

#endif
