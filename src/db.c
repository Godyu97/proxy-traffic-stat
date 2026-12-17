#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void format_today_date(char *buf, size_t sz) {
    time_t now = time(NULL);
    struct tm tm_local;
    localtime_r(&now, &tm_local);
    strftime(buf, sz, "%Y-%m-%d", &tm_local);
}

void format_iso_now(char *buf, size_t sz) {
    time_t now = time(NULL);
    struct tm tm_local;
    localtime_r(&now, &tm_local);
    char base[32];
    char tz[16];
    strftime(base, sizeof(base), "%Y-%m-%dT%H:%M:%S", &tm_local);
    strftime(tz, sizeof(tz), "%z", &tm_local);
    if (strlen(tz) == 5) {
        snprintf(buf, sz, "%s%.3s:%s", base, tz, tz + 3);
    } else {
        snprintf(buf, sz, "%s+00:00", base);
    }
}

static int exec_sql(sqlite_api_t *api, sqlite3 *db, const char *sql) {
    char *err = NULL;
    int rc = api->exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        if (err) {
            fprintf(stderr, "SQLite error (%d): %s\n", rc, err);
            api->free(err);
        }
        return -1;
    }
    return 0;
}

int db_open_rw(sqlite_api_t *api, const char *path, sqlite3 **out_db) {
    int rc = api->open_v2(path, out_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK) {
        if (*out_db) {
            api->close_v2(*out_db);
            *out_db = NULL;
        }
        return -1;
    }
    api->busy_timeout(*out_db, 5000);
    return 0;
}

int db_open_ro(sqlite_api_t *api, const char *path, sqlite3 **out_db) {
    int rc = api->open_v2(path, out_db, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK) {
        if (*out_db) {
            api->close_v2(*out_db);
            *out_db = NULL;
        }
        return -1;
    }
    api->busy_timeout(*out_db, 2000);
    return 0;
}

int db_init_schema(sqlite_api_t *api, sqlite3 *db) {
    if (exec_sql(api, db, "PRAGMA auto_vacuum=INCREMENTAL;") != 0) return -1;
    if (exec_sql(api, db, "PRAGMA journal_mode=TRUNCATE;") != 0) return -1;
    if (exec_sql(api, db, "PRAGMA synchronous=NORMAL;") != 0) return -1;

    const char *schema =
        "CREATE TABLE IF NOT EXISTS daily_staging ("
        "  stat_date TEXT NOT NULL,"
        "  client_ip TEXT NOT NULL,"
        "  user      TEXT NOT NULL DEFAULT '',"
        "  target    TEXT NOT NULL,"
        "  rx_bytes  INTEGER NOT NULL DEFAULT 0,"
        "  tx_bytes  INTEGER NOT NULL DEFAULT 0,"
        "  PRIMARY KEY (stat_date, client_ip, user, target)"
        ");"
        "CREATE TABLE IF NOT EXISTS daily_archive ("
        "  stat_date TEXT NOT NULL,"
        "  view_type TEXT NOT NULL,"
        "  rank      INTEGER NOT NULL,"
        "  client_ip TEXT NOT NULL DEFAULT '',"
        "  user      TEXT NOT NULL DEFAULT '',"
        "  target    TEXT NOT NULL DEFAULT '',"
        "  rx_bytes  INTEGER NOT NULL DEFAULT 0,"
        "  tx_bytes  INTEGER NOT NULL DEFAULT 0,"
        "  PRIMARY KEY (stat_date, view_type, rank)"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_archive_view_date "
        "  ON daily_archive(view_type, stat_date);"
        "CREATE TABLE IF NOT EXISTS meta ("
        "  key   TEXT PRIMARY KEY,"
        "  value TEXT NOT NULL"
        ");";
    return exec_sql(api, db, schema);
}

