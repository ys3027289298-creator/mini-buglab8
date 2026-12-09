#include "rlog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <sqlite3.h>

struct rlog {
    pthread_mutex_t lock;
    sqlite3        *db;
    char           *csv_path;   /* 回退后端用 */
    FILE           *csv;
    char            backend[8];
    uint64_t        next_round; /* 下一轮轮次：跨进程续写时从已有最大值 +1 */
    uint64_t        total;      /* 累计回收数，跨进程续写时从已有值继续 */
};

/* 打开已有的 sqlite 库时，把轮次和累计数续上，保证全局单调。 */
static void load_sqlite_counters(rlog_t *r) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(r->db,
            "SELECT COALESCE(MAX(round),0), COALESCE(MAX(total),0) FROM recycle",
            -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            r->next_round = (uint64_t)sqlite3_column_int64(st, 0);
            r->total = (uint64_t)sqlite3_column_int64(st, 1);
        }
        sqlite3_finalize(st);
    }
}

/* CSV 回退后端同样从文件最后一行续号。 */
static void load_csv_counters(rlog_t *r) {
    FILE *f = fopen(r->csv_path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        rlog_row_t w;
        if (sscanf(line, "%llu,%*f,%*d,%*d,%*d,%*d,%llu",
                   (unsigned long long *)&w.round,
                   (unsigned long long *)&w.total) == 2) {
            if (w.round >= r->next_round) r->next_round = w.round;
            if (w.total >= r->total) r->total = w.total;
        }
    }
    fclose(f);
}

static rlog_t *open_csv(const char *path) {
    size_t len = strlen(path) + 5;
    rlog_t *r = calloc(1, sizeof(*r));
    r->csv_path = malloc(len);
    snprintf(r->csv_path, len, "%s.csv", path);
    int fresh = 1;
    FILE *probe = fopen(r->csv_path, "r");
    if (probe) { fresh = 0; fclose(probe); }
    r->csv = fopen(r->csv_path, fresh ? "w" : "a");
    if (!r->csv) { free(r->csv_path); free(r); return NULL; }
    if (fresh) fprintf(r->csv, "round,ts,thread_id,scanned,reclaimed,busy,total\n");
    else load_csv_counters(r);
    strcpy(r->backend, "csv");
    pthread_mutex_init(&r->lock, NULL);
    return r;
}

