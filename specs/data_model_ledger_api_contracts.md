# PayStream — Data Model, Double-Entry Ledger & Contracts Specification

> **Purpose:** Authoritative technical contracts for PostgreSQL schema, FSM transitions, double-entry accounting, REST APIs, webhooks, and Redis Lua scripts. The coding agent must implement these schemas and contracts verbatim.

---

## 1. PostgreSQL 16 Schema (Flyway Migrations)

### `V001__core_schema.sql`

```sql
-- Merchants & API Keys (never store raw secrets; store SHA-256 hex digest)
CREATE TABLE merchants (
    id              UUID PRIMARY KEY,
    name            TEXT NOT NULL,
    fee_bps         INT NOT NULL DEFAULT 200 CHECK (fee_bps >= 0 AND fee_bps <= 10000), -- 200 = 2.00%
    currency        CHAR(3) NOT NULL DEFAULT 'INR',
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE api_keys (
    id              UUID PRIMARY KEY,
    merchant_id     UUID NOT NULL REFERENCES merchants(id),
    key_prefix      TEXT UNIQUE NOT NULL,          -- e.g. 'sk_test_m01'
    key_hash        CHAR(64) NOT NULL,             -- SHA-256 hex of full bearer token
    mode            TEXT NOT NULL CHECK (mode IN ('TEST', 'LIVE')),
    rate_limit_rps  INT NOT NULL DEFAULT 50 CHECK (rate_limit_rps > 0),
    burst_capacity  INT NOT NULL DEFAULT 100 CHECK (burst_capacity > 0),
    revoked_at      TIMESTAMPTZ,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Core Payments Table (Unpartitioned for strict FK & UNIQUE integrity)
CREATE TABLE payments (
    id                  UUID PRIMARY KEY,           -- UUIDv7 (time-ordered)
    merchant_id         UUID NOT NULL REFERENCES merchants(id),
    order_reference     TEXT NOT NULL,
    amount_minor        BIGINT NOT NULL CHECK (amount_minor > 0),
    captured_minor      BIGINT NOT NULL DEFAULT 0 CHECK (captured_minor >= 0),
    refunded_minor      BIGINT NOT NULL DEFAULT 0 CHECK (refunded_minor >= 0),
    currency            CHAR(3) NOT NULL,
    capture_method      TEXT NOT NULL CHECK (capture_method IN ('AUTOMATIC', 'MANUAL')),
    status              TEXT NOT NULL CHECK (status IN (
                            'CREATED', 'PENDING_ACQUIRER', 'AUTHORIZED', 'FAILED',
                            'CAPTURED', 'VOIDED', 'EXPIRED',
                            'PARTIALLY_REFUNDED', 'REFUNDED'
                        )),
    acquirer_ref        TEXT UNIQUE NOT NULL,       -- Pre-generated before acquirer call (upstream idempotency key)
    payment_token       TEXT NOT NULL,              -- Opaque test token; NEVER a real PAN
    failure_code        TEXT,
    failure_message     TEXT,
    metadata            JSONB NOT NULL DEFAULT '{}',
    version             INT NOT NULL DEFAULT 0,     -- Optimistic lock & cache invalidation version
    inquiry_attempts    INT NOT NULL DEFAULT 0,
    next_inquiry_at     TIMESTAMPTZ,
    created_at          TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at          TIMESTAMPTZ NOT NULL DEFAULT now(),
    CONSTRAINT chk_captured_le_amount CHECK (captured_minor <= amount_minor),
    CONSTRAINT chk_refunded_le_captured CHECK (refunded_minor <= captured_minor)
);

-- Append-only Payment State Transition Audit Trail
CREATE TABLE payment_events (
    id              BIGSERIAL PRIMARY KEY,
    payment_id      UUID NOT NULL REFERENCES payments(id),
    from_status     TEXT,
    to_status       TEXT NOT NULL,
    actor           TEXT NOT NULL,                  -- 'MERCHANT_API', 'INQUIRY_WORKER', 'SYSTEM'
    reason          TEXT,
    request_id      TEXT,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Individual Refunds (multiple partial refunds allowed per payment)
CREATE TABLE refunds (
    id              UUID PRIMARY KEY,               -- UUIDv7
    payment_id      UUID NOT NULL REFERENCES payments(id),
    merchant_id     UUID NOT NULL REFERENCES merchants(id),
    amount_minor    BIGINT NOT NULL CHECK (amount_minor > 0),
    currency        CHAR(3) NOT NULL,
    status          TEXT NOT NULL CHECK (status IN ('PENDING', 'SUCCEEDED', 'FAILED')),
    acquirer_ref    TEXT UNIQUE NOT NULL,
    reason          TEXT,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Durable Idempotency Store (Source of Truth backing Redis fast-path)
CREATE TABLE idempotency_keys (
    merchant_id     UUID NOT NULL REFERENCES merchants(id),
    idempotency_key TEXT NOT NULL,
    request_hash    CHAR(64) NOT NULL,              -- SHA-256 of canonical (method + path + sorted JSON body)
    state           TEXT NOT NULL CHECK (state IN ('IN_PROGRESS', 'COMPLETED')),
    payment_id      UUID REFERENCES payments(id),   -- Linked for crash recovery
    response_status INT,
    response_body   JSONB,
    locked_until    TIMESTAMPTZ NOT NULL,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (merchant_id, idempotency_key)
);

-- Double-Entry Ledger
CREATE TABLE ledger_accounts (
    id              BIGSERIAL PRIMARY KEY,
    code            TEXT UNIQUE NOT NULL,           -- e.g., 'ASSET:ACQUIRER_RECEIVABLE:INR'
    account_type    TEXT NOT NULL CHECK (account_type IN ('ASSET', 'LIABILITY', 'REVENUE', 'EXPENSE')),
    merchant_id     UUID REFERENCES merchants(id),  -- NULL for platform-wide accounts
    currency        CHAR(3) NOT NULL,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE ledger_txns (
    id              UUID PRIMARY KEY,               -- UUIDv7
    payment_id      UUID REFERENCES payments(id),
    settlement_id   UUID,                           -- FK added after settlements table creation
    kind            TEXT NOT NULL CHECK (kind IN ('CAPTURE', 'REFUND', 'ACQUIRER_SETTLEMENT', 'MERCHANT_PAYOUT', 'RECON_ADJUSTMENT')),
    idempotency_ref TEXT UNIQUE NOT NULL,           -- e.g., 'capture:<payment_id>', 'refund:<refund_id>'
    description     TEXT,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE ledger_entries (
    id              BIGSERIAL PRIMARY KEY,
    txn_id          UUID NOT NULL REFERENCES ledger_txns(id),
    account_id      BIGINT NOT NULL REFERENCES ledger_accounts(id),
    direction       CHAR(1) NOT NULL CHECK (direction IN ('D', 'C')),
    amount_minor    BIGINT NOT NULL CHECK (amount_minor > 0),
    currency        CHAR(3) NOT NULL,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- Transactional Outbox & Webhook Delivery Tables
CREATE TABLE outbox_events (
    id              BIGSERIAL PRIMARY KEY,
    aggregate_id    UUID NOT NULL,
    merchant_id     UUID NOT NULL REFERENCES merchants(id),
    event_type      TEXT NOT NULL,                  -- 'payment.authorized', 'payment.captured', etc.
    payload         JSONB NOT NULL,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    published_at    TIMESTAMPTZ
);

CREATE TABLE webhook_endpoints (
    id              UUID PRIMARY KEY,
    merchant_id     UUID NOT NULL REFERENCES merchants(id),
    url             TEXT NOT NULL,
    secret_current  TEXT NOT NULL,
    secret_previous TEXT,                           -- Supported for zero-downtime secret rotation
    enabled         BOOLEAN NOT NULL DEFAULT TRUE,
    consecutive_failures INT NOT NULL DEFAULT 0,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE webhook_deliveries (
    id              UUID PRIMARY KEY,
    outbox_event_id BIGINT NOT NULL REFERENCES outbox_events(id),
    endpoint_id     UUID NOT NULL REFERENCES webhook_endpoints(id),
    merchant_id     UUID NOT NULL REFERENCES merchants(id),
    event_type      TEXT NOT NULL,
    payload         JSONB NOT NULL,
    status          TEXT NOT NULL CHECK (status IN ('PENDING', 'DELIVERED', 'RETRYING', 'DEAD_LETTERED')),
    attempts        INT NOT NULL DEFAULT 0,
    last_http_status INT,
    last_error      TEXT,
    next_attempt_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    delivered_at    TIMESTAMPTZ,
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    UNIQUE (outbox_event_id, endpoint_id)
);

-- Settlement & 3-Way Reconciliation
CREATE TABLE settlements (
    id                  UUID PRIMARY KEY,
    merchant_id         UUID NOT NULL REFERENCES merchants(id),
    settlement_date     DATE NOT NULL,
    currency            CHAR(3) NOT NULL,
    gross_capture_minor BIGINT NOT NULL DEFAULT 0,
    refund_minor        BIGINT NOT NULL DEFAULT 0,
    fee_minor           BIGINT NOT NULL DEFAULT 0,
    net_payout_minor    BIGINT NOT NULL CHECK (net_payout_minor > 0),
    status              TEXT NOT NULL CHECK (status IN ('CREATED', 'PROCESSING', 'PAID', 'FAILED')),
    created_at          TIMESTAMPTZ NOT NULL DEFAULT now(),
    paid_at             TIMESTAMPTZ,
    UNIQUE (merchant_id, settlement_date, currency)
);

ALTER TABLE ledger_txns
    ADD CONSTRAINT fk_ledger_txns_settlement FOREIGN KEY (settlement_id) REFERENCES settlements(id);

CREATE TABLE settlement_items (
    id              BIGSERIAL PRIMARY KEY,
    settlement_id   UUID NOT NULL REFERENCES settlements(id),
    ledger_txn_id   UUID UNIQUE NOT NULL REFERENCES ledger_txns(id),
    payment_id      UUID REFERENCES payments(id),
    net_impact_minor BIGINT NOT NULL,               -- Positive for capture-net-of-fee, negative for refund
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE recon_runs (
    id                  UUID PRIMARY KEY,
    settlement_date     DATE NOT NULL,
    status              TEXT NOT NULL CHECK (status IN ('RUNNING', 'COMPLETED', 'FAILED')),
    total_internal_rows INT NOT NULL DEFAULT 0,
    total_acquirer_rows INT NOT NULL DEFAULT 0,
    matched_count       INT NOT NULL DEFAULT 0,
    break_count         INT NOT NULL DEFAULT 0,
    started_at          TIMESTAMPTZ NOT NULL DEFAULT now(),
    completed_at        TIMESTAMPTZ
);

CREATE TABLE recon_breaks (
    id                  UUID PRIMARY KEY,
    recon_run_id        UUID NOT NULL REFERENCES recon_runs(id),
    settlement_date     DATE NOT NULL,
    acquirer_ref        TEXT,
    payment_id          UUID REFERENCES payments(id),
    break_type          TEXT NOT NULL CHECK (break_type IN (
                            'MISSING_AT_ACQUIRER', 'MISSING_INTERNALLY',
                            'AMOUNT_MISMATCH', 'DUPLICATE',
                            'TIMING_DIFFERENCE', 'FEE_MISMATCH'
                        )),
    internal_amount_minor BIGINT,
    acquirer_amount_minor BIGINT,
    internal_fee_minor  BIGINT,
    acquirer_fee_minor  BIGINT,
    status              TEXT NOT NULL CHECK (status IN ('OPEN', 'INVESTIGATING', 'RESOLVED', 'WRITTEN_OFF')) DEFAULT 'OPEN',
    resolution_note     TEXT,
    adjustment_txn_id   UUID REFERENCES ledger_txns(id),
    created_at          TIMESTAMPTZ NOT NULL DEFAULT now(),
    resolved_at         TIMESTAMPTZ,
    -- Idempotency constraint so rerunning recon for the same date never creates duplicate breaks
    UNIQUE (settlement_date, break_type, COALESCE(acquirer_ref, ''), COALESCE(payment_id::TEXT, ''))
);
```

