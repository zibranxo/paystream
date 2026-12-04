# Database Schema & Benchmarking Strategy

This document defines PayStream's PostgreSQL 16 schema, query optimization techniques, and the reproducible `k6` benchmarking methodology used to verify a 40%+ p95 latency reduction on payment-status endpoints.

---

## 1. PostgreSQL Schema Blueprint

```sql
-- Core payment transaction table (range-partitioned by created_at in optimized mode)
CREATE TABLE payments (
    id                  UUID         NOT NULL, -- UUIDv7 for B-tree locality
    merchant_id         UUID         NOT NULL,
    idempotency_key     VARCHAR(128) NOT NULL,
    external_ref        VARCHAR(128),          -- Acquirer transaction ID
    amount_minor        BIGINT       NOT NULL CHECK (amount_minor > 0),
    captured_minor      BIGINT       NOT NULL DEFAULT 0 CHECK (captured_minor >= 0),
    refunded_minor      BIGINT       NOT NULL DEFAULT 0 CHECK (refunded_minor >= 0),
    currency            CHAR(3)      NOT NULL,
    status              VARCHAR(32)  NOT NULL,
    version             INT          NOT NULL DEFAULT 0, -- Optimistic locking
    created_at          TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    updated_at          TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    PRIMARY KEY (id, created_at),
    CONSTRAINT chk_capture_le_auth   CHECK (captured_minor <= amount_minor),
    CONSTRAINT chk_refund_le_capture CHECK (refunded_minor <= captured_minor)
) PARTITION BY RANGE (created_at);

-- Covering index for merchant dashboard & status queries (Index-Only Scan)
CREATE INDEX idx_payments_merchant_status_covering
    ON payments (merchant_id, status, created_at DESC)
    INCLUDE (id, amount_minor, captured_minor, refunded_minor, currency, updated_at);

-- Partial index exclusively for in-flight / reconciliation-eligible payments
CREATE INDEX idx_payments_inflight
    ON payments (status, updated_at)
    WHERE status IN ('CREATED', 'AUTHORIZED', 'PENDING_RECONCILIATION');

-- Immutable double-entry ledger postings
CREATE TABLE ledger_postings (
    id                  BIGSERIAL    PRIMARY KEY,
    journal_entry_id    UUID         NOT NULL,
    payment_id          UUID         NOT NULL,
    account_id          UUID         NOT NULL,
    direction           VARCHAR(6)   NOT NULL CHECK (direction IN ('DEBIT', 'CREDIT')),
    amount_minor        BIGINT       NOT NULL CHECK (amount_minor > 0),
    currency            CHAR(3)      NOT NULL,
    created_at          TIMESTAMPTZ  NOT NULL DEFAULT NOW()
);

-- Transactional outbox for guaranteed webhook delivery
CREATE TABLE outbox_events (
    id                  BIGSERIAL    PRIMARY KEY,
    aggregate_id        UUID         NOT NULL,
    event_type          VARCHAR(64)  NOT NULL,
    payload             JSONB        NOT NULL,
    status              VARCHAR(16)  NOT NULL DEFAULT 'PENDING',
    created_at          TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    processed_at        TIMESTAMPTZ
);

-- Settlement batches & 3-way reconciliation discrepancies
CREATE TABLE settlement_batches (
    id                  UUID         PRIMARY KEY,
    merchant_id         UUID         NOT NULL,
    window_start        TIMESTAMPTZ  NOT NULL,
    window_end          TIMESTAMPTZ  NOT NULL,
    gross_minor         BIGINT       NOT NULL,
    fee_minor           BIGINT       NOT NULL,
    net_minor           BIGINT       NOT NULL,
    currency            CHAR(3)      NOT NULL,
    status              VARCHAR(24)  NOT NULL,
    created_at          TIMESTAMPTZ  NOT NULL DEFAULT NOW()
);

CREATE TABLE reconciliation_discrepancies (
    id                  UUID         PRIMARY KEY,
    run_id              UUID         NOT NULL,
    payment_id          UUID,
    external_ref        VARCHAR(128),
    discrepancy_type    VARCHAR(32)  NOT NULL, -- MISSING_INTERNAL | MISSING_EXTERNAL | AMOUNT_MISMATCH | STATUS_DRIFT
    internal_amount     BIGINT,
    external_amount     BIGINT,
    resolved            BOOLEAN      NOT NULL DEFAULT FALSE,
    detected_at         TIMESTAMPTZ  NOT NULL DEFAULT NOW()
);
```

