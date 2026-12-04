# ADR-001: Keep `payments` Unpartitioned with UUIDv7 and Keyset Pagination

- **Status:** Accepted
- **Date:** 2026-12-04

## Context
Earlier design drafts proposed declarative range partitioning on `payments(created_at)` from Day 1. In PostgreSQL, every `PRIMARY KEY` and `UNIQUE` constraint on a partitioned table must include the partition key (`created_at`).

## Decision
Keep `payments` as a standard unpartitioned PostgreSQL table with:
1. **UUIDv7** (`id UUID PRIMARY KEY`) for monotonic time-ordered B-tree insert locality without hotspot contention on random UUIDv4.
2. Strict `UNIQUE (acquirer_ref)` constraint and direct foreign keys from `payment_events`, `refunds`, `idempotency_keys`, and `ledger_txns`.
3. Covering `INCLUDE` indexes (`V004__optimized_indexes.sql`) on `(merchant_id, created_at DESC, id DESC)` and `(merchant_id, status, created_at DESC, id DESC)` paired with Base64URL keyset cursor pagination (`(created_at, id) < (:cursorCreatedAt, :cursorId)`) to achieve Index-Only Scans instead of `OFFSET`.

## Consequences
- **Positive:** Preserves strict relational integrity (`PRIMARY KEY (id)`, `UNIQUE (acquirer_ref)`, foreign keys) and eliminates deep `OFFSET` scanning degradation.
- **Negative / Future Tradeoff:** At 100M+ rows, archival or partitioning by `created_at` would require either dropping global FKs/`UNIQUE (acquirer_ref)` or introducing an auxiliary lookup table for `acquirer_ref` uniqueness.
