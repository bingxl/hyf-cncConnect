/*
 * program_service.cpp - CNC program directory cache, search, refresh and
 * download/upload job service.
 *
 * Listens on 127.0.0.1:<programs.port> (default 8090).  The public webserver
 * proxies /api/programs/* to this service.  FOCAS access is performed by the
 * already-running fanuc_adapter processes through their loopback control port
 * (shdr_port + 1000), so no second FOCAS connection is opened.
 *
 * Upload is disabled by default and is only reachable through the explicit
 * prepare -> confirm flow.  No refresh/download/startup path creates uploads.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

std::string g_root = ".";
cfg::Config g_cfg;
std::mutex g_cfg_mu;
std::string g_config_path;
std::atomic<long long> g_config_mtime{0};
sqlite3 *g_db = nullptr;
std::mutex g_db_mu;
std::atomic<bool> g_stop{false};
std::atomic<long long> g_last_auto_refresh{0};
std::atomic<unsigned long long> g_token_ctr{0};

struct Machine {
    std::string name;
    int shdr_port = 0;
    int ctrl_port = 0;
};

std::vector<Machine> g_machines;

/* ---------------- small helpers ---------------- */

std::string json_escape(const std::string &in)
{
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) out += ' ';
            else out.push_back((char)c);
        }
    }
    return out;
}

std::string trim(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

std::string lower_ascii(std::string s)
{
    for (auto &c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string url_decode(const std::string &s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hv = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int a = hv(s[i + 1]), b = hv(s[i + 2]);
            if (a >= 0 && b >= 0) { out.push_back((char)((a << 4) | b)); i += 2; continue; }
        }
        out.push_back(s[i] == '+' ? ' ' : s[i]);
    }
    return out;
}

std::map<std::string, std::string> parse_query(const std::string &q)
{
    std::map<std::string, std::string> m;
    size_t p = 0;
    while (p <= q.size()) {
        size_t a = q.find('&', p);
        std::string pair = q.substr(p, a == std::string::npos ? std::string::npos : a - p);
        size_t e = pair.find('=');
        if (e != std::string::npos) m[url_decode(pair.substr(0, e))] = url_decode(pair.substr(e + 1));
        if (a == std::string::npos) break;
        p = a + 1;
    }
    return m;
}

std::string jstr(const std::string &body, const std::string &key, const std::string &def = "")
{
    std::string pat = "\"" + key + "\"";
    size_t p = body.find(pat);
    if (p == std::string::npos) return def;
    p = body.find(':', p + pat.size());
    if (p == std::string::npos) return def;
    p++;
    while (p < body.size() && (body[p] == ' ' || body[p] == '\t' || body[p] == '\r' || body[p] == '\n')) p++;
    if (p >= body.size() || body[p] != '"') return def;
    p++;
    std::string out;
    while (p < body.size() && body[p] != '"') {
        if (body[p] == '\\' && p + 1 < body.size()) {
            char c = body[++p];
            if (c == 'n') out.push_back('\n');
            else if (c == 'r') out.push_back('\r');
            else if (c == 't') out.push_back('\t');
            else out.push_back(c);
        } else out.push_back(body[p]);
        p++;
    }
    return out;
}

long long jint(const std::string &body, const std::string &key, long long def = 0)
{
    std::string pat = "\"" + key + "\"";
    size_t p = body.find(pat);
    if (p == std::string::npos) return def;
    p = body.find(':', p + pat.size());
    if (p == std::string::npos) return def;
    p++;
    while (p < body.size() && (body[p] == ' ' || body[p] == '\t')) p++;
    if (p >= body.size()) return def;
    return _atoi64(body.c_str() + p);
}

bool jbool(const std::string &body, const std::string &key, bool def = false)
{
    std::string pat = "\"" + key + "\"";
    size_t p = body.find(pat);
    if (p == std::string::npos) return def;
    p = body.find(':', p + pat.size());
    if (p == std::string::npos) return def;
    p++;
    while (p < body.size() && (body[p] == ' ' || body[p] == '\t' || body[p] == '\r' || body[p] == '\n')) p++;
    if (p >= body.size()) return def;
    if (body.compare(p, 4, "true") == 0) return true;
    if (body.compare(p, 5, "false") == 0) return false;
    return def;
}

bool hex_decode(const std::string &in, std::string &out)
{
    if (in.size() % 2) return false;
    out.clear(); out.reserve(in.size() / 2);
    auto v = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); i += 2) {
        int a = v(in[i]), b = v(in[i + 1]);
        if (a < 0 || b < 0) return false;
        out.push_back((char)((a << 4) | b));
    }
    return true;
}

std::string hex_encode(const std::string &in)
{
    static const char *h = "0123456789abcdef";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) { out.push_back(h[c >> 4]); out.push_back(h[c & 15]); }
    return out;
}

