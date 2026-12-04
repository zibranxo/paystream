#include "db/MigrationRunner.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace paystream::db {

namespace {

struct AdvisoryLockGuard {
    PooledConn& conn;
    bool locked = false;

    explicit AdvisoryLockGuard(PooledConn& c) : conn(c) {
        conn.exec("SELECT pg_advisory_lock(7291001)");
        locked = true;
    }

    ~AdvisoryLockGuard() {
        if (locked) {
            try {
                PGresult* r = PQexec(conn.get(), "SELECT pg_advisory_unlock(7291001)");
                if (r) PQclear(r);
            } catch (...) {
            }
        }
    }
};

std::string readFileWhole(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("Failed to open migration file: " + path.string());
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

} // namespace

std::vector<std::string> MigrationRunner::run(
    PgPool& pool,
    const std::string& migrationsDir,
    bool applyOptimizedIndexes,
    bool applyDevSeed
) {
    namespace fs = std::filesystem;
    fs::path dir(migrationsDir);
    if (!fs::exists(dir) || !fs::is_directory(dir)) {
        throw std::runtime_error("Migrations directory does not exist: " + migrationsDir);
    }

    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        auto name = entry.path().filename().string();
        if (entry.path().extension() == ".sql" && !name.empty() && name[0] == 'V') {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end(), [](const fs::path& a, const fs::path& b) {
        return a.filename().string() < b.filename().string();
    });

    auto conn = pool.acquire();
    AdvisoryLockGuard lockGuard(conn);

    conn.exec(
        "CREATE TABLE IF NOT EXISTS schema_migrations ("
        "    version TEXT PRIMARY KEY,"
        "    applied_at TIMESTAMPTZ NOT NULL DEFAULT now()"
        ")"
    );

    auto existingCountRes = conn.exec("SELECT COUNT(*) FROM schema_migrations");
    if (existingCountRes.rows() > 0 && existingCountRes.getInt64(0, 0) == 0) {
        auto legacyCheck = conn.exec("SELECT to_regclass('public.flyway_schema_history') IS NOT NULL");
        if (legacyCheck.rows() > 0 && legacyCheck.getBool(0, 0)) {
            conn.exec(
                "INSERT INTO schema_migrations (version) "
                "SELECT script FROM flyway_schema_history WHERE success = TRUE "
                "ON CONFLICT (version) DO NOTHING"
            );
        }
    }

    std::vector<std::string> appliedNow;

    for (const auto& file : files) {
        std::string filename = file.filename().string();
        if (!applyOptimizedIndexes && filename.rfind("V004", 0) == 0) {
            continue;
        }
        if (!applyDevSeed && filename.rfind("V005", 0) == 0) {
            continue;
        }

        auto checkRes = conn.execParams(
            "SELECT 1 FROM schema_migrations WHERE version = $1",
            {filename}
        );
        if (checkRes.rows() > 0) {
            continue;
        }

        std::string sql = readFileWhole(file);
        conn.exec("BEGIN");
        try {
            // Execute the entire SQL file whole so PL/pgSQL $$ blocks remain intact.
            conn.exec(sql.c_str());
            conn.execParams(
                "INSERT INTO schema_migrations (version) VALUES ($1)",
                {filename}
            );
            conn.exec("COMMIT");
            appliedNow.push_back(filename);
        } catch (...) {
            PGresult* rb = PQexec(conn.get(), "ROLLBACK");
            if (rb) PQclear(rb);
            throw;
        }
    }

    return appliedNow;
}

} // namespace paystream::db