int db_flush_staging(sqlite_api_t *api, sqlite3 *db, const char *stat_date,
                     const char *updated_at, const agg_row_t *rows, size_t count) {
    if (exec_sql(api, db, "BEGIN IMMEDIATE;") != 0) return -1;

    if (count > 0 && rows != NULL) {
        const char *sql =
            "INSERT INTO daily_staging (stat_date, client_ip, user, target, rx_bytes, tx_bytes) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6) "
            "ON CONFLICT(stat_date, client_ip, user, target) DO UPDATE SET "
            "  rx_bytes = rx_bytes + excluded.rx_bytes,"
            "  tx_bytes = tx_bytes + excluded.tx_bytes;";
        sqlite3_stmt *stmt = NULL;
        if (api->prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
            exec_sql(api, db, "ROLLBACK;");
            return -1;
        }
        for (size_t i = 0; i < count; i++) {
            if (rows[i].rx_bytes == 0 && rows[i].tx_bytes == 0) continue;
            api->bind_text(stmt, 1, stat_date, -1, SQLITE_TRANSIENT);
            api->bind_text(stmt, 2, rows[i].client_ip, -1, SQLITE_TRANSIENT);
            api->bind_text(stmt, 3, rows[i].user, -1, SQLITE_TRANSIENT);
            api->bind_text(stmt, 4, rows[i].target, -1, SQLITE_TRANSIENT);
            api->bind_int64(stmt, 5, (int64_t)rows[i].rx_bytes);
            api->bind_int64(stmt, 6, (int64_t)rows[i].tx_bytes);
            int rc = api->step(stmt);
            api->finalize(stmt);
            stmt = NULL;
            if (rc != SQLITE_DONE) {
                exec_sql(api, db, "ROLLBACK;");
                return -1;
            }
            if (i + 1 < count) {
                if (api->prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
                    exec_sql(api, db, "ROLLBACK;");
                    return -1;
                }
            }
        }
        if (stmt) api->finalize(stmt);
    }

    const char *meta_sql =
        "INSERT INTO meta (key, value) VALUES ('updated_at', ?1) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value;";
    sqlite3_stmt *mstmt = NULL;
    if (api->prepare_v2(db, meta_sql, -1, &mstmt, NULL) != SQLITE_OK) {
        exec_sql(api, db, "ROLLBACK;");
        return -1;
    }
    api->bind_text(mstmt, 1, updated_at, -1, SQLITE_TRANSIENT);
    int mrc = api->step(mstmt);
    api->finalize(mstmt);
    if (mrc != SQLITE_DONE) {
        exec_sql(api, db, "ROLLBACK;");
        return -1;
    }

    return exec_sql(api, db, "COMMIT;");
}

