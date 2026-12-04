-- PayStream skewed benchmark dataset seeder (500,000 payments + 500,000 payment_events)
-- Note: 2,000,000 payments alone took 121.69s on local Windows PG17 (exceeding the ~60s budget),
-- so the dataset is scaled 4x to 500,000 payments + 500,000 payment_events while preserving the exact
-- Pareto / Zipf skew across 500 merchants:
--   Top 5 merchants hold 40% of volume (Merchant 1 = 20% = 100,000 rows, Merchants 2..5 = 5% each)
--   Remaining 495 merchants form the 60% long tail.
-- Idempotent re-run guard: skips bulk insert if bench rows already exist.

\timing on

BEGIN;
SET LOCAL synchronous_commit = off;

-- 1. Ensure 500 merchants exist (preserving V005 Alpha Commerce & Beta Retail)
INSERT INTO merchants (id, name, fee_bps, currency)
SELECT
    ('01900000-0000-7000-8000-' || lpad(m::text, 12, '0'))::uuid,
    'Bench Merchant ' || m::text,
    CASE WHEN m % 2 = 0 THEN 250 ELSE 200 END,
    CASE WHEN m % 2 = 0 THEN 'USD' ELSE 'INR' END
FROM generate_series(1, 500) AS m
ON CONFLICT (id) DO NOTHING;

-- 2. Provision high-throughput benchmark API key for Merchant 1 (sk_test_bench_secret_benchmark_key_01)
--    Leaves sk_test_m01 / sk_test_m02 rate limits intact for correctness & E2E tests.
INSERT INTO api_keys (id, merchant_id, key_prefix, key_hash, mode, rate_limit_rps, burst_capacity)
VALUES (
    '01900000-0000-7000-8001-000000000099',
    '01900000-0000-7000-8000-000000000001',
    'sk_test_bench',
    '5d2129b37ea4ce4ef7e07df4ca7a7224d2a949546638bd400fa58e200809c381',
    'TEST',
    100000,
    100000
)
ON CONFLICT (key_prefix) DO UPDATE
SET rate_limit_rps = EXCLUDED.rate_limit_rps,
    burst_capacity = EXCLUDED.burst_capacity,
    revoked_at = NULL;

-- 3. Bulk-insert 500,000 skewed payments spanning 12 months
WITH params AS (
    SELECT COUNT(*) AS existing_cnt
    FROM payments
    WHERE order_reference LIKE 'bench_ord_%'
),
series AS (
    SELECT
        g,
        timestamptz '2025-12-01T00:00:00Z' + ((g::numeric / 500000.0) * interval '365 days') AS ts,
        CASE
            WHEN (g % 100) < 20 THEN 1
            WHEN (g % 100) < 25 THEN 2
            WHEN (g % 100) < 30 THEN 3
            WHEN (g % 100) < 35 THEN 4
            WHEN (g % 100) < 40 THEN 5
            ELSE 6 + (g % 495)
        END AS m_idx,
        ((g % 50) + 1) * 1000::bigint AS amt,
        CASE (g % 20)
            WHEN 15 THEN 'AUTHORIZED'
            WHEN 16 THEN 'AUTHORIZED'
            WHEN 17 THEN 'FAILED'
            WHEN 18 THEN 'REFUNDED'
            WHEN 19 THEN 'VOIDED'
            ELSE 'CAPTURED'
        END AS st
    FROM generate_series(1, 500000) AS g
    CROSS JOIN params
    WHERE params.existing_cnt = 0
)
INSERT INTO payments (
    id,
    merchant_id,
    order_reference,
    amount_minor,
    captured_minor,
    refunded_minor,
    currency,
    capture_method,
    status,
    acquirer_ref,
    payment_token,
    failure_code,
    failure_message,
    metadata,
    version,
    created_at,
    updated_at
)
SELECT
    (
        lpad(to_hex((extract(epoch FROM ts)::bigint * 1000)), 12, '0')
        || '70008000'
        || lpad(to_hex(g), 12, '0')
    )::uuid,
    ('01900000-0000-7000-8000-' || lpad(m_idx::text, 12, '0'))::uuid,
    'bench_ord_' || g::text,
    amt,
    CASE WHEN st IN ('CAPTURED', 'REFUNDED') THEN amt ELSE 0 END,
    CASE WHEN st = 'REFUNDED' THEN amt ELSE 0 END,
    CASE WHEN m_idx % 2 = 0 THEN 'USD' ELSE 'INR' END,
    CASE WHEN g % 3 = 0 THEN 'MANUAL' ELSE 'AUTOMATIC' END,
    st,
    'acq_bench_' || g::text,
    'tok_approve',
    CASE WHEN st = 'FAILED' THEN 'card_declined' ELSE NULL END,
    CASE WHEN st = 'FAILED' THEN 'Synthetic benchmark decline' ELSE NULL END,
    '{"bench":true}'::jsonb,
    CASE WHEN st IN ('CAPTURED', 'REFUNDED', 'VOIDED') THEN 2 ELSE 1 END,
    ts,
    ts
FROM series;

-- 4. Bulk-insert 500,000 matching payment_events rows
WITH params AS (
    SELECT COUNT(*) AS existing_cnt
    FROM payment_events
    WHERE request_id = 'bench_seed'
),
series AS (
    SELECT
        g,
        timestamptz '2025-12-01T00:00:00Z' + ((g::numeric / 500000.0) * interval '365 days') AS ts,
        CASE (g % 20)
            WHEN 15 THEN 'AUTHORIZED'
            WHEN 16 THEN 'AUTHORIZED'
            WHEN 17 THEN 'FAILED'
            WHEN 18 THEN 'REFUNDED'
            WHEN 19 THEN 'VOIDED'
            ELSE 'CAPTURED'
        END AS st
    FROM generate_series(1, 500000) AS g
    CROSS JOIN params
    WHERE params.existing_cnt = 0
)
INSERT INTO payment_events (
    payment_id,
    from_status,
    to_status,
    actor,
    reason,
    request_id,
    created_at
)
SELECT
    (
        lpad(to_hex((extract(epoch FROM ts)::bigint * 1000)), 12, '0')
        || '70008000'
        || lpad(to_hex(g), 12, '0')
    )::uuid,
    'PENDING_ACQUIRER',
    st,
    'SYSTEM',
    'Synthetic benchmark seed',
    'bench_seed',
    ts
FROM series;

COMMIT;

VACUUM ANALYZE payments;
VACUUM ANALYZE payment_events;

SELECT
    (SELECT COUNT(*) FROM payments) AS payments_count,
    (SELECT COUNT(*) FROM payment_events) AS payment_events_count,
    (SELECT COUNT(*) FROM payments WHERE merchant_id = '01900000-0000-7000-8000-000000000001') AS m01_payments_count;
