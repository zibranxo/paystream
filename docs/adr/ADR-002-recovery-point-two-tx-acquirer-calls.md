# ADR-002: Recovery-Point Two-Transaction Pattern for Acquirer Calls

- **Status:** Accepted
- **Date:** 2026-12-04

## Context
Holding a PostgreSQL transaction open while executing synchronous HTTP calls to the acquirer keeps a `PgPool` connection and row locks pinned across network I/O. A 3-second acquirer stall or socket hang can exhaust the connection pool and cascade across unrelated status queries.

## Decision
Strictly forbid holding any DB transaction open across network I/O, enforced structurally via an un-copyable, un-movable RAII `DbTransaction` class that is never accepted by `AcquirerClient`. Every acquirer-facing flow uses two short transactions:
1. **Tx 1 (Recovery Point):** Validate/reserve durable `idempotency_keys (IN_PROGRESS)`, generate deterministic `acquirer_ref` (`acq_<uuidv7>` or `rf_<uuidv7>`), persist `PENDING_ACQUIRER` (or refund reservation `refunded_minor + $amt` keeping `payments.status` intact), and call `tx.commit()`.
2. **Outside Tx (Network I/O):** Call the acquirer (`simulator`) via the C++ `Bulkhead` + `CircuitBreaker` + safe-retry HTTP client (`AcquirerClient`) with strict timeouts (`connect=500ms`, `read=1500ms`).
3. **Tx 2 (Finalization / Compensation):** Execute a conditional `UPDATE ... WHERE status = $expected AND version = ...` (or release refund reservation on decline/timeout/5xx), record `payment_events`, post double-entry `ledger_txns`, insert `outbox_events`, and finalize (or delete on `404`/`409`/`503`/`5xx`) `idempotency_keys`.
4. Ambiguous timeouts leave the payment in `PENDING_ACQUIRER` (`202 Accepted`) for `PendingAcquirerInquiryJob` to resolve idempotently via `GET /sim/authorizations/{acquirer_ref}`.

## Consequences
- **Positive:** DB connections are held for single-digit milliseconds; acquirer slowdowns cannot exhaust `PgPool`; crash recovery and ambiguous timeout reconciliation are deterministic and never double-charge.
- **Negative:** Requires explicit state machine guards (`PENDING_ACQUIRER`, conditional updates) and a background inquiry poller.
