# PayStream — Coding Agent Step-by-Step Implementation Spec

> **Instructions for Coding Agent:** Execute these phases strictly in order (**Phase 0 → Phase 7**). Do not skip ahead. At the end of each phase, run the specified Verification Gate commands and fix all failures before proceeding. Follow all guardrails in `specs/00_ARCHITECTURE_REVIEW_AND_MASTER_PLAN.md` and exact schemas/contracts in `specs/01_DATA_MODEL_LEDGER_AND_CONTRACTS.md`.

---

## Phase 0: Monorepo Skeleton, Infrastructure & Seeded Dev Environment

### Objectives
Stand up the full local topology (`PostgreSQL 16`, `Redis 7`, `simulator`, `core-api`, `core-worker`, `gateway`, `prometheus`, `grafana`) with health checks, Flyway baseline migrations, and GitHub Actions CI.

### Tasks
1. **Scaffold Monorepo** matching the exact folder layout in `00_ARCHITECTURE_REVIEW_AND_MASTER_PLAN.md`.
2. **Create `docker-compose.yml`:**
   * `postgres:16-alpine` (with healthcheck `pg_isready`, mounted init volume, `shared_preload_libraries=pg_stat_statements`).
   * `redis:7-alpine` (with healthcheck `redis-cli ping`).
   * `simulator` (Node 20, port `4001`), `core-api` (Java 21, port `8080`, `SPRING_PROFILES_ACTIVE=api`), `core-worker` (Java 21, same image, `SPRING_PROFILES_ACTIVE=worker`), `gateway` (Node 20, port `3000`), `dashboard` (Vite/Nginx, port `5173`), `prometheus` (`9090`), `grafana` (`3001`).
3. **Add Flyway Migrations (`core/src/main/resources/db/migration/`):**
   * `V001__core_schema.sql`, `V002__ledger_invariants_and_immutability.sql`, `V003__baseline_indexes.sql` verbatim from `01_DATA_MODEL_LEDGER_AND_CONTRACTS.md`.
   * `V005__dev_seed.sql` (loaded only in `dev`/`local` profile via Flyway locations) seeding 2 test merchants:
     * Merchant 1 (`Alpha Commerce`, `fee_bps = 200`, API key `sk_test_m01_alpha_secret_12345`, `rate_limit_rps = 50`, `burst_capacity = 100`).
     * Merchant 2 (`Beta Retail`, `fee_bps = 250`, API key `sk_test_m02_beta_secret_67890`, `rate_limit_rps = 20`, `burst_capacity = 40`).
     * Pre-provision the 4 `ledger_accounts` for each merchant in `INR` and `USD`.
4. **Health Endpoints:** Expose `/healthz` (process up) and `/readyz` (verifies Postgres/Redis connectivity) on `gateway`, `core-api`, and `simulator`.
5. **Create `Makefile`** with targets: `up`, `down`, `test`, `test-int`, `seed`, `bench`.
6. **Create `.github/workflows/ci.yml`** running lint, unit tests, and Testcontainers integration tests.

### Verification Gate (Phase 0)
* `docker compose up -d --build` exits `0` and `/readyz` returns `200` on `gateway`, `core-api`, and `simulator`.
* Flyway migrations apply cleanly with zero errors.

---

## Phase 1: Deterministic Chaos Acquirer Simulator & Core Payment FSM

### Objectives
Build the deterministic `simulator` and the Java `core` payment lifecycle (`authorize`, `capture`, `void`, `get`, `list`, `events`) with strict database-backed concurrency control.

