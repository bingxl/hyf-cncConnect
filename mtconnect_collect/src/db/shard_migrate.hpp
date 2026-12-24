/* shard_migrate.hpp - explicit, verified migration of legacy samples to month DBs. */
#pragma once

#include <string>

namespace db {

struct ShardMigrateOptions {
    std::string db_path;
    bool dry_run = false;
    bool verify_only = false;
};

/* Returns 0 on success, non-zero on failure. */
int migrate_shards(const ShardMigrateOptions &opt);

} // namespace db