---

## 2. Optimization Strategy (Baseline vs. Optimized)

To make performance tuning concrete and verifiable, PayStream ships with two schema/query modes (`baseline` vs. `optimized`) benchmarked via `k6` at 500–1,500 RPS across 1M+ seeded rows:

| Bottleneck in Baseline | Optimization Implemented | Mechanism / Expected Gain |
| :--- | :--- | :--- |
| Random UUIDv4 PKs fragmenting B-tree leaf pages | **UUIDv7 / ULID** time-ordered primary keys | Sequential index appends; reduces buffer churn and WAL volume. |
| Heap fetches on `GET /v1/payments/{id}` and merchant status filters | **Composite Covering Index (`INCLUDE`)** on `(merchant_id, status, created_at DESC) INCLUDE (amount_minor, currency, captured_minor, updated_at)` | Enables PostgreSQL **Index-Only Scans** with zero heap lookups. |
| Reconciliation sweeps scanning millions of settled rows | **Partial Index** `WHERE status IN ('CREATED', 'AUTHORIZED', 'PENDING_RECONCILIATION')` | Keeps active-flight index under a few MB, permanently resident in `shared_buffers`. |
| Unbounded table growth degrading range scans | **Declarative Monthly Range Partitioning** on `created_at` | Partition pruning isolates hot queries to the current month's partition. |
| Expensive `OFFSET` pagination on Merchant Dashboard | **Keyset (Cursor) Pagination** on `(created_at, id)` | Constant-time pagination regardless of page depth. |
| Repeated DB reads for already-finalized payments | **Redis Terminal-State Cache** for `SETTLED` / `REFUNDED` / `VOIDED` records | Cuts DB read load and drops p95 status-lookup latency by 40% or more. |

---

## 3. Testing, Benchmarking & CI Strategy

1. **Unit Tests (JUnit 5 / Mockito + Jest):**
   * Exhaustive FSM transition matrix tests (every legal transition passes; every illegal transition throws `InvalidStateTransitionException`).
   * Double-entry ledger balance invariant checks and integer rounding rules for percentage fees.
   * HMAC webhook signature generation and replay-window validation.
2. **Integration Tests (Testcontainers):**
   * Spin up real ephemeral PostgreSQL and Redis containers in CI—no mocked databases.
   * **Concurrency Stress Test:** Spawn 50 parallel threads hitting `POST /v1/payments/authorize` with the *same* `Idempotency-Key` and assert exactly 1 database row, 1 acquirer call, and balanced ledger postings.
   * **Partial Refund Race Test:** Fire two concurrent `$60` refunds against a `$100` capture and verify database locking prevents over-refunding.
3. **Load & Latency Benchmarks (`k6`):**
   * Seed 1,000,000 historical rows in PostgreSQL before benchmarking so query plans match production scale.
   * Run identical `k6` traffic profiles against the `baseline` schema and the `optimized` schema; archive `EXPLAIN (ANALYZE, BUFFERS)` outputs and p50/p95/p99 metrics directly in `benchmarks/reports/` to verify the 40% p95 reduction objectively.
4. **CI Pipeline (GitHub Actions):**
   * Parallel jobs for Java (`mvn verify`), Node (`npm test`), React (`npm run build && npm test`), Docker image builds, and a smoke-test `docker compose up` health check.