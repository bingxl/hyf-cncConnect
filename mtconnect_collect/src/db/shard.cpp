/* shard.cpp - shared shift-month helpers. */
#include "db/shard.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>

namespace db {

std::string shift_month_key(long long ts)
{
    time_t t = (time_t)(ts - kShiftOffsetSec);
    struct tm lt;
    localtime_s(&lt, &t);
    char b[16];
    _snprintf(b, sizeof(b), "%04d%02d", lt.tm_year + 1900, lt.tm_mon + 1);
    return b;
}

static long long local_ts(int y, int mo, int d, int h, int mi)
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

std::string month_path(const std::string &base_db, const std::string &ym)
{
    return path_dir(base_db) + path_stem(base_db) + "_" + ym + ".db";
}

} // namespace db
