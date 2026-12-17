#ifndef SQLITE_DL_H
#define SQLITE_DL_H

#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;

#define SQLITE_OK           0
#define SQLITE_ROW          100
#define SQLITE_DONE         101
#define SQLITE_OPEN_READONLY  0x00000001
#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_OPEN_CREATE    0x00000004
#define SQLITE_NULL         5
#define SQLITE_TRANSIENT    ((void (*)(void *))-1)

typedef struct {
    void *handle;
    int (*open_v2)(const char *filename, sqlite3 **ppDb, int flags, const char *zVfs);
    int (*close_v2)(sqlite3 *db);
    int (*exec)(sqlite3 *db, const char *sql, int (*callback)(void*,int,char**,char**), void *arg, char **errmsg);
    int (*busy_timeout)(sqlite3 *db, int ms);
    int (*prepare_v2)(sqlite3 *db, const char *zSql, int nByte, sqlite3_stmt **ppStmt, const char **pzTail);
    int (*bind_text)(sqlite3_stmt *stmt, int idx, const char *val, int n, void (*dtor)(void*));
    int (*bind_int64)(sqlite3_stmt *stmt, int idx, int64_t val);
    int (*bind_int)(sqlite3_stmt *stmt, int idx, int val);
    int (*step)(sqlite3_stmt *stmt);
    const unsigned char *(*column_text)(sqlite3_stmt *stmt, int col);
    int64_t (*column_int64)(sqlite3_stmt *stmt, int col);
    int (*column_int)(sqlite3_stmt *stmt, int col);
    int (*column_type)(sqlite3_stmt *stmt, int col);
    int (*finalize)(sqlite3_stmt *stmt);
    const char *(*errmsg)(sqlite3 *db);
    void (*free)(void *ptr);
} sqlite_api_t;

static inline int sqlite_api_load(sqlite_api_t *api) {
    const char *candidates[] = {
        "libsqlite3.so.0",
        "/usr/lib/x86_64-linux-gnu/libsqlite3.so.0",
        "/usr/lib/aarch64-linux-gnu/libsqlite3.so.0",
        "libsqlite3.so"
    };
    api->handle = NULL;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        api->handle = dlopen(candidates[i], RTLD_LAZY);
        if (api->handle) break;
    }
    if (!api->handle) return -1;

    #define LOAD_SYM(field, sym) do { \
        *(void **)(&api->field) = dlsym(api->handle, sym); \
        if (!api->field) { dlclose(api->handle); api->handle = NULL; return -1; } \
    } while (0)

    LOAD_SYM(open_v2, "sqlite3_open_v2");
    LOAD_SYM(close_v2, "sqlite3_close_v2");
    LOAD_SYM(exec, "sqlite3_exec");
    LOAD_SYM(busy_timeout, "sqlite3_busy_timeout");
    LOAD_SYM(prepare_v2, "sqlite3_prepare_v2");
    LOAD_SYM(bind_text, "sqlite3_bind_text");
    LOAD_SYM(bind_int64, "sqlite3_bind_int64");
    LOAD_SYM(bind_int, "sqlite3_bind_int");
    LOAD_SYM(step, "sqlite3_step");
    LOAD_SYM(column_text, "sqlite3_column_text");
    LOAD_SYM(column_int64, "sqlite3_column_int64");
    LOAD_SYM(column_int, "sqlite3_column_int");
    LOAD_SYM(column_type, "sqlite3_column_type");
    LOAD_SYM(finalize, "sqlite3_finalize");
    LOAD_SYM(errmsg, "sqlite3_errmsg");
    LOAD_SYM(free, "sqlite3_free");

    #undef LOAD_SYM
    return 0;
}

static inline void sqlite_api_unload(sqlite_api_t *api) {
    if (api->handle) {
        dlclose(api->handle);
        api->handle = NULL;
    }
}

#endif