rlog_t *rlog_open(const char *path) {
    rlog_t *r = calloc(1, sizeof(*r));
    pthread_mutex_init(&r->lock, NULL);
    if (sqlite3_open(path, &r->db) == SQLITE_OK) {
        char *err = NULL;
        const char *ddl =
            "CREATE TABLE IF NOT EXISTS recycle ("
            " id INTEGER PRIMARY KEY AUTOINCREMENT,"
            " round INTEGER NOT NULL,"
            " ts REAL NOT NULL,"
            " thread_id INTEGER NOT NULL,"
            " scanned INTEGER NOT NULL,"
            " reclaimed INTEGER NOT NULL,"
            " busy INTEGER NOT NULL,"
            " total INTEGER NOT NULL"
            ");";
        if (sqlite3_exec(r->db, ddl, NULL, NULL, &err) == SQLITE_OK) {
            sqlite3_exec(r->db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
            strcpy(r->backend, "sqlite");
            load_sqlite_counters(r);
            return r;
        }
        sqlite3_free(err);
        sqlite3_close(r->db);
    } else if (r->db) {
        sqlite3_close(r->db);
    }
    /* sqlite 不可用（头/库缺失或路径不可写）：回退 CSV。 */
    free(r);
    return open_csv(path);
}

void rlog_close(rlog_t *r) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    if (r->db) sqlite3_close(r->db);
    if (r->csv) fclose(r->csv);
    free(r->csv_path);
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

int rlog_append(rlog_t *r, const rlog_row_t *in) {
    pthread_mutex_lock(&r->lock);
    /* 轮次与累计数由 rlog 统一编号：调用方给的值忽略，保证跨进程单调。 */
    rlog_row_t row = *in;
    row.round = ++r->next_round;
    r->total += (uint64_t)row.reclaimed;
    row.total = r->total;
    int rc = -1;
    if (r->db) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(r->db,
                "INSERT INTO recycle(round,ts,thread_id,scanned,reclaimed,busy,total)"
                " VALUES(?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)row.round);
            sqlite3_bind_double(st, 2, row.ts);
            sqlite3_bind_int(st, 3, row.thread_id);
            sqlite3_bind_int(st, 4, row.scanned);
            sqlite3_bind_int(st, 5, row.reclaimed);
            sqlite3_bind_int(st, 6, row.busy);
            sqlite3_bind_int64(st, 7, (sqlite3_int64)row.total);
            rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
            sqlite3_finalize(st);
        }
    } else if (r->csv) {
        fprintf(r->csv, "%llu,%.6f,%d,%d,%d,%d,%llu\n",
                (unsigned long long)row.round, row.ts, row.thread_id,
                row.scanned, row.reclaimed, row.busy,
                (unsigned long long)row.total);
        fflush(r->csv);
        rc = 0;
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

size_t rlog_count(rlog_t *r) {
    pthread_mutex_lock(&r->lock);
    size_t n = 0;
    if (r->db) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(r->db, "SELECT COUNT(*) FROM recycle", -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) n = (size_t)sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
    } else if (r->csv) {
        fflush(r->csv);
        FILE *f = fopen(r->csv_path, "r");
        if (f) {
            int ch; while ((ch = fgetc(f)) != EOF) if (ch == '\n') n++;
            fclose(f);
            if (n) n--; /* 去掉表头 */
        }
    }
    pthread_mutex_unlock(&r->lock);
    return n;
}

int rlog_all(rlog_t *r, rlog_row_t **out) {
    pthread_mutex_lock(&r->lock);
    rlog_row_t *rows = NULL;
    int n = 0, cap = 0;
    if (r->db) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(r->db,
                "SELECT round,ts,thread_id,scanned,reclaimed,busy,total"
                " FROM recycle ORDER BY id", -1, &st, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                if (n == cap) { cap = cap ? cap * 2 : 64; rows = realloc(rows, (size_t)cap * sizeof(*rows)); }
                rows[n].round = (uint64_t)sqlite3_column_int64(st, 0);
                rows[n].ts = sqlite3_column_double(st, 1);
                rows[n].thread_id = sqlite3_column_int(st, 2);
                rows[n].scanned = sqlite3_column_int(st, 3);
                rows[n].reclaimed = sqlite3_column_int(st, 4);
                rows[n].busy = sqlite3_column_int(st, 5);
                rows[n].total = (uint64_t)sqlite3_column_int64(st, 6);
                n++;
            }
            sqlite3_finalize(st);
        }
    } else if (r->csv) {
        fflush(r->csv);
        FILE *f = fopen(r->csv_path, "r");
        if (f) {
            char line[256];
            if (!fgets(line, sizeof line, f)) { fclose(f); pthread_mutex_unlock(&r->lock); *out = rows; return n; }
            while (fgets(line, sizeof line, f)) {
                if (n == cap) { cap = cap ? cap * 2 : 64; rows = realloc(rows, (size_t)cap * sizeof(*rows)); }
                rlog_row_t *w = &rows[n];
                if (sscanf(line, "%llu,%lf,%d,%d,%d,%d,%llu",
                        (unsigned long long *)&w->round, &w->ts, &w->thread_id,
                        &w->scanned, &w->reclaimed, &w->busy,
                        (unsigned long long *)&w->total) == 7) n++;
            }
            fclose(f);
        }
    }
    pthread_mutex_unlock(&r->lock);
    *out = rows;
    return n;
}