### Tasks
1. **Build `simulator` (`Node.js + TypeScript + Express`):**
   * Endpoints:
     * `POST /sim/authorize` — accepts `{ acquirer_ref, amount_minor, currency, payment_token }`. Must be **idempotent on `acquirer_ref`** (return stored result if already seen; increment an internal `charge_count` counter per `acquirer_ref` exposed via `GET /sim/stats/{ref}` so tests can assert `charge_count === 1`!).
     * `POST /sim/capture`, `POST /sim/void`, `POST /sim/refund` — idempotent on `acquirer_ref`.
     * `GET /sim/authorizations/:ref` — returns `{ status: 'APPROVED' | 'DECLINED' | 'NOT_FOUND', amount_minor, currency }` for the PayStream inquiry worker.
     * `POST /sim/chaos` — updates in-memory chaos config `{ extraLatencyMs, error5xxRate, dropResponseRate }`.
   * Implement exact **Magic Token Routing Table**:
     * `tok_approve`: 50ms latency, `200 APPROVED`
     * `tok_decline_funds`: `200 DECLINED` (`insufficient_funds`)
     * `tok_decline_generic`: `200 DECLINED` (`do_not_honor`)
     * `tok_slow_3s`: sleep 3000ms, then `200 APPROVED`
     * `tok_timeout_before`: never record charge, hang 15s (forces client timeout)
     * `tok_timeout_after`: **record `APPROVED` in store**, then destroy socket / hang 15s without responding (simulates lost response after successful charge!)
     * `tok_error_500`: return `500 Internal Server Error`
     * `tok_flaky_30`: 30% `500`, 70% `200 APPROVED`
2. **Build Core Domain (`core/src/main/java/com/paystream/`):**
   * `MoneyMath.java`: pure utility validating `amountMinor > 0`, matching currencies, and `calculateFee(long amountMinor, int feeBps)` using `BigDecimal` + `RoundingMode.HALF_EVEN`.
   * `UuidV7.java`: RFC 9562 time-ordered UUID generator.
   * `PaymentStateMachine.java`: explicit `Map<PaymentStatus, Set<PaymentStatus>>` enforcing the exact transition matrix from `01_DATA_MODEL_LEDGER_AND_CONTRACTS.md`.
3. **Implement Core Payment Service (Recovery-Point Pattern — CRITICAL):**
   * Use `TransactionTemplate` (NOT method-level `@Transactional`!) in `PaymentService.createPayment()`:
     * **Tx 1:** Insert `payments` (`status = PENDING_ACQUIRER`, pre-generated `acquirer_ref = "acq_" + UuidV7.next()`) + insert `payment_events (null -> PENDING_ACQUIRER)`. Commit!
     * **Outside Tx:** Call `simulator` `POST /sim/authorize` passing `acquirer_ref`.
     * **Tx 2:** Conditional `UPDATE payments SET status = ..., version = version + 1 WHERE id = :id AND status = 'PENDING_ACQUIRER'`, insert `payment_events`. (If `capture_method == AUTOMATIC`, transition directly to `CAPTURED` and set `captured_minor = amount_minor` in Tx 2.)
   * Implement `capture(paymentId, amountMinor)` and `voidPayment(paymentId)` using atomic conditional SQL `UPDATE`s (`WHERE id = :id AND merchant_id = :merchantId AND status = 'AUTHORIZED'`).
   * Implement `GET /internal/v1/payments/{id}`, `GET /internal/v1/payments` (keyset cursor pagination), and `GET /internal/v1/payments/{id}/events`.
   * Enable Java 21 virtual threads (`spring.threads.virtual.enabled=true`).

### Anti-Patterns to Avoid in Phase 1
* Do NOT wrap `acquirerClient.authorize(...)` inside `@Transactional`.
* Do NOT read-modify-write `payments.status` in memory without `WHERE status = :expected` in SQL.

### Verification Gate (Phase 1)
* Unit tests for `PaymentStateMachine` (all legal + illegal pairs) and `MoneyMath` (including jqwik property test: splitting and re-summing any amount never loses a minor unit).
* Testcontainers integration test: **50 concurrent capture threads** on one `AUTHORIZED` payment -> assert **exact 1 `200 OK`** and **49 `409 invalid_state_transition`**.

---

## Phase 2: Double-Entry Ledger & Concurrency-Safe Refunds

### Objectives
Wire the immutable double-entry ledger into `capture` and `refund` flows, enforce balanced commits at the database layer, and guarantee concurrent partial refunds can never overspend a capture.

### Tasks
1. **Build `LedgerService` & `LedgerRepository`:**
   * `postTransaction(LedgerTxnRequest req)` MUST run inside the caller's active `TransactionTemplate` (`Propagation.MANDATORY` so ledger postings can never commit detached from the payment state update!).
   * Pre-validate in Java: `entries.size() >= 2`, single currency, `sum(D) == sum(C)`.
   * Insert `ledger_txns` with deterministic `idempotency_ref` (`capture:<payment_id>`, `refund:<refund_id>`) and batch-insert `ledger_entries`.
   * Rely on `trg_enforce_balanced_ledger_txn` as the non-bypassable database backstop.
