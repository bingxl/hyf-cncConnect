/* shard_migrate.cpp - explicit migration from legacy main-DB samples to
 * shift-month DBs.  Uses the same shift_month_key() as the runtime facade.
 *
 * Safety: all month DBs are written and verified (count + min/max + ordered
 * row hash) before the main samples table is cleared.  Any failure keeps main
 * data.  --dry-run and --verify-only open the main DB read-only.
 */
#include "db/shard_migrate.hpp"
#include "db/shard.hpp"

#include <sqlite3.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace db {
namespace {

struct MonthStat {
    long long rows = 0;
    long long min_ts = 0;
    long long max_ts = 0;
    unsigned long long hash = 1469598103934665603ULL;
};

void hash_bytes(unsigned long long &h, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
}

void hash_i64(unsigned long long &h, long long v)
{
    hash_bytes(h, &v, sizeof(v));
}

void hash_text(unsigned long long &h, const char *p, int n)
{
    hash_i64(h, n);
    if (n > 0) hash_bytes(h, p, (size_t)n);
}

void hash_col(sqlite3_stmt *st, int col, unsigned long long &h)
{
    if (sqlite3_column_type(st, col) == SQLITE_NULL) {
        hash_i64(h, -1);
        return;
    }
    if (col == 0 || col == 7 || col == 8) {
        hash_i64(h, sqlite3_column_int64(st, col));
    } else {
        const unsigned char *t = sqlite3_column_text(st, col);
        int n = sqlite3_column_bytes(st, col);
        hash_text(h, t ? (const char *)t : "", n);
    }
}

bool exec(sqlite3 *db, const char *sql, std::string *err)
{
    char *e = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &e) != SQLITE_OK) {
        if (err) *err = e ? e : "sqlite error";
        if (e) sqlite3_free(e);
        return false;
    }
    return true;
}

bool table_exists(sqlite3 *db, const char *name)
{
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", -1, &st, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return ok;
}

bool has_column(sqlite3 *db, const char *table, const char *col)
{
    std::string sql = std::string("PRAGMA table_info(") + table + ");";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    bool found = false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *n = sqlite3_column_text(st, 1);
        if (n && strcmp((const char *)n, col) == 0) { found = true; break; }
    }
    sqlite3_finalize(st);
    return found;
}

const char *kSampleSelect =
    "SELECT ts,machine,execution,mode,tmmode,program,comment,part_total,power "
    "FROM samples ORDER BY ts,machine;";

const char *kSampleSelectNoPower =
    "SELECT ts,machine,execution,mode,tmmode,program,comment,part_total,NULL AS power "
    "FROM samples ORDER BY ts,machine;";

const char *kSampleInsert =
    "INSERT OR REPLACE INTO samples(ts,machine,execution,mode,tmmode,program,comment,part_total,power) "
    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9);";

const char *kMonthSchema =
    "CREATE TABLE IF NOT EXISTS samples("
    "  ts INTEGER NOT NULL,"
    "  machine VARCHAR(64) NOT NULL,"
    "  execution TEXT, mode TEXT, tmmode TEXT,"
    "  program TEXT, comment TEXT,"
    "  part_total INTEGER, power INTEGER,"
    "  PRIMARY KEY(ts, machine));"
    "CREATE INDEX IF NOT EXISTS idx_samples_machine ON samples(machine, ts);";

void bind_row(sqlite3_stmt *dst, sqlite3_stmt *src)
{
    for (int i = 1; i <= 9; i++) {
        int t = sqlite3_column_type(src, i - 1);
        if (t == SQLITE_NULL) sqlite3_bind_null(dst, i);
        else if (t == SQLITE_INTEGER) sqlite3_bind_int64(dst, i, sqlite3_column_int64(src, i - 1));
        else {
            const unsigned char *p = sqlite3_column_text(src, i - 1);
            sqlite3_bind_text(dst, i, p ? (const char *)p : "", sqlite3_column_bytes(src, i - 1), SQLITE_TRANSIENT);
        }
    }
}

