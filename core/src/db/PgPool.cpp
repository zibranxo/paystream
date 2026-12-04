#include "db/PgPool.hpp"

#include <algorithm>
#include <chrono>

namespace paystream::db {

PooledConn::~PooledConn() {
    if (pool_ && conn_) {
        pool_->release(conn_);
    }
}

PooledConn& PooledConn::operator=(PooledConn&& other) noexcept {
    if (this != &other) {
        if (pool_ && conn_) {
            pool_->release(conn_);
        }
        pool_ = other.pool_;
        conn_ = other.conn_;
        other.pool_ = nullptr;
        other.conn_ = nullptr;
    }
    return *this;
}

PgResult PooledConn::exec(const char* sql) {
    return PgPool::exec(conn_, sql);
}

PgResult PooledConn::execParams(const char* sql, const std::vector<std::optional<std::string>>& params) {
    return PgPool::execParams(conn_, sql, params);
}

PgPool::PgPool(std::string databaseUrl, int poolSize, int connectTimeoutMs)
    : database_url_(std::move(databaseUrl)),
      max_size_(std::max(1, poolSize)),
      connect_timeout_ms_(std::max(100, connectTimeoutMs)) {}

PgPool::~PgPool() {
    std::lock_guard<std::mutex> lock(mutex_);
    shutting_down_ = true;
    while (!idle_.empty()) {
        PGconn* c = idle_.front();
        idle_.pop();
        if (c) {
            PQfinish(c);
        }
    }
    cv_.notify_all();
}

PGconn* PgPool::createConnection() const {
    std::string connStr = database_url_;
    int timeoutSec = std::max(1, (connect_timeout_ms_ + 999) / 1000);
    if (connStr.rfind("postgresql://", 0) == 0 || connStr.rfind("postgres://", 0) == 0) {
        if (connStr.find("connect_timeout=") == std::string::npos) {
            connStr += (connStr.find('?') == std::string::npos ? "?" : "&");
            connStr += "connect_timeout=" + std::to_string(timeoutSec);
        }
    } else if (connStr.find("connect_timeout=") == std::string::npos) {
        connStr += " connect_timeout=" + std::to_string(timeoutSec);
    }

    PGconn* conn = PQconnectdb(connStr.c_str());
    if (!conn || PQstatus(conn) != CONNECTION_OK) {
        std::string err = conn ? PQerrorMessage(conn) : "Out of memory allocating PGconn";
        if (conn) {
            PQfinish(conn);
        }
        throw DbUnavailableError("PostgreSQL connection failed: " + err);
    }
    return conn;
}

PooledConn PgPool::acquire() {
    PGconn* conn = nullptr;
    bool needCreate = false;

    {
        std::unique_lock<std::mutex> lock(mutex_);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(connect_timeout_ms_);

        while (idle_.empty() && total_created_ >= max_size_ && !shutting_down_) {
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                throw DbPoolTimeoutError("Timed out waiting for PostgreSQL pool connection");
            }
        }
        if (shutting_down_) {
            throw DbUnavailableError("PgPool is shutting down");
        }
        if (!idle_.empty()) {
            conn = idle_.front();
            idle_.pop();
        } else {
            ++total_created_;
            needCreate = true;
        }
    }

    if (needCreate) {
        try {
            conn = createConnection();
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            --total_created_;
            cv_.notify_one();
            throw;
        }
    } else {
        if (PQstatus(conn) != CONNECTION_OK) {
            PQreset(conn);
            if (PQstatus(conn) != CONNECTION_OK) {
                PQfinish(conn);
                conn = nullptr;
                try {
                    conn = createConnection();
                } catch (...) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    --total_created_;
                    cv_.notify_one();
                    throw;
                }
            }
        }
        if (PQtransactionStatus(conn) != PQTRANS_IDLE) {
            PGresult* rb = PQexec(conn, "ROLLBACK");
            if (rb) PQclear(rb);
        }
    }

    return PooledConn(*this, conn);
}

void PgPool::release(PGconn* conn) noexcept {
    if (!conn) return;
    if (PQstatus(conn) == CONNECTION_OK && PQtransactionStatus(conn) != PQTRANS_IDLE) {
        PGresult* rb = PQexec(conn, "ROLLBACK");
        if (rb) PQclear(rb);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (shutting_down_ || PQstatus(conn) != CONNECTION_OK) {
        PQfinish(conn);
        if (total_created_ > 0) --total_created_;
    } else {
        idle_.push(conn);
    }
    cv_.notify_one();
}

bool PgPool::ping() {
    try {
        auto conn = acquire();
        auto res = conn.exec("SELECT 1");
        return res.ok() && res.rows() == 1;
    } catch (...) {
        return false;
    }
}

PgResult PgPool::exec(PGconn* conn, const char* sql) {
    PgResult res(PQexec(conn, sql));
    if (!res.ok()) {
        throw DbSqlError(res.errorMessage(), res.sqlState());
    }
    return res;
}

PgResult PgPool::execParams(PGconn* conn, const char* sql, const std::vector<std::optional<std::string>>& params) {
    std::vector<const char*> values;
    values.reserve(params.size());
    for (const auto& p : params) {
        values.push_back(p.has_value() ? p->c_str() : nullptr);
    }

    PgResult res(PQexecParams(
        conn,
        sql,
        static_cast<int>(values.size()),
        nullptr,
        values.empty() ? nullptr : values.data(),
        nullptr,
        nullptr,
        0
    ));
    if (!res.ok()) {
        throw DbSqlError(res.errorMessage(), res.sqlState());
    }
    return res;
}

} // namespace paystream::db