2. **Integrate Ledger into `capture` (and `AUTOMATIC` capture in `createPayment`):**
   * In the same DB transaction as transitioning to `CAPTURED`:
     * Compute `fee = MoneyMath.calculateFee(capturedMinor, merchant.feeBps)`.
     * Post `CAPTURE` ledger transaction:
       * `D ASSET:ACQUIRER_RECEIVABLE:{ccy} : capturedMinor`
       * `C LIABILITY:MERCHANT_PAYABLE:{m}:{ccy} : capturedMinor - fee`
       * `C REVENUE:PLATFORM_FEES:{ccy} : fee` (omit fee line if `fee == 0`).
3. **Implement `POST /internal/v1/payments/{id}/refunds`:**
   * Validate `amount_minor > 0`.
   * Execute atomic conditional SQL update on `payments`:
     ```sql
     UPDATE payments
        SET refunded_minor = refunded_minor + :refundAmt,
            status = CASE
                WHEN refunded_minor + :refundAmt = captured_minor THEN 'REFUNDED'
                ELSE 'PARTIALLY_REFUNDED'
            END,
            version = version + 1,
            updated_at = now()
      WHERE id = :paymentId
        AND merchant_id = :merchantId
        AND status IN ('CAPTURED', 'PARTIALLY_REFUNDED')
        AND refunded_minor + :refundAmt <= captured_minor
     RETURNING *;
     ```
   * In the same DB transaction: insert `refunds` row, insert `payment_events`, and post `REFUND` ledger transaction (`D MERCHANT_PAYABLE`, `C ACQUIRER_RECEIVABLE`).
   * Note: Call `simulator` `POST /sim/refund` cleanly (for simplicity in refund flow, reserve `refunds` row with status `PENDING` + reserve `refunded_minor` in Tx 1, call simulator outside Tx, mark `SUCCEEDED` + post ledger in Tx 2; on hard acquirer reject, release reservation).
4. **Implement `GET /internal/v1/payments/{id}/ledger`** and a scheduled `LedgerBalanceAuditJob` (in `worker` profile) exposing Prometheus gauge `paystream_ledger_imbalance_minor` (computed across all `ledger_entries`, must always be `0`).

### Verification Gate (Phase 2)
* Testcontainers test: attempting to insert an unbalanced `ledger_txn` via raw SQL fails at `COMMIT` with the trigger exception.
* Testcontainers test: attempting `UPDATE` or `DELETE` on `ledger_entries` fails with the immutability trigger exception.
* **Concurrency test:** 100 parallel threads each refund `1` minor unit against a `50`-unit capture -> assert **exactly 50 succeed**, **50 fail with `422 amount_exceeds_limit`**, `refunded_minor == 50`, `status == REFUNDED`, and global ledger imbalance is `0`.
* **Property-based test (jqwik):** Execute random sequences of authorize, capture, void, and partial refunds -> assert `SUM(D) == SUM(C)` across every transaction and across the entire ledger.

---

## Phase 3: Node.js API Gateway, Two-Tier Idempotency & Atomic Rate Limiting

### Objectives
Build the production-grade Edge Gateway in Node.js + TypeScript with API key authentication, Zod validation, atomic Redis Lua rate limiting, two-tier idempotency (Redis fast-path + Postgres durable store), and versioned payment status caching.

### Tasks
1. **Middleware Pipeline Order (Strictly Enforced in `gateway/src/app.ts`):**
   1. `requestIdAndTraceMiddleware` (generate `X-Request-Id`, extract/create W3C `traceparent`).
   2. `apiKeyAuthMiddleware` (parse `Authorization: Bearer <token>`, compute SHA-256 hash, resolve merchant + rate limits from in-memory TTL cache backed by `core` internal lookup).
   3. `rateLimitMiddleware` (execute `token_bucket.lua` in Redis; set `X-RateLimit-Limit` and `X-RateLimit-Remaining`; return `429` with `Retry-After` if denied). **Redis Fallback:** If Redis throws a connection error, fall back to a local in-process token bucket (50% capacity) and log a warning—never crash requests!
   4. `zodValidationMiddleware` (strict schema validation per route; reject floats with `Number.isInteger()`).
   5. `idempotencyMiddleware` (on all `POST` mutating routes).