### `V002__ledger_invariants_and_immutability.sql`

```sql
-- Deferred constraint trigger: guarantees SUM(Debits) == SUM(Credits) per txn_id & currency at COMMIT time
CREATE OR REPLACE FUNCTION fn_enforce_balanced_ledger_txn()
RETURNS TRIGGER AS $$
DECLARE
    v_imbalance BIGINT;
    v_entry_count INT;
    v_currency_count INT;
BEGIN
    SELECT
        COUNT(*),
        COUNT(DISTINCT currency),
        COALESCE(SUM(CASE WHEN direction = 'D' THEN amount_minor ELSE -amount_minor END), 0)
    INTO v_entry_count, v_currency_count, v_imbalance
    FROM ledger_entries
    WHERE txn_id = NEW.txn_id;

    IF v_entry_count < 2 THEN
        RAISE EXCEPTION 'Ledger transaction % must have at least 2 entries (found %)', NEW.txn_id, v_entry_count;
    END IF;

    IF v_currency_count <> 1 THEN
        RAISE EXCEPTION 'Ledger transaction % cannot mix currencies', NEW.txn_id;
    END IF;

    IF v_imbalance <> 0 THEN
        RAISE EXCEPTION 'Ledger transaction % is unbalanced by % minor units', NEW.txn_id, v_imbalance;
    END IF;

    RETURN NULL;
END;
$$ LANGUAGE plpgsql;

CREATE CONSTRAINT TRIGGER trg_enforce_balanced_ledger_txn
    AFTER INSERT ON ledger_entries
    DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW
    EXECUTE FUNCTION fn_enforce_balanced_ledger_txn();

-- Prevent any UPDATE or DELETE on immutable ledger tables even by super-active app code
CREATE OR REPLACE FUNCTION fn_forbid_ledger_mutation()
RETURNS TRIGGER AS $$
BEGIN
    RAISE EXCEPTION 'Ledger table % is append-only; % is prohibited', TG_TABLE_NAME, TG_OP;
END;
$$ LANGUAGE plpgsql;

CREATE TRIGGER trg_no_update_delete_ledger_entries
    BEFORE UPDATE OR DELETE ON ledger_entries
    FOR EACH ROW EXECUTE FUNCTION fn_forbid_ledger_mutation();

CREATE TRIGGER trg_no_update_delete_payment_events
    BEFORE UPDATE OR DELETE ON payment_events
    FOR EACH ROW EXECUTE FUNCTION fn_forbid_ledger_mutation();
```

