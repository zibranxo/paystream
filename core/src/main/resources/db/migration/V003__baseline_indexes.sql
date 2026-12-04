-- Minimal baseline indexes (intentionally unoptimized on payments for Step 0 baseline benchmark)
CREATE INDEX idx_payment_events_payment ON payment_events (payment_id, id);
CREATE INDEX idx_ledger_entries_txn ON ledger_entries (txn_id);
CREATE INDEX idx_ledger_entries_account ON ledger_entries (account_id, created_at);
CREATE INDEX idx_refunds_payment ON refunds (payment_id);
CREATE INDEX idx_payments_merchant_basic ON payments (merchant_id);