static int archive_one_view(sqlite_api_t *api, sqlite3 *db, const char *stat_date,
                            const char *view_type, const char *select_sql) {
    sqlite3_stmt *sel = NULL;
    if (api->prepare_v2(db, select_sql, -1, &sel, NULL) != SQLITE_OK) return -1;
    api->bind_text(sel, 1, stat_date, -1, SQLITE_TRANSIENT);

    stat_item_t top[10];
    int n = 0;
    while (n < 10 && api->step(sel) == SQLITE_ROW) {
        const unsigned char *cip = api->column_text(sel, 0);
        const unsigned char *usr = api->column_text(sel, 1);
        const unsigned char *tgt = api->column_text(sel, 2);
        top[n].rank = n + 1;
        snprintf(top[n].client_ip, sizeof(top[n].client_ip), "%s", cip ? (const char *)cip : "");
        snprintf(top[n].user, sizeof(top[n].user), "%s", usr ? (const char *)usr : "");
        snprintf(top[n].target, sizeof(top[n].target), "%s", tgt ? (const char *)tgt : "");
        top[n].rx_bytes = (uint64_t)api->column_int64(sel, 3);
        top[n].tx_bytes = (uint64_t)api->column_int64(sel, 4);
        n++;
    }
    api->finalize(sel);

    const char *del_sql = "DELETE FROM daily_archive WHERE stat_date = ?1 AND view_type = ?2;";
    sqlite3_stmt *del = NULL;
    if (api->prepare_v2(db, del_sql, -1, &del, NULL) != SQLITE_OK) return -1;
    api->bind_text(del, 1, stat_date, -1, SQLITE_TRANSIENT);
    api->bind_text(del, 2, view_type, -1, SQLITE_TRANSIENT);
    int drc = api->step(del);
    api->finalize(del);
    if (drc != SQLITE_DONE) return -1;

    const char *ins_sql =
        "INSERT INTO daily_archive (stat_date, view_type, rank, client_ip, user, target, rx_bytes, tx_bytes) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8);";
    for (int i = 0; i < n; i++) {
        sqlite3_stmt *ins = NULL;
        if (api->prepare_v2(db, ins_sql, -1, &ins, NULL) != SQLITE_OK) return -1;
        api->bind_text(ins, 1, stat_date, -1, SQLITE_TRANSIENT);
        api->bind_text(ins, 2, view_type, -1, SQLITE_TRANSIENT);
        api->bind_int(ins, 3, top[i].rank);
        api->bind_text(ins, 4, top[i].client_ip, -1, SQLITE_TRANSIENT);
        api->bind_text(ins, 5, top[i].user, -1, SQLITE_TRANSIENT);
        api->bind_text(ins, 6, top[i].target, -1, SQLITE_TRANSIENT);
        api->bind_int64(ins, 7, (int64_t)top[i].rx_bytes);
        api->bind_int64(ins, 8, (int64_t)top[i].tx_bytes);
        int irc = api->step(ins);
        api->finalize(ins);
        if (irc != SQLITE_DONE) return -1;
    }
    return 0;
}

int db_archive_old_days(sqlite_api_t *api, sqlite3 *db, const char *today_date) {
    char dates[64][16];
    int date_count = 0;

    const char *find_sql = "SELECT DISTINCT stat_date FROM daily_staging WHERE stat_date < ?1 ORDER BY stat_date ASC;";
    sqlite3_stmt *fstmt = NULL;
    if (api->prepare_v2(db, find_sql, -1, &fstmt, NULL) != SQLITE_OK) return -1;
    api->bind_text(fstmt, 1, today_date, -1, SQLITE_TRANSIENT);
    while (date_count < 64 && api->step(fstmt) == SQLITE_ROW) {
        const unsigned char *d = api->column_text(fstmt, 0);
        if (d) {
            snprintf(dates[date_count], sizeof(dates[date_count]), "%s", (const char *)d);
            date_count++;
        }
    }
    api->finalize(fstmt);

    if (exec_sql(api, db, "BEGIN IMMEDIATE;") != 0) return -1;

    const char *pair_sql =
        "SELECT client_ip, user, target, SUM(rx_bytes), SUM(tx_bytes) "
        "FROM daily_staging WHERE stat_date = ?1 "
        "GROUP BY client_ip, user, target "
        "ORDER BY (SUM(rx_bytes) + SUM(tx_bytes)) DESC LIMIT 10;";
    const char *client_sql =
        "SELECT client_ip, user, '' AS target, SUM(rx_bytes), SUM(tx_bytes) "
        "FROM daily_staging WHERE stat_date = ?1 "
        "GROUP BY client_ip, user "
        "ORDER BY (SUM(rx_bytes) + SUM(tx_bytes)) DESC LIMIT 10;";
    const char *target_sql =
        "SELECT '' AS client_ip, '' AS user, target, SUM(rx_bytes), SUM(tx_bytes) "
        "FROM daily_staging WHERE stat_date = ?1 "
        "GROUP BY target "
        "ORDER BY (SUM(rx_bytes) + SUM(tx_bytes)) DESC LIMIT 10;";

    for (int i = 0; i < date_count; i++) {
        if (archive_one_view(api, db, dates[i], "pair", pair_sql) != 0 ||
            archive_one_view(api, db, dates[i], "client", client_sql) != 0 ||
            archive_one_view(api, db, dates[i], "target", target_sql) != 0) {
            exec_sql(api, db, "ROLLBACK;");
            return -1;
        }
        const char *purge_sql = "DELETE FROM daily_staging WHERE stat_date = ?1;";
        sqlite3_stmt *pstmt = NULL;
        if (api->prepare_v2(db, purge_sql, -1, &pstmt, NULL) != SQLITE_OK) {
            exec_sql(api, db, "ROLLBACK;");
            return -1;
        }
        api->bind_text(pstmt, 1, dates[i], -1, SQLITE_TRANSIENT);
        int prc = api->step(pstmt);
        api->finalize(pstmt);
        if (prc != SQLITE_DONE) {
            exec_sql(api, db, "ROLLBACK;");
            return -1;
        }
    }

    const char *prune_sql = "DELETE FROM daily_archive WHERE stat_date < date('now', 'localtime', '-30 days');";
    if (exec_sql(api, db, prune_sql) != 0) {
        exec_sql(api, db, "ROLLBACK;");
        return -1;
    }

    if (exec_sql(api, db, "COMMIT;") != 0) return -1;
    exec_sql(api, db, "PRAGMA incremental_vacuum(64);");
    return 0;
}

