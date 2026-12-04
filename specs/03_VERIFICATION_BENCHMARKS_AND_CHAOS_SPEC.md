# PayStream — Verification, Chaos & Reproducible Benchmarking Spec

> **Purpose:** Define the 14 non-negotiable correctness/chaos tests, the open-model k6 performance benchmarking protocol, and the observability/alerting contract. Every engineering claim about PayStream must trace directly back to an automated test or committed benchmark file specified here.

---

## 1. The 14 Mandatory Invariant & Chaos Tests

Code coverage percentage is a vanity metric. PayStream is considered **engineering-complete** only when all 14 tests below pass reliably in CI using real **Testcontainers (PostgreSQL 16 + Redis 7)**:

| # | Test Name | Setup & Fault / Concurrency Injection | Exact Assertions Required |
| :--- | :--- | :--- | :--- |
| **1** | **Idempotency Storm** | Fire 100 parallel `POST /v1/payments` requests with identical `Idempotency-Key` and body. | Exactly 1 row in `payments`; simulator `charge_count == 1`; every `201` response has the same `payment_id`; all replays include `X-Idempotent-Replay: true` (or `409` while in-flight). |
| **2** | **Idempotency Key Reuse Guard** | Send `POST /v1/payments` with `key=K1, amount=10000`, then send `key=K1, amount=20000`. | Second request returns `422 idempotency_key_reuse`; no second payment created. |
| **3** | **Redis Wipe Correctness** | Complete payment with `key=K2`, run `REDIS FLUSHALL`, then replay `key=K2` with identical body. | `core` serves cached response from Postgres `idempotency_keys`; `payments` count stays 1; simulator `charge_count == 1`. |
| **4** | **Concurrent Capture Race** | Spawn 50 threads calling `POST /v1/payments/{id}/capture` on one `AUTHORIZED` payment. | Exactly 1 returns `200 OK`; 49 return `409 invalid_state_transition`; exactly 1 `CAPTURE` `ledger_txn` exists. |
| **5** | **Concurrent Partial Refund Ceiling** | Capture `50` minor units. Spawn 100 threads each requesting a `1`-unit refund (distinct idempotency keys). | Exactly 50 return `201`; 50 return `422 amount_exceeds_limit`; `refunded_minor == 50`; `status == REFUNDED`; 50 balanced `REFUND` ledger txns exist. |
| **6** | **Ledger Imbalance Rejection** | Attempt raw SQL `INSERT` into `ledger_entries` with `Debit=1000, Credit=900` inside a transaction and `COMMIT`. | PostgreSQL aborts transaction via `trg_enforce_balanced_ledger_txn`. |
| **7** | **Ledger Immutability Enforcement** | Attempt raw SQL `UPDATE` and `DELETE` on `ledger_entries` and `payment_events`. | PostgreSQL aborts both statements via `trg_no_update_delete_*`. |
| **8** | **Property-Based Ledger Conservation** | `jqwik` generates 200 random sequences of authorize, capture (full/partial), void, and multiple partial refunds. | After every operation: `captured <= amount`, `refunded <= captured`, every `ledger_txn` sums to `0`, and global `SUM(D) - SUM(C) == 0`. |
| **9** | **Ambiguous Timeout Recovery** | Send `POST /v1/payments` with `tok_timeout_after`. Wait for `PendingAcquirerInquiryJob`. | Initial response is `202 PENDING_ACQUIRER`; within 10s payment transitions to `AUTHORIZED`; simulator `charge_count == 1` (zero double charges). |
| **10** | **Circuit Breaker Trip & Half-Open Recovery** | Configure `tok_error_500`; fire 15 authorizations; verify breaker opens; switch to `tok_approve` after `waitDurationInOpenState`. | Breaker transitions `CLOSED -> OPEN` (calls fail fast with `503` in `< 20ms`), then `HALF_OPEN -> CLOSED` on healthy probes. |
| **11** | **Atomic Rate Limiter Accuracy** | Merchant key with `burst_capacity = 20, rps = 1`. Fire 100 concurrent `GET /v1/payments` requests. | Exactly 20 succeed; 80 receive `429 rate_limited` with `Retry-After`. Stop Redis and send 5 requests -> fallback in-process limiter serves without `500`. |
| **12** | **Versioned Cache Stale-Write Race** | Execute `versioned_cache_set.lua` with `version=2, status=CAPTURED`, then attempt `version=1, status=AUTHORIZED`. | Script returns `0`; Redis retains `version=2, status=CAPTURED`. |
| **13** | **Webhook Security (HMAC, Replay, SSRF)** | Verify valid HMAC passes; tamper 1 byte -> fails; timestamp `now - 301s` -> fails; register `http://169.254.169.254/meta` -> blocked before connect. | All 4 security assertions pass; simulated worker crash mid-delivery redelivers with identical `event.id`. |
| **14** | **Settlement Idempotency & All-6 Recon Breaks** | Run settlement twice for same date; seed all 6 break types in `simulator` and run reconciliation twice. | Exact 1 `settlements` row & 1 `MERCHANT_PAYOUT` ledger txn; recon classifies all 6 break types (`MISSING_AT_ACQUIRER`, `MISSING_INTERNALLY`, `AMOUNT_MISMATCH`, `DUPLICATE`, `TIMING_DIFFERENCE`, `FEE_MISMATCH`) and creates zero duplicates on rerun. |

---

## 2. Reproducible Performance Benchmarking Protocol

### Why Open-Model Load Testing?
Do **not** use closed-loop virtual users (e.g., "50 VUs looping forever"). When the server slows down, closed-loop VUs wait before sending the next request, hiding queueing latency (**coordinated omission**). Use k6's **`constant-arrival-rate`** executor so arrival rate stays fixed regardless of server response time.

