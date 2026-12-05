-- Optimized covering & partial indexes (applied in classpath:db/migration-opt)

-- Covering index for merchant list & keyset pagination (Index-Only Scan)
CREATE INDEX idx_payments_merchant_created_cover
    ON payments (merchant_id, created_at DESC, id DESC)
    INCLUDE (status, amount_minor, captured_minor, refunded_minor, currency, order_reference, capture_method, acquirer_ref, version, updated_at);

-- Covering index for status-filtered merchant list
CREATE INDEX idx_payments_merchant_status_cover
    ON payments (merchant_id, status, created_at DESC, id DESC)
    INCLUDE (amount_minor, captured_minor, refunded_minor, currency, order_reference, capture_method, acquirer_ref, version, updated_at);

-- Partial index for active PENDING_ACQUIRER inquiry worker (stays tiny in shared_buffers)
CREATE INDEX idx_payments_pending_inquiry
    ON payments (next_inquiry_at)
    WHERE status = 'PENDING_ACQUIRER';

-- Partial index for unpublished outbox rows
CREATE INDEX idx_outbox_unpublished
    ON outbox_events (id)
    WHERE published_at IS NULL;

-- Partial index for pending/retrying webhook deliveries
CREATE INDEX idx_webhook_deliveries_due
    ON webhook_deliveries (next_attempt_at)
    WHERE status IN ('PENDING', 'RETRYING');