int db_query_stats(sqlite_api_t *api, sqlite3 *db, const char *range, const char *view,
                   const char *today_date, char *updated_at_buf, size_t updated_at_sz,
                   int *days_counted, stat_item_t *items, int *item_count) {
    *days_counted = 0;
    *item_count = 0;
    format_iso_now(updated_at_buf, updated_at_sz);

    sqlite3_stmt *mstmt = NULL;
    if (api->prepare_v2(db, "SELECT value FROM meta WHERE key = 'updated_at';", -1, &mstmt, NULL) == SQLITE_OK) {
        if (api->step(mstmt) == SQLITE_ROW) {
            const unsigned char *v = api->column_text(mstmt, 0);
            if (v && v[0] != '\0') {
                snprintf(updated_at_buf, updated_at_sz, "%s", (const char *)v);
            }
        }
        api->finalize(mstmt);
    }

    if (strcmp(range, "1d") == 0) {
        sqlite3_stmt *cstmt = NULL;
        if (api->prepare_v2(db, "SELECT COUNT(DISTINCT stat_date) FROM daily_staging WHERE stat_date = ?1;", -1, &cstmt, NULL) != SQLITE_OK) {
            return -1;
        }
        api->bind_text(cstmt, 1, today_date, -1, SQLITE_TRANSIENT);
        if (api->step(cstmt) == SQLITE_ROW) {
            *days_counted = api->column_int(cstmt, 0);
        }
        api->finalize(cstmt);

        const char *qsql = NULL;
        if (strcmp(view, "pair") == 0) {
            qsql = "SELECT client_ip, user, target, SUM(rx_bytes), SUM(tx_bytes) "
                   "FROM daily_staging WHERE stat_date = ?1 "
                   "GROUP BY client_ip, user, target "
                   "ORDER BY (SUM(rx_bytes) + SUM(tx_bytes)) DESC LIMIT 10;";
        } else if (strcmp(view, "client") == 0) {
            qsql = "SELECT client_ip, user, '' AS target, SUM(rx_bytes), SUM(tx_bytes) "
                   "FROM daily_staging WHERE stat_date = ?1 "
                   "GROUP BY client_ip, user "
                   "ORDER BY (SUM(rx_bytes) + SUM(tx_bytes)) DESC LIMIT 10;";
        } else {
            qsql = "SELECT '' AS client_ip, '' AS user, target, SUM(rx_bytes), SUM(tx_bytes) "
                   "FROM daily_staging WHERE stat_date = ?1 "
                   "GROUP BY target "
                   "ORDER BY (SUM(rx_bytes) + SUM(tx_bytes)) DESC LIMIT 10;";
        }

        sqlite3_stmt *qstmt = NULL;
        if (api->prepare_v2(db, qsql, -1, &qstmt, NULL) != SQLITE_OK) return -1;
        api->bind_text(qstmt, 1, today_date, -1, SQLITE_TRANSIENT);
        while (*item_count < 10 && api->step(qstmt) == SQLITE_ROW) {
            stat_item_t *it = &items[*item_count];
            const unsigned char *cip = api->column_text(qstmt, 0);
            const unsigned char *usr = api->column_text(qstmt, 1);
            const unsigned char *tgt = api->column_text(qstmt, 2);
            it->rank = *item_count + 1;
            snprintf(it->client_ip, sizeof(it->client_ip), "%s", cip ? (const char *)cip : "");
            snprintf(it->user, sizeof(it->user), "%s", usr ? (const char *)usr : "");
            snprintf(it->target, sizeof(it->target), "%s", tgt ? (const char *)tgt : "");
            it->rx_bytes = (uint64_t)api->column_int64(qstmt, 3);
            it->tx_bytes = (uint64_t)api->column_int64(qstmt, 4);
            (*item_count)++;
        }
        api->finalize(qstmt);
        return 0;
    }

    const char *offset = (strcmp(range, "7d") == 0) ? "-7 days" : "-30 days";
    sqlite3_stmt *cstmt = NULL;
    const char *cnt_sql =
        "SELECT COUNT(DISTINCT stat_date) FROM daily_archive "
        "WHERE view_type = ?1 AND stat_date >= date('now', 'localtime', ?2) AND stat_date < ?3;";
    if (api->prepare_v2(db, cnt_sql, -1, &cstmt, NULL) != SQLITE_OK) return -1;
    api->bind_text(cstmt, 1, view, -1, SQLITE_TRANSIENT);
    api->bind_text(cstmt, 2, offset, -1, SQLITE_TRANSIENT);
    api->bind_text(cstmt, 3, today_date, -1, SQLITE_TRANSIENT);
    if (api->step(cstmt) == SQLITE_ROW) {
        *days_counted = api->column_int(cstmt, 0);
    }
    api->finalize(cstmt);

    const char *qsql =
        "SELECT client_ip, user, target, SUM(rx_bytes), SUM(tx_bytes) "
        "FROM daily_archive "
        "WHERE view_type = ?1 AND stat_date >= date('now', 'localtime', ?2) AND stat_date < ?3 "
        "GROUP BY client_ip, user, target "
        "ORDER BY (SUM(rx_bytes) + SUM(tx_bytes)) DESC LIMIT 10;";
    sqlite3_stmt *qstmt = NULL;
    if (api->prepare_v2(db, qsql, -1, &qstmt, NULL) != SQLITE_OK) return -1;
    api->bind_text(qstmt, 1, view, -1, SQLITE_TRANSIENT);
    api->bind_text(qstmt, 2, offset, -1, SQLITE_TRANSIENT);
    api->bind_text(qstmt, 3, today_date, -1, SQLITE_TRANSIENT);
    while (*item_count < 10 && api->step(qstmt) == SQLITE_ROW) {
        stat_item_t *it = &items[*item_count];
        const unsigned char *cip = api->column_text(qstmt, 0);
        const unsigned char *usr = api->column_text(qstmt, 1);
        const unsigned char *tgt = api->column_text(qstmt, 2);
        it->rank = *item_count + 1;
        snprintf(it->client_ip, sizeof(it->client_ip), "%s", cip ? (const char *)cip : "");
        snprintf(it->user, sizeof(it->user), "%s", usr ? (const char *)usr : "");
        snprintf(it->target, sizeof(it->target), "%s", tgt ? (const char *)tgt : "");
        it->rx_bytes = (uint64_t)api->column_int64(qstmt, 3);
        it->tx_bytes = (uint64_t)api->column_int64(qstmt, 4);
        (*item_count)++;
    }
    api->finalize(qstmt);
    return 0;
}
