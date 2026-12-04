#pragma once

#include "db/PgResult.hpp"

#include <condition_variable>
#include <cstddef>
#include <libpq-fe.h>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <vector>

namespace paystream::db {

class PgPool;

class PooledConn {
public:
    PooledConn(PgPool& pool, PGconn* conn) noexcept : pool_(&pool), conn_(conn) {}
    ~PooledConn();

    PooledConn(const PooledConn&) = delete;
    PooledConn& operator=(const PooledConn&) = delete;

    PooledConn(PooledConn&& other) noexcept : pool_(other.pool_), conn_(other.conn_) {
        other.pool_ = nullptr;
        other.conn_ = nullptr;
    }
    PooledConn& operator=(PooledConn&& other) noexcept;

    PGconn* get() const noexcept { return conn_; }

    PgResult exec(const char* sql);
    PgResult execParams(const char* sql, const std::vector<std::optional<std::string>>& params);

private:
    PgPool* pool_;
    PGconn* conn_;
};

class PgPool {
public:
    PgPool(std::string databaseUrl, int poolSize = 16, int connectTimeoutMs = 3000);
    ~PgPool();

    PgPool(const PgPool&) = delete;
    PgPool& operator=(const PgPool&) = delete;

    PooledConn acquire();
    bool ping();

    static PgResult exec(PGconn* conn, const char* sql);
    static PgResult execParams(PGconn* conn, const char* sql, const std::vector<std::optional<std::string>>& params);

private:
    friend class PooledConn;
    void release(PGconn* conn) noexcept;
    PGconn* createConnection() const;

    std::string database_url_;
    int max_size_;
    int connect_timeout_ms_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<PGconn*> idle_;
    int total_created_ = 0;
    bool shutting_down_ = false;
};

} // namespace paystream::db