void hash_row(sqlite3_stmt *st, unsigned long long &h)
{
    for (int i = 0; i < 9; i++) hash_col(st, i, h);
}

bool read_month_stats(sqlite3 *m, const char *select, MonthStat &out)
{
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(m, select, -1, &st, nullptr) != SQLITE_OK) return false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        long long ts = sqlite3_column_int64(st, 0);
        if (out.rows == 0 || ts < out.min_ts) out.min_ts = ts;
        if (out.rows == 0 || ts > out.max_ts) out.max_ts = ts;
        out.rows++;
        hash_row(st, out.hash);
    }
    sqlite3_finalize(st);
    return true;
}

/* Verify a single month DB against expected stats. */
bool verify_month(const std::string &path, const std::string &ym,
                  const MonthStat &expect, const char *select)
{
    sqlite3 *m = nullptr;
    if (sqlite3_open_v2(path.c_str(), &m, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        fprintf(stderr, "[verify] missing/unreadable month db %s\n", path.c_str());
        if (m) sqlite3_close(m);
        return false;
    }
    MonthStat got;
    bool ok = read_month_stats(m, select, got);
    sqlite3_close(m);
    if (!ok) {
        fprintf(stderr, "[verify] cannot read %s\n", path.c_str());
        return false;
    }
    if (got.rows != expect.rows || got.min_ts != expect.min_ts ||
        got.max_ts != expect.max_ts || got.hash != expect.hash) {
        fprintf(stderr, "[verify] %s mismatch: rows %lld/%lld min %lld/%lld max %lld/%lld hash %llu/%llu\n",
                ym.c_str(), got.rows, expect.rows, got.min_ts, expect.min_ts,
                got.max_ts, expect.max_ts, got.hash, expect.hash);
        return false;
    }
    return true;
}

/* Post-migration verification using shard_months (main samples is empty). */
bool verify_migrated_state(sqlite3 *main_db, const std::string &base_db)
{
    bool ok = true;
    long long total = 0;
    int months = 0;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(main_db, "SELECT ym,first_ts,last_ts FROM shard_months ORDER BY ym;",
                           -1, &st, nullptr) != SQLITE_OK) {
        fprintf(stderr, "[verify] cannot read shard_months\n");
        return false;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *u = sqlite3_column_text(st, 0);
        std::string ym = u ? (const char *)u : "";
        long long first_ts = sqlite3_column_int64(st, 1);
        long long last_ts = sqlite3_column_int64(st, 2);
        months++;
        std::string path = month_path(base_db, ym);
        sqlite3 *m = nullptr;
        if (sqlite3_open_v2(path.c_str(), &m, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            fprintf(stderr, "[verify] missing month db %s\n", path.c_str());
            if (m) sqlite3_close(m);
            ok = false;
            continue;
        }
        long long c = 0, mn = 0, mx = 0;
        bool have = false;
        sqlite3_stmt *q = nullptr;
        if (sqlite3_prepare_v2(m, kSampleSelect, -1, &q, nullptr) != SQLITE_OK) {
            fprintf(stderr, "[verify] cannot read %s\n", path.c_str());
            ok = false;
        } else {
            while (sqlite3_step(q) == SQLITE_ROW) {
                long long ts = sqlite3_column_int64(q, 0);
                if (shift_month_key(ts) != ym) {
                    fprintf(stderr, "[verify] %s contains ts=%lld belonging to %s\n",
                            ym.c_str(), ts, shift_month_key(ts).c_str());
                    ok = false;
                    break;
                }
                if (!have || ts < mn) mn = ts;
                if (!have || ts > mx) mx = ts;
                have = true;
                c++;
            }
            sqlite3_finalize(q);
        }
        sqlite3_close(m);
        if (have && (mn < first_ts || mx >= last_ts)) {
            fprintf(stderr, "[verify] %s rows [%lld,%lld] outside bounds [%lld,%lld)\n",
                    ym.c_str(), mn, mx, first_ts, last_ts);
            ok = false;
        }
        total += c;
        printf("  %s rows=%lld min=%lld max=%lld bounds=[%lld,%lld)\n",
               ym.c_str(), c, have ? mn : 0, have ? mx : 0, first_ts, last_ts);
    }
    sqlite3_finalize(st);
    printf("[verify] shard index: %d months, %lld rows in month DBs; main samples empty\n",
           months, total);
    return ok;
}

} // namespace

