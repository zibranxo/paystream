#pragma once

#include "db/PgPool.hpp"

#include <optional>
#include <string>
#include <vector>

namespace paystream::db {

class DbTransaction {
public:
    explicit DbTransaction(PooledConn& conn);
    ~DbTransaction();

    DbTransaction(const DbTransaction&) = delete;
    DbTransaction& operator=(const DbTransaction&) = delete;
    DbTransaction(DbTransaction&&) = delete;
    DbTransaction& operator=(DbTransaction&&) = delete;

    PgResult exec(const char* sql);
    PgResult execParams(const char* sql, const std::vector<std::optional<std::string>>& params);

    void commit();
    void rollback() noexcept;
    bool isActive() const noexcept { return active_; }

private:
    PooledConn& conn_;
    bool active_ = false;
};

} // namespace paystream::db
