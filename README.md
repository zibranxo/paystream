# PayStream — Fault-Tolerant C++20 Payment Gateway, Double-Entry Ledger & Settlement Platform

> **PayStream** is an engineering capability showcase modeling the internals of a Stripe/Razorpay-style payment processor: **atomic concurrency control, two-tier idempotency, Recovery-Point acquirer orchestration, an immutable double-entry ledger, SSRF-guarded signed webhooks, ledger-driven T+1 settlement, 3-way reconciliation, and empirical PostgreSQL query optimization.**

Built as a disciplined polyglot monorepo running natively on **Windows** (`C++20` + `Node.js 22 / TypeScript` + `React 18` + `PostgreSQL 17`), with Docker Compose, Prometheus/Grafana configs, k6 scripts, and GitHub Actions CI included.

---

## Table of Contents

1. [System Architecture & Runtime Boundaries](#1-system-architecture--runtime-boundaries)
2. [Payment Finite State Machine (FSM)](#2-payment-finite-state-machine-fsm)
3. [End-to-End Request & Failure Recovery Flows](#3-end-to-end-request--failure-recovery-flows)
4. [Double-Entry Accounting Ledger & Database Schema](#4-double-entry-accounting-ledger--database-schema)
5. [Transactional Outbox, Webhooks & SSRF Guard](#5-transactional-outbox-webhooks--ssrf-guard)
6. [T+1 Settlement & 3-Way Reconciliation](#6-t1-settlement--3-way-reconciliation)
7. [Empirical Performance Engineering](#7-empirical-performance-engineering)
8. [Repository Layout & Module Guide](#8-repository-layout--module-guide)
9. [REST API & Error Contract Reference](#9-rest-api--error-contract-reference)
10. [How to Use PayStream (Quickstart & Walkthrough)](#10-how-to-use-paystream-quickstart--walkthrough)
11. [Verified Test Coverage & Benchmarks](#11-verified-test-coverage--benchmarks)
12. [Architecture Decision Records & Specs](#12-architecture-decision-records--specs)

---

## 1. System Architecture & Runtime Boundaries

PayStream separates **I/O-bound edge orchestration** (`Node.js / TypeScript`), **ACID financial state & background workers** (`C++20` binary running in `--mode api` and `--mode worker`), **deterministic acquirer fault simulation** (`Node.js / TypeScript`), and an **operational cockpit** (`React 18`). **No two runtimes share write ownership of PostgreSQL tables.**

```mermaid
flowchart LR
    Client["Merchant Client / bench_driver.mjs"] -->|"REST + Bearer sk_test_... + Idempotency-Key"| GW
    UI["React Operational Cockpit (:5173)"] -->|"REST (BFF)"| GW

    subgraph Edge["Node.js 22 + TypeScript Edge"]
        GW["gateway (:3000)<br/>1. Request-ID and traceparent<br/>2. Bearer API-Key Auth Cache<br/>3. Token-Bucket Rate Limiter<br/>4. Strict Integer Zod Validation<br/>5. Tier-1 Idempotency and Versioned Cache"]
    end

    GW <--> REDIS[("Redis or InMemoryRedisGatewayClient<br/>token_bucket.lua / idem:* / versioned_cache_set.lua")]
    GW -->|"Internal REST + X-Merchant-Id + traceparent"| API

    subgraph CoreCpp["C++20 Binary: paystream_core.exe (libpq + OpenSSL 3 + httplib)"]
        API["--mode api (:8080)<br/>Payment FSM and Recovery-Point 2-TX<br/>Double-Entry Ledger and Tier-2 Idempotency<br/>Bulkhead + CircuitBreaker + /metrics"]
        WK["--mode worker (:8081)<br/>PendingAcquirerInquiryJob and OutboxRelayJob<br/>WebhookDispatcherJob and AuthExpirationJob<br/>LedgerBalanceAuditJob and /metrics"]
    end

    API <--> PG[("PostgreSQL 17 (:5432)<br/>Payments / Ledger / Idempotency<br/>Outbox / Settlements / Recon")]
    WK <--> PG

    API -->|"Bulkhead (50) + CircuitBreaker + Safe Retry"| SIM["simulator (:4001)<br/>Magic Tokens and Chaos Toggles<br/>6-Col CSV and 6 Break Injectors"]
    WK -->|"Inquiry GET /sim/authorizations and CSV"| SIM
    WK -->|"HMAC-SHA256 + SsrfGuard"| HOOK["Merchant Webhook Receiver"]

    PROM["Prometheus (:9090)"] -.->|"Scrapes /metrics"| GW
    PROM -.->|"Scrapes /metrics"| API
    PROM -.->|"Scrapes /metrics"| WK
    GRAF["Grafana (:3001)"] -.-> PROM

    style GW fill:#0f3b57,stroke:#38bdf8,color:#f8fafc
    style API fill:#14452f,stroke:#34d399,color:#f8fafc
    style WK fill:#14452f,stroke:#34d399,color:#f8fafc
    style PG fill:#1e293b,stroke:#94a3b8,color:#f8fafc
    style REDIS fill:#451a1a,stroke:#f87171,color:#f8fafc
    style SIM fill:#422c0c,stroke:#fbbf24,color:#f8fafc
    style UI fill:#2e1f4d,stroke:#a78bfa,color:#f8fafc
```

### Strict Ownership Matrix

| Deployable | Stack | Owns | Explicitly Forbidden From |
| :--- | :--- | :--- | :--- |
| **`gateway`** (`:3000`) | Node.js 22, TypeScript, Express 5, Zod, `ioredis` / `InMemoryRedisGatewayClient` | Bearer API-key lookup & TTL cache, Zod schema validation, Lua/in-memory token-bucket rate limiter, Tier-1 idempotency fast-path, versioned `GET /v1/payments/{id}` cache-aside with single-flight, Dashboard BFF | Writing to PostgreSQL directly; performing money/fee arithmetic; calling `simulator` directly for payments |
| **`core` (`--mode api`, `:8080`)** | C++20, `libpq` (`PQexecParams`), OpenSSL 3, `cpp-httplib` (64 threads), `nlohmann/json` | Payment FSM, Recovery-Point 2-TX orchestration, Tier-2 durable PostgreSQL idempotency, double-entry ledger, transactional outbox writes, `Bulkhead`/`CircuitBreaker` acquirer client, settlement/recon/webhook APIs | Depending on Redis for financial correctness; using `float`/`double` for money; holding DB transactions across network I/O |
| **`core` (`--mode worker`, `:8081`)** | Same `paystream_core.exe` binary (`--mode worker`) | `PendingAcquirerInquiryJob`, `OutboxRelayJob`, `WebhookDispatcherJob`, `AuthExpirationJob`, `LedgerBalanceAuditJob`, `/healthz`, `/readyz`, `/metrics` | Serving synchronous merchant API requests |
| **`simulator`** (`:4001`) | Node.js 22, TypeScript, Express | Deterministic magic-token responses, idempotent `/sim/*` store (`charge_count`), runtime chaos (`POST /sim/chaos`), 6-column settlement CSV & 6 break injectors | Reading or writing PayStream's PostgreSQL or Redis |
| **`dashboard`** (`:5173`) | React 18, TypeScript, Vite, Tailwind, TanStack Query, Recharts | Payments Explorer (keyset pagination, ID lookup, 100x storm lab), Audit Drawer (FSM timeline + ledger side-by-side), Settlements & Recon Break Resolver, Webhooks Console, Chaos & Live Telemetry Panel | Bypassing `gateway`; computing currency math in floating-point (`BigInt` minor units only) |

> **Redis Resilience Guarantee:** Redis is strictly an accelerator. When `REDIS_URL` is unset on Windows, `gateway` uses `InMemoryRedisGatewayClient` (including `flushAll()` for wipe testing); if a live Redis server fails mid-flight, `gateway` drops to a 50%-capacity local token bucket while PostgreSQL `idempotency_keys` prevents any duplicate charge.

---

## 2. Payment Finite State Machine (FSM)

Every payment transition is validated in C++ by `PaymentStateMachine::assertLegal(from, to)` **and** guarded in PostgreSQL by an atomic conditional `UPDATE ... WHERE id = $1 AND status = $expected` (incrementing `version` on every change) and recorded in the append-only `payment_events` table.

```mermaid
stateDiagram-v2
    [*] --> PENDING_ACQUIRER: Tx 1 initiate with unique acquirer_ref
    PENDING_ACQUIRER --> AUTHORIZED: Acquirer approved MANUAL
    PENDING_ACQUIRER --> CAPTURED: Acquirer approved AUTOMATIC + CAPTURE ledger
    PENDING_ACQUIRER --> FAILED: Acquirer declined or circuit open or inquiry exhausted
    AUTHORIZED --> CAPTURED: POST capture full or partial + CAPTURE ledger
    AUTHORIZED --> VOIDED: POST void
    AUTHORIZED --> EXPIRED: AuthExpirationJob after TTL elapsed
    CAPTURED --> PARTIALLY_REFUNDED: POST refunds partial balance
    CAPTURED --> REFUNDED: POST refunds full balance
    PARTIALLY_REFUNDED --> PARTIALLY_REFUNDED: POST refunds partial balance
    PARTIALLY_REFUNDED --> REFUNDED: POST refunds final remaining balance
    FAILED --> [*]
    VOIDED --> [*]
    EXPIRED --> [*]
    REFUNDED --> [*]
```

* **Settlement is intentionally decoupled from `payments.status`** ([ADR-001](docs/adr/ADR-001-unpartitioned-payments-with-keyset-pagination.md), [Architecture Plan](docs/CPP_ARCHITECTURE_PLAN.md)): a `CAPTURED` payment can settle on T+1 and later transition to `PARTIALLY_REFUNDED` on T+3 without losing state.
* **Zero-row conditional update semantics:** If a concurrent race causes `UPDATE ... WHERE status = ...` to affect `0` rows, `core` inspects the row to distinguish `404 resource_not_found`, `422 amount_exceeds_limit`, or `409 invalid_state_transition`.

---

## 3. End-to-End Request & Failure Recovery Flows

### 3.1 Edge Middleware Pipeline (`gateway`)

Every request to `/v1/*` executes through a fixed middleware chain before touching `core`:

```mermaid
flowchart LR
    REQ["POST /v1/... + Idempotency-Key"] --> M1["1. Request ID + traceparent"]
    M1 --> M2["2. Bearer Auth + SHA-256 Cache"]
    M2 --> M3{"3. Token Bucket"}
    M3 -->|"Empty"| E429["429 rate_limited + Retry-After"]
    M3 -->|"Allowed"| M4{"4. Zod Integer Schema"}
    M4 -->|"Invalid"| E400["400 validation_failed"]
    M4 -->|"Valid"| M5{"5. Redis SET NX EX 30"}
    M5 -->|"Mismatch hash"| E422["422 idempotency_key_reuse"]
    M5 -->|"IN_PROGRESS"| E409["409 idempotency_in_progress"]
    M5 -->|"COMPLETED"| REP["Cached Response (X-Idempotent-Replay: true)"]
    M5 -->|"Acquired"| CORE["Forward to C++ Core API (Tier-2 PG Guard)"]

    style E429 fill:#451a1a,stroke:#f87171,color:#f8fafc
    style E400 fill:#451a1a,stroke:#f87171,color:#f8fafc
    style E422 fill:#451a1a,stroke:#f87171,color:#f8fafc
    style E409 fill:#422c0c,stroke:#fbbf24,color:#f8fafc
    style REP fill:#0f3b57,stroke:#38bdf8,color:#f8fafc
    style CORE fill:#14452f,stroke:#34d399,color:#f8fafc
```

### 3.2 Recovery-Point Pattern (2 Short DB Transactions) & Ambiguous Timeouts

`DbTransaction` is a non-copyable, non-movable RAII guard (`BEGIN` on construction, auto-`ROLLBACK` on destruction unless `commit()` is called). Neither `AcquirerClient` nor `WebhookDispatcherJob` accepts a `DbTransaction&`, making it **structurally impossible** to hold PostgreSQL locks or pool connections open across network I/O.

```mermaid
sequenceDiagram
    autonumber
    participant M as Merchant Client
    participant GW as Gateway (:3000)
    participant API as C++ Core API (:8080)
    participant DB as PostgreSQL 17
    participant SIM as Simulator (:4001)
    participant WK as C++ Core Worker (:8081)

    M->>GW: POST /v1/payments (Idempotency-Key: K1, tok_approve / tok_timeout_after)
    GW->>GW: Auth + Rate Limit + Zod + SET idem:{m}:K1 IN_PROGRESS NX EX 30
    GW->>API: POST /internal/v1/payments (X-Idempotency-Key, X-Request-Hash, traceparent)

    rect rgb(28, 45, 72)
        Note over API,DB: Tx 1 (Commits BEFORE any HTTP call)
        API->>DB: INSERT idempotency_keys (IN_PROGRESS) ON CONFLICT DO NOTHING
        API->>DB: INSERT payments (PENDING_ACQUIRER, acquirer_ref="acq_...") + payment_events
        API->>DB: COMMIT
    end

    API->>SIM: POST /sim/authorize (acquirer_ref) [Bulkhead + CircuitBreaker + Connect-Only Retry]

    alt Happy Path (tok_approve yields 200 APPROVED)
        SIM-->>API: 200 APPROVED
        rect rgb(24, 62, 48)
            Note over API,DB: Tx 2 (State + Ledger + Outbox + Idempotency)
            API->>DB: UPDATE payments SET status='AUTHORIZED' (or 'CAPTURED' + Ledger CAPTURE)
            API->>DB: INSERT payment_events + outbox_events + UPDATE idempotency_keys='COMPLETED'
            API->>DB: COMMIT
        end
        API-->>GW: 201 Created
        GW->>GW: Cache idem:{m}:K1 COMPLETED + versioned status cache
        GW-->>M: 201 Created
    else Ambiguous Read Timeout (tok_timeout_after approves upstream, drops socket)
        SIM--xAPI: Read Timeout (1500ms) — NEVER retried!
        rect rgb(78, 52, 22)
            Note over API,DB: Tx 2 (Schedule Async Inquiry)
            API->>DB: UPDATE payments SET next_inquiry_at = now() + 5s WHERE status='PENDING_ACQUIRER'
            API->>DB: UPDATE idempotency_keys='COMPLETED' (202 body) + COMMIT
        end
        API-->>GW: 202 Accepted (PENDING_ACQUIRER, skipped from status cache)
        GW-->>M: 202 Accepted
        loop Every 2s (Backoff: 5s, 15s, 45s, 2m, 5m)
            WK->>DB: SELECT ... WHERE status='PENDING_ACQUIRER' FOR UPDATE SKIP LOCKED (lease 30s)
            WK->>SIM: GET /sim/authorizations/{acquirer_ref}
            SIM-->>WK: 200 APPROVED
            WK->>DB: Tx: PENDING_ACQUIRER becomes AUTHORIZED + payment_events + outbox_events + COMMIT
        end
    end
```

### 3.3 Concurrent Partial Refund Ceiling & Acquirer Circuit Breaker

```mermaid
sequenceDiagram
    autonumber
    participant T1 as Thread A (Refund 30)
    participant T2 as Thread B (Refund 30)
    participant DB as PostgreSQL 17 (captured=50, refunded=0)
    participant SIM as Simulator (:4001)

    par Concurrent Tx 1 Reservations
        T1->>DB: UPDATE payments SET refunded_minor = refunded_minor + 30 WHERE refunded_minor + 30 <= 50
        T2->>DB: UPDATE payments SET refunded_minor = refunded_minor + 30 WHERE refunded_minor + 30 <= 50
    end
    DB-->>T1: 1 row updated (refunded_minor=30, PENDING refund inserted, COMMIT)
    DB-->>T2: 0 rows updated (ceiling breached, return 422 amount_exceeds_limit)
    T1->>SIM: POST /sim/refund (outside DB transaction)
    SIM-->>T1: 200 SUCCEEDED
    T1->>DB: Tx 2: Mark refund SUCCEEDED + REFUND ledger txn + outbox_events + COMMIT
```

* **Retry Predicate (`AcquirerClient`):** Up to `3` attempts (`150ms` exponential backoff + jitter) **only** on TCP connect failure or HTTP `502`/`503`/`504`. **Read timeouts and `4xx` declines are never retried**, preventing double charges when a charge succeeded upstream before a dropped socket.
* **Bulkhead & Circuit Breaker:** `Bulkhead` caps concurrent acquirer calls (`50`, `100ms` wait). `CircuitBreaker` tracks a 20-call sliding window (`>= 10` min calls, `50%` failure or `60%` slow `> 1200ms`), trips `CLOSED -> OPEN` (`15s` fail-fast `503`), probes `5` calls in `HALF_OPEN`, and recovers to `CLOSED`.
* **50x Capture & 100x Partial Refund Races:**
  * Concurrent captures race on `WHERE id = $1 AND status = 'AUTHORIZED'`: **1** wins (`200 OK` + `CAPTURE` ledger txn), **49** get `409 invalid_state_transition`.
  * Concurrent partial refunds race on Tx 1's atomic ceiling check `WHERE status IN ('CAPTURED','PARTIALLY_REFUNDED') AND refunded_minor + $amt <= captured_minor`: against a `50`-minor-unit capture, 100 parallel `1`-unit refunds yield **50** successes, **50** `422 amount_exceeds_limit`, `refunded_minor == 50`, and `status == REFUNDED`. On an upstream refund decline, Tx 2 releases the `refunded_minor` reservation cleanly.

---

## 4. Double-Entry Accounting Ledger & Database Schema

All monetary amounts use `int64_t` / PostgreSQL `BIGINT` in minor units (`₹1,000.00` = `100000` paise) with `CHAR(3)` ISO-4217 currencies. Fee math uses `(__int128)amount_minor * fee_bps` with exact integer `HALF_EVEN` (banker's) rounding in [MoneyMath.cpp](core/src/domain/MoneyMath.cpp).

### Schema Relationships

```mermaid
erDiagram
    MERCHANTS ||--o{ API_KEYS : owns
    MERCHANTS ||--o{ PAYMENTS : processes
    PAYMENTS ||--o{ PAYMENT_EVENTS : audits
    PAYMENTS ||--o{ REFUNDS : has
    PAYMENTS ||--o{ LEDGER_TXNS : posts
    MERCHANTS ||--o{ IDEMPOTENCY_KEYS : scopes
    LEDGER_TXNS ||--|{ LEDGER_ENTRIES : contains
    LEDGER_ACCOUNTS ||--o{ LEDGER_ENTRIES : balances
    OUTBOX_EVENTS ||--o{ WEBHOOK_DELIVERIES : fans_out
    WEBHOOK_ENDPOINTS ||--o{ WEBHOOK_DELIVERIES : receives
    MERCHANTS ||--o{ SETTLEMENTS : receives
    SETTLEMENTS ||--|{ SETTLEMENT_ITEMS : covers
    LEDGER_TXNS ||--o| SETTLEMENT_ITEMS : settled_by
    RECON_RUNS ||--o{ RECON_BREAKS : detects
```

### Compile-Time & Database-Enforced Ledger Invariants

1. **Mandatory Transaction Propagation:** `LedgerService::postTransaction(DbTransaction& tx, ...)` requires a live `DbTransaction&` at compile time—ledger postings cannot commit outside the payment/settlement/recon state transition.
2. **Balanced Transaction Trigger ([V002](db/migrations/V002__ledger_invariants_and_immutability.sql)):** `trg_enforce_balanced_ledger_txn` (`DEFERRABLE INITIALLY DEFERRED`) verifies at `COMMIT` that every `txn_id` has `>= 2` entries, a single currency, and `SUM(D) - SUM(C) == 0`.
3. **Append-Only Immutability ([V002](db/migrations/V002__ledger_invariants_and_immutability.sql)):** `BEFORE UPDATE OR DELETE` triggers abort any mutation on `ledger_entries` or `payment_events`.

### Worked Example (`100,000` paise capture, `200 bps` = 2% fee, `30,000` partial refund)

> **Policy ([ADR-006](docs/adr/ADR-006-non-refundable-platform-fees.md)):** Platform processing fees are **non-refundable** on customer refunds.

| Event (`kind`) | `idempotency_ref` | Debit Account (`D`) | Credit Account (`C`) | Amount (Minor) |
| :--- | :--- | :--- | :--- | ---: |
| **Capture** (`CAPTURE`) | `capture:{payment_id}` | `ASSET:ACQUIRER_RECEIVABLE:INR` | `LIABILITY:MERCHANT_PAYABLE:{m}:INR` | `98,000` |
| **Capture Fee** *(same txn)* | *(same)* | `ASSET:ACQUIRER_RECEIVABLE:INR` | `REVENUE:PLATFORM_FEES:INR` | `2,000` |
| **Partial Refund** (`REFUND`) | `refund:{refund_id}` | `LIABILITY:MERCHANT_PAYABLE:{m}:INR` | `ASSET:ACQUIRER_RECEIVABLE:INR` | `30,000` |
| **Acquirer Clearing** (`ACQUIRER_SETTLEMENT`) | `acq_settle:{date}:{m}:{ccy}` | `ASSET:PLATFORM_BANK_CASH:INR` | `ASSET:ACQUIRER_RECEIVABLE:INR` | `70,000` |
| **Merchant Payout** (`MERCHANT_PAYOUT`) | `payout:{settlement_id}` | `LIABILITY:MERCHANT_PAYABLE:{m}:INR` | `ASSET:PLATFORM_BANK_CASH:INR` | `68,000` |

After all 5 events: `ACQUIRER_RECEIVABLE = 0`, `MERCHANT_PAYABLE = 0`, `PLATFORM_BANK_CASH = +2,000`, `PLATFORM_FEES = +2,000`, and global `SUM(D) - SUM(C) = 0`.

---

## 5. Transactional Outbox, Webhooks & SSRF Guard

Every significant payment state change writes an event to `outbox_events` inside the **same transaction** as `payments` (eliminating dual-write loss).

```mermaid
sequenceDiagram
    autonumber
    participant TX as Core API / Inquiry Tx
    participant DB as PostgreSQL 17
    participant RELAY as OutboxRelayJob (1s)
    participant DISP as WebhookDispatcherJob (1s)
    participant SSRF as SsrfGuard + HmacSigner
    participant DST as Merchant Webhook Endpoint

    TX->>DB: UPDATE payments + INSERT outbox_events (published_at=NULL) + COMMIT
    RELAY->>DB: SELECT outbox_events WHERE published_at IS NULL FOR UPDATE SKIP LOCKED LIMIT 100
    RELAY->>DB: INSERT webhook_deliveries (ON CONFLICT DO NOTHING) + SET published_at=now() + COMMIT

    DISP->>DB: SELECT due webhook_deliveries FOR UPDATE OF wd SKIP LOCKED (lease 30s) + COMMIT
    DISP->>SSRF: validateAndResolve(url) [DNS lookup right before connect]
    alt Blocked IP (Loopback, Private, Link-Local, Metadata, IPv4-mapped IPv6, NAT64)
        SSRF-->>DISP: Rejected before socket connect()
        DISP->>DB: Mark DEAD_LETTERED (last_error='ssrf_blocked')
    else Public or Allowlisted Dev Host
        SSRF-->>DISP: Resolved IP + Host header
        DISP->>DST: POST raw JSON (no redirects, PayStream-Signature t=unix,v1=hex)
        alt HTTP 2xx
            DISP->>DB: Mark DELIVERED and reset consecutive_failures = 0
        else HTTP Error or Timeout
            DISP->>DB: Increment attempts, set RETRYING (DEAD_LETTERED at 5, endpoint disabled at 20)
        end
    end
```

* **Verification:** `HmacSigner` computes `HMAC_SHA256(secret, t + "." + raw_body)` using OpenSSL and validates with `CRYPTO_memcmp` and a `|now - t| <= 300s` replay window (supporting dual-secret rotation via `secret_current` / `secret_previous`).
* **Replay:** `POST /v1/webhook-deliveries/{id}/replay` resets `status = 'PENDING'`, `attempts = 0`, and `next_attempt_at = now()`.

---

## 6. T+1 Settlement & 3-Way Reconciliation

```mermaid
flowchart TD
    S1["POST /v1/settlements/run"] --> S2["Find (merchant_id, currency) with unsettled CAPTURE/REFUND ledger_txns"]
    S2 --> S3["Per-merchant isolated DB Tx: sum LIABILITY:MERCHANT_PAYABLE (C - D)"]
    S3 -->|"net_payout_minor <= 0"| S4["Skip (negative balance carries forward)"]
    S3 -->|"net_payout_minor > 0"| S5["INSERT settlements ON CONFLICT DO NOTHING + settlement_items"]
    S5 --> S6["Post ACQUIRER_SETTLEMENT + MERCHANT_PAYOUT ledger txns -> PAID"]

    R1["POST /v1/reconciliation/run"] --> R2["Fetch simulator CSVs: target date + adjacent (-1/+1 day)"]
    R2 --> R3["Load internal CAPTURE + REFUND rows (joined via payments.acquirer_ref)"]
    R3 --> R4{"Matching Ladder by (acquirer_ref, type)"}
    R4 -->|"CSV count > 1"| B1["DUPLICATE"]
    R4 -->|"STALE_PENDING or adjacent day"| B2["TIMING_DIFFERENCE"]
    R4 -->|"amount_minor differs"| B3["AMOUNT_MISMATCH"]
    R4 -->|"fee_minor differs"| B4["FEE_MISMATCH"]
    R4 -->|"Only in internal ledger"| B5["MISSING_AT_ACQUIRER"]
    R4 -->|"Only in acquirer CSV"| B6["MISSING_INTERNALLY"]
    R4 -->|"Exact match"| M1["MATCHED"]

    B1 --> R5["Persist recon_breaks (uq_recon_breaks_idempotent) -> Resolve via RECON_ADJUSTMENT"]
    B2 --> R5
    B3 --> R5
    B4 --> R5
    B5 --> R5
    B6 --> R5

    style M1 fill:#14452f,stroke:#34d399,color:#f8fafc
    style S6 fill:#14452f,stroke:#34d399,color:#f8fafc
    style R5 fill:#422c0c,stroke:#fbbf24,color:#f8fafc
```

---

## 7. Empirical Performance Engineering

Measured natively on **Windows 11** (AMD Ryzen 7 7840HS, 15.29 GiB RAM, PostgreSQL `17.6` default `128MB` `shared_buffers`) using the open-model `constant-arrival-rate` load driver ([bench_driver.mjs](loadtest/bench_driver.mjs)) against a **500,000-payment / 1,000,000-row Pareto-skewed dataset** ([seed.sql](loadtest/seed.sql), where top 5 merchants hold 40% of volume and Merchant 1 holds 100,000 rows).

### Open-Model 4-Step Optimization Ladder (`200 req/s`: 70% `GET /{id}` / 25% `GET /payments` / 5% `POST /payments`)

```mermaid
flowchart LR
    S0["Step 0: Baseline (V003)<br/>Pool=10 · Cache=OFF<br/>p50 = 6021.92 ms · 75.3% err"] -->|"Add V004 Covering Indexes + Keyset"| S1["Step 1: Indexes + Keyset<br/>Pool=10 · Cache=OFF<br/>p50 = 3.37 ms · 0.00% err"]
    S1 -->|"Tune PG Pool 10 -> 32"| S2["Step 2: Pool Tuned<br/>Pool=32 · Cache=OFF<br/>p50 = 3.29 ms · p95 = 9.68 ms"]
    S2 -->|"Enable Versioned Cache + Single-Flight"| S3["Step 3: Versioned Cache<br/>Pool=32 · 100% Cache Hit<br/>p50 = 1.60 ms · GET p50 = 1.38 ms"]

    style S0 fill:#451a1a,stroke:#f87171,color:#f8fafc
    style S1 fill:#422c0c,stroke:#fbbf24,color:#f8fafc
    style S2 fill:#0f3b57,stroke:#38bdf8,color:#f8fafc
    style S3 fill:#14452f,stroke:#34d399,color:#f8fafc
```

| Step | Configuration | Achieved rps | p50 (ms) | p95 (ms) | p99 (ms) | Error % | Cache Hit % |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **0: Baseline** | `V003` only, `DB_POOL_SIZE=10`, cache OFF | `150.38` | `6021.92` | `10011.38` | `10025.36` | `75.300%` | `0.00%` |
| **1: Covering + Keyset** | `V004` covering/partial indexes + keyset cursor, `DB_POOL_SIZE=10` | `199.95` | `3.37` | `10.16` | `22.46` | `0.000%` | `0.00%` |
| **2: Pool Tuned** | `V004` + Keyset + `DB_POOL_SIZE=32`, cache OFF | `199.90` | `3.29` | `9.68` | `22.04` | `0.000%` | `0.00%` |
| **3: Versioned Cache** | `V004` + Keyset + `DB_POOL_SIZE=32` + Versioned Gateway Cache | `199.88` | `1.60` | `10.08` | `22.84` | `0.000%` | `100.00%` |

* **`GET /v1/payments/{id}` (70% of traffic):** `6057.26 ms` p50 (Step 0 collapse) → `2.86 ms` p50 (Step 2 DB-backed) → **`1.38 ms` p50 / `2.55 ms` p95** (Step 3 versioned cache, **51.8%** p50 cut).
* **Isolated Pagination Micro-Benchmark (`25 req/s`):** `OFFSET 5000` (`V003`) **`337.70 ms` p50 / `575.72 ms` p99** → Keyset cursor (`V004`) **`3.77 ms` p50 / `9.79 ms` p99** (**`89.5x`** p50 speedup).
* **`EXPLAIN (ANALYZE, BUFFERS)`:** With [V004](db/migrations/V004__optimized_indexes.sql)'s `INCLUDE` list matching [PaymentRepository.cpp](core/src/payment/PaymentRepository.cpp)'s `kPaymentListColumns` and table-qualified `ORDER BY p.created_at DESC, p.id DESC`, PostgreSQL switches from `Parallel Bitmap Heap Scan` + disk `Sort` (`165.924 ms`) to a pure **`Index Only Scan using idx_payments_merchant_status_cover`** (`1.320 ms`, zero `Incremental Sort`).

Full raw plans and JSON summaries live in [docs/benchmarks/RESULTS.md](docs/benchmarks/RESULTS.md) and [loadtest/results/](loadtest/results).

---

## 8. Repository Layout & Module Guide

```text
paystream/
├── core/                                 # C++20 payment engine & background worker
│   ├── CMakeLists.txt                    # Builds paystream_core.exe + 3 CTest executables
│   ├── third_party/                      # Vendored cpp-httplib (v0.18.3) & nlohmann/json (v3.11.3)
│   ├── src/
│   │   ├── main.cpp                      # Dual entrypoint: --mode api (:8080) | --mode worker (:8081)
│   │   ├── common/                       # Config, structured JSON Logger, UuidV7, TraceContext, MetricsRegistry
│   │   ├── db/                           # PgPool (PQexecParams), non-copyable RAII DbTransaction, MigrationRunner
│   │   ├── domain/                       # MoneyMath (__int128 HALF_EVEN), PaymentStateMachine, KeysetCursor, Errors
│   │   ├── idempotency/                  # Tier-2 durable Postgres idempotency_keys repository
│   │   ├── acquirer/                     # Bulkhead, sliding-window CircuitBreaker, safe-retry AcquirerClient
│   │   ├── payment/                      # PaymentService (Recovery-Point 2-TX), PaymentRepository, HTTP handlers
│   │   ├── ledger/                       # LedgerService (requires DbTransaction&) & LedgerRepository
│   │   ├── outbox/                       # OutboxRepository, WebhookRepository, HmacSigner, SsrfGuard
│   │   ├── settlement/                   # Ledger-driven per-merchant T+1 SettlementService
│   │   ├── reconciliation/               # CsvParser, 6-break ReconciliationService & adjustment postings
│   │   └── worker/                       # WorkerHost, InquiryJob, OutboxRelayJob, WebhookDispatcherJob, AuthExpirationJob, LedgerAuditJob
│   └── tests/                            # C++ unit tests + PG17 concurrency/invariant integration suites
├── gateway/                              # Node.js 22 + TypeScript Express 5 Edge Gateway & BFF (:3000)
│   ├── src/
│   │   ├── middleware/                   # requestId, auth, rateLimit, validate (Zod), idempotency
│   │   ├── cache/                        # Versioned payment status cache + single-flight deduplication
│   │   ├── clients/                      # IoRedisGatewayClient, InMemoryRedisGatewayClient, httpClient
│   │   ├── lua/                          # token_bucket.lua, versioned_cache_set.lua
│   │   ├── routes/v1.ts                  # Merchant /v1 routes + /v1/dev/* chaos, stats & telemetry BFF
│   │   └── telemetry/                    # JSON logger + prom-client Prometheus metrics
│   └── tests/                            # Vitest + Supertest gateway unit/integration suite
├── simulator/                            # Node.js 22 + TypeScript Deterministic Chaos Acquirer (:4001)
│   └── src/                              # tokens.ts, chaos.ts, store.ts, settlement.ts (CSV + 6 break injectors)
├── dashboard/                            # React 18 + Vite + Tailwind + TanStack Query + Recharts (:5173)
│   └── src/
│       ├── pages/                        # PaymentsExplorer, SettlementsReconPage, WebhooksConsolePage, ChaosTelemetryPage
│       └── components/                   # PaymentAuditDrawer (FSM + Ledger side-by-side), StatusBadge
├── db/migrations/                        # SQL migrations V001..V005 (schema, triggers, baseline/opt indexes, seed)
├── loadtest/                             # seed.sql, bench_driver.mjs, loadtest/k6/*.js, raw results/
├── ops/                                  # Prometheus scrape/alert rules & Grafana dashboard provisioning
├── scripts/                              # Windows PowerShell tooling (pg-local, start-stack, smoke-test, stop-stack)
├── tests/e2e/                            # Black-box 10-suite E2E invariant verifier (verify_all.mjs)
├── docs/                                 # CPP_ARCHITECTURE_PLAN.md, ADR-001..006, openapi.yaml, benchmarks/RESULTS.md
├── docker-compose.yml                    # Reference container topology (Postgres, Redis, core, gateway, sim, Prom/Grafana)
└── .github/workflows/ci.yml              # Windows C++ unit build + Ubuntu PG16 integration + Node/React CI
```

---

## 9. REST API & Error Contract Reference

All `/v1/*` requests require `Authorization: Bearer sk_test_...`; mutating payment `POST` routes require `Idempotency-Key`. Responses include `X-Request-Id`, `X-RateLimit-Limit`, `X-RateLimit-Remaining`, and `X-Idempotent-Replay: true|false`.

| Method | Path | Success | Description |
| :--- | :--- | :---: | :--- |
| `POST` | `/v1/payments` | `201` / `202` | Create & authorize (`capture_method: MANUAL \| AUTOMATIC`); `202` on `PENDING_ACQUIRER` |
| `GET` | `/v1/payments/{id}` | `200` | Fetch payment via versioned status cache-aside (`X-Cache: HIT \| MISS`) |
| `GET` | `/v1/payments` | `200` | Keyset-paginated list (`?status=&limit=50&cursor=...`) |
| `POST` | `/v1/payments/{id}/capture` | `200` | Full or partial capture (`{ "amount_minor"?: int }`) + `CAPTURE` ledger txn |
| `POST` | `/v1/payments/{id}/void` | `200` | Void uncaptured `AUTHORIZED` hold |
| `POST` | `/v1/payments/{id}/refunds` | `201` | Full or partial refund (`{ "amount_minor": int, "reason"?: string }`) + `REFUND` ledger txn |
| `GET` | `/v1/payments/{id}/events` | `200` | Chronological FSM audit timeline |
| `GET` | `/v1/payments/{id}/ledger` | `200` | Balanced double-entry ledger postings for the payment |
| `POST` | `/v1/settlements/run` | `200` | Idempotent T+1 settlement batch (`{ "settlement_date": "YYYY-MM-DD" }`) |
| `GET` | `/v1/settlements` | `200` | List settlement batches |
| `POST` | `/v1/reconciliation/run` | `200` | 3-way reconciliation against simulator CSV (`{ "settlement_date": "YYYY-MM-DD" }`) |
| `GET` | `/v1/reconciliation/runs` & `.../breaks` | `200` | Inspect reconciliation runs & classified discrepancies |
| `POST` | `/v1/reconciliation/breaks/{id}/resolve` | `200` | Mark `RESOLVED` / `WRITTEN_OFF` (optional `RECON_ADJUSTMENT` ledger posting) |
| `GET` / `POST` | `/v1/webhook-endpoints` | `200` / `201` | List or register merchant webhook endpoints (dual-secret rotation supported) |
| `GET` / `POST` | `/v1/webhook-deliveries` & `.../replay` | `200` / `202` | Inspect webhook delivery logs and manually replay deliveries |
| `POST` / `GET` | `/v1/dev/chaos` & `/v1/dev/telemetry` | `200` | Dashboard BFF chaos toggles & live breaker/ledger/cache telemetry |

<details>
<summary><strong>Magic Acquirer Tokens (`simulator`) & Canonical Error Codes</strong></summary>

| `payment_token` | Simulator Behavior |
| :--- | :--- |
| `tok_approve` | `200 APPROVED` (immediate) |
| `tok_decline_funds` | `200 DECLINED` (`insufficient_funds` -> gateway returns `402 card_declined`) |
| `tok_decline_generic` | `200 DECLINED` (`do_not_honor` -> gateway returns `402 card_declined`) |
| `tok_slow_3s` | Sleeps `3000ms` then `200 APPROVED` (exceeds `1500ms` read timeout -> inquiry recovery) |
| `tok_timeout_before` | Never records charge; hangs `15s` (tests unresolved timeout retries/exhaustion) |
| `tok_timeout_after` | Records `APPROVED` in simulator store, then drops socket (tests `202` -> `AUTHORIZED` with `charge_count === 1`) |
| `tok_error_500` | `500 Internal Server Error` (trips `CircuitBreaker` -> `503 acquirer_unavailable`) |
| `tok_flaky_30` | `30%` HTTP `500`, `70%` `200 APPROVED` |

| HTTP | `error.code` | Trigger |
| :---: | :--- | :--- |
| `400` | `validation_failed` | Invalid JSON, missing `Idempotency-Key`, float/non-positive amount |
| `401` | `unauthenticated` | Missing, invalid, or revoked Bearer API key |
| `402` | `card_declined` | Acquirer business decline |
| `404` | `resource_not_found` | Unknown ID (scoped per merchant) |
| `409` | `idempotency_in_progress` | Duplicate request while key is in-flight (`Retry-After: 1`) |
| `409` | `invalid_state_transition` | Concurrent capture race lost or illegal FSM move |
| `422` | `idempotency_key_reuse` | Same `Idempotency-Key` with different canonical payload SHA-256 |
| `422` | `amount_exceeds_limit` | Capture > authorized or cumulative refunds > captured |
| `429` | `rate_limited` | Token bucket exhausted (`Retry-After` set) |
| `503` | `acquirer_unavailable` | Circuit breaker `OPEN` or bulkhead full |

</details>

---

## 10. How to Use PayStream (Quickstart & Walkthrough)

### Option A: Download Pre-Built GitHub Release (Windows / Linux)

Pre-built release bundles are published on **[GitHub Releases](https://github.com/zibranxo/paystream/releases)**:
* `paystream-v*-win64.zip` — Full Windows bundle (`paystream_core.exe` + runtime DLLs + migrations + prebuilt `gateway`, `simulator`, `dashboard/dist` + `scripts/`). Requires only **PostgreSQL 17** and **Node.js 22+**: unzip and run `.\scripts\start-stack.ps1`.
* `paystream-core-v*-win64.zip` — Standalone Windows C++20 engine (`paystream_core.exe` + runtime DLLs + `db/migrations/`).
* `paystream-core-v*-linux-x64.tar.gz` — Standalone Linux C++20 engine (`paystream_core` + `db/migrations/`).

### Option B: Build from Source on Windows (Recommended for Development)

**Prerequisites:**
* **PostgreSQL 17** (`C:\Program Files\PostgreSQL\17\bin`, `lib\libpq.lib`, OpenSSL 3)
* **MSYS2 MinGW-w64 GCC 14+ & GNU Make** (`C:\msys64\mingw64\bin\g++.exe`, `C:\msys64\usr\bin\make.exe`)
* **CMake 3.20+** & **Node.js 22+ / npm**

**1. Install Node dependencies (first time only) & start PostgreSQL 17 + C++ Core:**
```powershell
cd simulator; npm install; cd ..
cd gateway;   npm install; cd ..
cd dashboard; npm install; cd ..

.\scripts\pg-local.ps1 -Action start

cmake -S core -B core/build -G "MSYS Makefiles" `
  -DCMAKE_MAKE_PROGRAM="C:/msys64/usr/bin/make.exe" `
  -DCMAKE_CXX_COMPILER="C:/msys64/mingw64/bin/g++.exe" `
  -DCMAKE_BUILD_TYPE=Release
cmake --build core/build -j
```

**2. Launch all 5 services with one command:**
```powershell
.\scripts\start-stack.ps1
```

| Service | URL | Purpose |
| :--- | :--- | :--- |
| **Operational Cockpit (`dashboard`)** | `http://127.0.0.1:5173` | Interactive React UI for payments, audit drawers, chaos, webhooks & recon |
| **Edge Gateway (`gateway`)** | `http://127.0.0.1:3000` | Public merchant API (`/v1/*`), Swagger/health (`/readyz`), Prometheus (`/metrics`) |
| **C++ Core API (`core --mode api`)** | `http://127.0.0.1:8080` | Internal ACID engine & Prometheus (`/metrics`) |
| **C++ Core Worker (`core --mode worker`)** | `http://127.0.0.1:8081` | Inquiry, outbox relay, webhook dispatch, audit & auth-expiry worker |
| **Acquirer Simulator (`simulator`)** | `http://127.0.0.1:4001` | Deterministic upstream card acquirer + chaos fault injector |

To stop everything later (including local PostgreSQL):
```powershell
.\scripts\stop-stack.ps1 -StopPostgres
```
To wipe the local PostgreSQL data directory cleanly and start fresh:
```powershell
.\scripts\pg-local.ps1 -Action reset
```

---

### Option C: Docker Compose (Full Stack + Redis + Prometheus + Grafana)

If you have Docker Desktop installed and want Redis, Prometheus (`:9090`), and Grafana (`:3001`) alongside the application services:
```powershell
docker compose up --build
```
* **Grafana:** `http://localhost:3001` (pre-provisioned PayStream dashboard; anonymous viewer enabled or `admin` / `admin`)
* **Prometheus:** `http://localhost:9090`

---

### Interactive Walkthrough: Using the Dashboard & API

#### 1. Seeded Test Merchants (`V005__dev_seed.sql`)

| Merchant | Currency | Fee (`fee_bps`) | Rate Limit | Bearer API Key |
| :--- | :---: | :---: | :---: | :--- |
| **Alpha Commerce** | `INR` | `200` (2.00%) | `50 rps` / `100 burst` | `Bearer sk_test_m01_alpha_secret_12345` |
| **Beta Retail** | `USD` | `250` (2.50%) | `20 rps` / `40 burst` | `Bearer sk_test_m02_beta_secret_67890` |

#### 2. Explore via the React Dashboard (`http://127.0.0.1:5173`)
* **Payments Explorer:** Create payments with magic tokens (`tok_approve`, `tok_timeout_after`, `tok_decline_funds`), filter by status using keyset pagination, launch the **100x Idempotency Storm Lab**, and click any row to open the **Audit Drawer** showing the FSM event timeline side-by-side with balanced double-entry ledger postings.
* **Settlements & Recon:** Trigger a T+1 settlement payout batch (`POST /v1/settlements/run`), run 3-way reconciliation against simulator CSVs (`POST /v1/reconciliation/run`), inspect the 6 break classifications, and resolve discrepancies with balanced `RECON_ADJUSTMENT` postings.
* **Webhooks Console:** Register webhook endpoints (notice `127.0.0.1` / `169.254.169.254` are dead-lettered as `ssrf_blocked`, while `localhost` is allowlisted for local testing via `WEBHOOK_ALLOW_HOSTS=localhost`), inspect delivery attempts, and replay dead-lettered events.
* **Chaos & Telemetry:** Toggle simulator latency (`delay_ms`), error rate (`error_rate_pct`), or socket drops (`drop_after_commit`), and watch the C++ `CircuitBreaker` state (`CLOSED -> OPEN -> HALF_OPEN`), cache hit ratio, and ledger imbalance telemetry update live.

#### 3. Exercise the Payment Lifecycle via API (`curl` / PowerShell)

**Create & authorize a payment (`MANUAL` capture):**
```powershell
$headers = @{
  "Authorization"   = "Bearer sk_test_m01_alpha_secret_12345"
  "Content-Type"    = "application/json"
  "Idempotency-Key" = "demo-pay-001"
}
$pay = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:3000/v1/payments" -Headers $headers -Body '{
  "order_reference": "ord_demo_001",
  "amount_minor": 100000,
  "currency": "INR",
  "capture_method": "MANUAL",
  "payment_token": "tok_approve"
}'
$pay | ConvertTo-Json
```

**Capture, partially refund, and inspect the double-entry ledger:**
```powershell
# 1. Capture full authorized amount (100000 paise = ₹1,000.00)
Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:3000/v1/payments/$($pay.id)/capture" `
  -Headers @{ "Authorization" = "Bearer sk_test_m01_alpha_secret_12345"; "Content-Type" = "application/json"; "Idempotency-Key" = "demo-cap-001" } `
  -Body '{}'

# 2. Issue a partial refund of 30000 paise
Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:3000/v1/payments/$($pay.id)/refunds" `
  -Headers @{ "Authorization" = "Bearer sk_test_m01_alpha_secret_12345"; "Content-Type" = "application/json"; "Idempotency-Key" = "demo-ref-001" } `
  -Body '{"amount_minor": 30000, "reason": "partial_return"}'

# 3. Verify FSM events & balanced ledger postings (SUM(D) == SUM(C))
Invoke-RestMethod -Uri "http://127.0.0.1:3000/v1/payments/$($pay.id)/events" `
  -Headers @{ "Authorization" = "Bearer sk_test_m01_alpha_secret_12345" } | ConvertTo-Json -Depth 5
Invoke-RestMethod -Uri "http://127.0.0.1:3000/v1/payments/$($pay.id)/ledger" `
  -Headers @{ "Authorization" = "Bearer sk_test_m01_alpha_secret_12345" } | ConvertTo-Json -Depth 5
```

**Test ambiguous timeout recovery (`tok_timeout_after`) & SSRF-guarded webhooks:**
```powershell
# Returns 202 PENDING_ACQUIRER; C++ worker reconciles it to AUTHORIZED (~2-5s) with charge_count === 1
Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:3000/v1/payments" `
  -Headers @{ "Authorization" = "Bearer sk_test_m01_alpha_secret_12345"; "Content-Type" = "application/json"; "Idempotency-Key" = "demo-timeout-001" } `
  -Body '{"order_reference":"ord_to_001","amount_minor":25000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_timeout_after"}'

# Trigger settlement & 3-way reconciliation for today's UTC date
$today = (Get-Date).ToUniversalTime().ToString("yyyy-MM-dd")
Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:3000/v1/settlements/run" `
  -Headers @{ "Authorization" = "Bearer sk_test_m01_alpha_secret_12345"; "Content-Type" = "application/json" } `
  -Body (@{ settlement_date = $today } | ConvertTo-Json)
Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:3000/v1/reconciliation/run" `
  -Headers @{ "Authorization" = "Bearer sk_test_m01_alpha_secret_12345"; "Content-Type" = "application/json" } `
  -Body (@{ settlement_date = $today } | ConvertTo-Json)
```

---

## 11. Verified Test Coverage & Benchmarks

### Running the Full Test & Benchmark Suites
```powershell
# 1. C++20 unit + PG17 concurrency & invariant suites (3/3 CTest executables)
ctest --test-dir core/build --output-on-failure

# 2. Node/React service suites
cd simulator; npm test; cd ..
cd gateway;   npm test; cd ..
cd dashboard; npm test; cd ..

# 3. Live stack smoke check & 10-suite black-box E2E harness
.\scripts\smoke-test.ps1
node tests/e2e/verify_all.mjs

# 4. Optional: 500k-row Pareto benchmark driver
node loadtest/bench_driver.mjs
```

| Suite | Command | Result |
| :--- | :--- | :---: |
| C++ Unit Tests | `ctest -R paystream_core_unit_tests` | **9/9 groups passed** (FSM 81 pairs, `HALF_EVEN`, 200-trial ledger conservation, cursor, CB, UUIDv7, HMAC, SSRF, CSV) |
| C++ PG17 Integration (Phases 1–2) | `ctest -R paystream_core_integration_tests` | **8/8 checks passed** (V001–V005, 50x capture race, 100x refund ceiling, SQL balance & immutability triggers) |
| C++ PG17 Integration (Phases 3–6) | `ctest -R paystream_core_integration_phase3_6_tests` | **7/7 checks passed** (Tier-2 idempotency, inquiry, outbox/SSRF/HMAC/replay, settlement, 6 recon breaks, audit, auth expiry) |
| Node / React Suites | `npm test` in `simulator/`, `gateway/`, `dashboard/` | **6/6**, **9/9**, **3/3** passed |
| Black-Box Live Stack E2E | `node tests/e2e/verify_all.mjs` | **10/10 suites passed** (`33.94s`) |
| GitHub Actions CI | `.github/workflows/ci.yml` | **5/5 jobs green** (`core`, `core-integration`, `gateway`, `simulator`, `dashboard`) |

---

## 12. Architecture Decision Records & Specs

* **Revised C++20 Architecture Plan:** [docs/CPP_ARCHITECTURE_PLAN.md](docs/CPP_ARCHITECTURE_PLAN.md)
* **OpenAPI 3.1 Contract:** [docs/api/openapi.yaml](docs/api/openapi.yaml)
* **Benchmark Methodology & Plans:** [docs/benchmarks/RESULTS.md](docs/benchmarks/RESULTS.md)
* **ADRs:**
  * [ADR-001: Unpartitioned Payments with Keyset Pagination](docs/adr/ADR-001-unpartitioned-payments-with-keyset-pagination.md)
  * [ADR-002: Recovery-Point Two-TX Acquirer Calls](docs/adr/ADR-002-recovery-point-two-tx-acquirer-calls.md)
  * [ADR-003: Double-Entry Ledger with Deferred Trigger](docs/adr/ADR-003-double-entry-ledger-with-deferred-trigger.md)
  * [ADR-004: Two-Tier Idempotency and Versioned Cache](docs/adr/ADR-004-two-tier-idempotency-and-versioned-cache.md)
  * [ADR-005: Transactional Outbox and SSRF-Guarded Webhooks](docs/adr/ADR-005-transactional-outbox-and-ssrf-guarded-webhooks.md)
  * [ADR-006: Non-Refundable Platform Fees](docs/adr/ADR-006-non-refundable-platform-fees.md)