std::wstring utf8_to_wide(const std::string &s)
{
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

bool mkdir_p(const std::string &dir)
{
    if (dir.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < dir.size(); i++) {
        char c = dir[i];
        cur.push_back(c);
        if (c == '\\' || c == '/') {
            if (cur.size() > 1) CreateDirectoryW(utf8_to_wide(cur).c_str(), nullptr);
        }
    }
    if (!cur.empty()) CreateDirectoryW(utf8_to_wide(cur).c_str(), nullptr);
    DWORD a = GetFileAttributesW(utf8_to_wide(cur).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::vector<std::string> split_char(const std::string &s, char sep);

cfg::Config cfg_snapshot()
{
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    return g_cfg;
}

long long file_mtime(const std::string &p)
{
    WIN32_FILE_ATTRIBUTE_DATA d = {};
    if (!GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    ULARGE_INTEGER t;
    t.LowPart = d.ftLastWriteTime.dwLowDateTime;
    t.HighPart = d.ftLastWriteTime.dwHighDateTime;
    return (long long)(t.QuadPart / 10000000ULL);
}

void maybe_reload_config()
{
    if (g_config_path.empty()) return;
    long long mt = file_mtime(g_config_path);
    if (mt == 0 || mt == g_config_mtime.load()) return;
    cfg::Config nc;
    std::string err;
    if (!cfg::load(nc, g_root, &err) || !err.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mu);
        g_cfg = nc;
        g_config_mtime.store(mt);
    }
    mkdir_p(cfg_snapshot().programs_download_dir);
    printf("[programs] config reloaded\n");
}

bool machine_upload_allowed(const std::string &machine)
{
    cfg::Config c = cfg_snapshot();
    if (!c.programs_upload_enabled) return false;
    for (const auto &a : split_char(c.programs_upload_allowed, ','))
        if (trim(a) == machine) return true;
    return false;
}

/* ---------------- SHA-256 ---------------- */

struct Sha256 {
    uint32_t h[8];
    uint64_t len = 0;
    unsigned char buf[64];
    size_t n = 0;
    Sha256() {
        h[0]=0x6a09e667; h[1]=0xbb67ae85; h[2]=0x3c6ef372; h[3]=0xa54ff53a;
        h[4]=0x510e527f; h[5]=0x9b05688c; h[6]=0x1f83d9ab; h[7]=0x5be0cd19;
    }
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void block(const unsigned char *p) {
        static const uint32_t k[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
        };
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (p[i*4]<<24)|(p[i*4+1]<<16)|(p[i*4+2]<<8)|p[i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i-15],7)^rotr(w[i-15],18)^(w[i-15]>>3);
            uint32_t s1 = rotr(w[i-2],17)^rotr(w[i-2],19)^(w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e,6)^rotr(e,11)^rotr(e,25);
            uint32_t ch = (e&f)^((~e)&g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a,2)^rotr(a,13)^rotr(a,22);
            uint32_t maj = (a&b)^(a&c)^(b&c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    void add(const void *data, size_t nbytes) {
        const unsigned char *p = (const unsigned char *)data;
        len += nbytes;
        while (nbytes) {
            size_t take = std::min(nbytes, (size_t)(64 - n));
            memcpy(buf + n, p, take);
            n += take; p += take; nbytes -= take;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    std::string finish() {
        uint64_t bits = len * 8;
        unsigned char pad = 0x80;
        add(&pad, 1);
        unsigned char z = 0;
        while (n != 56) add(&z, 1);
        unsigned char lb[8];
        for (int i = 0; i < 8; i++) lb[i] = (unsigned char)(bits >> (56 - i * 8));
        add(lb, 8);
        static const char *hx = "0123456789abcdef";
        std::string out;
        for (int i = 0; i < 8; i++) for (int j = 3; j >= 0; j--) {
            unsigned char b = (unsigned char)(h[i] >> (j * 8));
            out.push_back(hx[b >> 4]); out.push_back(hx[b & 15]);
        }
        return out;
    }
};

std::string sha256_hex(const std::string &s)
{
    Sha256 h; h.add(s.data(), s.size()); return h.finish();
}

/* ---------------- SQLite (all access under g_db_mu) ---------------- */

bool db_exec(const char *sql)
{
    char *e = nullptr;
    if (sqlite3_exec(g_db, sql, nullptr, nullptr, &e) != SQLITE_OK) {
        fprintf(stderr, "[programs] sql error: %s\n", e ? e : "?");
        if (e) sqlite3_free(e);
        return false;
    }
    return true;
}

bool db_init()
{
    const char *schema =
        "CREATE TABLE IF NOT EXISTS machines(machine TEXT PRIMARY KEY, shdr_port INTEGER, ctrl_port INTEGER,"
        " paths INTEGER DEFAULT 0, current_path INTEGER DEFAULT 0, last_attempt_ts INTEGER DEFAULT 0,"
        " last_success_ts INTEGER DEFAULT 0, last_error TEXT DEFAULT '');"
        "CREATE TABLE IF NOT EXISTS paths(machine TEXT, path_no INTEGER, label TEXT,"
        " last_success_ts INTEGER DEFAULT 0, last_error TEXT DEFAULT '', PRIMARY KEY(machine,path_no));"
        "CREATE TABLE IF NOT EXISTS programs(machine TEXT, path_no INTEGER, prog_no INTEGER,"
        " comment TEXT, comment_norm TEXT, size INTEGER, cnc_mtime TEXT, first_seen_ts INTEGER, last_seen_ts INTEGER,"
        " PRIMARY KEY(machine,path_no,prog_no));"
        "CREATE INDEX IF NOT EXISTS idx_programs_comment ON programs(comment_norm);"
        "CREATE TABLE IF NOT EXISTS jobs(id INTEGER PRIMARY KEY AUTOINCREMENT, type TEXT, state TEXT,"
        " params TEXT, progress TEXT, created_ts INTEGER, started_ts INTEGER, finished_ts INTEGER, error TEXT);"
        "CREATE TABLE IF NOT EXISTS files(id INTEGER PRIMARY KEY AUTOINCREMENT, machine TEXT, path_no INTEGER,"
        " prog_no INTEGER, sha256 TEXT, size INTEGER, storage_path TEXT, fetched_ts INTEGER);"
        "CREATE TABLE IF NOT EXISTS pending_uploads(token TEXT PRIMARY KEY, machine TEXT, path_no INTEGER,"
        " prog_no INTEGER, content BLOB, sha256 TEXT, created_ts INTEGER, used INTEGER DEFAULT 0,"
        " target_sha TEXT DEFAULT '', target_exists INTEGER DEFAULT 0);"
        "CREATE TABLE IF NOT EXISTS audit(id INTEGER PRIMARY KEY AUTOINCREMENT, ts INTEGER, actor TEXT, action TEXT,"
        " machine TEXT, path_no INTEGER, prog_no INTEGER, before_sha TEXT, after_sha TEXT, result TEXT, detail TEXT);";
    return db_exec(schema);
}

void db_audit(const std::string &actor, const std::string &action, const std::string &machine,
              int path, long long prog, const std::string &before, const std::string &after,
              const std::string &result, const std::string &detail)
{
    std::lock_guard<std::mutex> lk(g_db_mu);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO audit(ts,actor,action,machine,path_no,prog_no,before_sha,after_sha,result,detail)"
            " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);", -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (long long)time(nullptr));
    sqlite3_bind_text(st, 2, actor.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, action.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, machine.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 5, path);
    sqlite3_bind_int64(st, 6, prog);
    sqlite3_bind_text(st, 7, before.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 8, after.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 9, result.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 10, detail.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* ---------------- adapter control client ---------------- */

std::string adapter_call(const Machine &m, const std::string &line, int timeout_ms = 30000)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return "ERR|SOCKET|socket failed";
    DWORD tv = (DWORD)timeout_ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((u_short)m.ctrl_port);
    if (connect(s, (sockaddr *)&a, sizeof(a)) != 0) {
        closesocket(s);
        return "ERR|CONNECT|adapter control port not reachable";
    }
    std::string req = line + "\n";
    send(s, req.data(), (int)req.size(), 0);
    std::string resp;
    char buf[8192];
    for (;;) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, n);
        if (resp.find('\n') != std::string::npos) break;
    }
    closesocket(s);
    size_t nl = resp.find('\n');
    if (nl != std::string::npos) resp.resize(nl);
    if (!resp.empty() && resp.back() == '\r') resp.pop_back();
    if (resp.empty()) return "ERR|TIMEOUT|no response";
    return resp;
}

std::vector<std::string> split_char(const std::string &s, char sep)
{
    std::vector<std::string> v;
    size_t p = 0;
    while (true) {
        size_t q = s.find(sep, p);
        v.push_back(s.substr(p, q == std::string::npos ? std::string::npos : q - p));
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return v;
}

const Machine *find_machine(const std::string &name)
{
    for (const auto &m : g_machines) if (m.name == name) return &m;
    return nullptr;
}

std::string machine_category(const std::string &machine)
{
    std::string u = lower_ascii(machine);
    if (u.rfind("zxj", 0) == 0) return "zxj";
    if (u.rfind("zdj", 0) == 0) return "zdj";
    return "other";
}

std::string path_label(const std::string &machine, int path)
{
    bool swiss = machine_category(machine) == "zxj";
    if (swiss) return path == 1 ? "主轴" : (path == 2 ? "背轴" : ("路径" + std::to_string(path)));
    return "路径" + std::to_string(path);
}

/* ---------------- job helpers ---------------- */

long long create_job(const std::string &type, const std::string &params)
{
    std::lock_guard<std::mutex> lk(g_db_mu);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO jobs(type,state,params,progress,created_ts,error) VALUES(?1,'queued',?2,'',?3,'');",
            -1, &st, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_text(st, 1, type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, params.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, (long long)time(nullptr));
    sqlite3_step(st);
    sqlite3_finalize(st);
    return sqlite3_last_insert_rowid(g_db);
}

void update_job(long long id, const std::string &state, const std::string &progress,
                const std::string &error = "")
{
    std::lock_guard<std::mutex> lk(g_db_mu);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(g_db,
            "UPDATE jobs SET state=?1, progress=?2, error=?3,"
            " started_ts=CASE WHEN ?1='running' AND started_ts IS NULL THEN ?4 ELSE started_ts END,"
            " finished_ts=CASE WHEN ?1 IN ('done','failed','cancelled','unknown') THEN ?4 ELSE finished_ts END WHERE id=?5;",
            -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_text(st, 1, state.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, progress.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (long long)time(nullptr));
    sqlite3_bind_int64(st, 5, id);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* ---------------- refresh ---------------- */

bool refresh_machine(const Machine &m, std::string &err)
{
    std::string r = adapter_call(m, "LIST_PATHS");
    if (r.rfind("OK|", 0) != 0) { err = r; return false; }
    std::vector<std::string> f = split_char(r, '|');
    int cur = f.size() > 1 ? atoi(f[1].c_str()) : 0;
    int paths = f.size() > 2 ? atoi(f[2].c_str()) : 0;
    if (paths <= 0) { err = "no paths reported"; return false; }

    struct Row { long long prog = 0; long long size = 0; std::string comment; };
    std::map<int, std::vector<Row>> all;
    int page_want = cfg_snapshot().programs_page_size;
    if (page_want <= 0 || page_want > 100) page_want = 100;
    for (int p = 1; p <= paths; p++) {
        std::map<long long, Row> seen;
        long long top = 0;
        bool finished = false;
        for (int page = 0; page < 500; page++) {
            std::string cmd = "LIST_DIR|" + std::to_string(p) + "|" +
                              std::to_string(top) + "|" + std::to_string(page_want);
            std::string rr = adapter_call(m, cmd, 60000);
            if (rr.rfind("OK|", 0) != 0) { err = "path " + std::to_string(p) + ": " + rr; return false; }
            std::vector<std::string> rf = split_char(rr, '|');
            if (rf.size() < 4) { err = "bad LIST_DIR response"; return false; }
            long long next_top = _atoi64(rf[2].c_str());
            int more = atoi(rf[3].c_str());
            if (rf.size() >= 5 && !rf[4].empty()) {
                std::vector<std::string> rows = split_char(rf[4], ';');
                for (const auto &row : rows) {
                    if (row.empty()) continue;
                    std::vector<std::string> parts = split_char(row, ':');
                    if (parts.size() < 3) continue;
                    Row x;
                    x.prog = _atoi64(parts[0].c_str());
                    x.size = _atoi64(parts[1].c_str());
                    std::string cmt;
                    hex_decode(parts[2], cmt);
                    x.comment = cmt;
                    if (x.prog > 0) seen[x.prog] = x;
                }
            }
            if (!more) { finished = true; break; }
            if (next_top <= top) { err = "path " + std::to_string(p) + ": directory paging did not advance"; return false; }
            top = next_top;
            int delay = cfg_snapshot().programs_call_delay_ms;
            if (delay > 0) Sleep(delay);
        }
        if (!finished) { err = "path " + std::to_string(p) + ": too many directory pages"; return false; }
        for (const auto &kv : seen) all[p].push_back(kv.second);
    }

    long long now = (long long)time(nullptr);
    std::lock_guard<std::mutex> lk(g_db_mu);
    if (!db_exec("BEGIN IMMEDIATE;")) return false;
    for (int p = 1; p <= paths; p++) {
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(g_db, "DELETE FROM programs WHERE machine=?1 AND path_no=?2;", -1, &del, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(del, 1, m.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(del, 2, p);
            sqlite3_step(del);
            sqlite3_finalize(del);
        }
        sqlite3_stmt *ins = nullptr;
        if (sqlite3_prepare_v2(g_db,
                "INSERT OR REPLACE INTO programs(machine,path_no,prog_no,comment,comment_norm,size,cnc_mtime,first_seen_ts,last_seen_ts)"
                " VALUES(?1,?2,?3,?4,?5,?6,'',?7,?7);", -1, &ins, nullptr) != SQLITE_OK) {
            db_exec("ROLLBACK;");
            return false;
        }
        for (const auto &x : all[p]) {
            sqlite3_reset(ins);
            sqlite3_clear_bindings(ins);
            sqlite3_bind_text(ins, 1, m.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(ins, 2, p);
            sqlite3_bind_int64(ins, 3, x.prog);
            sqlite3_bind_text(ins, 4, x.comment.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 5, lower_ascii(x.comment).c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(ins, 6, x.size);
            sqlite3_bind_int64(ins, 7, now);
            sqlite3_step(ins);
        }
        sqlite3_finalize(ins);
        sqlite3_stmt *up = nullptr;
        if (sqlite3_prepare_v2(g_db,
                "INSERT OR REPLACE INTO paths(machine,path_no,label,last_success_ts,last_error) VALUES(?1,?2,?3,?4,'');",
                -1, &up, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(up, 1, m.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(up, 2, p);
            sqlite3_bind_text(up, 3, path_label(m.name, p).c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(up, 4, now);
            sqlite3_step(up);
            sqlite3_finalize(up);
        }
    }
    sqlite3_stmt *mu = nullptr;
    if (sqlite3_prepare_v2(g_db,
            "INSERT OR REPLACE INTO machines(machine,shdr_port,ctrl_port,paths,current_path,last_attempt_ts,last_success_ts,last_error)"
            " VALUES(?1,?2,?3,?4,?5,?6,?6,'');", -1, &mu, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(mu, 1, m.name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(mu, 2, m.shdr_port);
        sqlite3_bind_int(mu, 3, m.ctrl_port);
        sqlite3_bind_int(mu, 4, paths);
        sqlite3_bind_int(mu, 5, cur);
        sqlite3_bind_int64(mu, 6, now);
        sqlite3_step(mu);
        sqlite3_finalize(mu);
    }
    if (!db_exec("COMMIT;")) { db_exec("ROLLBACK;"); return false; }
    return true;
}

/* ---------------- download / upload ---------------- */

bool store_file(const std::string &machine, int path, long long prog, const std::string &data,
                long long &file_id, std::string &sha, std::string *stored_path = nullptr)
{
    sha = sha256_hex(data);
    cfg::Config c = cfg_snapshot();
    std::string base = c.programs_download_dir.empty() ? c.programs_storage_dir : c.programs_download_dir;
    std::string cat = machine_category(machine);
    std::string dir = base + "\\" + cat + "\\" + machine;
    if (cat == "zxj" || cat == "other") dir += "\\" + path_label(machine, path);
    if (!mkdir_p(dir)) return false;
    std::string pathfile = dir + "\\O" + std::to_string(prog);
    FILE *f = _wfopen(utf8_to_wide(pathfile).c_str(), L"wb");
    if (!f) return false;
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    if (stored_path) *stored_path = pathfile;
    std::lock_guard<std::mutex> lk(g_db_mu);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO files(machine,path_no,prog_no,sha256,size,storage_path,fetched_ts) VALUES(?1,?2,?3,?4,?5,?6,?7);",
            -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, machine.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, path);
    sqlite3_bind_int64(st, 3, prog);
    sqlite3_bind_text(st, 4, sha.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 5, (long long)data.size());
    sqlite3_bind_text(st, 6, pathfile.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 7, (long long)time(nullptr));
    sqlite3_step(st);
    sqlite3_finalize(st);
    file_id = sqlite3_last_insert_rowid(g_db);
    return true;
}

std::string normalize_nc(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\r') continue;
        out.push_back(s[i]);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\t')) out.pop_back();
    return out;
}

/* Log to stdout (mtc_ctl redirects it to log\program_service.log, unbuffered in main). */
void plog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

/* Parse a FANUC program-number line such as "O15(size)" / "O0015 ...". */
bool parse_prog_line(const std::string &line, long long &num, std::string &rest)
{
    if (line.size() < 2 || (line[0] != 'O' && line[0] != 'o')) return false;
    size_t i = 1;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
    size_t d0 = i;
    long long v = 0;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
        v = v * 10 + (line[i] - '0');
        if (v > 100000000LL) return false;
        i++;
    }
    if (i == d0) return false;
    if (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '(') return false;
    num = v;
    rest = line.substr(i);
    return true;
}

/* Normalize uploaded NC text into the data format FOCAS cnc_download expects:
   LF line endings, leading LF, an "Oxxxx" program-number line, trailing "%".
   The result is stored in pending_uploads, sent to the CNC and compared
   against the readback content. */
bool normalize_upload_content(const std::string &raw, long long prog,
                              std::string &out, std::string &err)
{
    out.clear();
    err.clear();
    if (prog <= 0 || prog > 32767) { err = "program number out of range"; return false; }
    std::string s = raw;
    if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
        s.erase(0, 3);
    std::vector<std::string> lines;
    {
        size_t p = 0;
        while (p <= s.size()) {
            size_t q = s.find('\n', p);
            std::string ln = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
            if (!ln.empty() && ln.back() == '\r') ln.pop_back();
            while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\t')) ln.pop_back();
            for (unsigned char ch : ln) {
                if (ch < 0x20 && ch != '\t') {
                    err = "program contains unsupported control characters";
                    return false;
                }
            }
            lines.push_back(ln);
            if (q == std::string::npos) break;
            p = q + 1;
        }
    }
    while (!lines.empty() && trim(lines.front()).empty()) lines.erase(lines.begin());
    while (!lines.empty() && trim(lines.back()).empty()) lines.pop_back();
    if (lines.empty()) { err = "program content is empty"; return false; }
    /* Strip optional FOCAS program wrappers (%) from the source file. */
    if (trim(lines.front()) == "%") lines.erase(lines.begin());
    if (!lines.empty() && trim(lines.back()) == "%") lines.pop_back();
    for (const auto &ln : lines) {
        if (trim(ln) == "%") { err = "program contains an embedded '%' line"; return false; }
    }
    if (lines.empty()) { err = "program content is empty"; return false; }

    std::string oline_rest;
    long long num = 0;
    if (parse_prog_line(lines.front(), num, oline_rest)) {
        if (num != prog) {
            err = "program number O" + std::to_string(num) + " in content does not match target O" + std::to_string(prog);
            return false;
        }
        lines.erase(lines.begin());
    } else {
        // Reject conflicting/misplaced program-number lines inside the body.
        for (size_t i = 0; i < lines.size(); i++) {
            long long n2 = 0;
            std::string r2;
            if (parse_prog_line(lines[i], n2, r2)) {
                if (n2 != prog) {
                    err = "program number O" + std::to_string(n2) + " in content does not match target O" + std::to_string(prog);
                    return false;
                }
                lines.erase(lines.begin() + (long)i);
                i--;
            }
        }
        oline_rest.clear();
    }
    while (!lines.empty() && trim(lines.front()).empty()) lines.erase(lines.begin());
    while (!lines.empty() && trim(lines.back()).empty()) lines.pop_back();

    std::string oline;
    if (prog <= 9999) {
        std::string pad = std::to_string(prog);
        while (pad.size() < 4) pad.insert(pad.begin(), '0');
        oline = "O" + pad;
    } else {
        oline = "O" + std::to_string(prog);
    }
    oline += oline_rest;

    out = "\n" + oline + "\n";
    for (const auto &ln : lines) {
        out += ln;
        out.push_back('\n');
    }
    out += "%\n";
    return true;
}

/* Comparison key for readback verification: ignore line endings, trailing
   whitespace, EOB markers (";" sent on download vs plain line break returned
   by cnc_upload) and the optional leading/trailing "%" lines added by CNC.
   ";" inside parentheses (comments/macro text) is kept as-is. */
std::string nc_compare_key(const std::string &s)
{
    std::string t = s;
    if (t.size() >= 3 && (unsigned char)t[0] == 0xEF && (unsigned char)t[1] == 0xBB && (unsigned char)t[2] == 0xBF)
        t.erase(0, 3);
    std::vector<std::string> segs;
    std::string cur;
    int depth = 0;
    auto flush = [&]() {
        size_t a = 0, b = cur.size();
        while (a < b && (cur[a] == ' ' || cur[a] == '\t')) ++a;
        while (b > a && (cur[b - 1] == ' ' || cur[b - 1] == '\t')) --b;
        if (b > a) segs.push_back(cur.substr(a, b - a));
        cur.clear();
    };
    for (size_t i = 0; i < t.size(); ++i) {
        char c = t[i];
        if (c == '\r') continue;
        if (c == '(') { ++depth; cur.push_back(c); }
        else if (c == ')') { if (depth > 0) --depth; cur.push_back(c); }
        else if (depth == 0 && (c == '\n' || c == ';')) flush();
        else cur.push_back(c);
    }
    flush();
    while (!segs.empty() && segs.front() == "%") segs.erase(segs.begin());
    while (!segs.empty() && segs.back() == "%") segs.pop_back();
    std::string out;
    for (const auto &ln : segs) { out += ln; out.push_back('\n'); }
    return out;
}

bool read_program(const Machine &m, int path, long long prog, std::string &data, std::string &err)
{
    std::string r = adapter_call(m, "READ|" + std::to_string(path) + "|" + std::to_string(prog), 60000);
    if (r.rfind("OK|", 0) != 0) { err = r; return false; }
    if (!hex_decode(r.substr(3), data)) { err = "bad hex response"; return false; }
    return true;
}

bool write_program(const Machine &m, int path, long long prog, const std::string &data, std::string &err)
{
    std::string r = adapter_call(m, "WRITE|" + std::to_string(path) + "|" + std::to_string(prog) + "|" + hex_encode(data), 120000);
    if (r.rfind("OK|", 0) != 0) { err = r; return false; }
    return true;
}

bool machine_safe_for_upload(const Machine &m, std::string &err)
{
    std::string r = adapter_call(m, "STATUS");
    if (r.rfind("OK|", 0) != 0) { err = r; return false; }
    std::vector<std::string> f = split_char(r, '|');
    int run = f.size() > 1 ? atoi(f[1].c_str()) : -1;
    int aut = f.size() > 2 ? atoi(f[2].c_str()) : -1;
    int emerg = f.size() > 3 ? atoi(f[3].c_str()) : 0;
    int alarm = f.size() > 5 ? atoi(f[5].c_str()) : 0;
    if (run == 3 || run == 4) { err = "machine is running (execution ACTIVE)"; return false; }
    if (emerg) { err = "emergency stop active"; return false; }
    if (alarm) { err = "machine has active alarm"; return false; }
    if (aut == 0) { err = "machine is in MDI mode; switch CNC to EDIT (or MEM) mode before upload"; return false; }
    return true;
}

/* ---------------- worker ---------------- */

void process_job(long long id, const std::string &type, const std::string &params)
{
    update_job(id, "running", "starting");
    if (type == "refresh") {
        std::string scope = jstr(params, "scope", "all");
        std::string only = jstr(params, "machine", "");
        int done = 0, failed = 0;
        std::string last_err;
        for (const auto &m : g_machines) {
            if (scope == "machine" && m.name != only) continue;
            std::string err;
            if (!refresh_machine(m, err)) {
                failed++;
                last_err = m.name + ": " + err;
                std::lock_guard<std::mutex> lk(g_db_mu);
                sqlite3_stmt *st = nullptr;
                if (sqlite3_prepare_v2(g_db, "UPDATE machines SET last_attempt_ts=?1,last_error=?2 WHERE machine=?3;", -1, &st, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(st, 1, (long long)time(nullptr));
                    sqlite3_bind_text(st, 2, err.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 3, m.name.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_step(st);
                    sqlite3_finalize(st);
                }
            }
            done++;
            update_job(id, "running", std::to_string(done) + "/" + std::to_string(g_machines.size()));
            int delay = cfg_snapshot().programs_call_delay_ms;
            if (delay > 0) Sleep(delay);
        }
        update_job(id, failed ? "failed" : "done", std::to_string(done) + " machines", last_err);
        return;
    }

    if (type == "download") {
        std::string machine = jstr(params, "machine");
        int path = (int)jint(params, "path", 1);
        long long prog = jint(params, "prog_no", 0);
        const Machine *m = find_machine(machine);
        if (!m) { update_job(id, "failed", "", "unknown machine"); return; }
        std::string data, err;
        if (!read_program(*m, path, prog, data, err)) { update_job(id, "failed", "", err); return; }
        long long fid = 0; std::string sha, stored;
        if (!store_file(machine, path, prog, data, fid, sha, &stored)) { update_job(id, "failed", "", "store file failed"); return; }
        update_job(id, "done", "{\"file_id\":" + std::to_string(fid) + ",\"sha256\":\"" + sha + "\",\"size\":" + std::to_string(data.size()) + ",\"path\":\"" + json_escape(stored) + "\"}");
        return;
    }

    if (type == "upload") {
        std::string token = jstr(params, "token");
        std::string actor = jstr(params, "actor", "operator");
        std::string machine; int path = 1; long long prog = 0; std::string content, sha;
        std::string prepared_target_sha; int prepared_exists = 0;
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db,
                    "SELECT machine,path_no,prog_no,content,sha256,target_sha,target_exists FROM pending_uploads WHERE token=?1;",
                    -1, &st, nullptr) != SQLITE_OK) { update_job(id, "failed", "", "db error"); return; }
            sqlite3_bind_text(st, 1, token.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); update_job(id, "failed", "", "invalid or expired token"); return; }
            machine = (const char *)sqlite3_column_text(st, 0);
            path = sqlite3_column_int(st, 1);
            prog = sqlite3_column_int64(st, 2);
            const void *blob = sqlite3_column_blob(st, 3);
            int n = sqlite3_column_bytes(st, 3);
            content.assign((const char *)blob, n);
            sha = (const char *)sqlite3_column_text(st, 4);
            const unsigned char *tsha = sqlite3_column_text(st, 5);
            prepared_target_sha = tsha ? (const char *)tsha : "";
            prepared_exists = sqlite3_column_int(st, 6);
            sqlite3_finalize(st);
        }
        plog("[upload] job=%lld start machine=%s path=%d prog=%lld actor=%s size=%zu",
             id, machine.c_str(), path, prog, actor.c_str(), content.size());
        const Machine *m = find_machine(machine);
        if (!m) { update_job(id, "failed", "", "unknown machine"); return; }
        if (!machine_upload_allowed(machine)) {
            db_audit(actor, "upload", machine, path, prog, "", sha, "rejected", "upload disabled or machine not allowlisted");
            update_job(id, "failed", "", "upload disabled or machine not allowlisted");
            return;
        }
        std::string err;
        if (!machine_safe_for_upload(*m, err)) {
            db_audit(actor, "upload", machine, path, prog, "", sha, "rejected", err);
            update_job(id, "failed", "", err);
            return;
        }
        /* Verify target metadata has not changed since prepare; back up if present. */
        std::string old, old_err;
        std::string before_sha;
        int old_exists = read_program(*m, path, prog, old, old_err) ? 1 : 0;
        if (!old_exists && old_err.rfind("ERR|NOTFOUND", 0) != 0) {
            db_audit(actor, "upload", machine, path, prog, "", sha, "rejected", "cannot verify target: " + old_err);
            update_job(id, "failed", "", "cannot verify target: " + old_err);
            return;
        }
        if (old_exists) before_sha = sha256_hex(old);
        if (old_exists != prepared_exists || before_sha != prepared_target_sha) {
            db_audit(actor, "upload", machine, path, prog, before_sha, sha, "rejected", "target changed since prepare");
            update_job(id, "failed", "", "target changed since prepare; prepare again");
            return;
        }
        if (old_exists) {
            long long bid = 0;
            std::string bsha;
            if (!store_file(machine, path, prog, old, bid, bsha)) {
                update_job(id, "failed", "", "backup failed; upload aborted");
                return;
            }
        }
        if (!write_program(*m, path, prog, content, err)) {
            bool unknown = err.rfind("ERR|UNKNOWN", 0) == 0;
            std::string detail = err;
            bool may_restore = old_exists &&
                err.rfind("ERR|FOCAS|delete existing program failed", 0) != 0 &&
                err.rfind("ERR|CONNECT", 0) != 0 &&
                err.rfind("ERR|OFFLINE", 0) != 0;
            if (may_restore) {
                std::string old_send, oerr;
                if (normalize_upload_content(old, prog, old_send, oerr) &&
                    write_program(*m, path, prog, old_send, oerr)) {
                    detail += "; old program restored from backup";
                    unknown = false;
                } else {
                    detail += "; restoring old program failed: " + oerr;
                }
            }
            plog("[upload] job=%lld write FAILED: %s", id, detail.c_str());
            db_audit(actor, "upload", machine, path, prog, before_sha, sha,
                     unknown ? "unknown" : "failed", detail);
            update_job(id, unknown ? "unknown" : "failed", "", detail);
            return;
        }
        std::string back, rerr;
        if (!read_program(*m, path, prog, back, rerr)) {
            db_audit(actor, "upload", machine, path, prog, before_sha, sha, "unknown", "readback failed: " + rerr);
            update_job(id, "unknown", "", "readback failed; state unknown: " + rerr);
            return;
        }
        if (nc_compare_key(back) != nc_compare_key(content)) {
            {
                auto esc = [](const std::string &x) {
                    std::string o;
                    for (unsigned char c : x) {
                        if (c == '\n') o += "\\n";
                        else if (c == '\r') {}
                        else if (c >= 0x20 && c < 0x7f) o.push_back((char)c);
                        else { char b[8]; snprintf(b, sizeof(b), "\\x%02x", c); o += b; }
                    }
                    if (o.size() > 400) o = o.substr(0, 400) + "...";
                    return o;
                };
                std::string kexp = nc_compare_key(content), kact = nc_compare_key(back);
                plog("[upload] job=%lld readback mismatch expected=[%s] actual=[%s]",
                     id, esc(kexp).c_str(), esc(kact).c_str());
            }
            db_audit(actor, "upload", machine, path, prog, before_sha, sha, "failed", "readback mismatch");
            update_job(id, "failed", "", "readback mismatch; backup kept");
            return;
        }
        /* Keep directory cache in sync with the verified program metadata. */
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db,
                    "INSERT OR REPLACE INTO programs(machine,path_no,prog_no,comment,comment_norm,size,cnc_mtime,first_seen_ts,last_seen_ts)"
                    " VALUES(?1,?2,?3,COALESCE((SELECT comment FROM programs WHERE machine=?1 AND path_no=?2 AND prog_no=?3),''),"
                    " COALESCE((SELECT comment_norm FROM programs WHERE machine=?1 AND path_no=?2 AND prog_no=?3),''),?4,'',"
                    " COALESCE((SELECT first_seen_ts FROM programs WHERE machine=?1 AND path_no=?2 AND prog_no=?3),?5),?5);",
                    -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, machine.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(st, 2, path);
                sqlite3_bind_int64(st, 3, prog);
                sqlite3_bind_int64(st, 4, (long long)content.size());
                sqlite3_bind_int64(st, 5, (long long)time(nullptr));
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        plog("[upload] job=%lld done machine=%s path=%d prog=%lld sha=%s",
             id, machine.c_str(), path, prog, sha.c_str());
        db_audit(actor, "upload", machine, path, prog, before_sha, sha, "ok", "readback verified");
        update_job(id, "done", "{\"sha256\":\"" + sha + "\",\"verified\":true}");
        return;
    }

    update_job(id, "failed", "", "unknown job type");
}

void worker_loop()
{
    while (!g_stop) {
        maybe_reload_config();
        /* Auto refresh timer. */
        cfg::Config c = cfg_snapshot();
        if (c.programs_auto_refresh_hours > 0) {
            long long now = (long long)time(nullptr);
            long long interval = (long long)c.programs_auto_refresh_hours * 3600;
            if (g_last_auto_refresh.load() == 0) g_last_auto_refresh.store(now);
            if (now - g_last_auto_refresh.load() >= interval) {
                g_last_auto_refresh.store(now);
                create_job("refresh", "{\"scope\":\"all\"}");
            }
        }
        long long id = 0; std::string type, params;
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db, "SELECT id,type,params FROM jobs WHERE state='queued' ORDER BY id LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
                if (sqlite3_step(st) == SQLITE_ROW) {
                    id = sqlite3_column_int64(st, 0);
                    type = (const char *)sqlite3_column_text(st, 1);
                    params = (const char *)sqlite3_column_text(st, 2);
                }
                sqlite3_finalize(st);
            }
        }
        if (id) process_job(id, type, params);
        else Sleep(300);
    }
}

/* ---------------- HTTP server ---------------- */

struct Response {
    int status = 200;
    std::string type = "application/json; charset=utf-8";
    std::string body;
    std::string extra_headers;
};

void send_response(SOCKET c, const Response &r)
{
    std::string head = "HTTP/1.1 " + std::to_string(r.status) + (r.status == 200 ? " OK" : " Error") + "\r\n";
    head += "Content-Type: " + r.type + "\r\n";
    head += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    head += "Connection: close\r\n";
    head += r.extra_headers;
    head += "\r\n";
    send(c, head.data(), (int)head.size(), 0);
    size_t off = 0;
    while (off < r.body.size()) {
        int n = send(c, r.body.data() + off, (int)std::min<size_t>(r.body.size() - off, 65536), 0);
        if (n <= 0) break;
        off += (size_t)n;
    }
}

Response json_ok(const std::string &body) { Response r; r.body = body; return r; }
Response json_err(int code, const std::string &msg) {
    Response r; r.status = code; r.body = "{\"error\":\"" + json_escape(msg) + "\"}"; return r;
}

/* 将 files.storage_path（相对 g_root）解析为规范化绝对路径 */
std::string resolve_root_path(const std::string &file)
{
    std::string f = file;
    for (auto &ch : f) if (ch == '/') ch = '\\';
    bool absolute = f.size() > 2 && f[1] == ':';
    std::string full = f;
    while (!full.empty() && full[0] == '\\') full.erase(full.begin());
    if (!absolute) full = g_root + "\\" + full;
    std::string norm;
    norm.reserve(full.size());
    for (char ch : full) {
        if (ch == '/') ch = '\\';
        if (ch == '\\' && !norm.empty() && norm.back() == '\\') continue;
        norm.push_back(ch);
    }
    return norm;
}

std::string path_basename(const std::string &path)
{
    size_t pos = path.find_last_of("\\/");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

/* 判断程序头部是否声明了目标程序号，兼容 O106 与 O0106 等前导零写法 */
bool content_has_program_no(const std::string &head, long long prog)
{
    std::string want = std::to_string(prog);
    for (size_t i = 0; i < head.size(); i++) {
        if (head[i] != 'O' && head[i] != 'o') continue;
        size_t j = i + 1;
        while (j < head.size() && head[j] == '0') j++;
        size_t k = j;
        while (k < head.size() && head[k] >= '0' && head[k] <= '9') k++;
        if (k > j && head.compare(j, k - j, want) == 0) return true;
    }
    return false;
}

std::string machines_json()
{
    std::lock_guard<std::mutex> lk(g_db_mu);
    std::string o = "{\"machines\":[";
    bool first = true;
    for (const auto &m : g_machines) {
        if (!first) o += ",";
        first = false;
        int paths = 0, cur = 0; long long succ = 0, attempt = 0; std::string err;
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(g_db, "SELECT paths,current_path,last_success_ts,last_error,last_attempt_ts FROM machines WHERE machine=?1;", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, m.name.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) {
                paths = sqlite3_column_int(st, 0);
                cur = sqlite3_column_int(st, 1);
                succ = sqlite3_column_int64(st, 2);
                const unsigned char *e = sqlite3_column_text(st, 3);
                err = e ? (const char *)e : "";
                attempt = sqlite3_column_int64(st, 4);
            }
            sqlite3_finalize(st);
        }
        o += "{\"name\":\"" + json_escape(m.name) + "\",\"paths\":" + std::to_string(paths) +
             ",\"current_path\":" + std::to_string(cur) + ",\"last_success_ts\":" + std::to_string(succ) +
             ",\"last_attempt_ts\":" + std::to_string(attempt) +
             ",\"last_error\":\"" + json_escape(err) + "\",\"upload_enabled\":" +
             (cfg_snapshot().programs_upload_enabled ? "true" : "false") +
             ",\"upload_allowed\":" + (machine_upload_allowed(m.name) ? "true" : "false") +
             ",\"path_labels\":[";
        for (int p = 1; p <= std::max(paths, 1); p++) {
            if (p > 1) o += ",";
            o += "\"" + json_escape(path_label(m.name, p)) + "\"";
        }
        o += "]}";
    }
    o += "]}";
    return o;
}

std::string search_json(const std::map<std::string, std::string> &q)
{
    std::string query = q.count("q") ? trim(q.at("q")) : "";
    std::string machine = q.count("machine") ? q.at("machine") : "";
    std::string category = lower_ascii(q.count("category") ? trim(q.at("category")) : "");
    std::string axis = lower_ascii(q.count("axis") ? trim(q.at("axis")) : "");
    std::string sort = lower_ascii(q.count("sort") ? trim(q.at("sort")) : "");
    int path = q.count("path") ? atoi(q.at("path").c_str()) : 0;
    int page = q.count("page") ? std::max(1, atoi(q.at("page").c_str())) : 1;
    cfg::Config c = cfg_snapshot();
    int def_ps = c.programs_list_page_size > 0 ? std::min(500, c.programs_list_page_size) : 100;
    int page_size = q.count("page_size") ? std::min(500, std::max(1, atoi(q.at("page_size").c_str()))) : def_ps;
    std::string qn = lower_ascii(query);
    if (sort.empty()) sort = lower_ascii(c.programs_default_sort);

    std::lock_guard<std::mutex> lk(g_db_mu);
    std::string where = "WHERE 1=1";
    if (!machine.empty()) where += " AND machine=:m";
    if (path > 0) where += " AND path_no=:p";
    if (!qn.empty()) where += " AND instr(comment_norm, :q) > 0";
    if (category == "zxj") where += " AND upper(machine) LIKE 'ZXJ%'";
    else if (category == "zdj") where += " AND upper(machine) LIKE 'ZDJ%'";
    else if (category == "other") where += " AND upper(machine) NOT LIKE 'ZXJ%' AND upper(machine) NOT LIKE 'ZDJ%'";
    if (axis == "main") where += " AND upper(machine) LIKE 'ZXJ%' AND path_no=1";
    else if (axis == "back") where += " AND upper(machine) LIKE 'ZXJ%' AND path_no=2";
    auto bind = [&](sqlite3_stmt *st) {
        if (!machine.empty()) sqlite3_bind_text(st, sqlite3_bind_parameter_index(st, ":m"), machine.c_str(), -1, SQLITE_TRANSIENT);
        if (path > 0) sqlite3_bind_int(st, sqlite3_bind_parameter_index(st, ":p"), path);
        if (!qn.empty()) sqlite3_bind_text(st, sqlite3_bind_parameter_index(st, ":q"), qn.c_str(), -1, SQLITE_TRANSIENT);
    };
    long long total = 0;
    sqlite3_stmt *cnt = nullptr;
    if (sqlite3_prepare_v2(g_db, ("SELECT COUNT(*) FROM programs " + where + ";").c_str(), -1, &cnt, nullptr) == SQLITE_OK) {
        bind(cnt);
        if (sqlite3_step(cnt) == SQLITE_ROW) total = sqlite3_column_int64(cnt, 0);
        sqlite3_finalize(cnt);
    }
    std::string o = "{\"total\":" + std::to_string(total) + ",\"page\":" + std::to_string(page) +
                    ",\"page_size\":" + std::to_string(page_size) + ",\"items\":[";
    sqlite3_stmt *st = nullptr;
    std::string order = (sort == "prog_no") ? "machine,path_no,prog_no"
                                            : "machine,comment_norm,path_no,prog_no";
    std::string sql = "SELECT machine,path_no,prog_no,comment,size,last_seen_ts FROM programs " + where +
                      " ORDER BY " + order + " LIMIT :lim OFFSET :off;";
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind(st);
        sqlite3_bind_int(st, sqlite3_bind_parameter_index(st, ":lim"), page_size);
        sqlite3_bind_int(st, sqlite3_bind_parameter_index(st, ":off"), (page - 1) * page_size);
        bool first = true;
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (!first) o += ",";
            first = false;
            std::string m = (const char *)sqlite3_column_text(st, 0);
            int p = sqlite3_column_int(st, 1);
            long long prog = sqlite3_column_int64(st, 2);
            const unsigned char *cm = sqlite3_column_text(st, 3);
            std::string comment = cm ? (const char *)cm : "";
            o += "{\"machine\":\"" + json_escape(m) + "\",\"path\":" + std::to_string(p) +
                 ",\"path_label\":\"" + json_escape(path_label(m, p)) + "\",\"prog_no\":" + std::to_string(prog) +
                 ",\"comment\":\"" + json_escape(comment) + "\",\"size\":" + std::to_string(sqlite3_column_int64(st, 4)) +
                 ",\"last_seen_ts\":" + std::to_string(sqlite3_column_int64(st, 5)) + "}";
        }
        sqlite3_finalize(st);
    }
    o += "]}";
    return o;
}

std::string job_json(long long id)
{
    std::lock_guard<std::mutex> lk(g_db_mu);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(g_db, "SELECT id,type,state,progress,error,created_ts,started_ts,finished_ts FROM jobs WHERE id=?1;", -1, &st, nullptr) != SQLITE_OK)
        return "{}";
    sqlite3_bind_int64(st, 1, id);
    std::string o = "{}";
    if (sqlite3_step(st) == SQLITE_ROW) {
        auto txt = [&](int c) { const unsigned char *p = sqlite3_column_text(st, c); return p ? std::string((const char *)p) : std::string(); };
        o = "{\"id\":" + std::to_string(sqlite3_column_int64(st, 0)) +
            ",\"type\":\"" + json_escape(txt(1)) + "\",\"state\":\"" + json_escape(txt(2)) +
            "\",\"progress\":\"" + json_escape(txt(3)) + "\",\"error\":\"" + json_escape(txt(4)) +
            "\",\"created_ts\":" + std::to_string(sqlite3_column_int64(st, 5)) +
            ",\"started_ts\":" + std::to_string(sqlite3_column_int64(st, 6)) +
            ",\"finished_ts\":" + std::to_string(sqlite3_column_int64(st, 7)) + "}";
    }
    sqlite3_finalize(st);
    return o;
}

Response handle_http(const std::string &method, const std::string &path, const std::string &query, const std::string &body)
{
    maybe_reload_config();
    auto q = parse_query(query);
    if (path == "/api/health") return json_ok("{\"status\":\"ok\",\"service\":\"programs\"}");
    if (path == "/api/programs/machines" && method == "GET") return json_ok(machines_json());
    if (path == "/api/programs" && method == "GET") return json_ok(search_json(q));

    if (path == "/api/programs/refresh" && method == "POST") {
        std::string scope = jstr(body, "scope", "all");
        std::string machine = jstr(body, "machine", "");
        if (scope == "machine" && machine.empty()) return json_err(400, "machine required");
        std::string params = "{\"scope\":\"" + json_escape(scope) + "\",\"machine\":\"" + json_escape(machine) + "\"}";
        long long existing = 0;
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db,
                    "SELECT id FROM jobs WHERE type='refresh' AND state IN ('queued','running') AND params=?1 ORDER BY id LIMIT 1;",
                    -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, params.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) == SQLITE_ROW) existing = sqlite3_column_int64(st, 0);
                sqlite3_finalize(st);
            }
        }
        if (existing) return json_ok("{\"job_id\":" + std::to_string(existing) + ",\"reused\":true}");
        long long id = create_job("refresh", params);
        return json_ok("{\"job_id\":" + std::to_string(id) + "}");
    }

    if (path.rfind("/api/programs/jobs/", 0) == 0) {
        long long id = _atoi64(path.substr(strlen("/api/programs/jobs/")).c_str());
        if (method == "GET") return json_ok(job_json(id));
        if (method == "POST" && path.size() > 5 && path.substr(path.size() - 7) == "/cancel") {
            /* cancel only queued jobs */
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db, "UPDATE jobs SET state='cancelled',finished_ts=?1 WHERE id=?2 AND state='queued';", -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, (long long)time(nullptr));
                sqlite3_bind_int64(st, 2, id);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
            return json_ok(job_json(id));
        }
    }

    if (path == "/api/programs/download" && method == "POST") {
        std::string machine = jstr(body, "machine");
        int p = (int)jint(body, "path", 1);
        long long prog = jint(body, "prog_no", 0);
        if (machine.empty() || prog <= 0) return json_err(400, "machine and prog_no required");
        std::string params = "{\"machine\":\"" + json_escape(machine) + "\",\"path\":" + std::to_string(p) +
                             ",\"prog_no\":" + std::to_string(prog) + "}";
        long long id = create_job("download", params);
        return json_ok("{\"job_id\":" + std::to_string(id) + "}");
    }

    if (path == "/api/programs/reveal" && method == "POST") {
        long long fid = jint(body, "file_id", 0);
        if (fid <= 0) return json_err(400, "file_id required");
        std::string file;
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db, "SELECT storage_path FROM files WHERE id=?1;", -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, fid);
                if (sqlite3_step(st) == SQLITE_ROW) {
                    const unsigned char *p = sqlite3_column_text(st, 0);
                    file = p ? (const char *)p : "";
                }
                sqlite3_finalize(st);
            }
        }
        if (file.empty()) return json_err(404, "file not found");
        for (auto &ch : file) if (ch == '/') ch = '\\';
        bool absolute = file.size() > 2 && file[1] == ':';
        std::string full = file;
        while (!full.empty() && full[0] == '\\') full.erase(full.begin());
        if (!absolute) full = g_root + "\\" + full;
        std::string norm;
        norm.reserve(full.size());
        for (char ch : full) {
            if (ch == '/') ch = '\\';
            if (ch == '\\' && !norm.empty() && norm.back() == '\\') continue;
            norm.push_back(ch);
        }
        full.swap(norm);
        std::wstring wfile = utf8_to_wide(full);
        DWORD attr = GetFileAttributesW(wfile.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) return json_err(404, "downloaded file missing on disk");
        std::string folder = full;
        size_t slash = folder.find_last_of('\\');
        if (slash != std::string::npos) folder = folder.substr(0, slash);
        std::wstring wparams = L"/select,\"" + wfile + L"\"";
        HINSTANCE h = ShellExecuteW(nullptr, L"open", L"explorer.exe", wparams.c_str(), nullptr, SW_SHOWNORMAL);
        if ((INT_PTR)h <= 32) return json_err(500, "failed to open explorer on server");
        return json_ok("{\"file_id\":" + std::to_string(fid) + ",\"folder\":\"" + json_escape(folder) + "\",\"path\":\"" + json_escape(full) + "\"}");
    }

    if (path.rfind("/api/programs/files/", 0) == 0 && method == "GET") {
        long long id = _atoi64(path.substr(strlen("/api/programs/files/")).c_str());
        std::string file, name;
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db, "SELECT storage_path,machine,path_no,prog_no FROM files WHERE id=?1;", -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, id);
                if (sqlite3_step(st) == SQLITE_ROW) {
                    const unsigned char *p = sqlite3_column_text(st, 0);
                    file = p ? (const char *)p : "";
                    name = std::string((const char *)sqlite3_column_text(st, 1)) + "_P" +
                           std::to_string(sqlite3_column_int(st, 2)) + "_O" +
                           std::to_string(sqlite3_column_int64(st, 3)) + ".nc";
                }
                sqlite3_finalize(st);
            }
        }
        if (file.empty()) return json_err(404, "file not found");
        FILE *f = _wfopen(utf8_to_wide(file).c_str(), L"rb");
        if (!f) return json_err(404, "file missing");
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        Response r; r.type = "application/octet-stream";
        r.body.resize((size_t)sz);
        if (sz > 0) fread(&r.body[0], 1, (size_t)sz, f);
        fclose(f);
        r.extra_headers = "Content-Disposition: attachment; filename=\"" + name + "\"\r\n";
        return r;
    }

    if (path == "/api/programs/cached" && method == "GET") {
        std::string o = "{\"items\":[";
        bool first = true;
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            const char *sql =
                "SELECT f.id,f.machine,f.path_no,f.prog_no,f.size,f.sha256,f.storage_path,f.fetched_ts "
                "FROM files f JOIN (SELECT machine,path_no,prog_no,MAX(id) AS mid FROM files "
                "GROUP BY machine,path_no,prog_no) g ON f.id=g.mid "
                "ORDER BY f.fetched_ts DESC, f.id DESC LIMIT 500;";
            if (sqlite3_prepare_v2(g_db, sql, -1, &st, nullptr) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    long long id = sqlite3_column_int64(st, 0);
                    std::string m = (const char *)sqlite3_column_text(st, 1);
                    int p = sqlite3_column_int(st, 2);
                    long long prog = sqlite3_column_int64(st, 3);
                    long long size = sqlite3_column_int64(st, 4);
                    const unsigned char *sh = sqlite3_column_text(st, 5);
                    std::string sha = sh ? (const char *)sh : "";
                    const unsigned char *sp = sqlite3_column_text(st, 6);
                    std::string stored = sp ? (const char *)sp : "";
                    long long fetched = sqlite3_column_int64(st, 7);
                    bool exists = false;
                    if (!stored.empty()) {
                        DWORD attr = GetFileAttributesW(utf8_to_wide(resolve_root_path(stored)).c_str());
                        exists = attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
                    }
                    if (!first) o += ",";
                    first = false;
                    o += "{\"id\":" + std::to_string(id) +
                         ",\"machine\":\"" + json_escape(m) + "\"" +
                         ",\"path_no\":" + std::to_string(p) +
                         ",\"path_label\":\"" + json_escape(path_label(m, p)) + "\"" +
                         ",\"prog_no\":" + std::to_string(prog) +
                         ",\"name\":\"" + json_escape(path_basename(stored)) + "\"" +
                         ",\"size\":" + std::to_string(size) +
                         ",\"sha256\":\"" + json_escape(sha) + "\"" +
                         ",\"fetched_ts\":" + std::to_string(fetched) +
                         ",\"exists\":" + (exists ? "true" : "false") + "}";
                }
                sqlite3_finalize(st);
            }
        }
        o += "]}";
        return json_ok(o);
    }

    if (path == "/api/programs/upload/prepare" && method == "POST") {
        if (!cfg_snapshot().programs_upload_enabled) return json_err(403, "upload is disabled");
        std::string machine = jstr(body, "machine");
        int p = (int)jint(body, "path", 1);
        long long prog = jint(body, "prog_no", 0);
        std::string hex = jstr(body, "content_hex");
        long long file_id = jint(body, "file_id", 0);
        if (machine.empty() || prog <= 0)
            return json_err(400, "machine and prog_no required");
        if (prog > 32767) return json_err(400, "prog_no out of supported range");
        std::string content;
        if (file_id > 0) {
            std::string stored;
            {
                std::lock_guard<std::mutex> lk(g_db_mu);
                sqlite3_stmt *st = nullptr;
                if (sqlite3_prepare_v2(g_db, "SELECT storage_path FROM files WHERE id=?1;", -1, &st, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(st, 1, file_id);
                    if (sqlite3_step(st) == SQLITE_ROW) {
                        const unsigned char *sp = sqlite3_column_text(st, 0);
                        stored = sp ? (const char *)sp : "";
                    }
                    sqlite3_finalize(st);
                }
            }
            if (stored.empty()) return json_err(404, "cached file not found");
            std::string full = resolve_root_path(stored);
            FILE *cf = _wfopen(utf8_to_wide(full).c_str(), L"rb");
            if (!cf) return json_err(404, "cached file missing on disk");
            fseek(cf, 0, SEEK_END);
            long sz = ftell(cf);
            fseek(cf, 0, SEEK_SET);
            if (sz <= 0) { fclose(cf); return json_err(400, "cached file empty"); }
            if ((long long)sz > cfg_snapshot().programs_max_program_bytes) {
                fclose(cf);
                return json_err(413, "program too large");
            }
            content.resize((size_t)sz);
            size_t got = fread(&content[0], 1, (size_t)sz, cf);
            fclose(cf);
            if ((long)got != sz) return json_err(500, "failed to read cached file");
        } else {
            if (!hex_decode(hex, content) || content.empty())
                return json_err(400, "machine, prog_no and content (content_hex or file_id) required");
        }
        if ((long long)content.size() > cfg_snapshot().programs_max_program_bytes)
            return json_err(413, "program too large");
        if (content.find('\0') != std::string::npos) return json_err(400, "NUL byte in program");
        if (!machine_upload_allowed(machine)) return json_err(403, "machine is not in upload allowlist");
        const Machine *m = find_machine(machine);
        if (!m) return json_err(404, "unknown machine");
        std::string err;
        if (!machine_safe_for_upload(*m, err)) return json_err(409, err);
        /* Validate the target path with the adapter before creating a token. */
        {
            std::string pr = adapter_call(*m, "LIST_PATHS", 10000);
            if (pr.rfind("OK|", 0) != 0) return json_err(409, "machine preflight failed: " + pr);
            std::vector<std::string> pf = split_char(pr, '|');
            int paths = pf.size() > 2 ? atoi(pf[2].c_str()) : 0;
            if (p < 1 || p > paths) return json_err(400, "path does not exist on this machine");
        }
        /* Normalize to FOCAS download format (LF, Oxxxx line, trailing %)
           and reject conflicting program numbers. */
        {
            std::string send_content, fmt_err;
            if (!normalize_upload_content(content, prog, send_content, fmt_err))
                return json_err(400, fmt_err);
            content.swap(send_content);
            if ((long long)content.size() > cfg_snapshot().programs_max_program_bytes)
                return json_err(413, "program too large after normalization");
        }
        /* Snapshot current target metadata so confirm can detect concurrent changes. */
        std::string old, old_err;
        int target_exists = read_program(*m, p, prog, old, old_err) ? 1 : 0;
        if (!target_exists && old_err.rfind("ERR|NOTFOUND", 0) != 0)
            return json_err(409, "cannot verify target program: " + old_err);
        std::string target_sha = target_exists ? sha256_hex(old) : "";
        std::string token = sha256_hex(std::to_string(time(nullptr)) + std::to_string(++g_token_ctr) +
                                        machine + std::to_string(prog) + hex);
        std::string sha = sha256_hex(content);
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db,
                    "INSERT OR REPLACE INTO pending_uploads(token,machine,path_no,prog_no,content,sha256,created_ts,used,target_sha,target_exists)"
                    " VALUES(?1,?2,?3,?4,?5,?6,?7,0,?8,?9);", -1, &st, nullptr) != SQLITE_OK)
                return json_err(500, "db error");
            sqlite3_bind_text(st, 1, token.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, machine.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 3, p);
            sqlite3_bind_int64(st, 4, prog);
            sqlite3_bind_blob(st, 5, content.data(), (int)content.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 6, sha.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 7, (long long)time(nullptr));
            sqlite3_bind_text(st, 8, target_sha.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 9, target_exists);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
        plog("[upload] prepare machine=%s path=%d prog=%lld exists=%d size=%zu sha=%s",
             machine.c_str(), p, prog, target_exists, content.size(), sha.c_str());
        return json_ok("{\"token\":\"" + token + "\",\"sha256\":\"" + sha + "\",\"size\":" +
                       std::to_string(content.size()) + ",\"machine\":\"" + json_escape(machine) +
                       "\",\"path\":" + std::to_string(p) + ",\"prog_no\":" + std::to_string(prog) +
                       ",\"target_exists\":" + (target_exists ? "true" : "false") +
                       ",\"overwrite_required\":" + (target_exists ? "true" : "false") +
                       ",\"target_sha256\":\"" + target_sha + "\"}");
    }

    if (path == "/api/programs/upload/confirm" && method == "POST") {
        if (!cfg_snapshot().programs_upload_enabled) return json_err(403, "upload is disabled");
        std::string token = jstr(body, "token");
        std::string confirm = jstr(body, "confirm");
        std::string actor = jstr(body, "actor", "operator");
        if (token.empty() || confirm != "UPLOAD") return json_err(400, "explicit confirmation required");
        {
            std::lock_guard<std::mutex> lk(g_db_mu);
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db, "SELECT used,created_ts,target_exists FROM pending_uploads WHERE token=?1;", -1, &st, nullptr) != SQLITE_OK)
                return json_err(500, "db error");
            sqlite3_bind_text(st, 1, token.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); return json_err(404, "unknown token"); }
            int used = sqlite3_column_int(st, 0);
            long long created = sqlite3_column_int64(st, 1);
            int target_exists = sqlite3_column_int(st, 2);
            sqlite3_finalize(st);
            if (used) return json_err(409, "token already used");
            if (time(nullptr) - created > 300) return json_err(410, "token expired");
            if (target_exists && !jbool(body, "overwrite", false))
                return json_err(409, "target exists; explicit overwrite confirmation required");
            sqlite3_stmt *up = nullptr;
            if (sqlite3_prepare_v2(g_db, "UPDATE pending_uploads SET used=1 WHERE token=?1 AND used=0;", -1, &up, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(up, 1, token.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(up);
                int changed = sqlite3_changes(g_db);
                sqlite3_finalize(up);
                if (changed != 1) return json_err(409, "token already used");
            } else {
                return json_err(500, "db error");
            }
        }
        std::string params = "{\"token\":\"" + json_escape(token) + "\",\"actor\":\"" + json_escape(actor) + "\"}";
        long long id = create_job("upload", params);
        plog("[upload] confirm job=%lld actor=%s", id, actor.c_str());
        return json_ok("{\"job_id\":" + std::to_string(id) + "}");
    }

    if (path == "/api/programs/audit" && method == "GET") {
        std::lock_guard<std::mutex> lk(g_db_mu);
        std::string o = "{\"items\":[";
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(g_db, "SELECT ts,actor,action,machine,path_no,prog_no,before_sha,after_sha,result,detail FROM audit ORDER BY id DESC LIMIT 200;", -1, &st, nullptr) == SQLITE_OK) {
            bool first = true;
            while (sqlite3_step(st) == SQLITE_ROW) {
                if (!first) o += ",";
                first = false;
                auto txt = [&](int c) { const unsigned char *p = sqlite3_column_text(st, c); return p ? std::string((const char *)p) : std::string(); };
                o += "{\"ts\":" + std::to_string(sqlite3_column_int64(st, 0)) +
                     ",\"actor\":\"" + json_escape(txt(1)) + "\",\"action\":\"" + json_escape(txt(2)) +
                     "\",\"machine\":\"" + json_escape(txt(3)) + "\",\"path\":" + std::to_string(sqlite3_column_int(st, 4)) +
                     ",\"prog_no\":" + std::to_string(sqlite3_column_int64(st, 5)) +
                     ",\"before_sha\":\"" + json_escape(txt(6)) + "\",\"after_sha\":\"" + json_escape(txt(7)) +
                     "\",\"result\":\"" + json_escape(txt(8)) + "\",\"detail\":\"" + json_escape(txt(9)) + "\"}";
            }
            sqlite3_finalize(st);
        }
        o += "]}";
        return json_ok(o);
    }

    return json_err(404, "unknown endpoint");
}

