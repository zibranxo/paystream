# ADR-004: Two-Tier Idempotency and Versioned Status Cache

- **Status:** Accepted
- **Date:** 2026-12-04

## Context
Network retries and concurrent client storms (`Idempotency-Key`) can cause duplicate charges, while Redis failures or out-of-order cache fills must never violate financial correctness or overwrite newer payment states with stale reads.

## Decision
1. **Two-Tier Idempotency** (strictly required on the 4 mutating payment `POST` routes: `/v1/payments`, `/capture`, `/void`, `/refunds`):
   - **Tier 1 (`gateway` Redis / `InMemoryRedisGatewayClient` fast-path):** Atomic `SET idem:{merchant_id}:{key} ... NX EX 30` (`IN_PROGRESS`), upgraded to `EX 86400` (`COMPLETED`) on `2xx`/`402`/`422`, or deleted (`DEL`) on `5xx`. Canonical request hash = `SHA-256(METHOD + ":" + PATH + ":" + sortedCanonicalJson)`. When `REDIS_URL` is unset on Windows, `InMemoryRedisGatewayClient` preserves exact semantics locally.
   - **Tier 2 (`core` Postgres durable store):** `INSERT INTO idempotency_keys ... ON CONFLICT DO NOTHING` inside Tx 1, finalized in Tx 2, and deleted on `404`/`409`/`503`/`5xx` so callers can retry safely. Cache flushes (`FLUSHALL` / `flushAll()`) or unavailability degrade cleanly to Tier 2 without duplicate charges.
2. **Versioned Status Cache (`GET /v1/payments/{id}`):**
   - `gateway` collapses concurrent cache misses via single-flight and writes Redis via `versioned_cache_set.lua` (or equivalent atomic version check in `InMemoryRedisGatewayClient`), which compares `incoming_version >= current_version` atomically and rejects stale writes. On `201` from `POST /v1/payments/{id}/refunds`, `gateway` invalidates `pay:v1:{merchantId}:{paymentId}` so subsequent `GET` requests reflect the updated refund state.

## Consequences
- **Positive:** Survives Redis wipes (`FLUSHALL`) and Redis outages with 100% financial correctness; eliminates stale-cache overwrite races.
- **Negative:** Requires propagating `version` and `X-Request-Hash` between `gateway` and `core`.
