#pragma once

#include <string>

namespace paystream::common {

struct Config {
    std::string mode = "api";
    int port = 8080;
    std::string database_url = "postgresql://paystream:paystream@127.0.0.1:5432/paystream";
    int db_pool_size = 16;
    int db_connect_timeout_ms = 3000;
    std::string migrations_dir;
    bool apply_dev_seed = true;
    bool apply_optimized_indexes = true;
    bool bench_baseline_offset = false;

    std::string acquirer_base_url = "http://127.0.0.1:4001";
    int acquirer_connect_timeout_ms = 500;
    int acquirer_read_timeout_ms = 1500;
    int acquirer_max_concurrent = 50;
    int acquirer_bulkhead_wait_ms = 100;

    int cb_window_size = 20;
    int cb_min_calls = 10;
    int cb_failure_rate_pct = 50;
    int cb_slow_call_ms = 1200;
    int cb_slow_rate_pct = 60;
    int cb_open_wait_sec = 15;
    int cb_half_open_calls = 5;

    int inquiry_poll_ms = 2000;
    int outbox_poll_ms = 1000;
    int webhook_poll_ms = 1000;
    int ledger_audit_poll_ms = 5000;
    int auth_expiry_poll_ms = 60000;
    int auth_expiry_hours = 168;
    int webhook_timeout_ms = 5000;
    std::string webhook_retry_delays_ms = "10000,30000,120000,600000,1800000";
    std::string webhook_allow_hosts;

    static Config fromEnvAndArgs(int argc, char* argv[]);
    static std::string resolveMigrationsDir(const std::string& configured);
};

} // namespace paystream::common
