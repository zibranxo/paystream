#include "db/DbTransaction.hpp"

namespace paystream::db {

DbTransaction::DbTransaction(PooledConn& conn) : conn_(conn) {
    conn_.exec("BEGIN");
    active_ = true;
}

DbTransaction::~DbTransaction() {
    rollback();
}

PgResult DbTransaction::exec(const char* sql) {
    return conn_.exec(sql);
}

PgResult DbTransaction::execParams(const char* sql, const std::vector<std::optional<std::string>>& params) {
    return conn_.execParams(sql, params);
}

void DbTransaction::commit() {
    if (!active_) return;
    active_ = false;
    conn_.exec("COMMIT");
}

void DbTransaction::rollback() noexcept {
    if (!active_) return;
    active_ = false;
    try {
        PGresult* res = PQexec(conn_.get(), "ROLLBACK");
        if (res) PQclear(res);
    } catch (...) {
    }
}

} // namespace paystream::db
