#ifndef DB_H
#define DB_H

#include "sqlite_dl.h"
#include <stdint.h>

typedef struct {
    char client_ip[48];
    char user[64];
    char target[128];
    uint64_t rx_bytes;
    uint64_t tx_bytes;
} agg_row_t;

typedef struct {
    int rank;
    char client_ip[48];
    char user[64];
    char target[128];
    uint64_t rx_bytes;
    uint64_t tx_bytes;
} stat_item_t;

int db_open_rw(sqlite_api_t *api, const char *path, sqlite3 **out_db);
int db_open_ro(sqlite_api_t *api, const char *path, sqlite3 **out_db);
int db_init_schema(sqlite_api_t *api, sqlite3 *db);
int db_flush_staging(sqlite_api_t *api, sqlite3 *db, const char *stat_date,
                     const char *updated_at, const agg_row_t *rows, size_t count);
int db_archive_old_days(sqlite_api_t *api, sqlite3 *db, const char *today_date);
int db_query_stats(sqlite_api_t *api, sqlite3 *db, const char *range, const char *view,
                   const char *today_date, char *updated_at_buf, size_t updated_at_sz,
                   int *days_counted, stat_item_t *items, int *item_count);

void format_today_date(char *buf, size_t sz);
void format_iso_now(char *buf, size_t sz);

#endif