void serve_client(SOCKET c)
{
    DWORD tv = 5000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    std::string req;
    char buf[8192];
    size_t hdr_end = std::string::npos;
    while (req.size() < 16 * 1024 * 1024) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, n);
        hdr_end = req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
    }
    if (hdr_end == std::string::npos) { closesocket(c); return; }
    std::string head = req.substr(0, hdr_end);
    size_t line_end = head.find("\r\n");
    std::string first = head.substr(0, line_end);
    size_t sp1 = first.find(' '), sp2 = first.find(' ', sp1 + 1);
    std::string method = first.substr(0, sp1);
    std::string target = first.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qpos = target.find('?');
    std::string path = target.substr(0, qpos);
    std::string query = qpos == std::string::npos ? "" : target.substr(qpos + 1);
    size_t clen = 0;
    std::string lower = lower_ascii(head);
    size_t cp = lower.find("content-length:");
    if (cp != std::string::npos) clen = (size_t)_atoi64(head.c_str() + cp + 15);
    if (clen > 16 * 1024 * 1024) { closesocket(c); return; }
    std::string body = req.substr(hdr_end + 4);
    while (body.size() < clen) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        body.append(buf, n);
    }
    if (body.size() > clen) body.resize(clen);
    Response r = handle_http(method, path, query, body);
    send_response(c, r);
    shutdown(c, SD_SEND);
    closesocket(c);
}