### `V003__baseline_indexes.sql` vs. `V004__optimized_indexes.sql`

Keep index migrations explicitly separated so the Phase 7 benchmark ladder can run cleanly on **Baseline** vs. **Optimized**!

* **`V003__baseline_indexes.sql` (Minimal indexes for baseline benchmark):**
  * `CREATE INDEX idx_payment_events_payment ON payment_events (payment_id, id);`
  * `CREATE INDEX idx_ledger_entries_txn ON ledger_entries (txn_id);`
  * `CREATE INDEX idx_ledger_entries_account ON ledger_entries (account_id, created_at);`
  * `CREATE INDEX idx_refunds_payment ON refunds (payment_id);`
  * `CREATE INDEX idx_payments_merchant_basic ON payments (merchant_id);` (intentionally unoptimized for baseline)
* **`V004__optimized_indexes.sql` (Applied during Performance Engineering phase):**
  * Covering index for merchant list & keyset pagination (Index-Only Scan):
    ```sql
    CREATE INDEX idx_payments_merchant_created_cover
        ON payments (merchant_id, created_at DESC, id DESC)
        INCLUDE (status, amount_minor, captured_minor, refunded_minor, currency, order_reference, version);
    ```
  * Covering index for status-filtered merchant list:
    ```sql
    CREATE INDEX idx_payments_merchant_status_cover
        ON payments (merchant_id, status, created_at DESC, id DESC)
        INCLUDE (amount_minor, captured_minor, refunded_minor, currency, order_reference, version);
    ```
  * Partial index for active `PENDING_ACQUIRER` inquiry worker (stays tiny in `shared_buffers`):
    ```sql
    CREATE INDEX idx_payments_pending_inquiry
        ON payments (next_inquiry_at)
        WHERE status = 'PENDING_ACQUIRER';
    ```
  * Partial index for unpublished outbox rows:
    ```sql
    CREATE INDEX idx_outbox_unpublished
        ON outbox_events (id)
        WHERE published_at IS NULL;
    ```
  * Partial index for pending/retrying webhook deliveries:
    ```sql
    CREATE INDEX idx_webhook_deliveries_due
        ON webhook_deliveries (next_attempt_at)
        WHERE status IN ('PENDING', 'RETRYING');
    ```

