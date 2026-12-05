#include "common/Config.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace paystream::common {

namespace {

std::string getEnvStr(const char* name) {
    const char* val = std::getenv(name);
    return val ? std::string(val) : std::string();
}

int getEnvInt(const char* name, int fallback) {
    std::string val = getEnvStr(name);
    if (val.empty()) return fallback;
    try {
        return std::stoi(val);
    } catch (...) {
        return fallback;
    }
}

bool getEnvBool(const char* name, bool fallback) {
    std::string val = getEnvStr(name);
    if (val.empty()) return fallback;
    std::string lower = val;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (lower == "true" || lower == "1" || lower == "yes") return true;
    if (lower == "false" || lower == "0" || lower == "no") return false;
    return fallback;
}

std::string buildDatabaseUrlFromPgEnv() {
    std::string dbUrl = getEnvStr("DATABASE_URL");
    if (!dbUrl.empty()) {
        return dbUrl;
    }
    std::string host = getEnvStr("PGHOST");
    std::string port = getEnvStr("PGPORT");
    std::string user = getEnvStr("PGUSER");
    std::string pass = getEnvStr("PGPASSWORD");
    std::string db = getEnvStr("PGDATABASE");
    if (host.empty() && port.empty() && user.empty() && pass.empty() && db.empty()) {
        return "postgresql://paystream:paystream@127.0.0.1:5432/paystream";
    }
    if (host.empty()) host = "127.0.0.1";
    if (port.empty()) port = "5432";
    if (user.empty()) user = "paystream";
    if (pass.empty()) pass = "paystream";
    if (db.empty()) db = "paystream";
    std::ostringstream oss;
    oss << "postgresql://" << user << ":" << pass << "@" << host << ":" << port << "/" << db;
    return oss.str();
}

} // namespace

std::string Config::resolveMigrationsDir(const std::string& configured) {
    namespace fs = std::filesystem;
    if (!configured.empty()) {
        return configured;
    }
    std::vector<fs::path> candidates = {
        fs::path("db") / "migrations",
        fs::path("..") / "db" / "migrations",
        fs::path("..") / ".." / "db" / "migrations",
        fs::path("/app/db/migrations")
    };
    for (const auto& p : candidates) {
        std::error_code ec;
        if (fs::exists(p, ec) && fs::is_directory(p, ec)) {
            return fs::weakly_canonical(p, ec).string();
        }
    }
    return (fs::path("db") / "migrations").string();
}

Config Config::fromEnvAndArgs(int argc, char* argv[]) {
    Config cfg;

    std::string envMode = getEnvStr("PAYSTREAM_MODE");
    if (!envMode.empty()) {
        cfg.mode = envMode;
    }

    bool portExplicit = false;
    int envPort = getEnvInt("PORT", -1);
    if (envPort > 0) {
        cfg.port = envPort;
        portExplicit = true;
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--mode" && i + 1 < argc) {
            cfg.mode = argv[++i];
        } else if (arg.rfind("--mode=", 0) == 0) {
            cfg.mode = arg.substr(7);
        } else if (arg == "--port" && i + 1 < argc) {
            cfg.port = std::stoi(argv[++i]);
            portExplicit = true;
        } else if (arg.rfind("--port=", 0) == 0) {
            cfg.port = std::stoi(arg.substr(7));
            portExplicit = true;
        }
    }

    if (cfg.mode != "api" && cfg.mode != "worker") {
        throw std::invalid_argument("Invalid PAYSTREAM_MODE / --mode: " + cfg.mode + " (expected api|worker)");
    }

    if (!portExplicit) {
        cfg.port = (cfg.mode == "worker") ? 8081 : 8080;
    }

    cfg.database_url = buildDatabaseUrlFromPgEnv();
    cfg.db_pool_size = std::max(1, getEnvInt("DB_POOL_SIZE", 16));
    cfg.db_connect_timeout_ms = std::max(100, getEnvInt("DB_CONNECT_TIMEOUT_MS", 3000));
    cfg.migrations_dir = resolveMigrationsDir(getEnvStr("MIGRATIONS_DIR"));
    cfg.apply_dev_seed = getEnvBool("APPLY_DEV_SEED", true);
    cfg.apply_optimized_indexes = getEnvBool("APPLY_OPTIMIZED_INDEXES", true);
    cfg.bench_baseline_offset = getEnvBool("BENCH_BASELINE_OFFSET", false);

    std::string acqUrl = getEnvStr("ACQUIRER_BASE_URL");
    if (!acqUrl.empty()) cfg.acquirer_base_url = acqUrl;
    cfg.acquirer_connect_timeout_ms = std::max(50, getEnvInt("ACQUIRER_CONNECT_TIMEOUT_MS", 500));
    cfg.acquirer_read_timeout_ms = std::max(50, getEnvInt("ACQUIRER_READ_TIMEOUT_MS", 1500));
    cfg.acquirer_max_concurrent = std::max(1, getEnvInt("ACQUIRER_MAX_CONCURRENT", 50));
    cfg.acquirer_bulkhead_wait_ms = std::max(1, getEnvInt("ACQUIRER_BULKHEAD_WAIT_MS", 100));

    cfg.cb_window_size = std::max(1, getEnvInt("CB_WINDOW_SIZE", 20));
    cfg.cb_min_calls = std::max(1, getEnvInt("CB_MIN_CALLS", 10));
    cfg.cb_failure_rate_pct = std::clamp(getEnvInt("CB_FAILURE_RATE_PCT", 50), 1, 100);
    cfg.cb_slow_call_ms = std::max(1, getEnvInt("CB_SLOW_CALL_MS", 1200));
    cfg.cb_slow_rate_pct = std::clamp(getEnvInt("CB_SLOW_RATE_PCT", 60), 1, 100);
    cfg.cb_open_wait_sec = std::max(1, getEnvInt("CB_OPEN_WAIT_SEC", 15));
    cfg.cb_half_open_calls = std::max(1, getEnvInt("CB_HALF_OPEN_CALLS", 5));

    cfg.inquiry_poll_ms = std::max(50, getEnvInt("INQUIRY_POLL_MS", 2000));
    cfg.outbox_poll_ms = std::max(50, getEnvInt("OUTBOX_POLL_MS", 1000));
    cfg.webhook_poll_ms = std::max(50, getEnvInt("WEBHOOK_POLL_MS", 1000));
    cfg.ledger_audit_poll_ms = std::max(100, getEnvInt("LEDGER_AUDIT_POLL_MS", 5000));
    cfg.auth_expiry_poll_ms = std::max(100, getEnvInt("AUTH_EXPIRY_POLL_MS", 60000));
    cfg.auth_expiry_hours = std::max(1, getEnvInt("AUTH_EXPIRY_HOURS", 168));
    cfg.webhook_timeout_ms = std::max(100, getEnvInt("WEBHOOK_TIMEOUT_MS", 5000));

    std::string whDelays = getEnvStr("WEBHOOK_RETRY_DELAYS_MS");
    if (!whDelays.empty()) cfg.webhook_retry_delays_ms = whDelays;
    cfg.webhook_allow_hosts = getEnvStr("WEBHOOK_ALLOW_HOSTS");

    return cfg;
}

} // namespace paystream::common
