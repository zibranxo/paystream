# PayStream — Revised C++20 on Windows Architecture & Implementation Plan

> **Purpose:** Authoritative revised architecture and implementation blueprint for PayStream on **Windows**, implementing `core` (`api` and `worker` modes) strictly in **C++20** while keeping `gateway` (Node.js/TypeScript), `simulator` (Node.js/TypeScript), and `dashboard` (React/TypeScript) aligned with shared contracts. This document reconciles all eight specification files in `specs/` prior to any C++ implementation (Requirement R1).

---

## 1. Non-Negotiable System Constraints & Polyglot Boundaries

1. **Zero Legacy Build Artifacts (R1 / R2):** Zero legacy JVM source, build, or wrapper files anywhere in the repository. `core` is built natively with CMake + `g++` (C++20) on Windows.
2. **Strict Windows-Native Execution (R3):** All compilation, database migrations, unit/integration testing, E2E verification, and benchmarking run directly on **Windows** (no WSL, Ubuntu, or Linux VMs).
3. **Database & Infrastructure Fidelity (R3):**
   - **Primary Database:** Local Windows **PostgreSQL 17** (`postgresql-x64-17`, managed via `scripts/pg-local.ps1` in `%LOCALAPPDATA%\paystream\pgdata` on port `5432`) with SQL migrations `V001`–`V005` applied natively so constraint triggers, immutability triggers, partial/covering indexes, and `EXPLAIN (ANALYZE, BUFFERS)` plans operate identically to production.
   - **Windows-Native Stand-ins:** Because Redis, k6, and Prometheus/Grafana containers are not installed natively on the Windows host:
     - `gateway` uses `InMemoryRedisGatewayClient` (including `flushAll()` for cache-wipe invariant testing) whenever `REDIS_URL` is unset, while preserving `IoRedisGatewayClient` and 50%-capacity degraded fallback when `REDIS_URL` is configured.
     - Open-model `constant-arrival-rate` load testing runs via `loadtest/bench_driver.mjs` (Node.js) alongside native `psql` `EXPLAIN (ANALYZE, BUFFERS)`.
     - `core` (`:8080`, `:8081`) and `gateway` (`:3000`) expose Prometheus v0.0.4 `/metrics` text endpoints directly.
4. **Runtime Ownership Boundaries (No Shared Write Ownership):**

| Deployable | Stack | Owns | Forbidden From |
| :--- | :--- | :--- | :--- |
| **`gateway`** | Node.js 22, TypeScript, Express 5, Zod, `ioredis` / `InMemoryRedisGatewayClient` | Bearer API-key lookup & TTL cache, strict integer Zod validation, Lua/in-memory token-bucket rate limiter, Tier-1 idempotency fast-path, versioned `GET /v1/payments/{id}` cache-aside with single-flight, Dashboard BFF proxy | Writing to PostgreSQL directly; performing money/fee arithmetic; calling `simulator` directly for payments |
| **`core` (`--mode api`)** | C++20 (`paystream_core.exe`), `libpq`, OpenSSL 3, `cpp-httplib`, `nlohmann/json` | Payment FSM, Recovery-Point 2-TX orchestration, Tier-2 durable Postgres idempotency, double-entry ledger, transactional outbox writes, CircuitBreaker/Bulkhead acquirer client, internal settlement/recon/webhook endpoints, `/metrics` | Relying on Redis for financial correctness; using floating-point types for money; holding DB transactions across network I/O |
| **`core` (`--mode worker`)** | Same C++20 binary (`paystream_core.exe --mode worker`) | `PendingAcquirerInquiryJob`, `OutboxRelayJob`, `WebhookDispatcherJob` (HMAC-SHA256 + `SsrfGuard`), `LedgerBalanceAuditJob`, scheduled T+1 settlement & 3-way reconciliation, `:8081` `/healthz`, `/readyz`, `/metrics` | Serving synchronous merchant API traffic |
| **`simulator`** | Node.js 22, TypeScript, Express | Magic-token acquirer (`tok_approve`, `tok_timeout_after`, `tok_error_500`, etc.), idempotent `/sim/*` store, runtime chaos injection, 6-column settlement CSV & 6 break injectors | Reading or writing PayStream's PostgreSQL or Redis |
| **`dashboard`** | React 18, TypeScript, Vite, Tailwind CSS, TanStack Query, Recharts | Keyset-paginated Payments Explorer, FSM + Ledger Audit Drawer, Settlements & Reconciliation Break Resolver, Webhooks Console, Live Chaos & Resilience Cockpit | Bypassing `gateway`; computing currency math in floating-point |