---

## 2. Payment Finite State Machine (Exact Transition Matrix)

Every state change in Java MUST pass through `PaymentStateMachine.assertLegal(from, to)` AND execute an atomic conditional SQL `UPDATE` checking `status` and `version`:

| Current Status | Action / Trigger | Next Status | Mandatory SQL Guard (`WHERE` clause) | Side Effects in Same DB Transaction |
| :--- | :--- | :--- | :--- | :--- |
| `(none)` | `initiate` (Tx 1) | `PENDING_ACQUIRER` | `INSERT` with unique `acquirer_ref` | Insert `idempotency_keys (IN_PROGRESS)`, `payment_events (null -> PENDING_ACQUIRER)` |
| `PENDING_ACQUIRER` | `acquirer_approved` (manual) | `AUTHORIZED` | `WHERE id = :id AND status = 'PENDING_ACQUIRER'` | Insert `payment_events`, `outbox_events (payment.authorized)`, finalize `idempotency_keys` |
| `PENDING_ACQUIRER` | `acquirer_approved` (auto) | `CAPTURED` | `WHERE id = :id AND status = 'PENDING_ACQUIRER'` | Set `captured_minor = amount_minor`, insert 2 `payment_events`, post `CAPTURE` ledger txn, insert `outbox_events (payment.captured)`, finalize `idempotency_keys` |
| `PENDING_ACQUIRER` | `acquirer_declined` / inquiry exhausted | `FAILED` | `WHERE id = :id AND status = 'PENDING_ACQUIRER'` | Set `failure_code`, `failure_message`, insert `payment_events`, `outbox_events (payment.failed)` |
| `AUTHORIZED` | `capture(amt)` | `CAPTURED` | `WHERE id = :id AND status = 'AUTHORIZED' AND :amt > 0 AND :amt <= amount_minor` | Set `captured_minor = :amt`, post `CAPTURE` ledger txn, insert `payment_events`, `outbox_events (payment.captured)` |
| `AUTHORIZED` | `void` | `VOIDED` | `WHERE id = :id AND status = 'AUTHORIZED'` | Insert `payment_events`, `outbox_events (payment.voided)` |
| `AUTHORIZED` | `expire` (7d auth TTL) | `EXPIRED` | `WHERE id = :id AND status = 'AUTHORIZED'` | Insert `payment_events`, `outbox_events (payment.expired)` |
| `CAPTURED` / `PARTIALLY_REFUNDED` | `refund(amt)` | `PARTIALLY_REFUNDED` or `REFUNDED` | `WHERE id = :id AND status IN ('CAPTURED','PARTIALLY_REFUNDED') AND refunded_minor + :amt <= captured_minor` | Increment `refunded_minor`, set status to `REFUNDED` if `refunded_minor + :amt == captured_minor` else `PARTIALLY_REFUNDED`, insert `refunds`, post `REFUND` ledger txn, insert `payment_events`, `outbox_events (payment.refunded)` |

