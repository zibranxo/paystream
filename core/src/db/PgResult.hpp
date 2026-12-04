#pragma once

#include <cstdint>
#include <libpq-fe.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace paystream::db {

class DbSqlError : public std::runtime_error {
public:
    DbSqlError(const std::string& msg, std::string sqlstate = "")
        : std::runtime_error(msg), sqlstate_(std::move(sqlstate)) {}

    const std::string& sqlstate() const noexcept { return sqlstate_; }

private:
    std::string sqlstate_;
};

class DbPoolTimeoutError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class DbUnavailableError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class PgResult {
public:
    explicit PgResult(PGresult* res = nullptr) noexcept : res_(res) {}
    ~PgResult() {
        if (res_) {
            PQclear(res_);
        }
    }

    PgResult(const PgResult&) = delete;
    PgResult& operator=(const PgResult&) = delete;

    PgResult(PgResult&& other) noexcept : res_(other.res_) {
        other.res_ = nullptr;
    }
    PgResult& operator=(PgResult&& other) noexcept {
        if (this != &other) {
            if (res_) PQclear(res_);
            res_ = other.res_;
            other.res_ = nullptr;
        }
        return *this;
    }

    PGresult* get() const noexcept { return res_; }
    ExecStatusType status() const noexcept { return res_ ? PQresultStatus(res_) : PGRES_FATAL_ERROR; }
    bool ok() const noexcept {
        auto st = status();
        return st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK;
    }

    int rows() const noexcept { return res_ ? PQntuples(res_) : 0; }
    int cols() const noexcept { return res_ ? PQnfields(res_) : 0; }
    bool isNull(int r, int c) const noexcept { return PQgetisnull(res_, r, c) == 1; }

    std::string getString(int r, int c) const {
        if (!res_ || isNull(r, c)) return "";
        const char* val = PQgetvalue(res_, r, c);
        return val ? std::string(val) : std::string();
    }

    std::optional<std::string> getOptString(int r, int c) const {
        if (!res_ || isNull(r, c)) return std::nullopt;
        return getString(r, c);
    }

    int getInt(int r, int c) const {
        return std::stoi(getString(r, c));
    }

    int64_t getInt64(int r, int c) const {
        return std::stoll(getString(r, c));
    }

    bool getBool(int r, int c) const {
        std::string v = getString(r, c);
        return v == "t" || v == "true" || v == "1";
    }

    int64_t affectedRows() const {
        if (!res_) return 0;
        const char* s = PQcmdTuples(res_);
        if (!s || *s == '\0') return 0;
        return std::stoll(s);
    }

    std::string errorMessage() const {
        if (!res_) return "Null PGresult";
        const char* msg = PQresultErrorMessage(res_);
        return msg ? std::string(msg) : "";
    }

    std::string sqlState() const {
        if (!res_) return "";
        const char* st = PQresultErrorField(res_, PG_DIAG_SQLSTATE);
        return st ? std::string(st) : "";
    }

private:
    PGresult* res_;
};

} // namespace paystream::db
