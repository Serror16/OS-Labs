#include "database.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int prepare(Database *db, sqlite3_stmt **statement, const char *sql) {
    if (sqlite3_prepare_v2(db->handle, sql, -1, statement, NULL) != SQLITE_OK) {
        fprintf(stderr, "SQLite: %s\n", sqlite3_errmsg(db->handle));
        return -1;
    }
    return 0;
}

static int finalize_checked(Database *db, sqlite3_stmt *statement) {
    int rc = sqlite3_finalize(statement);
    if (rc == SQLITE_OK) return 0;
    fprintf(stderr, "SQLite finalize: %s\n", sqlite3_errmsg(db->handle));
    return -1;
}

static int check_done(Database *db, int rc) {
    if (rc == SQLITE_DONE) return 0;
    fprintf(stderr, "SQLite: %s\n", sqlite3_errmsg(db->handle));
    return -1;
}

static int execute(Database *db, const char *sql) {
    sqlite3_stmt *statement = NULL;
    if (prepare(db, &statement, sql) != 0) return -1;
    int rc;
    do {
        rc = sqlite3_step(statement);
    } while (rc == SQLITE_ROW);
    int step_ok = check_done(db, rc);
    int finalize_ok = finalize_checked(db, statement);
    return step_ok == 0 && finalize_ok == 0 ? 0 : -1;
}

static int copy_database_path(char *filename, size_t capacity, const char *path) {
    if (!path) return 0;
    for (size_t i = 0; i < capacity; ++i) {
        unsigned char ch = (unsigned char)path[i];
        if (ch == 0) {
            filename[i] = 0;
            return i > 0 && strcmp(filename, ":memory:") != 0 &&
                   strncmp(filename, "file:", 5) != 0;
        }
        if (ch < 32 || ch == 127) return 0;
        filename[i] = (char)ch;
    }
    return 0;
}

int database_open(Database *db, const char *path) {
    db->handle = NULL;
    char filename[4096];
    if (!copy_database_path(filename, sizeof(filename), path)) {
        fprintf(stderr, "SQLite open: invalid persistent database path\n");
        return -1;
    }
    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW;
    if (sqlite3_open_v2(filename, &db->handle, flags, NULL) != SQLITE_OK) {
        fprintf(stderr, "SQLite open: %s\n",
                db->handle ? sqlite3_errmsg(db->handle) : "out of memory");
        database_close(db);
        return -1;
    }
    if (sqlite3_busy_timeout(db->handle, 5000) != SQLITE_OK ||
        execute(db, "PRAGMA journal_mode=WAL") != 0 ||
        execute(db, "PRAGMA synchronous=FULL") != 0 ||
        execute(db, "CREATE TABLE IF NOT EXISTS messages ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    "sender TEXT NOT NULL,"
                    "recipient TEXT NOT NULL,"
                    "body TEXT NOT NULL,"
                    "created_at_ms INTEGER NOT NULL,"
                    "due_at_ms INTEGER NOT NULL,"
                    "acked_at_ms INTEGER)") != 0 ||
        execute(db, "CREATE INDEX IF NOT EXISTS pending_by_recipient "
                    "ON messages(recipient, due_at_ms) WHERE acked_at_ms IS NULL") != 0) {
        database_close(db);
        return -1;
    }
    return 0;
}

int database_close(Database *db) {
    if (!db->handle) return 0;
    int rc = sqlite3_close(db->handle);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "SQLite close: %s\n", sqlite3_errmsg(db->handle));
        return -1;
    }
    db->handle = NULL;
    return 0;
}