int migrate_shards(const ShardMigrateOptions &opt)
{
    const bool read_only = opt.dry_run || opt.verify_only;
    sqlite3 *main_db = nullptr;
    if (sqlite3_open_v2(opt.db_path.c_str(), &main_db,
                        read_only ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE),
                        nullptr) != SQLITE_OK) {
        fprintf(stderr, "[migrate] cannot open %s: %s\n", opt.db_path.c_str(),
                main_db ? sqlite3_errmsg(main_db) : "open failed");
        if (main_db) sqlite3_close(main_db);
        return 1;
    }
    sqlite3_busy_timeout(main_db, 5000);

    std::string err;
    /* integrity check result is a result set; use a simple prepared query. */
    {
        sqlite3_stmt *ic = nullptr;
        bool ic_ok = true;
        if (sqlite3_prepare_v2(main_db, "PRAGMA integrity_check;", -1, &ic, nullptr) != SQLITE_OK ||
            sqlite3_step(ic) != SQLITE_ROW) {
            ic_ok = false;
        } else {
            const unsigned char *t = sqlite3_column_text(ic, 0);
            if (!t || strcmp((const char *)t, "ok") != 0) {
                fprintf(stderr, "[migrate] integrity_check: %s\n", t ? (const char *)t : "(null)");
                ic_ok = false;
            }
        }
        if (ic) sqlite3_finalize(ic);
        if (!ic_ok) {
            fprintf(stderr, "[migrate] integrity check failed\n");
            sqlite3_close(main_db);
            return 1;
        }
    }

    if (!table_exists(main_db, "samples")) {
        fprintf(stderr, "[migrate] no samples table in %s\n", opt.db_path.c_str());
        sqlite3_close(main_db);
        return 1;
    }

    bool has_power = has_column(main_db, "samples", "power");
    if (!read_only && !has_power) {
        if (!exec(main_db, "ALTER TABLE samples ADD COLUMN power INTEGER;", &err)) {
            fprintf(stderr, "[migrate] add power failed: %s\n", err.c_str());
            sqlite3_close(main_db);
            return 1;
        }
        has_power = true;
    }
    const char *sample_select = has_power ? kSampleSelect : kSampleSelectNoPower;

    sqlite3_stmt *sel = nullptr;
    if (sqlite3_prepare_v2(main_db, sample_select, -1, &sel, nullptr) != SQLITE_OK) {
        fprintf(stderr, "[migrate] prepare select failed: %s\n", sqlite3_errmsg(main_db));
        sqlite3_close(main_db);
        return 1;
    }

    std::map<std::string, MonthStat> stats;
    long long total = 0;
    while (sqlite3_step(sel) == SQLITE_ROW) {
        long long ts = sqlite3_column_int64(sel, 0);
        std::string ym = shift_month_key(ts);
        MonthStat &s = stats[ym];
        if (s.rows == 0 || ts < s.min_ts) s.min_ts = ts;
        if (s.rows == 0 || ts > s.max_ts) s.max_ts = ts;
        s.rows++;
        hash_row(sel, s.hash);
        total++;
    }
    sqlite3_finalize(sel);

    printf("[migrate] db=%s rows=%lld months=%zu power_column=%s\n",
           opt.db_path.c_str(), total, stats.size(), has_power ? "yes" : "no");
    for (const auto &kv : stats) {
        long long b0 = 0, b1 = 0;
        month_bounds(kv.first, &b0, &b1);
        printf("  %s rows=%lld min=%lld max=%lld bounds=[%lld,%lld)\n",
               kv.first.c_str(), kv.second.rows, kv.second.min_ts, kv.second.max_ts, b0, b1);
    }

    if (opt.dry_run) {
        printf("[migrate] dry-run only, no files or schema changed\n");
        sqlite3_close(main_db);
        return 0;
    }

    if (opt.verify_only) {
        bool ok = true;
        if (total > 0) {
            for (const auto &kv : stats) {
                if (!verify_month(month_path(opt.db_path, kv.first), kv.first,
                                  kv.second, kSampleSelect))
                    ok = false;
            }
        } else if (table_exists(main_db, "shard_months")) {
            ok = verify_migrated_state(main_db, opt.db_path);
        } else {
            printf("[verify] main samples empty and no shard_months table\n");
        }
        sqlite3_close(main_db);
        return ok ? 0 : 1;
    }

    if (total == 0) {
        printf("[migrate] main samples is empty; nothing to migrate\n");
        sqlite3_close(main_db);
        return 0;
    }

    /* Write all month DBs in a transaction per month. */
    std::map<std::string, sqlite3 *> months;
    bool failed = false;
    for (const auto &kv : stats) {
        const std::string &ym = kv.first;
        std::string path = month_path(opt.db_path, ym);
        sqlite3 *m = nullptr;
        if (sqlite3_open(path.c_str(), &m) != SQLITE_OK) {
            fprintf(stderr, "[migrate] cannot open month db %s: %s\n", path.c_str(),
                    m ? sqlite3_errmsg(m) : "open failed");
            if (m) sqlite3_close(m);
            failed = true;
            break;
        }
        sqlite3_busy_timeout(m, 5000);
        if (!exec(m, kMonthSchema, &err)) {
            fprintf(stderr, "[migrate] schema %s failed: %s\n", path.c_str(), err.c_str());
            sqlite3_close(m);
            failed = true;
            break;
        }
        months[ym] = m;
    }

    if (!failed) {
        for (auto &kv : months) {
            if (!exec(kv.second, "BEGIN IMMEDIATE;", &err)) { failed = true; break; }
        }
    }

    if (!failed) {
        sqlite3_stmt *src = nullptr;
        if (sqlite3_prepare_v2(main_db, sample_select, -1, &src, nullptr) != SQLITE_OK) {
            failed = true;
        } else {
            std::map<std::string, sqlite3_stmt *> ins;
            for (auto &kv : months) {
                sqlite3_stmt *w = nullptr;
                if (sqlite3_prepare_v2(kv.second, kSampleInsert, -1, &w, nullptr) != SQLITE_OK) {
                    failed = true;
                    break;
                }
                ins[kv.first] = w;
            }
            while (!failed && sqlite3_step(src) == SQLITE_ROW) {
                long long ts = sqlite3_column_int64(src, 0);
                std::string ym = shift_month_key(ts);
                auto it = ins.find(ym);
                if (it == ins.end()) { failed = true; break; }
                sqlite3_stmt *w = it->second;
                sqlite3_reset(w);
                sqlite3_clear_bindings(w);
                bind_row(w, src);
                if (sqlite3_step(w) != SQLITE_DONE) {
                    fprintf(stderr, "[migrate] insert %s failed: %s\n", ym.c_str(),
                            sqlite3_errmsg(months[ym]));
                    failed = true;
                    break;
                }
            }
            if (src) sqlite3_finalize(src);
            for (auto &kv : ins) sqlite3_finalize(kv.second);
        }
    }

    if (failed) {
        for (auto &kv : months) {
            exec(kv.second, "ROLLBACK;", nullptr);
            sqlite3_close(kv.second);
        }
        fprintf(stderr, "[migrate] failed; main samples kept\n");
        sqlite3_close(main_db);
        return 1;
    }

    /* Commit month DBs, then verify counts/min/max/hash against source. */
    for (auto &kv : months) {
        if (!exec(kv.second, "COMMIT;", &err)) {
            fprintf(stderr, "[migrate] commit %s failed: %s\n", kv.first.c_str(), err.c_str());
            failed = true;
        }
    }
    if (!failed) {
        for (const auto &kv : stats) {
            sqlite3 *m = months[kv.first];
            MonthStat got;
            if (!read_month_stats(m, kSampleSelect, got)) {
                fprintf(stderr, "[migrate] cannot re-read %s\n", kv.first.c_str());
                failed = true;
                break;
            }
            if (got.rows != kv.second.rows || got.min_ts != kv.second.min_ts ||
                got.max_ts != kv.second.max_ts || got.hash != kv.second.hash) {
                fprintf(stderr, "[migrate] verify %s failed: rows %lld/%lld hash %llu/%llu\n",
                        kv.first.c_str(), got.rows, kv.second.rows, got.hash, kv.second.hash);
                failed = true;
                break;
            }
        }
    }

    if (failed) {
        for (auto &kv : months) sqlite3_close(kv.second);
        fprintf(stderr, "[migrate] verification failed; main samples kept\n");
        sqlite3_close(main_db);
        return 1;
    }

    /* Register shard index and clear main samples only after full verification. */
    exec(main_db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr);
    if (!exec(main_db, "BEGIN IMMEDIATE;", &err)) {
        fprintf(stderr, "[migrate] main begin failed: %s\n", err.c_str());
        for (auto &kv : months) sqlite3_close(kv.second);
        sqlite3_close(main_db);
        return 1;
    }
    if (!exec(main_db,
              "CREATE TABLE IF NOT EXISTS shard_months("
              "ym TEXT PRIMARY KEY, first_ts INTEGER, last_ts INTEGER);", &err)) {
        fprintf(stderr, "[migrate] create shard_months failed: %s\n", err.c_str());
        failed = true;
    }
    for (const auto &kv : stats) {
        if (failed) break;
        long long b0 = 0, b1 = 0;
        month_bounds(kv.first, &b0, &b1);
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(main_db,
                "INSERT OR REPLACE INTO shard_months(ym,first_ts,last_ts) VALUES(?1,?2,?3);",
                -1, &st, nullptr) != SQLITE_OK) {
            failed = true;
            break;
        }
        sqlite3_bind_text(st, 1, kv.first.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, b0);
        sqlite3_bind_int64(st, 3, b1);
        if (sqlite3_step(st) != SQLITE_DONE) failed = true;
        sqlite3_finalize(st);
    }
    if (!failed && !exec(main_db, "DELETE FROM samples;", &err)) {
        fprintf(stderr, "[migrate] delete main samples failed: %s\n", err.c_str());
        failed = true;
    }
    if (failed) {
        exec(main_db, "ROLLBACK;", nullptr);
        for (auto &kv : months) sqlite3_close(kv.second);
        fprintf(stderr, "[migrate] main update failed; main samples kept\n");
        sqlite3_close(main_db);
        return 1;
    }
    if (!exec(main_db, "COMMIT;", &err)) {
        fprintf(stderr, "[migrate] main commit failed: %s\n", err.c_str());
        for (auto &kv : months) sqlite3_close(kv.second);
        sqlite3_close(main_db);
        return 1;
    }
    for (auto &kv : months) {
        sqlite3_exec(kv.second, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
        sqlite3_close(kv.second);
    }
    sqlite3_exec(main_db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
    sqlite3_close(main_db);
    printf("[migrate] done: %lld rows migrated to %zu month DBs; main samples cleared\n",
           total, stats.size());
    return 0;
}

} // namespace db