> **Zero-Affected-Rows Semantics:** If any conditional `UPDATE` returns `0` rows affected, query the current row to distinguish `404 payment_not_found`, `422 amount_exceeds_limit`, or `409 invalid_state_transition`.

---

## 3. Double-Entry Ledger Rules & Chart of Accounts

### Accounts (Auto-provisioned per Merchant & Currency)

| Account Code Pattern | Type | Normal Balance | Meaning |
| :--- | :--- | :--- | :--- |
| `ASSET:ACQUIRER_RECEIVABLE:{ccy}` | `ASSET` | Debit (`D - C`) | Money owed to PayStream by the acquirer |
| `ASSET:PLATFORM_BANK_CASH:{ccy}` | `ASSET` | Debit (`D - C`) | Settled cash in PayStream's bank account |
| `LIABILITY:MERCHANT_PAYABLE:{merchant_id}:{ccy}` | `LIABILITY` | Credit (`C - D`) | Net balance PayStream owes the merchant |
| `REVENUE:PLATFORM_FEES:{ccy}` | `REVENUE` | Credit (`C - D`) | Processing fees earned by PayStream |

### Fee & Rounding Policy
* Fee calculation lives in `MoneyMath.calculateFee(long amountMinor, int feeBps)`:
  $$\text{fee} = \text{round\_half\_even}\left(\frac{\text{amount\_minor} \times \text{fee\_bps}}{10000}\right)$$
