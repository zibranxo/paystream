#pragma once

#include "db/PgPool.hpp"

#include <string>
#include <vector>

namespace paystream::db {

class MigrationRunner {
public:
    static std::vector<std::string> run(
        PgPool& pool,
        const std::string& migrationsDir,
        bool applyOptimizedIndexes = true,
        bool applyDevSeed = true
    );
};

} // namespace paystream::db
