#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include "sqlite_dl.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_json_str(const char *s) {
    if (!s || s[0] == '\0') {
        printf("null");
        return;
    }
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  printf("\\\""); break;
            case '\\': printf("\\\\"); break;
            case '\b': printf("\\b"); break;
            case '\f': printf("\\f"); break;
            case '\n': printf("\\n"); break;
            case '\r': printf("\\r"); break;
            case '\t': printf("\\t"); break;
            default:
                if (*p < 0x20) {
                    printf("\\u%04x", *p);
                } else {
                    putchar(*p);
                }
                break;
        }
    }
    putchar('"');
}

static int json_err(int code, const char *err_code, const char *msg) {
    printf("{\"error\":");
    print_json_str(err_code);
    printf(",\"message\":");
    print_json_str(msg);
    printf("}\n");
    return code;
}

static double bytes_to_gb(uint64_t b) {
    double v = (double)b / 1073741824.0;
    return floor(v * 100.0 + 0.5) / 100.0;
}

static void print_help(void) {
    printf(
        "Usage: proxy-traffic-stat [OPTIONS]\n"
        "Options:\n"
        "  --range 1d|7d|30d        Time range (default: 1d)\n"
        "  --view pair|client|target Aggregation view (default: pair)\n"
        "  --human                  Print human-readable table\n"
        "  --db PATH                SQLite DB path (default: /var/lib/proxy-traffic-stat/stats.db)\n"
        "  -h, --help               Show this help\n"
    );
}

int main(int argc, char **argv) {
    const char *range = "1d";
    const char *view = "pair";
    const char *db_path = "/var/lib/proxy-traffic-stat/stats.db";
    int human = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--range") == 0) {
            if (i + 1 >= argc) return json_err(2, "invalid_argument", "--range requires a value: 1d, 7d, 30d");
            range = argv[++i];
        } else if (strcmp(argv[i], "--view") == 0) {
            if (i + 1 >= argc) return json_err(2, "invalid_argument", "--view requires a value: pair, client, target");
            view = argv[++i];
        } else if (strcmp(argv[i], "--human") == 0) {
            human = 1;
        } else if (strcmp(argv[i], "--db") == 0) {
            if (i + 1 >= argc) return json_err(2, "invalid_argument", "--db requires a file path");
            db_path = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help();
            return 0;
        } else {
            char msg[160];
            snprintf(msg, sizeof(msg), "unknown argument: %s", argv[i]);
            return json_err(2, "invalid_argument", msg);
        }
    }

    if (strcmp(range, "1d") != 0 && strcmp(range, "7d") != 0 && strcmp(range, "30d") != 0) {
        return json_err(2, "invalid_argument", "--range must be one of: 1d, 7d, 30d");
    }
    if (strcmp(view, "pair") != 0 && strcmp(view, "client") != 0 && strcmp(view, "target") != 0) {
        return json_err(2, "invalid_argument", "--view must be one of: pair, client, target");
    }

    sqlite_api_t sapi;
    if (sqlite_api_load(&sapi) != 0) {
        return json_err(1, "runtime_error", "failed to load libsqlite3.so.0");
    }

    sqlite3 *db = NULL;
    if (db_open_ro(&sapi, db_path, &db) != 0) {
        sqlite_api_unload(&sapi);
        return json_err(1, "db_unavailable", "failed to open statistics database");
    }

    char today[16];
    format_today_date(today, sizeof(today));

    char updated_at[40];
    int days_counted = 0;
    stat_item_t items[10];
    int item_count = 0;

    if (db_query_stats(&sapi, db, range, view, today, updated_at, sizeof(updated_at),
                       &days_counted, items, &item_count) != 0) {
        sapi.close_v2(db);
        sqlite_api_unload(&sapi);
        return json_err(1, "query_failed", "failed to query statistics database");
    }

    sapi.close_v2(db);
    sqlite_api_unload(&sapi);

    if (human) {
        printf("Range: %s | View: %s | Days: %d | Updated: %s\n",
               range, view, days_counted, updated_at);
        printf("%-4s  %-18s  %-24s  %-32s  %8s  %8s  %9s\n",
               "RANK", "CLIENT_IP", "USER", "TARGET", "RX(GB)", "TX(GB)", "TOTAL(GB)");
        if (item_count == 0) {
            printf("(no data)\n");
            return 0;
        }
        for (int i = 0; i < item_count; i++) {
            double rx_gb = bytes_to_gb(items[i].rx_bytes);
            double tx_gb = bytes_to_gb(items[i].tx_bytes);
            double tot_gb = bytes_to_gb(items[i].rx_bytes + items[i].tx_bytes);
            const char *cip = items[i].client_ip[0] ? items[i].client_ip : "-";
            const char *usr = items[i].user[0] ? items[i].user : "-";
            const char *tgt = items[i].target[0] ? items[i].target : "-";
            printf("%-4d  %-18s  %-24s  %-32s  %8.2f  %8.2f  %9.2f\n",
                   items[i].rank, cip, usr, tgt, rx_gb, tx_gb, tot_gb);
        }
        return 0;
    }

    printf("{\"range\":");
    print_json_str(range);
    printf(",\"view\":");
    print_json_str(view);
    printf(",\"updated_at\":");
    print_json_str(updated_at);
    printf(",\"days_counted\":%d,\"top10\":[", days_counted);

    for (int i = 0; i < item_count; i++) {
        double rx_gb = bytes_to_gb(items[i].rx_bytes);
        double tx_gb = bytes_to_gb(items[i].tx_bytes);
        double tot_gb = bytes_to_gb(items[i].rx_bytes + items[i].tx_bytes);
        if (i > 0) putchar(',');
        printf("{\"rank\":%d,\"client_ip\":", items[i].rank);
        print_json_str(items[i].client_ip);
        printf(",\"user\":");
        print_json_str(items[i].user);
        printf(",\"target\":");
        print_json_str(items[i].target);
        printf(",\"rx_gb\":%.2f,\"tx_gb\":%.2f,\"total_gb\":%.2f}",
               rx_gb, tx_gb, tot_gb);
    }

    printf("]}\n");
    return 0;
}