* **Policy (ADR-006):** Platform processing fees are **not refunded** when a merchant issues a customer refund (matching Stripe/Razorpay standard terms).

### Posting Templates (Example: `100000` INR paise = ₹1,000.00, 200 bps = 2% fee)

| Event (`kind`) | `idempotency_ref` | Debit Account | Credit Account | Amount (Minor) |
| :--- | :--- | :--- | :--- | :--- |
| **Capture** (`CAPTURE`) | `capture:{payment_id}` | `ASSET:ACQUIRER_RECEIVABLE:INR` | `LIABILITY:MERCHANT_PAYABLE:{m}:INR` | `98000` |
| **Capture Fee** (same txn) | *(same)* | `ASSET:ACQUIRER_RECEIVABLE:INR` | `REVENUE:PLATFORM_FEES:INR` | `2000` |
| **Refund 30000** (`REFUND`) | `refund:{refund_id}` | `LIABILITY:MERCHANT_PAYABLE:{m}:INR` | `ASSET:ACQUIRER_RECEIVABLE:INR` | `30000` |
| **Acquirer Clearing** (`ACQUIRER_SETTLEMENT`) | `acq_settle:{date}:{ccy}` | `ASSET:PLATFORM_BANK_CASH:INR` | `ASSET:ACQUIRER_RECEIVABLE:INR` | `70000` |
| **Merchant Payout** (`MERCHANT_PAYOUT`) | `payout:{settlement_id}` | `LIABILITY:MERCHANT_PAYABLE:{m}:INR` | `ASSET:PLATFORM_BANK_CASH:INR` | `68000` |

*Audit Check:* After all 5 events:
* `ACQUIRER_RECEIVABLE`: $100000 - 30000 - 70000 = 0$
* `MERCHANT_PAYABLE`: $98000 - 30000 - 68000 = 0$
* `PLATFORM_BANK_CASH`: $70000 - 68000 = 2000$
* `PLATFORM_FEES`: $2000$ (Assets = Liabilities + Revenue: $2000 = 0 + 2000$)

---

## 4. REST API Contract (`/v1`)

### Standard Headers
* **Request (All endpoints):** `Authorization: Bearer sk_test_<prefix>_<secret>`
* **Request (All `POST` mutating payment endpoints):** `Idempotency-Key: <1..128 char string>` (Required; missing returns `400`)
* **Response (All endpoints):** `X-Request-Id`, `X-RateLimit-Limit`, `X-RateLimit-Remaining`, `X-Idempotent-Replay: true|false` (on idempotent endpoints)

### Endpoint Matrix

