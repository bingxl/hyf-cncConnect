/* db.cpp - SQLite 后端实现（数据库抽象层）
 *
 * 采样表按月分库：
 *   - samples 的写入/查询按“班次月”路由到 <base>_YYYYMM.db；
 *   - alarms / stream_state 等仍留在主库 <base>.db（stream 游标必须全局，
 *     报警要跨月保持 active 语义）；
 *   - 上层（mtc_stats / webserver）仍只依赖 Database / Statement，
 *     不需要感知分库，改动最小。
 *
 * 班次月归属：ts 先减 08:30 再取本地月份（白班 08:30 开始新班次日），
 * 例如 9/1 08:00 的数据归属 8 月(→ <base>_202608.db)。
 *
 * 月库索引：主库中的 shard_months(ym,first_ts,last_ts) 记录已建月库，
 * 避免扫描文件系统；读查询若带 ts 范围则直接按月键推算。
 */
#include "db/db.hpp"

#include <sqlite3.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace db {
namespace {

/* 班次日偏移：08:30 */
const long long kShiftOffsetSec = 8 * 3600 + 30 * 60;

const char *kShardIndexTable =
    "CREATE TABLE IF NOT EXISTS shard_months("
    "  ym TEXT PRIMARY KEY, first_ts INTEGER, last_ts INTEGER);";

const char *kSampleUpsertSql =
    "INSERT OR REPLACE INTO samples(ts,machine,execution,mode,tmmode,"
    "program,comment,part_total,power) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9);";

/* ---------------- 小工具 ---------------- */

std::string lower_s(std::string s)
{
    for (auto &c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool icontains(const std::string &hay, const char *needle)
{
    return lower_s(hay).find(needle) != std::string::npos;
}

std::string trim_s(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' ||
                     s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

bool file_exists(const std::string &p)
{
    FILE *f = fopen(p.c_str(), "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

/* 班次月键 "YYYYMM"：localtime(ts - 08:30) 的月份 */
std::string shift_month_key(long long ts)
{
    time_t t = (time_t)(ts - kShiftOffsetSec);
    struct tm lt;
    localtime_s(&lt, &t);
    char b[16];
    _snprintf(b, sizeof(b), "%04d%02d", lt.tm_year + 1900, lt.tm_mon + 1);
    return b;
}

long long local_ts(int y, int mo, int d, int h, int mi)
{
    struct tm t = {};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_isdst = -1;
    return (long long)mktime(&t);
}

/* 月库覆盖的 ts 半开区间 [start,end)（含 08:30 偏移） */
void month_bounds(const std::string &ym, long long *start, long long *end)
{
    int y = atoi(ym.substr(0, 4).c_str());
    int m = atoi(ym.substr(4, 2).c_str());
    if (start) *start = local_ts(y, m, 1, 8, 30);
    if (end)
        *end = (m == 12) ? local_ts(y + 1, 1, 1, 8, 30) : local_ts(y, m + 1, 1, 8, 30);
}

std::string month_key_next(const std::string &ym)
{
    int y = atoi(ym.substr(0, 4).c_str());
    int m = atoi(ym.substr(4, 2).c_str());
    if (++m > 12) { m = 1; y++; }
    char b[16];
    _snprintf(b, sizeof(b), "%04d%02d", y, m);
    return b;
}

std::string path_dir(const std::string &p)
{
    size_t s = p.find_last_of("\\/");
    return s == std::string::npos ? std::string() : p.substr(0, s + 1);
}

std::string path_stem(const std::string &p)
{
    size_t s = p.find_last_of("\\/");
    std::string base = (s == std::string::npos) ? p : p.substr(s + 1);
    size_t d = base.find_last_of('.');
    if (d != std::string::npos) base = base.substr(0, d);
    return base;
}

/* ---------------- SQLite 单连接（主库 / 月库通用） ---------------- */

class SqliteStatement : public Statement {
public:
    SqliteStatement(sqlite3 *conn, sqlite3_stmt *st)
        : conn_(conn), st_(st), rc_(SQLITE_DONE) {}

    ~SqliteStatement() override
    {
        if (st_) sqlite3_finalize(st_);
    }

    bool step() override
    {
        rc_ = sqlite3_step(st_);
        return rc_ == SQLITE_ROW;
    }
    bool ok() const override { return rc_ == SQLITE_ROW || rc_ == SQLITE_DONE; }

    void bind_int64(int idx, long long v) override { sqlite3_bind_int64(st_, idx, v); }
    void bind_int(int idx, int v) override { sqlite3_bind_int(st_, idx, v); }
    void bind_text(int idx, const std::string &v) override
    {
        sqlite3_bind_text(st_, idx, v.c_str(), -1, SQLITE_TRANSIENT);
    }
    void reset() override
    {
        sqlite3_reset(st_);
        sqlite3_clear_bindings(st_);
        rc_ = SQLITE_DONE;
    }

    long long column_int64(int idx) const override { return sqlite3_column_int64(st_, idx); }
    int column_int(int idx) const override { return sqlite3_column_int(st_, idx); }
    std::string column_text(int idx) const override
    {
        const unsigned char *p = sqlite3_column_text(st_, idx);
        return p ? reinterpret_cast<const char *>(p) : "";
    }
    bool column_is_null(int idx) const override
    {
        return sqlite3_column_type(st_, idx) == SQLITE_NULL;
    }

    long long affected_rows() override { return sqlite3_changes(conn_); }

private:
    sqlite3 *conn_ = nullptr;
    sqlite3_stmt *st_ = nullptr;
    int rc_ = SQLITE_DONE;
};

class SqliteDatabase : public Database {
public:
    explicit SqliteDatabase(sqlite3 *conn) : conn_(conn) {}
    ~SqliteDatabase() override
    {
        if (conn_) sqlite3_close(conn_);
    }

    Backend backend() const override { return Backend::Sqlite; }

    bool exec(const std::string &sql) override
    {
        char *err = nullptr;
        if (sqlite3_exec(conn_, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            err_ = err ? err : "sqlite error";
            sqlite3_free(err);
            return false;
        }
        return true;
    }

    std::unique_ptr<Statement> prepare(const std::string &sql) override
    {
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(conn_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
            err_ = sqlite3_errmsg(conn_);
            return nullptr;
        }
        return std::make_unique<SqliteStatement>(conn_, st);
    }

    bool begin() override { return exec("BEGIN;"); }
    bool commit() override { return exec("COMMIT;"); }
    bool rollback() override { return exec("ROLLBACK;"); }
    std::string last_error() const override { return err_; }

private:
    sqlite3 *conn_ = nullptr;
    std::string err_;
};

/* ---------------- 绑定值暂存（供多库重放） ---------------- */

struct Binds {
    std::map<int, long long> ints;
    std::map<int, std::string> texts;

    void clear()
    {
        ints.clear();
        texts.clear();
    }
    void apply(Statement &st) const
    {
        for (const auto &kv : ints) st.bind_int64(kv.first, kv.second);
        for (const auto &kv : texts) st.bind_text(kv.first, kv.second);
    }
};

class ShardedDatabase;

/* 采样写入：按参数1(ts)所在班次月路由到对应月库 */
class ShardWriter : public Statement {
public:
    ShardWriter(ShardedDatabase *d, const std::string &sql) : d_(d), sql_(sql) {}

    bool step() override;
    bool ok() const override { return ok_; }
    void bind_int64(int idx, long long v) override;
    void bind_int(int idx, int v) override { b_.ints[idx] = v; }
    void bind_text(int idx, const std::string &v) override { b_.texts[idx] = v; }
    void reset() override;
    long long column_int64(int) const override { return 0; }
    int column_int(int) const override { return 0; }
    std::string column_text(int) const override { return ""; }
    bool column_is_null(int) const override { return true; }
    long long affected_rows() override { return affected_; }

private:
    ShardedDatabase *d_;
    std::string sql_;
    Binds b_;
    long long ts_ = -1;
    bool ok_ = true;
    long long affected_ = 0;
    std::map<std::string, std::unique_ptr<Statement>> stmts_;
};

/* 采样读取：按月库顺序串联（每月内 ORDER BY ts，月按时间递增拼接，
   同一机台的时间序仍严格递增）；聚合查询（COUNT/MIN/MAX、GROUP BY machine）
   跨月合并。 */
class ShardReader : public Statement {
public:
    ShardReader(ShardedDatabase *d, const std::string &sql) : d_(d), sql_(sql) {}

    bool step() override;
    bool ok() const override { return ok_; }
    void bind_int64(int idx, long long v) override { b_.ints[idx] = v; have_.insert(idx); }
    void bind_int(int idx, int v) override { b_.ints[idx] = v; have_.insert(idx); }
    void bind_text(int idx, const std::string &v) override { b_.texts[idx] = v; }
    void reset() override;
    long long column_int64(int idx) const override;
    int column_int(int idx) const override { return (int)column_int64(idx); }
    std::string column_text(int idx) const override;
    bool column_is_null(int idx) const override;
    long long affected_rows() override { return 0; }

private:
    enum Mode { Plain, GlobalAgg, GroupByMachine };
    struct AggRow {
        std::string key;
        long long v[3] = { 0, 0, 0 };
        bool nul[3] = { true, true, true };
    };

    void init();
    void load_aggregate();

    ShardedDatabase *d_;
    std::string sql_;
    Binds b_;
    std::set<int> have_;
    Mode mode_ = Plain;
    bool inited_ = false;
    std::vector<std::string> months_;
    size_t mi_ = 0;
    std::unique_ptr<Statement> cur_;
    bool ok_ = true;
    std::vector<AggRow> agg_;
    size_t ai_ = 0, curAgg_ = 0;
    bool aggLoaded_ = false;
};

/* 采样清理：按月库执行；整月早于 cutoff 的月库直接删文件 */
class ShardDelete : public Statement {
public:
    ShardDelete(ShardedDatabase *d, const std::string &sql) : d_(d), sql_(sql) {}

    bool step() override;
    bool ok() const override { return ok_; }
    void bind_int64(int idx, long long v) override { b_.ints[idx] = v; }
    void bind_int(int idx, int v) override { b_.ints[idx] = v; }
    void bind_text(int idx, const std::string &v) override { b_.texts[idx] = v; }
    void reset() override { b_.clear(); ok_ = true; affected_ = 0; }
    long long column_int64(int) const override { return 0; }
    int column_int(int) const override { return 0; }
    std::string column_text(int) const override { return ""; }
    bool column_is_null(int) const override { return true; }
    long long affected_rows() override { return affected_; }

private:
    ShardedDatabase *d_;
    std::string sql_;
    Binds b_;
    bool ok_ = true;
    long long affected_ = 0;
};

/* ---------------- 分库门面 ---------------- */

class ShardedDatabase : public Database {
public:
    ShardedDatabase(std::unique_ptr<SqliteDatabase> main, const std::string &dir,
                    const std::string &stem)
        : main_(std::move(main)), dir_(dir), stem_(stem)
    {
        main_->exec(kShardIndexTable); /* 月库索引表（幂等；失败仅影响索引） */
    }

    Backend backend() const override { return Backend::Sqlite; }

    bool exec(const std::string &sql) override
    {
        if (!main_->exec(sql)) {
            err_ = main_->last_error();
            return false;
        }
        /* 记录 samples 的 CREATE DDL，月库新建时据此建表;
           建表完成后触发一次遗留数据迁移。 */
        if (record_ddl(sql)) maybe_migrate();
        return true;
    }

    /* 非样本表直接走主库；样本表按 SQL 语义分发到分库语句 */
    std::unique_ptr<Statement> prepare(const std::string &sql) override;

    bool begin() override
    {
        inTx_ = true;
        return true;
    }
    bool commit() override { return end_tx(true); }
    bool rollback() override { return end_tx(false); }

    std::string last_error() const override { return err_; }

    /* ---- 供分库语句使用 ---- */
    SqliteDatabase *main_db() { return main_.get(); }

    /* ym 为空串表示主库（未迁移/无月库时的回退） */
    SqliteDatabase *month_db(const std::string &ym, bool create)
    {
        if (ym.empty()) return main_.get();
        auto it = months_.find(ym);
        if (it != months_.end()) return it->second.get();
        const std::string path = month_path(ym);
        if (!create && !file_exists(path)) return nullptr;
        sqlite3 *conn = nullptr;
        if (sqlite3_open(path.c_str(), &conn) != SQLITE_OK) {
            if (conn) sqlite3_close(conn);
            return nullptr;
        }
        auto m = std::unique_ptr<SqliteDatabase>(new SqliteDatabase(conn));
        if (create)
            for (const auto &ddl : sampleDdl_) m->exec(ddl);
        SqliteDatabase *raw = m.get();
        months_[ym] = std::move(m);
        return raw;
    }

    /* 登记月库索引；若处于事务中则在该月库上延迟开启事务 */
    void note_write(const std::string &ym)
    {
        long long s = 0, e = 0;
        month_bounds(ym, &s, &e);
        if (auto st = main_->prepare(
                "INSERT OR REPLACE INTO shard_months(ym,first_ts,last_ts) VALUES(?1,?2,?3);")) {
            st->bind_text(1, ym);
            st->bind_int64(2, s);
            st->bind_int64(3, e);
            st->step();
        }
        if (inTx_ && !txMonths_.count(ym)) {
            if (SqliteDatabase *m = month_db(ym, true)) {
                m->begin();
                txMonths_.insert(ym);
            }
        }
    }

    std::vector<std::string> all_months()
    {
        std::vector<std::string> v;
        if (auto st = main_->prepare("SELECT ym FROM shard_months ORDER BY ym;"))
            while (st->step()) v.push_back(st->column_text(0));
        return v;
    }

    /* 读查询要扫描的月库：给定 ts 范围则按月键推算，否则取索引中全部月库 */
    std::vector<std::string> read_months(long long f, long long t, bool haveRange)
    {
        std::vector<std::string> v;
        if (haveRange && t >= f) {
            std::string ym = shift_month_key(f);
            const std::string last = shift_month_key(t);
            for (int guard = 0; guard < 1200; guard++) {
                v.push_back(ym);
                if (ym == last) break;
                ym = month_key_next(ym);
            }
        } else {
            v = all_months();
        }
        if (v.empty()) v.push_back(""); /* 回退主库 */
        return v;
    }

    /* 删除某月库文件；rowsOut 返回其样本数（用于 prune 统计） */
    void drop_month(const std::string &ym, long long *rowsOut)
    {
        long long rows = 0;
        if (SqliteDatabase *m = month_db(ym, false)) {
            if (auto st = m->prepare("SELECT COUNT(*) FROM samples;"))
                if (st->step()) rows = st->column_int64(0);
        }
        months_.erase(ym); /* 关闭连接 */
        std::remove(month_path(ym).c_str());
        if (auto st = main_->prepare("DELETE FROM shard_months WHERE ym=?1;")) {
            st->bind_text(1, ym);
            st->step();
        }
        if (rowsOut) *rowsOut = rows;
    }

private:
    std::string month_path(const std::string &ym) const
    {
        return dir_ + stem_ + "_" + ym + ".db";
    }

    /* 记录 samples 的 CREATE 语句（按月库重建表/索引） */
    bool record_ddl(const std::string &sql)
    {
        bool rec = false;
        size_t i = 0;
        while (i < sql.size()) {
            size_t j = sql.find(';', i);
            std::string part = sql.substr(i, j == std::string::npos ? std::string::npos : j - i);
            i = (j == std::string::npos) ? sql.size() : j + 1;
            std::string t = trim_s(part);
            std::string lt = lower_s(t);
            if (lt.compare(0, 6, "create") == 0 && lt.find("samples") != std::string::npos) {
                if (std::find(sampleDdl_.begin(), sampleDdl_.end(), t) == sampleDdl_.end())
                    sampleDdl_.push_back(t);
                rec = true;
            }
        }
        return rec;
    }

    /* 一次性把主库遗留的 samples 拆分到月库（幂等，由建表 DDL 触发） */
    void maybe_migrate()
    {
        if (migrated_) return;
        if (!main_->prepare("SELECT ts FROM samples LIMIT 1;")) return; /* 表尚未创建 */

        /* 旧库补 power 列，保证下面 SELECT 可读 */
        if (!main_->prepare("SELECT power FROM samples LIMIT 1;"))
            main_->exec("ALTER TABLE samples ADD COLUMN power INTEGER;");

        auto st = main_->prepare(
            "SELECT ts,machine,execution,mode,tmmode,program,comment,part_total,power "
            "FROM samples;");
        if (!st) {
            migrated_ = true;
            return;
        }

        std::map<std::string, std::unique_ptr<Statement>> ins;
        std::vector<std::string> began;
        bool any = false;
        while (st->step()) {
            const long long ts = st->column_int64(0);
            const std::string ym = shift_month_key(ts);
            SqliteDatabase *m = month_db(ym, true);
            if (!m) continue;
            auto it = ins.find(ym);
            if (it == ins.end()) {
                auto s2 = m->prepare(kSampleUpsertSql);
                if (!s2) continue;
                m->begin();
                began.push_back(ym);
                it = ins.emplace(ym, std::move(s2)).first;
            }
            Statement *w = it->second.get();
            w->reset();
            w->bind_int64(1, ts);
            w->bind_text(2, st->column_text(1));
            w->bind_text(3, st->column_text(2));
            w->bind_text(4, st->column_text(3));
            w->bind_text(5, st->column_text(4));
            w->bind_text(6, st->column_text(5));
            w->bind_text(7, st->column_text(6));
            w->bind_int64(8, st->column_int64(7));
            w->bind_int(9, st->column_is_null(8) ? -1 : st->column_int(8));
            w->step();
            any = true;
        }
        for (const auto &ym : began) {
            if (SqliteDatabase *m = month_db(ym, false)) m->commit();
            note_write(ym);
        }
        if (any) main_->exec("DELETE FROM samples;");
        migrated_ = true;
    }

    bool end_tx(bool doCommit)
    {
        bool ok = true;
        for (const auto &ym : txMonths_) {
            auto it = months_.find(ym);
            if (it == months_.end()) continue;
            bool r = doCommit ? it->second->commit() : it->second->rollback();
            if (!r) ok = false;
        }
        txMonths_.clear();
        if (mainTx_) {
            bool r = doCommit ? main_->commit() : main_->rollback();
            if (!r) ok = false;
            mainTx_ = false;
        }
        inTx_ = false;
        return ok;
    }

    std::unique_ptr<SqliteDatabase> main_;
    std::string dir_, stem_, err_;
    std::map<std::string, std::unique_ptr<SqliteDatabase>> months_;
    std::vector<std::string> sampleDdl_;
    std::set<std::string> txMonths_;
    bool inTx_ = false, mainTx_ = false, migrated_ = false;
};

/* ---------------- 分库语句实现 ---------------- */

void ShardWriter::bind_int64(int idx, long long v)
{
    b_.ints[idx] = v;
    if (idx == 1) ts_ = v; /* 参数1 = ts，决定所属月库 */
}

void ShardWriter::reset()
{
    b_.clear();
    ts_ = -1;
    ok_ = true;
    affected_ = 0;
    for (auto &kv : stmts_) kv.second->reset();
}

bool ShardWriter::step()
{
    if (ts_ < 0) {
        ok_ = false;
        return false;
    }
    const std::string ym = shift_month_key(ts_);
    SqliteDatabase *m = d_->month_db(ym, true);
    if (!m) {
        ok_ = false;
        return false;
    }
    auto it = stmts_.find(ym);
    if (it == stmts_.end()) {
        auto s2 = m->prepare(sql_);
        if (!s2) {
            ok_ = false;
            return false;
        }
        it = stmts_.emplace(ym, std::move(s2)).first;
    }
    Statement *w = it->second.get();
    b_.apply(*w);
    d_->note_write(ym);
    const bool row = w->step();
    ok_ = w->ok();
    affected_ = w->affected_rows();
    return row;
}

void ShardReader::init()
{
    const bool haveRange = have_.count(1) && have_.count(2);
    const long long f = haveRange ? b_.ints[1] : 0;
    const long long t = haveRange ? b_.ints[2] : 0;
    months_ = d_->read_months(f, t, haveRange);

    const std::string l = lower_s(sql_);
    if (l.find("group by machine") != std::string::npos)
        mode_ = GroupByMachine;
    else if (l.find("count(") != std::string::npos)
        mode_ = GlobalAgg;
    else
        mode_ = Plain;
}

void ShardReader::reset()
{
    b_.clear();
    have_.clear();
    inited_ = false;
    months_.clear();
    mi_ = 0;
    cur_.reset();
    agg_.clear();
    ai_ = curAgg_ = 0;
    aggLoaded_ = false;
    ok_ = true;
}

void ShardReader::load_aggregate()
{
    AggRow global;
    global.nul[0] = false; /* COUNT 行始终存在 */
    std::map<std::string, AggRow> byKey;

    for (const auto &ym : months_) {
        SqliteDatabase *m = d_->month_db(ym, false);
        if (!m) continue;
        auto st = m->prepare(sql_);
        if (!st) continue;
        b_.apply(*st);
        while (st->step()) {
            if (mode_ == GlobalAgg) {
                global.v[0] += st->column_int64(0);
                if (!st->column_is_null(1)) {
                    const long long v = st->column_int64(1);
                    if (global.nul[1] || v < global.v[1]) global.v[1] = v;
                    global.nul[1] = false;
                }
                if (!st->column_is_null(2)) {
                    const long long v = st->column_int64(2);
                    if (global.nul[2] || v > global.v[2]) global.v[2] = v;
                    global.nul[2] = false;
                }
            } else {
                const std::string k = st->column_text(0);
                AggRow &r = byKey[k];
                r.key = k;
                r.nul[0] = false;
                if (!st->column_is_null(1)) {
                    const long long v = st->column_int64(1);
                    if (r.nul[1] || v < r.v[1]) r.v[1] = v;
                    r.nul[1] = false;
                }
                if (!st->column_is_null(2)) {
                    const long long v = st->column_int64(2);
                    if (r.nul[2] || v > r.v[2]) r.v[2] = v;
                    r.nul[2] = false;
                }
            }
        }
    }

    if (mode_ == GlobalAgg) {
        agg_.push_back(global);
    } else {
        for (const auto &kv : byKey) agg_.push_back(kv.second); /* map 已按机台有序 */
    }
    ok_ = true;
}

bool ShardReader::step()
{
    if (!inited_) {
        init();
        inited_ = true;
    }

    if (mode_ != Plain) {
        if (!aggLoaded_) {
            load_aggregate();
            aggLoaded_ = true;
        }
        if (ai_ < agg_.size()) {
            curAgg_ = ai_++;
            ok_ = true;
            return true;
        }
        ok_ = true;
        return false;
    }

    for (;;) {
        if (cur_) {
            if (cur_->step()) {
                ok_ = true;
                return true;
            }
            if (!cur_->ok()) {
                ok_ = false;
                return false;
            }
            cur_.reset();
        }
        if (mi_ >= months_.size()) {
            ok_ = true;
            return false;
        }
        SqliteDatabase *m = d_->month_db(months_[mi_++], false);
        if (!m) continue;
        auto st = m->prepare(sql_);
        if (!st) continue;
        b_.apply(*st);
        cur_ = std::move(st);
    }
}

long long ShardReader::column_int64(int idx) const
{
    if (mode_ != Plain) return agg_[curAgg_].v[idx];
    return cur_ ? cur_->column_int64(idx) : 0;
}

std::string ShardReader::column_text(int idx) const
{
    if (mode_ != Plain) return idx == 0 ? agg_[curAgg_].key : std::string();
    return cur_ ? cur_->column_text(idx) : "";
}

bool ShardReader::column_is_null(int idx) const
{
    if (mode_ != Plain) return agg_[curAgg_].nul[idx];
    return cur_ ? cur_->column_is_null(idx) : true;
}

bool ShardDelete::step()
{
    const long long cutoff = b_.ints.count(1) ? b_.ints[1] : 0;
    affected_ = 0;

    auto keys = d_->all_months();
    if (keys.empty()) {
        /* 无月库：直接在主库删除（兼容未迁移的数据） */
        auto st = d_->main_db()->prepare(sql_);
        if (!st) {
            ok_ = false;
            return false;
        }
        b_.apply(*st);
        st->step();
        ok_ = st->ok();
        affected_ = st->affected_rows();
        return false;
    }

    for (const auto &ym : keys) {
        long long s = 0, e = 0;
        month_bounds(ym, &s, &e);
        if (e <= cutoff) {
            long long rows = 0;
            d_->drop_month(ym, &rows); /* 整月过期：直接删月库文件 */
            affected_ += rows;
            continue;
        }
        SqliteDatabase *m = d_->month_db(ym, false);
        if (!m) continue;
        auto st = m->prepare(sql_);
        if (!st) continue;
        st->bind_int64(1, cutoff);
        st->step();
        if (!st->ok()) {
            ok_ = false;
            return false;
        }
        affected_ += st->affected_rows();
    }
    ok_ = true;
    return false;
}

std::unique_ptr<Statement> ShardedDatabase::prepare(const std::string &sql)
{
    if (icontains(sql, "samples")) {
        if (icontains(sql, "insert") && icontains(sql, "into samples"))
            return std::make_unique<ShardWriter>(this, sql);
        if (icontains(sql, "delete") && icontains(sql, "from samples"))
            return std::make_unique<ShardDelete>(this, sql);
        if (icontains(sql, "from samples"))
            return std::make_unique<ShardReader>(this, sql);
    }
    /* 其它表（alarms/stream_state 等）走主库；事务中首次使用则延迟开启 */
    if (inTx_ && !mainTx_) {
        main_->begin();
        mainTx_ = true;
    }
    return main_->prepare(sql);
}

} // namespace

std::unique_ptr<Database> open(const Config &cfg, std::string *err)
{
    switch (cfg.backend) {
    case Backend::Sqlite: {
        sqlite3 *conn = nullptr;
        if (sqlite3_open(cfg.file.c_str(), &conn) != SQLITE_OK) {
            if (err) *err = conn ? sqlite3_errmsg(conn) : "sqlite open failed";
            if (conn) sqlite3_close(conn);
            return nullptr;
        }
        auto mainDb = std::unique_ptr<SqliteDatabase>(new SqliteDatabase(conn));
        return std::unique_ptr<Database>(
            new ShardedDatabase(std::move(mainDb), path_dir(cfg.file), path_stem(cfg.file)));
    }
    case Backend::Mysql:
        return open_mysql(cfg, err);
    case Backend::Postgres:
        if (err) *err = "postgres backend not built yet";
        return nullptr;
    }
    if (err) *err = "unknown backend";
    return nullptr;
}

const char *backend_name(Backend b)
{
    switch (b) {
    case Backend::Sqlite: return "sqlite";
    case Backend::Mysql: return "mysql";
    case Backend::Postgres: return "postgres";
    }
    return "?";
}

} // namespace db
