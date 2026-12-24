/* shard.hpp - shared "shift month" sharding rules for SQLite sample DBs.
 *
 * A sample belongs to the month of localtime(ts - 08:30).  This is the single
 * source of truth used by both the runtime sharded database and the explicit
 * migration tool.
 */
#pragma once

#include <string>

namespace db {

constexpr long long kShiftOffsetSec = 8 * 3600 + 30 * 60;

/* "YYYYMM" of localtime(ts - 08:30). */
std::string shift_month_key(long long ts);

/* Half-open ts range [start, end) covered by a shift-month DB. */
void month_bounds(const std::string &ym, long long *start, long long *end);

std::string month_key_next(const std::string &ym);

std::string path_dir(const std::string &p);
std::string path_stem(const std::string &p);

/* <dir><stem>_<ym>.db for a base DB path such as stats.db. */
std::string month_path(const std::string &base_db, const std::string &ym);

} // namespace db