int rlog_summary(rlog_t *r, uint64_t *rounds, uint64_t *max_round, uint64_t *total) {
    if (!r || !rounds || !max_round || !total) return -1;
    pthread_mutex_lock(&r->lock);
    int rc = -1;
    *rounds = 0;
    *max_round = 0;
    *total = 0;
    if (r->db) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(r->db,
                "SELECT COUNT(*), COALESCE(MAX(round),0), COALESCE(SUM(reclaimed),0)"
                " FROM recycle", -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) {
                *rounds = (uint64_t)sqlite3_column_int64(st, 0);
                *max_round = (uint64_t)sqlite3_column_int64(st, 1);
                *total = (uint64_t)sqlite3_column_int64(st, 2);
                rc = 0;
            }
            sqlite3_finalize(st);
        }
    } else if (r->csv) {
        /* CSV 回退后端没有聚合 SQL，逐行扫描文件统计。 */
        fflush(r->csv);
        FILE *f = fopen(r->csv_path, "r");
        if (f) {
            char line[256];
            int header = 1;
            unsigned long long rd = 0, rec = 0, tot = 0;
            double ts = 0;
            int tid = 0, scanned = 0, busy = 0;
            while (fgets(line, sizeof line, f)) {
                if (header) { header = 0; continue; }
                if (sscanf(line, "%llu,%lf,%d,%d,%llu,%d,%llu",
                           &rd, &ts, &tid, &scanned, &rec, &busy, &tot) == 7) {
                    (*rounds)++;
                    if ((uint64_t)rd > *max_round) *max_round = (uint64_t)rd;
                    *total += (uint64_t)rec;
                }
            }
            fclose(f);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

int rlog_query_rounds(rlog_t *r, int limit, long from, rlog_row_t **out) {
    if (!r || !out || limit <= 0) return -1;
    if (limit > 100000) limit = 100000;
    pthread_mutex_lock(&r->lock);
    rlog_row_t *rows = NULL;
    int n = 0;
    if (r->db) {
        sqlite3_stmt *st = NULL;
        char sql[256];
        if (from >= 0)
            snprintf(sql, sizeof sql,
                     "SELECT round,ts,thread_id,scanned,reclaimed,busy,total"
                     " FROM recycle WHERE round > ? ORDER BY id DESC LIMIT ?");
        else
            snprintf(sql, sizeof sql,
                     "SELECT round,ts,thread_id,scanned,reclaimed,busy,total"
                     " FROM recycle ORDER BY id DESC LIMIT ?");
        if (sqlite3_prepare_v2(r->db, sql, -1, &st, NULL) == SQLITE_OK) {
            int bind = 1;
            if (from >= 0) sqlite3_bind_int64(st, bind++, (sqlite3_int64)from);
            sqlite3_bind_int(st, bind, limit);
            rows = malloc((size_t)limit * sizeof(*rows));
            if (rows) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    rlog_row_t *w = &rows[n++];
                    w->round = (uint64_t)sqlite3_column_int64(st, 0);
                    w->ts = sqlite3_column_double(st, 1);
                    w->thread_id = sqlite3_column_int(st, 2);
                    w->scanned = sqlite3_column_int(st, 3);
                    w->reclaimed = sqlite3_column_int(st, 4);
                    w->busy = sqlite3_column_int(st, 5);
                    w->total = (uint64_t)sqlite3_column_int64(st, 6);
                }
                /* 库内按 id 倒序取最新若干轮，反转为与接口约定一致的升序。 */
                for (int i = 0, j = n - 1; i < j; i++, j--) {
                    rlog_row_t tmp = rows[i];
                    rows[i] = rows[j];
                    rows[j] = tmp;
                }
            }
            sqlite3_finalize(st);
        }
    } else if (r->csv) {
        fflush(r->csv);
        FILE *f = fopen(r->csv_path, "r");
        if (f) {
            char line[256];
            if (fgets(line, sizeof line, f)) {
                int cap = 64, total_n = 0;
                rlog_row_t *all = malloc((size_t)cap * sizeof(*all));
                while (all && fgets(line, sizeof line, f)) {
                    if (total_n == cap) { cap *= 2; all = realloc(all, (size_t)cap * sizeof(*all)); }
                    if (!all) break;
                    rlog_row_t *w = &all[total_n];
                    if (sscanf(line, "%llu,%lf,%d,%d,%d,%d,%llu",
                            (unsigned long long *)&w->round, &w->ts, &w->thread_id,
                            &w->scanned, &w->reclaimed, &w->busy,
                            (unsigned long long *)&w->total) == 7)
                        total_n++;
                }
                fclose(f);
                int lo = 0;
                if (from >= 0)
                    while (lo < total_n && (long)all[lo].round <= from) lo++;
                int hi = total_n;
                if (hi - lo > limit) lo = hi - limit;
                n = hi - lo;
                if (n > 0) {
                    rows = malloc((size_t)n * sizeof(*rows));
                    if (rows) memcpy(rows, all + lo, (size_t)n * sizeof(*rows));
                    else n = 0;
                }
                free(all);
            } else {
                fclose(f);
            }
        }
    }
    pthread_mutex_unlock(&r->lock);
    *out = rows;
    return n;
}

uint64_t rlog_total_reclaimed(rlog_t *r) {
    rlog_row_t *rows = NULL;
    int n = rlog_all(r, &rows);
    uint64_t sum = 0;
    for (int i = 0; i < n; i++) sum += (uint64_t)rows[i].reclaimed;
    free(rows);
    return sum;
}

const char *rlog_backend(rlog_t *r) { return r->backend; }
