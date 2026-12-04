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