2. **Two-Tier Idempotency Implementation:**
   * **Canonical Payload Hash:** Recursively sort JSON object keys, serialize cleanly, compute `SHA-256(METHOD + ":" + PATH + ":" + canonicalJson)`.
   * **Tier 1 (Gateway Redis Fast-Path):**
     * Atomically run `SET idem:{m}:{k} '{"state":"IN_PROGRESS","hash":"<h>"}' NX EX 30`.
     * If `SET` returns `null` (already exists): `GET` value:
       * If `hash !== reqHash` -> return `422 idempotency_key_reuse`.
       * If `state === 'IN_PROGRESS'` -> return `409 idempotency_in_progress` with `Retry-After: 1`.
       * If `state === 'COMPLETED'` -> return stored `status` and `body` with header `X-Idempotent-Replay: true`.
     * Forward request to `core` with `X-Idempotency-Key` and `X-Request-Hash`.
     * On response from `core`: if `2xx` or deterministic `402`/`422`, overwrite Redis key with `{state: "COMPLETED", hash, status, body}` and TTL `86400s`. If `5xx`, delete the Redis `IN_PROGRESS` key so clients can retry.
   * **Tier 2 (Core Postgres Durable Store):**
     * Inside Tx 1 in `core`, execute `INSERT INTO idempotency_keys (...) ON CONFLICT (merchant_id, idempotency_key) DO NOTHING`.
     * If conflict occurred, query existing row:
       * If `request_hash != incomingHash` -> return `422 idempotency_key_reuse`.
       * If `state == 'COMPLETED'` -> return saved `response_status` and `response_body` with `X-Idempotent-Replay: true`.
       * If `state == 'IN_PROGRESS'` and `locked_until > now()` -> return `409 idempotency_in_progress`.
     * In Tx 2, update `idempotency_keys SET state = 'COMPLETED', response_status = ..., response_body = ...`.
3. **Versioned Status Cache (`GET /v1/payments/{id}`):**
   * On `GET`, check Redis `HGETALL pay:v1:{merchant}:{id}`. Hit -> return cached JSON.
   * Miss -> collapse concurrent misses per key with an in-process single-flight `Map<string, Promise<...>>`, fetch from `core`, then write to Redis using `versioned_cache_set.lua` (refuses to overwrite a newer `version`!).
   * On any mutating response (`capture`, `void`, `refund`) passing through `gateway`, immediately update Redis via `versioned_cache_set.lua` using the returned payment's new `version`.

### Verification Gate (Phase 3)
* **Idempotency Storm Test:** 100 parallel identical `POST /v1/payments` requests -> assert **exact 1 row in `payments`**, `simulator` `charge_count === 1`, and all successful responses return the identical `payment_id`.
* **Payload Mismatch Test:** Reuse key with different `amount_minor` -> assert `422 idempotency_key_reuse`.
* **Redis Wipe Resilience Test:** Flush Redis (`FLUSHALL`) mid-run and replay an already-completed idempotency key -> assert `core` returns the exact stored response from Postgres with **zero duplicate charges**.
* **Rate Limit Concurrency Test:** 100 parallel requests against a key with `burst_capacity = 20` -> assert **at most 20 admitted** and the rest get `429` with `Retry-After`.
* **Stale Cache Overwrite Test:** Interleave a slow `version=1` cache fill after a `version=2` write -> assert `version=2` survives in Redis.

---

## Phase 4: Resilience4j Acquirer Client & Ambiguous Timeout Recovery

### Objectives
Harden `core` against slow, flaky, and silently dropping acquirers using Resilience4j and an asynchronous status-inquiry worker.

### Tasks
1. **Configure Resilience4j on `AcquirerClient` (`core/src/main/resources/application.yml`):**
   * **TimeLimiter:** `timeoutDuration: 1500ms`, `cancelRunningFuture: true`.
   * **Bulkhead (Semaphore):** `maxConcurrentCalls: 50`, `maxWaitDuration: 100ms` (prevents acquirer stalls from starving status/refund traffic).
   * **CircuitBreaker:** `slidingWindowType: COUNT_BASED`, `slidingWindowSize: 20`, `minimumNumberOfCalls: 10`, `failureRateThreshold: 50`, `slowCallDurationThreshold: 1200ms`, `slowCallRateThreshold: 60`, `waitDurationInOpenState: 15s`, `permittedNumberOfCallsInHalfOpenState: 5`.
   * **Retry:** `maxAttempts: 3`, `waitDuration: 150ms`, `enableExponentialBackoff: true`, `exponentialBackoffMultiplier: 2`, `enableRandomizedWait: true` (jitter!).
   * **CRITICAL Retry Predicate:** Retry ONLY on `ConnectException` or HTTP `502/503/504`! **NEVER retry on `SocketTimeoutException` / `ReadTimeoutException` or `4xx` declines!**