int database_insert(Database *db, const char *sender, const char *recipient,
                    const Frame *body, int64_t due_at_ms, int64_t created_at_ms,
                    int64_t *id) {
    sqlite3_stmt *statement = NULL;
    if (prepare(db, &statement,
                "INSERT INTO messages (sender, recipient, body, created_at_ms, due_at_ms) "
                "VALUES (?, ?, ?, ?, ?)") != 0) return -1;
    int rc = sqlite3_bind_text(statement, 1, sender, -1, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(statement, 2, recipient, -1, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(statement, 3, body->data,
                                               (int)body->len, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(statement, 4, created_at_ms);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(statement, 5, due_at_ms);
    if (rc == SQLITE_OK) rc = sqlite3_step(statement);
    if (rc != SQLITE_DONE)
        fprintf(stderr, "SQLite insert: %s\n", sqlite3_errmsg(db->handle));
    int64_t inserted_id = rc == SQLITE_DONE ? sqlite3_last_insert_rowid(db->handle) : 0;
    int finalize_ok = finalize_checked(db, statement);
    if (rc != SQLITE_DONE || finalize_ok != 0) return -1;
    *id = inserted_id;
    return 0;
}

static char *copy_column(sqlite3_stmt *statement, int index, size_t *length) {
    const void *value = sqlite3_column_text(statement, index);
    if (!value) return NULL;
    int size = sqlite3_column_bytes(statement, index);
    if (size < 0) return NULL;
    char *copy = malloc((size_t)size + 1);
    if (!copy) return NULL;
    if (size) memcpy(copy, value, (size_t)size);
    copy[size] = '\0';
    if (length) *length = (size_t)size;
    return copy;
}

void database_free_messages(Message *messages) {
    while (messages) {
        Message *next = messages->next;
        free(messages->sender);
        free(messages->body);
        free(messages);
        messages = next;
    }
}

int database_due_for(Database *db, const char *recipient, int64_t now_ms,
                     Message **result) {
    *result = NULL;
    sqlite3_stmt *statement = NULL;
    if (prepare(db, &statement,
                "SELECT id, sender, body, due_at_ms FROM messages "
                "WHERE recipient = ? AND due_at_ms <= ? AND acked_at_ms IS NULL "
                "ORDER BY due_at_ms, id") != 0) return -1;
    int rc = sqlite3_bind_text(statement, 1, recipient, -1, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(statement, 2, now_ms);
    Message **tail = result;
    if (rc == SQLITE_OK) {
        while ((rc = sqlite3_step(statement)) == SQLITE_ROW) {
            Message *item = calloc(1, sizeof(*item));
            if (!item) {
                rc = SQLITE_NOMEM;
                break;
            }
            item->id = sqlite3_column_int64(statement, 0);
            item->sender = copy_column(statement, 1, NULL);
            item->body = copy_column(statement, 2, &item->body_len);
            item->due_at_ms = sqlite3_column_int64(statement, 3);
            if (!item->sender || !item->body) {
                free(item->sender);
                free(item->body);
                free(item);
                rc = SQLITE_NOMEM;
                break;
            }
            *tail = item;
            tail = &item->next;
        }
    }
    if (rc != SQLITE_DONE)
        fprintf(stderr, "SQLite query: %s\n",
                rc == SQLITE_NOMEM ? "out of memory" : sqlite3_errmsg(db->handle));
    int finalize_ok = finalize_checked(db, statement);
    if (rc != SQLITE_DONE || finalize_ok != 0) {
        database_free_messages(*result);
        *result = NULL;
        return -1;
    }
    return 0;
}

int database_acknowledge(Database *db, int64_t id, const char *recipient,
                         int64_t now_ms) {
    sqlite3_stmt *statement = NULL;
    if (prepare(db, &statement,
                "UPDATE messages SET acked_at_ms = ? "
                "WHERE id = ? AND recipient = ? AND acked_at_ms IS NULL "
                "AND due_at_ms <= ?") != 0) return -1;
    int rc = sqlite3_bind_int64(statement, 1, now_ms);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(statement, 2, id);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(statement, 3, recipient, -1, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(statement, 4, now_ms);
    if (rc == SQLITE_OK) rc = sqlite3_step(statement);
    int step_ok = check_done(db, rc);
    int finalize_ok = finalize_checked(db, statement);
    return step_ok == 0 && finalize_ok == 0 ? 0 : -1;
}