### Step 1: Realistic Skewed Dataset Seeder (`loadtest/seed.sql`)
* Seed **2,000,000 rows** into `payments` spanning 12 months across 500 merchants with a **Pareto / Zipf skew** (top 5 merchants hold ~40% of transactions; 495 merchants form the long tail) using PostgreSQL `generate_series` + `COPY` (completes in `< 30s` locally).
* Run `ANALYZE payments;` after seeding so the planner has accurate statistics.

### Step 2: The 4-Step Optimization Ladder
Run the exact same k6 workload (`loadtest/k6/status_read_mix.js`: **70% `GET /v1/payments/{id}`**, **25% `GET /v1/payments?status=CAPTURED&limit=50`**, **5% `POST /v1/payments`** at a fixed arrival rate, e.g. `300 req/s` for `120s` after a `30s` warmup) at each step, changing **one variable at a time**:

| Step | Configuration | What to Capture |
| :--- | :--- | :--- |
| **Step 0 (Baseline)** | `V003__baseline_indexes.sql` only, `OFFSET` pagination (`OFFSET 5000`), Redis status cache OFF, default HikariCP pool (`10`). | k6 `p50 / p95 / p99 / err%` + `EXPLAIN (ANALYZE, BUFFERS)` for list & status queries. |
| **Step 1 (Indexes + Keyset)** | Apply `V004__optimized_indexes.sql` (covering `INCLUDE` indexes + partial indexes) and switch list endpoint to keyset cursor pagination. | Verify **Index-Only Scan** (`Heap Fetches: 0` after `VACUUM`) in `EXPLAIN (ANALYZE, BUFFERS)` + k6 delta. |
| **Step 2 (Pool Tuning)** | Tune HikariCP pool size (`min(20, CPU_cores * 2 + 2)`) and Postgres `work_mem` / `effective_cache_size` in Docker Compose. | Compare tail latency (`p99`) and Postgres connection wait time. |
| **Step 3 (Versioned Redis Cache)** | Enable versioned Redis cache-aside with single-flight on `GET /v1/payments/{id}`. | Measure cache hit ratio, DB CPU drop, and final `p50 / p95 / p99` delta. |

### Step 3: Archive Artifacts (`docs/benchmarks/RESULTS.md`)
Record hardware specs (CPU, RAM, Docker limits, Postgres/JVM/Node versions), commit raw k6 JSON summaries to `loadtest/results/`, and populate this table strictly from real measurements:

```markdown
| Step | Workload | Arrival Rate | p50 (ms) | p95 (ms) | p99 (ms) | Error % | Cache Hit % |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| 0: Baseline | 70/25/5 mix (2M rows) | 300 rps | <measured> | <measured> | <measured> | <measured> | 0% |
| 1: Covering + Keyset | 70/25/5 mix (2M rows) | 300 rps | <measured> | <measured> | <measured> | <measured> | 0% |
| 2: Pool Tuned | 70/25/5 mix (2M rows) | 300 rps | <measured> | <measured> | <measured> | <measured> | 0% |
| 3: Versioned Cache | 70/25/5 mix (2M rows) | 300 rps | <measured> | <measured> | <measured> | <measured> | <measured> |
```

---

## 3. Observability & Alerting Contract (`ops/`)

### Required Prometheus Metrics

| Service | Metric Name | Type | Labels |
| :--- | :--- | :--- | :--- |
| `gateway` | `paystream_gateway_http_duration_seconds` | Histogram | `route`, `method`, `status_code` |
| `gateway` | `paystream_rate_limit_decisions_total` | Counter | `decision` (`allowed\|denied\|fallback`) |
| `gateway` | `paystream_idempotency_events_total` | Counter | `outcome` (`miss\|replay\|in_flight\|mismatch`) |
| `gateway` | `paystream_status_cache_total` | Counter | `outcome` (`hit\|miss\|stale_rejected`) |
| `core` | `paystream_payments_total` | Counter | `status`, `capture_method` |
| `core` | `paystream_ledger_imbalance_minor` | Gauge | `currency` (**Zero-Tolerance: MUST equal 0**) |
| `core` | `resilience4j_circuitbreaker_state` | Gauge | `name="acquirer"`, `state` |
| `worker` | `paystream_outbox_oldest_unpublished_seconds` | Gauge | *(none)* |
| `worker` | `paystream_webhook_deliveries_total` | Counter | `status` (`delivered\|retrying\|dead_lettered\|ssrf_blocked`) |
| `worker` | `paystream_recon_open_breaks` | Gauge | `break_type` |

### Zero-Tolerance & SLO Alert Rules (`ops/prometheus/alerts.yml`)

```yaml
groups:
  - name: paystream_critical
    rules:
      - alert: LedgerImbalanceDetected
        expr: abs(paystream_ledger_imbalance_minor) > 0
        for: 0m
        labels:
          severity: page
        annotations:
          summary: "CRITICAL: Double-entry ledger imbalance detected"

      - alert: AcquirerCircuitBreakerOpen
        expr: resilience4j_circuitbreaker_state{name="acquirer",state="open"} == 1
        for: 30s
        labels:
          severity: warning
        annotations:
          summary: "Acquirer circuit breaker has been OPEN for > 30s"

      - alert: OutboxRelayLagHigh
        expr: paystream_outbox_oldest_unpublished_seconds > 30
        for: 1m
        labels:
          severity: warning
        annotations:
          summary: "Outbox relay lag exceeds 30 seconds"
```