2. **Ambiguous Timeout Handling (`tok_timeout_after` / `tok_timeout_before`):**
   * When `acquirerClient.authorize` throws a read timeout or `TimeoutException`:
     * Do NOT mark `FAILED`!
     * Keep `payments.status = 'PENDING_ACQUIRER'`, set `next_inquiry_at = now() + interval '5 seconds'`.
     * Finalize `idempotency_keys` with HTTP `202 Accepted` and the `PENDING_ACQUIRER` payment payload.
   * When CircuitBreaker is `OPEN` (`CallNotPermittedException`):
     * Transition payment to `FAILED` (`acquirer_unavailable`), do NOT cache in idempotency store, return `503 Service Unavailable` with `Retry-After: 15`.
3. **Build `PendingAcquirerInquiryJob` (in `worker` profile):**
   * Runs every 2 seconds (configurable).
   * Claims due rows with:
     ```sql
     SELECT * FROM payments
      WHERE status = 'PENDING_ACQUIRER'
        AND next_inquiry_at <= now()
      ORDER BY next_inquiry_at ASC
      LIMIT 50
        FOR UPDATE SKIP LOCKED
     ```
   * Calls `simulator` `GET /sim/authorizations/{acquirer_ref}` outside any DB transaction!
   * Resolution:
     * If `APPROVED` -> transition `PENDING_ACQUIRER -> AUTHORIZED` (or `CAPTURED` + ledger if `AUTOMATIC`) + write `outbox_events`.
     * If `DECLINED` -> transition `PENDING_ACQUIRER -> FAILED` + write `outbox_events`.
     * If `NOT_FOUND` -> increment `inquiry_attempts`; if `inquiry_attempts >= 5`, transition to `FAILED` (`acquirer_timeout_unresolved`), else reschedule `next_inquiry_at` with exponential backoff (`5s, 15s, 45s, 2m, 5m`).

### Verification Gate (Phase 4)
* **`tok_timeout_after` Test:** `POST /v1/payments` returns `202 PENDING_ACQUIRER`. Within 10s, inquiry worker resolves payment to `AUTHORIZED`, `simulator` `charge_count === 1` (never double-charged!).
* **Circuit Breaker Test:** Send 15 calls with `tok_error_500` -> assert breaker trips to `OPEN` and subsequent calls fail fast with `503` in `< 20ms`. Wait for half-open window, switch to `tok_approve` -> assert breaker recovers to `CLOSED`.

---

## Phase 5: Transactional Outbox & Secure Webhook Dispatcher

### Objectives
Eliminate dual-write failures with a transactional outbox and build a hardened webhook dispatcher with HMAC-SHA256 signing, replay protection, SSRF blocking, backoff retries, and manual replay.

### Tasks
1. **Outbox Writes:** Ensure every terminal/significant state transition (`payment.authorized`, `payment.captured`, `payment.failed`, `payment.voided`, `payment.refunded`) inserts a row into `outbox_events` inside the **same DB transaction** as the `payments` update.
2. **Build `OutboxRelayJob` (`worker` profile):**
   * Every 1 second, run in a transaction:
     * `SELECT * FROM outbox_events WHERE published_at IS NULL ORDER BY id ASC LIMIT 100 FOR UPDATE SKIP LOCKED`.
     * For each event, look up enabled `webhook_endpoints` for `event.merchant_id`.
     * Insert rows into `webhook_deliveries` (`ON CONFLICT (outbox_event_id, endpoint_id) DO NOTHING`).
     * Update `outbox_events SET published_at = now() WHERE id = ANY(:ids)`.