void load_machines()
{
    std::string path = g_root + "\\agent\\adapters.txt";
    FILE *f = fopen(path.c_str(), "r");
    if (!f) { fprintf(stderr, "[programs] cannot open %s\n", path.c_str()); return; }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        char type[32] = {}, name[128] = {}, ip[64] = {};
        int port = 0, shdr = 0;
        if (sscanf(s.c_str(), "%31s %127s %63s %d %d", type, name, ip, &port, &shdr) < 5) continue;
        if (lower_ascii(type) != "fanuc") continue;
        Machine m; m.name = name; m.shdr_port = shdr; m.ctrl_port = shdr + 1000;
        g_machines.push_back(m);
    }
    fclose(f);
    printf("[programs] loaded %zu FANUC machines\n", g_machines.size());
}

} // namespace

int main(int argc, char **argv)
{
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) g_root = argv[++i];
    }
    std::string cerr;
    cfg::load(g_cfg, g_root, &cerr);
    if (!cerr.empty()) fprintf(stderr, "[programs] %s\n", cerr.c_str());
    if (!g_cfg.programs_enabled) { printf("[programs] disabled by config\n"); return 0; }

    g_config_path = g_cfg.config_path.empty() ? (g_root + "\\config.json") : g_cfg.config_path;
    g_config_mtime.store(file_mtime(g_config_path));

    load_machines();
    mkdir_p(g_cfg.programs_storage_dir);
    mkdir_p(g_cfg.programs_download_dir);
    {
        size_t slash = g_cfg.programs_db.find_last_of("\\/");
        if (slash != std::string::npos) mkdir_p(g_cfg.programs_db.substr(0, slash));
    }
    if (sqlite3_open(g_cfg.programs_db.c_str(), &g_db) != SQLITE_OK) {
        fprintf(stderr, "[programs] cannot open %s\n", g_cfg.programs_db.c_str());
        return 1;
    }
    sqlite3_busy_timeout(g_db, 5000);
    if (!db_init()) return 1;

    /* Seed machine rows so the UI can show offline machines too. */
    {
        std::lock_guard<std::mutex> lk(g_db_mu);
        for (const auto &m : g_machines) {
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(g_db,
                    "INSERT OR IGNORE INTO machines(machine,shdr_port,ctrl_port,paths,current_path,last_attempt_ts,last_success_ts,last_error)"
                    " VALUES(?1,?2,?3,0,0,0,0,'');", -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, m.name.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(st, 2, m.shdr_port);
                sqlite3_bind_int(st, 3, m.ctrl_port);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
    }

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((u_short)g_cfg.programs_port);
    if (ls == INVALID_SOCKET || bind(ls, (sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 16) != 0) {
        fprintf(stderr, "[programs] cannot listen on 127.0.0.1:%d\n", g_cfg.programs_port);
        return 1;
    }
    printf("[programs] listening on 127.0.0.1:%d db=%s upload=%s\n",
           g_cfg.programs_port, g_cfg.programs_db.c_str(),
           g_cfg.programs_upload_enabled ? "enabled" : "disabled");

    std::thread worker(worker_loop);
    while (!g_stop) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        serve_client(c);
    }
    worker.join();
    closesocket(ls);
    WSACleanup();
    sqlite3_close(g_db);
    return 0;
}
