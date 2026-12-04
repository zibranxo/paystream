# ADR-003: Immutable Double-Entry Ledger with Deferred Constraint Trigger

- **Status:** Accepted
- **Date:** 2026-12-04

## Context
Application-level balance checks alone cannot prevent bugs, partial writes, or direct SQL scripts from committing unbalanced accounting entries or mutating historical financial records.

## Decision
1. Model accounting with a 4-account Chart of Accounts (`ASSET:ACQUIRER_RECEIVABLE:{ccy}`, `ASSET:PLATFORM_BANK_CASH:{ccy}`, `LIABILITY:MERCHANT_PAYABLE:{merchant_id}:{ccy}`, `REVENUE:PLATFORM_FEES:{ccy}`, plus `EXPENSE:RECON_VARIANCE:{ccy}` for reconciliation adjustments).
2. Store all monetary amounts as `BIGINT` minor units (`int64_t` in C++) with `CHAR(3)` ISO-4217 currency; prohibit `float`/`double`/`REAL`/`DOUBLE PRECISION` and any ORM.
3. Require `LedgerService::postTransaction(DbTransaction& tx, ...)` to accept a `DbTransaction&` parameter at compile time so ledger postings always commit atomically with the payment/refund/settlement state transition.
4. Enforce balance at PostgreSQL `COMMIT` time using `DEFERRABLE INITIALLY DEFERRED` constraint trigger `trg_enforce_balanced_ledger_txn` (`COUNT(*) >= 2`, `COUNT(DISTINCT currency) = 1`, `SUM(D) == SUM(C)`).
5. Enforce append-only immutability on `ledger_entries` and `payment_events` via `BEFORE UPDATE OR DELETE` trigger `trg_no_update_delete_*`.

## Consequences
- **Positive:** Unbalanced transactions and historical ledger tampering are impossible even from raw SQL; T+1 settlement and 3-way reconciliation derive from an immutable audit trail.
- **Negative:** Tests resetting the database must use `TRUNCATE ... RESTART IDENTITY CASCADE` rather than `DELETE`.