3. **Build `WebhookDispatcherJob` (`worker` profile):**
   * Claims due `webhook_deliveries` (`WHERE status IN ('PENDING', 'RETRYING') AND next_attempt_at <= now() FOR UPDATE SKIP LOCKED LIMIT 50`), updates status/lease, commits Tx before HTTP delivery.
   * Runs `SsrfGuard.validateAndResolve(endpoint.url)` (rejects private/loopback/link-local IPs post-DNS; disables HTTP redirects).
   * Signs raw JSON payload using `HmacSigner` (`PayStream-Signature: t=<unix>,v1=<hex>`).
   * Sends HTTP `POST` with 5-second timeout.
   * On `2xx`: mark `DELIVERED`, reset `webhook_endpoints.consecutive_failures = 0`.
   * On error/timeout: increment `attempts`, compute jittered backoff, mark `RETRYING` (or `DEAD_LETTERED` after 5 attempts). Increment `consecutive_failures` and auto-disable endpoint at 20.
4. **Replay Endpoint:** `POST /v1/webhook-deliveries/{id}/replay` resets `status = 'PENDING'`, `attempts = 0`, `next_attempt_at = now()`.

### Verification Gate (Phase 5)
* **Crash / Duplicate Delivery Test:** Simulate crash after HTTP send before marking `DELIVERED` -> assert redelivery occurs with identical `event.id` (at-least-once).
* **Signature & Replay Test:** Verify HMAC signature helper accepts valid headers, rejects tampered bodies, and rejects timestamps older than 5 minutes.
* **SSRF Test:** Register `http://169.254.169.254/latest/meta-data/` and `http://127.0.0.1:8080/healthz` -> assert delivery is blocked with `ssrf_blocked` error and zero outbound socket connection is made.

---

## Phase 6: Ledger-Driven T+1 Settlement & 3-Way Reconciliation Engine

### Objectives
Compute merchant payouts strictly from immutable ledger entries and reconcile internal records against acquirer settlement CSV files with deterministic break classification.

### Tasks
1. **Simulator Settlement File & Break Seeder (`simulator/src/settlement.ts`):**
   * `GET /sim/settlements/:date.csv` generates CSV with columns: `acquirer_ref,type,amount_minor,currency,fee_minor,settled_at` for all captured/refunded simulator transactions on `:date`.
   * `POST /sim/settlements/seed-breaks` accepts break injection directives for `:date`: `DROP_REF` (creates `MISSING_AT_ACQUIRER`), `ADD_PHANTOM` (`MISSING_INTERNALLY`), `ALTER_AMOUNT` (`AMOUNT_MISMATCH`), `DUPLICATE_ROW` (`DUPLICATE`), `SHIFT_DATE` (`TIMING_DIFFERENCE`), `ALTER_FEE` (`FEE_MISMATCH`).
2. **Build `SettlementService` (`core`):**
   * Triggered via `POST /v1/settlements/run` (or nightly scheduler).
   * For each merchant (each merchant runs in its **own isolated DB transaction** so one failure never blocks others):
     * Query all unsettled `ledger_txns` (`kind IN ('CAPTURE', 'REFUND')`) for `merchant_id` up to `settlement_date` cutoff that are NOT yet referenced in `settlement_items`.
     * Compute net payable strictly from `ledger_entries` on `LIABILITY:MERCHANT_PAYABLE:{m}:{ccy}` (`SUM(C) - SUM(D)`).
     * If `net_payout_minor <= 0`: skip (negative balance carries forward automatically!).
     * Insert `settlements` row (`ON CONFLICT (merchant_id, settlement_date, currency) DO NOTHING` -> guarantees idempotency!).
     * Insert `settlement_items` linking every covered `ledger_txn_id`.
     * Post `MERCHANT_PAYOUT` ledger transaction (`D MERCHANT_PAYABLE`, `C PLATFORM_BANK_CASH`) with `idempotency_ref = "payout:" + settlement.id`.
     * Mark `settlements.status = 'PAID'`, `paid_at = now()`.
