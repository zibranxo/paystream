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
    resolved_at         TIMESTAMPTZ
);

-- Idempotency constraint so rerunning recon for the same date never creates duplicate breaks
CREATE UNIQUE INDEX uq_recon_breaks_idempotent
    ON recon_breaks (settlement_date, break_type, COALESCE(acquirer_ref, ''), COALESCE(payment_id::TEXT, ''));