---

## 2. Spec Reconciliation Across All 8 `specs/` Documents

Hashing and comparing all eight files in `specs/` establishes their exact relationships and how every discrepancy is resolved for C++20 on Windows:

| Spec File(s) | Relationship | Authoritative Scope & Resolution for C++20 on Windows |
| :--- | :--- | :--- |
| `specs/00_ARCHITECTURE_REVIEW_AND_MASTER_PLAN.md` & `specs/FINAL-ARCHITECTURE-PLAN.md` | **Byte-identical** (same SHA-256) | **Master Architecture:** Resolves the 8 draft traps (unpartitioned `payments`, 3-service split without Redis Streams, Recovery-Point 2-TX pattern, settlement decoupled from `payments.status`, 4-account CoA + non-refundable fees, zero ORM, empirical benchmarks, focused scope). Prior managed-runtime / ORM / container-test references map directly to **C++20 / `libpq` / OpenSSL 3 / CMake / native PostgreSQL 17**. |
| `specs/01_DATA_MODEL_LEDGER_AND_CONTRACTS.md` & `specs/data_model_ledger_api_contracts.md` | **Byte-identical** (same SHA-256) | **Authoritative Contracts:** Locks PostgreSQL DDL (`V001`–`V004`), FSM transition matrix, 4-account Chart of Accounts (`+ EXPENSE:RECON_VARIANCE:{ccy}`), REST `/v1/*` and `/internal/v1/*` endpoints, canonical error envelope, Base64URL keyset cursor, HMAC-SHA256 + SSRF webhook rules, and Redis Lua scripts. |
| `specs/02_AGENT_IMPLEMENTATION_SPEC.md` & `specs/coding_agent_implementation_spec.md` | **Byte-identical** (same SHA-256) | **Authoritative Phase 0–7 Roadmap:** Preserves all Phase 0–7 functional requirements and verification gates; maps build/test commands to CMake `"MSYS Makefiles"`, `ctest`, local Windows PG17 (`paystream` & `paystream_test`), and `gateway`/`simulator`/`dashboard` Vitest suites. |
| `specs/03_VERIFICATION_BENCHMARKS_AND_CHAOS_SPEC.md` | **Unique authoritative verification spec** | **Authoritative Gates & Metrics:** Defines the 14 mandatory invariant/chaos tests, open-model `constant-arrival-rate` 4-step benchmark ladder (executed via `loadtest/bench_driver.mjs` + `psql`), and Prometheus metrics/alerts (renaming the legacy circuit-breaker metric to `paystream_circuitbreaker_state{name="acquirer",state}`). |
| `specs/database_schema_benchmarking_strategy.md` | **Early draft — SUPERSEDED** | **Why Superseded:** (1) Proposes `PARTITION BY RANGE (created_at)` on `payments`, which breaks global `PRIMARY KEY (id)`, `UNIQUE (acquirer_ref)`, and foreign keys in PostgreSQL (`specs/00` Trap #1, `ADR-001`, `V001`). (2) Uses obsolete table/column names (`ledger_postings`, `settlement_batches`, `reconciliation_discrepancies`, `external_ref`, `SETTLED` status) replaced by `ledger_accounts`/`ledger_txns`/`ledger_entries`, `settlements`/`settlement_items`, and `recon_runs`/`recon_breaks` in `V001`. (3) Pre-claims a `"40%+ p95 latency reduction"` (`specs/00` Trap #7); all performance figures must be measured empirically on Windows PG17. |

### Observed Baseline Alignment Items (Tracked for M4)
During spec reconciliation, the following pre-existing gaps in the TypeScript/React components were audited and assigned to Milestone 4:
- **`gateway`:** Fix `ioredis` named import under `NodeNext`, narrow Express v5 `string | string[]` route params, add `InMemoryRedisGatewayClient` (with `flushAll()`) for Redis-less Windows runs, and invalidate `pay:v1:{merchantId}:{paymentId}` on `201` from `POST /v1/payments/:id/refunds`.
- **`simulator`:** Fix `FLAKY_50` type union in `app.ts` and `amountMinor` typo in `store.ts`, emit 6-column settlement CSV (`acquirer_ref,type,amount_minor,currency,fee_minor,settled_at`) using integer `HALF_EVEN` `fee_bps` (default `200`, `0` on `REFUND`), handle `ALTER_FEE`/`FEE_MISMATCH` and `V001` break names + aliases, and add `tok_timeout_before` & `tok_flaky_30` in `tokens.ts`.
- **`dashboard`:** Add missing `src/vite-env.d.ts`, `src/main.tsx`, `src/App.tsx`, `tests/setup.ts`, and align `ChaosTelemetryPage.tsx` with `paystream_circuitbreaker_state`.

---

## 3. Verified Windows Toolchain & Canonical Commands

All tools below are verified on the target Windows host:

| Tool / Library | Verified Path / Version | Windows Build & Runtime Rules |
| :--- | :--- | :--- |
| **C++20 Compiler** | `C:\msys64\mingw64\bin\g++.exe` (GCC 14.2.0, `x86_64-w64-mingw32`) | Compile with `-std=c++20 -Wall -Wextra -Wpedantic`. Supports native `__int128` for overflow-free `HALF_EVEN` fee math. |
| **CMake & GNU Make** | `C:\Program Files\CMake\bin\cmake.exe` (3.31.3) + `C:\msys64\usr\bin\make.exe` (4.4.1) | **Must** configure with `-G "MSYS Makefiles" -DCMAKE_MAKE_PROGRAM="C:/msys64/usr/bin/make.exe" -DCMAKE_CXX_COMPILER="C:/msys64/mingw64/bin/g++.exe"`. (`MinGW Makefiles` fails under MSYS `make.exe`.) |
| **PostgreSQL 17** | `C:\Program Files\PostgreSQL\17\` (`psql` 17.6, `include/`, `lib/libpq.lib`, `bin/libpq.dll`) | Link against **`libpq.lib`** (never `libpq.a`, which contains MSVC `__security_cookie` symbols). Copy `libpq.dll`, `libcrypto-3-x64.dll`, `libssl-3-x64.dll` next to built executables (or prepend `C:\Program Files\PostgreSQL\17\bin` to `PATH`). |
| **OpenSSL 3 & Win32** | `C:\Program Files\PostgreSQL\17\include\openssl\`, `lib/libcrypto.lib`, `lib/libssl.lib`, `ws2_32`, `crypt32`, `bcrypt` | Provides `RAND_bytes` (UUIDv7 CSPRNG), `SHA256` (request/API-key hashing), `HMAC(EVP_sha256(), ...)` + `CRYPTO_memcmp` (webhooks), and TLS client sockets for HTTPS webhooks. |
| **Vendored Header-Only Deps** | `core/third_party/nlohmann/json.hpp` (v3.11.3) & `core/third_party/httplib.h` (v0.18.3) | Offline reproducible builds. Compile `httplib.h` with `-D_WIN32_WINNT=0x0A00 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DCPPHTTPLIB_OPENSSL_SUPPORT -DCPPHTTPLIB_THREAD_POOL_COUNT=64`. |
| **Node.js / npm** | Node `v22.11.0`, npm `11.8.0` | Runs `simulator`, `gateway`, `dashboard`, and `loadtest/bench_driver.mjs`. |
| **Local PG17 Cluster** | `./scripts/pg-local.ps1 -Action start` | Unprivileged cluster in `%LOCALAPPDATA%\paystream\pgdata`, port `5432`, user/pass `paystream`/`paystream`, DBs `paystream` & `paystream_test`, `pg_stat_statements` enabled. |

### Canonical Windows Build, Test & Run Commands

```powershell
# 1. Start local PostgreSQL 17 cluster (paystream & paystream_test DBs)
.\scripts\pg-local.ps1 -Action start

# 2. Configure, build, and test C++20 core
cmake -S core -B core/build -G "MSYS Makefiles" `
  -DCMAKE_MAKE_PROGRAM="C:/msys64/usr/bin/make.exe" `
  -DCMAKE_CXX_COMPILER="C:/msys64/mingw64/bin/g++.exe" `
  -DCMAKE_BUILD_TYPE=Release
cmake --build core/build -j
ctest --test-dir core/build --output-on-failure

# 3. Build & test Node/TS services and React dashboard
Push-Location simulator; npm run build; npm test; Pop-Location
Push-Location gateway;   npm run build; npm test; Pop-Location
Push-Location dashboard; npm run build; npm test; Pop-Location

# 4. Run full local Windows stack & smoke test
.\scripts\start-stack.ps1
.\scripts\smoke-test.ps1
.\scripts\stop-stack.ps1
```

---

## 4. The 8 Architectural Guardrails Mapped to C++20 Constructs

| # | Guardrail (`specs/00`) | C++20 Implementation Mechanism |
| :--- | :--- | :--- |
| **1** | **No Floating-Point Money** | Monetary fields are strictly `int64_t` (`amount_minor`, `captured_minor`, `refunded_minor`, `fee_minor`) + 3-char `std::string` currency. `MoneyMath::calculateFee(int64_t amountMinor, int32_t feeBps)` uses `(__int128)amountMinor * feeBps` with exact integer `HALF_EVEN` (banker's) rounding dividing by `10000`. Zero `float`/`double` in `domain/`, `ledger/`, `payment/`, `settlement/`, or `reconciliation/`. |
| **2** | **No ORM; Explicit Parameterized SQL & Versioned Migrations** | `PgPool` manages a bounded pool of `PGconn*` connections; all queries use `PQexecParams` (never string-interpolated user inputs). `MigrationRunner` acquires `pg_advisory_lock(7291001)`, tracks `schema_migrations`, and executes `db/migrations/V001`–`V005` **whole** via `PQexec` inside `BEGIN ... COMMIT` (preserving `$$` dollar-quoted PL/pgSQL blocks). |
| **3** | **Recovery-Point 2-TX Pattern (Zero Network I/O Inside DB Tx)** | `DbTransaction` is an **un-copyable, un-movable RAII class** (`DbTransaction(const DbTransaction&) = delete;`) that issues `BEGIN` on construction and auto-`ROLLBACK` on destruction unless `commit()` was called. Neither `AcquirerClient` nor `WebhookDispatcherJob` accepts a `DbTransaction&` parameter—holding a transaction open across HTTP I/O is structurally prevented. |
| **4** | **DB-Enforced Accounting & Compile-Time Mandatory Propagation** | `LedgerService::postTransaction(DbTransaction& tx, const LedgerTxnRequest& req)` requires `DbTransaction&` at compile time (`Propagation.MANDATORY` equivalent). It pre-validates `entries.size() >= 2`, single currency, positive amounts, and `SUM(D) == SUM(C)` before inserting `ledger_txns` + `ledger_entries`. `V002` `trg_enforce_balanced_ledger_txn` and `trg_no_update_delete_*` enforce balance and append-only immutability in PostgreSQL. State transitions execute conditional `UPDATE ... WHERE status = $expected AND version = ... RETURNING *`. |
| **5** | **Time-Ordered Keys (RFC 9562 UUIDv7)** | `UuidV7::next()` packs a 48-bit Unix millisecond timestamp, version `0b0111`, a 12-bit monotonic intra-millisecond counter, variant `0b10`, and 62 CSPRNG bits from OpenSSL `RAND_bytes`, preserving B-tree append locality across all primary keys. |
| **6** | **Single Binary, Dual Runtime Modes (`api` \| `worker`)** | `paystream_core.exe --mode api` (`:8080`) configures `httplib::Server` with `CPPHTTPLIB_THREAD_POOL_COUNT=64` so 50–100 concurrent calls never queue behind an 8-thread default. `paystream_core.exe --mode worker` (`:8081`) runs background pollers (`FOR UPDATE SKIP LOCKED`) plus health/metrics endpoints without handling synchronous merchant API traffic. |
| **7** | **Bulkhead + CircuitBreaker + Safe Retry + SSRF/HMAC Security** | `Bulkhead` (`std::counting_semaphore` / mutex+condvar, `maxConcurrent=50`, `maxWait=100ms`) and `CircuitBreaker` (thread-safe 20-call sliding window, `50%` fail / `60%` slow `>1200ms`, `15s` open wait, `5` half-open probes) wrap per-call `httplib::Client` instances (`connect=500ms`, `read=1500ms`). Retries (`<=3`, `150ms` exponential + jitter) execute **only** on connect error or `502`/`503`/`504`—never on read timeout or `4xx`. Webhooks use `HmacSigner` (`HMAC(EVP_sha256(), ...)` + `CRYPTO_memcmp`, 300s window) and `SsrfGuard` (`WSAStartup`, `getaddrinfo` pre-connect CIDR check including `::ffff:*`, redirects off, direct IP + `Host`/SNI). |
| **8** | **T+1 Ledger-Driven Settlement & 3-Way Reconciliation** | `SettlementService` runs isolated per-`(merchant_id, currency)` transactions over unsettled `CAPTURE`/`REFUND` `ledger_txns`, computes net payable strictly from `LIABILITY:MERCHANT_PAYABLE:{m}:{ccy}`, uses `ON CONFLICT DO NOTHING` on `settlements`, and posts `ACQUIRER_SETTLEMENT` + `MERCHANT_PAYOUT`. `ReconciliationService` joins `REFUND` rows via `payments.acquirer_ref`, runs the 6-break classification ladder with `+/-1` day adjacency, and persists breaks idempotently via `uq_recon_breaks_idempotent`. |

---

## 5. C++20 `core` System Architecture & Module Layout

```mermaid
flowchart LR
    Client["Merchant / bench_driver.mjs"] -->|"HTTP + Bearer sk_test_..."| GW
    UI["React Ops Cockpit (:5173)"] -->|"REST (BFF)"| GW

    subgraph Edge["Node.js 22 + TypeScript"]
        GW["gateway (:3000)<br/>Auth, Zod, Token-Bucket RL,<br/>Idempotency Fast-Path,<br/>Versioned Cache + Single-Flight"]
    end

    GW <--> REDIS["Redis / InMemoryRedisGatewayClient"]
    GW -->|"Internal REST + W3C traceparent"| API

    subgraph CoreCpp["C++20 paystream_core.exe (libpq + OpenSSL 3 + httplib)"]
        API["--mode api (:8080)<br/>FSM, Recovery-Point 2-TX,<br/>Double-Entry Ledger, Tier-2 Idem,<br/>Bulkhead + CircuitBreaker"]
        WK["--mode worker (:8081)<br/>Inquiry Job, Outbox Relay,<br/>Webhook Dispatcher (HMAC + SSRF),<br/>Balance Auditor, Settlement & Recon"]
    end

    API <--> PG[("Windows PostgreSQL 17 (:5432)<br/>V001..V005, Constraint & Immutability Triggers")]
    WK <--> PG
    API -->|"Per-call httplib::Client"| SIM
    WK -->|"Inquiry GET / Settlement CSV"| SIM["simulator (:4001)<br/>Node.js 22 + TS"]
    WK -->|"PayStream-Signature + SsrfGuard"| HOOK["Merchant Webhook Receiver"]
```

### Target `core/` Directory Layout

```text
core/
├── CMakeLists.txt
├── Dockerfile
├── third_party/
│   ├── nlohmann/json.hpp                 # v3.11.3 (MIT)
│   └── httplib.h                         # v0.18.3 (MIT)
├── src/
│   ├── main.cpp                          # CLI (--mode api|worker, --port), WinSock init, server/worker lifecycle
│   ├── common/                           # Config, Logger (JSON + secret redaction), UuidV7, TraceContext, MetricsRegistry
│   ├── db/                               # PgPool (RAII PooledConn), DbTransaction (RAII), MigrationRunner
│   ├── domain/                           # MoneyMath (__int128 HALF_EVEN), PaymentStatus, PaymentStateMachine, KeysetCursor
│   ├── ledger/                           # LedgerService (DbTransaction&), LedgerRepository (JOIN ledger_accounts)
│   ├── acquirer/                         # Bulkhead, CircuitBreaker, AcquirerClient (per-call httplib::Client)
│   ├── idempotency/                      # IdempotencyRepository (Tier-2 Postgres IN_PROGRESS/COMPLETED/DELETE policy)
│   ├── payment/                          # PaymentRepository, PaymentService (Recovery-Point 2-TX), ApiKeyRepository, HttpRouter
│   ├── outbox/                           # OutboxRepository, HmacSigner, SsrfGuard, WebhookRepository
│   ├── settlement/                       # SettlementService, SettlementRepository
│   ├── reconciliation/                   # ReconciliationService, CsvParser, ReconRepository
│   └── worker/                           # WorkerHost, PendingAcquirerInquiryJob, OutboxRelayJob, WebhookDispatcherJob, LedgerBalanceAuditJob
└── tests/
    ├── unit_tests.cpp                    # FSM exhaustive matrix, MoneyMath HALF_EVEN, 200-trial randomized ledger conservation, KeysetCursor, HmacSigner, SsrfGuard
    ├── integration_phase1_2_tests.cpp    # PG17: 50-thread capture race, 100-thread refund ceiling, unbalanced/immutable SQL triggers
    └── integration_phase3_6_tests.cpp    # PG17: Tier-2 idempotency, tok_timeout_after inquiry, CB trip/recovery, webhook crash/SSRF, settlement & 6-break recon
```

### Key Runtime Configuration (`paystream_core.exe`)

- **Process & DB:** `PAYSTREAM_MODE` (`api` | `worker`), `PORT` (`8080` / `8081`), `DATABASE_URL` (default `postgresql://paystream:paystream@127.0.0.1:5432/paystream`), `DB_POOL_SIZE` (`16`), `DB_CONNECT_TIMEOUT_MS` (`3000`), `MIGRATIONS_DIR` (`db/migrations`), `APPLY_DEV_SEED` (`true`), `APPLY_OPTIMIZED_INDEXES` (`true`; `false` for Benchmark Step 0 Baseline), `BENCH_BASELINE_OFFSET` (`false`; `true` enables `?offset=` scan for Step 0 Baseline).
- **Acquirer & Resilience:** `ACQUIRER_BASE_URL` (`http://127.0.0.1:4001`), `ACQUIRER_CONNECT_TIMEOUT_MS` (`500`), `ACQUIRER_READ_TIMEOUT_MS` (`1500`), `ACQUIRER_MAX_CONCURRENT` (`50`), `ACQUIRER_BULKHEAD_WAIT_MS` (`100`), `CB_WINDOW_SIZE` (`20`), `CB_MIN_CALLS` (`10`), `CB_FAILURE_RATE_PCT` (`50`), `CB_SLOW_CALL_MS` (`1200`), `CB_SLOW_RATE_PCT` (`60`), `CB_OPEN_WAIT_SEC` (`15`), `CB_HALF_OPEN_CALLS` (`5`).
- **Worker & Webhooks:** `INQUIRY_POLL_MS` (`2000`), `OUTBOX_POLL_MS` (`1000`), `WEBHOOK_POLL_MS` (`1000`), `LEDGER_AUDIT_POLL_MS` (`5000`), `WEBHOOK_TIMEOUT_MS` (`5000`), `WEBHOOK_RETRY_DELAYS_MS` (`10000,30000,120000,600000,1800000`), `WEBHOOK_ALLOW_HOSTS` (empty by default).

### Critical Domain & Concurrency Semantics

1. **Unified Tier-2 `idempotency_keys` Policy (all 4 mutating `POST` routes):**
   - Persist `COMPLETED` (`response_status`, `response_body`) on `2xx`, `402` (`card_declined`), and `422` (`amount_exceeds_limit`; note `422 idempotency_key_reuse` returns immediately without altering the existing record).
   - `DELETE` the `idempotency_keys` row on `404` (`resource_not_found`), `409` (`invalid_state_transition`), `500`, and `503` (`acquirer_unavailable`) so callers can safely retry.
2. **Recovery-Point Flows:**
   - `createPayment`: Tx 1 reserves `idempotency_keys (IN_PROGRESS)` + `payments (PENDING_ACQUIRER, acquirer_ref = "acq_" + UuidV7)` + `payment_events`. Acquirer `/sim/authorize` (passing merchant `fee_bps`) runs outside Tx. Tx 2 transitions to `AUTHORIZED` (`MANUAL`), `CAPTURED` + `CAPTURE` ledger + 2 events (`AUTOMATIC`), `FAILED` (`402` or `503`), or sets `next_inquiry_at` (`202` on `ReadTimeout`).
   - `capturePayment`: Defaults omitted `amount_minor` to `payment.amount_minor`; validates in Tx 1, calls `/sim/capture` outside Tx, executes conditional `UPDATE payments ... WHERE status = 'AUTHORIZED' AND $3 > 0 AND $3 <= amount_minor RETURNING *` + `CAPTURE` ledger + outbox in Tx 2.
   - `refundPayment`: Tx 1 atomically reserves ceiling via `UPDATE payments SET refunded_minor = refunded_minor + $3, status = CASE WHEN refunded_minor + $3 = captured_minor THEN 'REFUNDED' ELSE 'PARTIALLY_REFUNDED' END ... WHERE status IN ('CAPTURED','PARTIALLY_REFUNDED') AND refunded_minor + $3 <= captured_minor RETURNING *` and inserts `refunds (PENDING)`. `/sim/refund` runs outside Tx. Tx 2 finalizes `SUCCEEDED` + `REFUND` ledger + outbox, or releases the reservation on decline/error.
3. **Keyset Cursor Precision:** Base64URL JSON `{"c":"<YYYY-MM-DDTHH:MM:SS.uuuuuuZ>","i":"<UUID>"}` preserving PostgreSQL `TIMESTAMPTZ` microsecond precision; malformed cursors or UUID path parameters return `400 validation_failed`.
4. **Prometheus Metrics Exposed by `core`:**
   - `paystream_payments_total{status,capture_method}` (Counter)
   - `paystream_ledger_imbalance_minor{currency}` (Gauge — zero-tolerance `0`)
   - `paystream_circuitbreaker_state{name="acquirer",state="closed|open|half_open"}` (Gauge)
   - `paystream_outbox_oldest_unpublished_seconds` (Gauge)
   - `paystream_webhook_deliveries_total{status="delivered|retrying|dead_lettered|ssrf_blocked"}` (Counter)
   - `paystream_recon_open_breaks{break_type}` (Gauge)

---

## 6. Phased Implementation Plan & Verification Gates

Execution proceeds across four disjoint milestones (**M1 -> M2 -> M3 -> M4**) implementing **Phases 0–7** of `specs/02_AGENT_IMPLEMENTATION_SPEC.md` and `specs/03_VERIFICATION_BENCHMARKS_AND_CHAOS_SPEC.md`:

| Milestone | Scope (Specs Phases) | Key Deliverables | Hard Exit Gate |
| :--- | :--- | :--- | :--- |
| **M1** | Plan & Repo Hygiene (R1) | `docs/CPP_ARCHITECTURE_PLAN.md`; clean `README.md`, `Makefile`, `docker-compose.yml`, `.github/workflows/ci.yml`, `.gitignore`, `scripts/start-stack.ps1`, `docs/adr/ADR-002..006`, `docs/api/openapi.yaml`. | Zero legacy JVM/wrapper files; zero stale build/runtime references across docs, scripts, CI, and compose. |
| **M2** | Phases 0–2 (`core` Foundation, FSM, Ledger) | `core/CMakeLists.txt`, `core/Dockerfile`, vendored `json.hpp` & `httplib.h`, `common/`, `db/` (`PgPool`, `DbTransaction`, `MigrationRunner`), `domain/`, `ledger/`, `acquirer/`, `payment/` (sync API + auth lookup), `unit_tests.cpp`, `integration_phase1_2_tests.cpp`. | Clean Windows `cmake --build`; unit tests pass (all FSM pairs, `HALF_EVEN`, 200-trial ledger conservation); PG17 integration tests pass (50 concurrent captures -> 1 `200` + 49 `409`; 100 concurrent `1`-minor refunds on `50` -> 50 `201` + 50 `422`; unbalanced & immutable SQL trigger errors; global imbalance `== 0`). |
| **M3** | Phases 3–6 (`core` Idempotency, Worker, Webhooks, Settlement, Recon) | `idempotency/`, `outbox/` (`HmacSigner`, `SsrfGuard`, `WebhookRepository`), `settlement/`, `reconciliation/`, `worker/` (`--mode worker` & `:8081`), `integration_phase3_6_tests.cpp`. | `ctest` passes all Phase 0–6 tests: Tier-2 replay/reuse/in-flight; `tok_timeout_after` -> `202` -> worker `AUTHORIZED` (`charge_count == 1`); `CircuitBreaker` `CLOSED -> OPEN -> HALF_OPEN -> CLOSED`; HMAC verify/tamper/301s-replay + SSRF `169.254.169.254`/`127.0.0.1` zero-connect block + crash redelivery; settlement idempotency; all 6 recon breaks detected with zero duplicates on rerun. |
| **M4** | Phases 3, 6, 7 (`gateway`, `simulator`, `dashboard`, Benchmarks & E2E) | Fix `gateway`, `simulator`, `dashboard` TypeScript/Vite/contract gaps; add `InMemoryRedisGatewayClient`; `loadtest/seed.sql` + `loadtest/bench_driver.mjs`; `scripts/smoke-test.ps1`; `docs/benchmarks/RESULTS.md` + `loadtest/results/*`. | `gateway`, `simulator`, `dashboard` pass `npm run build && npm test`; `./scripts/start-stack.ps1` + `./scripts/smoke-test.ps1` succeed; all 14 invariant tests from `specs/03` pass E2E (including Test #11 50% rate-limit fallback and Test #12 versioned cache stale-write race + refund cache invalidation); 4-step Windows benchmark ladder (`Step 0`–`Step 3`) & `EXPLAIN (ANALYZE, BUFFERS)` archived with real measured numbers. |

### The 14 Mandatory Invariant & Chaos Tests (`specs/03`)
1. **Idempotency Storm:** 100 parallel identical `POST /v1/payments` -> 1 `payments` row, `simulator` `charge_count == 1`.
2. **Idempotency Key Reuse Guard:** Reused key with altered body -> `422 idempotency_key_reuse`.
3. **Cache Wipe Correctness:** `flushAll()` / `FLUSHALL` mid-run -> replay serves from Postgres `idempotency_keys` with `charge_count == 1`.
4. **Concurrent Capture Race:** 50 parallel captures on 1 `AUTHORIZED` payment -> 1 `200 OK`, 49 `409 invalid_state_transition`, 1 `CAPTURE` ledger txn.
5. **Concurrent Partial Refund Ceiling:** 100 parallel `1`-minor refunds on `50`-minor capture -> 50 `201`, 50 `422 amount_exceeds_limit`, `refunded_minor == 50`, `status == REFUNDED`.
6. **Ledger Imbalance Rejection:** Raw SQL unbalanced `INSERT` -> aborted at `COMMIT` by `trg_enforce_balanced_ledger_txn`.
7. **Ledger Immutability Enforcement:** Raw SQL `UPDATE`/`DELETE` on `ledger_entries` & `payment_events` -> aborted by `trg_no_update_delete_*`.
8. **Property-Based Ledger Conservation:** 200 randomized authorize/capture/void/refund sequences -> `SUM(D) == SUM(C)` everywhere.
9. **Ambiguous Timeout Recovery:** `tok_timeout_after` -> `202 PENDING_ACQUIRER` -> inquiry worker resolves to `AUTHORIZED` (or `CAPTURED` for `AUTOMATIC`), `charge_count == 1`.
10. **Circuit Breaker Trip & Half-Open Recovery:** `15x tok_error_500` trips `OPEN` (`503` `< 20ms`), recovers `HALF_OPEN -> CLOSED` on `tok_approve`.
11. **Atomic Rate Limiter Accuracy & Degraded Fallback:** `burst_capacity = 20` under 100 concurrent `GET` -> 20 `200`, 80 `429` + `Retry-After`; cache error/disconnect -> 50%-capacity in-process fallback with zero `500`s.
12. **Versioned Cache Stale-Write Race:** `version=2 CAPTURED` rejects late `version=1 AUTHORIZED` write; `/refunds` invalidates `pay:v1:{merchantId}:{paymentId}`.
13. **Webhook Security (HMAC, Replay, SSRF, Crash Redelivery):** Valid HMAC passes, 1-byte tamper & `>300s` replay fail, `169.254.169.254` & `127.0.0.1` block before `connect()`, crash redelivers identical `event.id`.
14. **Settlement Idempotency & All-6 Recon Breaks:** Repeated settlement produces 1 row & 1 payout; recon detects all 6 breaks (`MISSING_AT_ACQUIRER`, `MISSING_INTERNALLY`, `AMOUNT_MISMATCH`, `DUPLICATE`, `TIMING_DIFFERENCE`, `FEE_MISMATCH`) with zero duplicates on rerun.