3. **Build `ReconciliationService` (`core`):**
   * Fetches CSV from `simulator` (`GET /sim/settlements/{date}.csv`).
   * Loads all internal `CAPTURE` and `REFUND` transactions for `settlement_date` (joined with `payments` and ledger fees).
   * **Matching Ladder:**
     1. Detect duplicates in CSV (`acquirer_ref` + `type` appearing $>1$ time -> `DUPLICATE`).
     2. Exact match on `(acquirer_ref, type)`:
        * If `amount_minor` differs -> `AMOUNT_MISMATCH`.
        * Else if `fee_minor` differs -> `FEE_MISMATCH`.
        * Else if `settled_date != expected_date` -> `TIMING_DIFFERENCE`.
        * Else -> `MATCHED`.
     3. Unmatched internal rows -> check adjacent $\pm 1$ day before flagging `MISSING_AT_ACQUIRER`.
     4. Unmatched acquirer rows -> flag `MISSING_INTERNALLY`.
   * Persist `recon_runs` and `recon_breaks` using `ON CONFLICT DO NOTHING` so rerunning reconciliation for the same date is 100% idempotent.
   * Implement `POST /v1/reconciliation/breaks/{id}/resolve`: updates status to `RESOLVED`/`WRITTEN_OFF` and optionally posts a balanced `RECON_ADJUSTMENT` ledger transaction.

### Verification Gate (Phase 6)
* **Settlement Idempotency Test:** Run settlement twice for the same date -> assert exact 1 `settlements` row and exact 1 `MERCHANT_PAYOUT` ledger txn.
* **Recon All-6-Breaks Test:** Seed all 6 break types in `simulator`, run reconciliation -> assert all 6 breaks are found and classified accurately; rerun -> assert break count stays identical (zero duplicates).

---

## Phase 7: Operational React Cockpit, Observability & Benchmarks

### Objectives
Deliver a crisp, high-signal Merchant & Operations Dashboard, wire Prometheus/Grafana + OpenTelemetry tracing, and execute the reproducible k6 optimization ladder.

### Tasks
1. **React Dashboard (`dashboard/` — React 18 + TS + Vite + Tailwind + TanStack Query + Recharts):**
   * **Payments Explorer:** Keyset-paginated table (Next/Prev cursor), filters by status & payment ID, "Simulate Payment" modal (pick magic token, amount, auto/manual capture, and an optional "Fire 10x Duplicate Idempotency Storm" button!).
   * **Payment Audit Drawer:** Opens on row click. Displays **FSM Event Timeline side-by-side with Balanced Double-Entry Ledger Entries** (clearly highlighting `SUM(Debit) == SUM(Credit)`), plus contextual **Capture**, **Void**, and **Refund** buttons (generating fresh client-side `Idempotency-Key`s).
   * **Settlements & Reconciliation Page:** Trigger Settlement / Run Reconciliation buttons, payout breakdown cards, and a Reconciliation Breaks queue with Break Type badges and a "Resolve / Write Off" action.
   * **Webhooks Console:** Register endpoint, view delivery log (`DELIVERED` / `RETRYING` / `DEAD_LETTERED`), inspect signature & HTTP response, and click **Replay**.
   * **Resilience & Chaos Panel:** Interactive sliders calling `POST /v1/dev/chaos` (Latency ms, 5xx Rate %, Drop Response Rate %) beside live charts of **Circuit Breaker State**, TPS, and p95 latency.
2. **Observability (`ops/`):**
   * Wire OpenTelemetry W3C `traceparent` propagation (`gateway` -> `core` -> `simulator`).
   * Export Prometheus metrics from `gateway` (`prom-client`) and `core` (Micrometer + Resilience4j metrics).
   * Provision 1 clean Grafana dashboard (`ops/grafana/provisioning/dashboards/paystream.json`) showing: Request Rate, Error Rate, p50/p95/p99 Latency, Circuit Breaker State, Redis Cache Hit Ratio, Outbox Lag, and **Ledger Imbalance Gauge**.
3. **Execute Performance Benchmark Ladder** (defined in full detail in `03_VERIFICATION_BENCHMARKS_AND_CHAOS_SPEC.md`) and commit raw results + `EXPLAIN (ANALYZE, BUFFERS)` outputs to `docs/benchmarks/`.

### Verification Gate (Phase 7)
* End-to-end smoke flow works via both `curl` and the React Dashboard (`docker compose up` -> authorize -> capture -> partial refund -> inspect ledger -> webhook replay -> settlement -> recon).
* All 14 invariant tests in `03_VERIFICATION_BENCHMARKS_AND_CHAOS_SPEC.md` pass in CI.
* Benchmark report table in `docs/benchmarks/RESULTS.md` is populated with real measured numbers (no placeholders).