| Method | Path | Success Status | Description |
| :--- | :--- | :--- | :--- |
| `POST` | `/v1/payments` | `201` (or `202` if `PENDING_ACQUIRER`) | Create & authorize (`capture_method: "AUTOMATIC" \| "MANUAL"`) |
| `GET` | `/v1/payments/{id}` | `200` | Fetch payment (versioned Redis cache-aside) |
| `GET` | `/v1/payments` | `200` | Keyset-paginated list (`?status=&limit=50&cursor=<base64>`) |
| `POST` | `/v1/payments/{id}/capture` | `200` | Full or partial capture (`{ "amount_minor"?: number }`) |
| `POST` | `/v1/payments/{id}/void` | `200` | Void an uncaptured `AUTHORIZED` payment |
| `POST` | `/v1/payments/{id}/refunds` | `201` | Full or partial refund (`{ "amount_minor": number, "reason"?: string }`) |
| `GET` | `/v1/payments/{id}/events` | `200` | Chronological FSM transition timeline |
| `GET` | `/v1/payments/{id}/ledger` | `200` | All balanced double-entry ledger postings for this payment |
| `POST` | `/v1/settlements/run` | `200` | Trigger idempotent T+1 settlement batch (`{ "settlement_date": "YYYY-MM-DD" }`) |
| `GET` | `/v1/settlements` | `200` | List settlement batches and net payouts |
| `POST` | `/v1/reconciliation/run` | `200` | Run 3-way reconciliation against simulator CSV (`{ "settlement_date": "YYYY-MM-DD" }`) |
| `GET` | `/v1/reconciliation/runs/{id}/breaks` | `200` | List discrepancies for a recon run |
| `POST` | `/v1/reconciliation/breaks/{id}/resolve` | `200` | Mark `RESOLVED` or `WRITTEN_OFF` (optional adjusting ledger entry) |
| `GET/POST` | `/v1/webhook-endpoints` | `200` / `201` | Register or list merchant webhook endpoints |
| `GET` | `/v1/webhook-deliveries` | `200` | List webhook delivery attempts & dead-lettered items |
| `POST` | `/v1/webhook-deliveries/{id}/replay` | `202` | Re-enqueue a failed/dead-lettered webhook delivery |
| `POST` | `/v1/dev/chaos` | `200` | BFF proxy to `simulator` chaos settings (dev/dashboard cockpit) |

### Canonical Error Envelope

```json
{
  "error": {
    "type": "invalid_request",
    "code": "idempotency_key_reuse",
    "message": "Idempotency-Key was previously used with a different request payload.",
    "request_id": "req_0193a8f1-..."
  }
}
```

| HTTP | `code` | Trigger |
| :--- | :--- | :--- |
| `400` | `validation_failed` | Invalid JSON, missing `Idempotency-Key`, non-positive/float amount |
| `401` | `unauthenticated` | Missing, invalid, or revoked API key |
| `402` | `card_declined` | Acquirer returned a business decline (`tok_decline_*`) |
| `404` | `resource_not_found` | Unknown payment/settlement/break ID (scoped by `merchant_id`) |
| `409` | `idempotency_in_progress` | Same key currently executing; includes `Retry-After: 1` |
| `409` | `invalid_state_transition` | Race lost or illegal FSM move |
| `422` | `idempotency_key_reuse` | Same key with different canonical payload SHA-256 hash |
| `422` | `amount_exceeds_limit` | Capture > authorized or cumulative refunds > captured |
| `429` | `rate_limited` | Token bucket empty; includes `Retry-After` |
| `503` | `acquirer_unavailable` | Resilience4j circuit breaker `OPEN` or bulkhead full; includes `Retry-After` |

### Keyset Pagination Cursor Format
* Cursor encodes JSON `{"c":"<ISO-8601 created_at>","i":"<UUIDv7 id>"}` in URL-safe Base64.
* SQL query:
  ```sql
  WHERE merchant_id = :merchantId
    AND (created_at, id) < (:cursorCreatedAt, :cursorId)
  ORDER BY created_at DESC, id DESC
  LIMIT :limitPlusOne
  ```

---

## 5. Webhook Security Contract

* **Header:** `PayStream-Signature: t=<unix_seconds>,v1=<hex_hmac_sha256>`
* **Signing Payload:** `t + "." + raw_json_body`
* **Signature Formula:** `HMAC_SHA256(endpoint.secret_current, t + "." + raw_json_body)` (during secret rotation, receivers validate against `secret_current` OR `secret_previous` using constant-time byte comparison).
* **Replay Window:** Verifiers MUST reject events where $|now - t| > 300$ seconds.
* **SSRF Protection (Mandatory before every HTTP delivery):**
  1. Parse endpoint URL; allow ONLY `http` (dev) or `https`.
  2. Resolve hostname via `InetAddress.getAllByName(host)` *immediately before connecting*.
  3. Reject delivery if ANY resolved IP matches: loopback (`127.0.0.0/8`, `::1`), private (`10.0.0.0/8`, `172.16.0.0/12`, `192.168.0.0/16`), link-local / cloud metadata (`169.254.0.0/16`, `fe80::/10`), multicast, or unspecified (`0.0.0.0`) — unless an explicit dev allowlist env var (`WEBHOOK_ALLOW_HOSTS=webhook-receiver`) permits the local test container.
  4. Disable automatic HTTP redirects (prevent redirect-to-metadata SSRF bypass).
* **Retry Schedule:** `[10s, 30s, 2m, 10m, 30m]` (configurable to `[1s, 2s, 4s]` in test profile) with $\pm 20\%$ jitter. After 5 failures, mark `DEAD_LETTERED`. After 20 consecutive endpoint failures, set `webhook_endpoints.enabled = FALSE`.

---

## 6. Redis Keyspace & Atomic Lua Scripts

| Key Pattern | Purpose | TTL |
| :--- | :--- | :--- |
| `rl:{api_key_id}` | Hash `{tokens, last_refill_ms}` for token bucket | `max(60, ceil(capacity / refill_rate) * 2)` |
| `idem:{merchant_id}:{key}` | JSON `{state, hash, status, body}` | `30s` while `IN_PROGRESS`, `86400s` (24h) when `COMPLETED` |
| `pay:v1:{merchant_id}:{payment_id}` | Hash `{version, payload}` for versioned status cache | `300s + random(0..30s)` jitter |

### `gateway/src/lua/token_bucket.lua` (Uses Redis `TIME` — zero client clock skew)

```lua
-- KEYS[1] = rl:{api_key_id}
-- ARGV[1] = capacity (burst)
-- ARGV[2] = refill_rate_per_sec
-- ARGV[3] = tokens_requested (1)
local t = redis.call('TIME')
local now_ms = tonumber(t[1]) * 1000 + math.floor(tonumber(t[2]) / 1000)

local capacity = tonumber(ARGV[1])
local rate = tonumber(ARGV[2])
local requested = tonumber(ARGV[3])

local data = redis.call('HMGET', KEYS[1], 'tokens', 'last_ms')
local tokens = tonumber(data[1])
local last_ms = tonumber(data[2])

if tokens == nil then
    tokens = capacity
    last_ms = now_ms
else
    local elapsed_sec = math.max(0, (now_ms - last_ms) / 1000.0)
    tokens = math.min(capacity, tokens + elapsed_sec * rate)
    last_ms = now_ms
end

local allowed = 0
local retry_after_ms = 0
if tokens >= requested then
    tokens = tokens - requested
    allowed = 1
else
    retry_after_ms = math.ceil(((requested - tokens) / rate) * 1000)
end

local ttl_sec = math.max(60, math.ceil((capacity / rate) * 2))
redis.call('HMSET', KEYS[1], 'tokens', tokens, 'last_ms', last_ms)
redis.call('EXPIRE', KEYS[1], ttl_sec)

return {allowed, math.floor(tokens), retry_after_ms}
```

### `gateway/src/lua/versioned_cache_set.lua` (Prevents Stale-Write Races)

```lua
-- KEYS[1] = pay:v1:{merchant_id}:{payment_id}
-- ARGV[1] = incoming_version (integer)
-- ARGV[2] = payload_json
-- ARGV[3] = ttl_seconds
local current_ver = tonumber(redis.call('HGET', KEYS[1], 'version'))
local incoming_ver = tonumber(ARGV[1])

if current_ver == nil or incoming_ver >= current_ver then
    redis.call('HMSET', KEYS[1], 'version', incoming_ver, 'payload', ARGV[2])
    redis.call('EXPIRE', KEYS[1], tonumber(ARGV[3]))
    return 1
end
return 0
```