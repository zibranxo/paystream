# PayStream — Fault-Tolerant Payment Gateway & Ledger Platform

PayStream is an engineering capability showcase demonstrating distributed-systems, payments, and database invariants across a disciplined polyglot architecture:

- **`gateway` (Node.js 22 + TypeScript + Express + Zod + `ioredis`)**: Edge authentication (`Bearer sk_test_...`), strict integer schema validation, Redis Lua token-bucket rate limiting (with in-process fallback when Redis is unavailable), two-tier idempotency fast-path, versioned `GET /v1/payments/{id}` cache-aside with single-flight, and Dashboard BFF proxy.
- **`core` (Java 23 Virtual Threads + Spring Boot 3.4 + `JdbcClient` + Flyway + Resilience4j)**: Runs as two profiles from one artifact:
  - `api`: Payment Finite State Machine, Recovery-Point two-transaction acquirer orchestration, durable PostgreSQL idempotency, double-entry ledger, and Resilience4j circuit breaker / bulkhead / retry client.
  - `worker`: Ambiguous-timeout inquiry poller (`FOR UPDATE SKIP LOCKED`), transactional outbox relay + HMAC-SHA256 SSRF-guarded webhook dispatcher, T+1 ledger-driven settlement engine, 3-way reconciliation engine, and continuous ledger balance auditor.
- **`simulator` (Node.js 22 + TypeScript)**: Deterministic magic-token chaos acquirer (`tok_approve`, `tok_timeout_after`, `tok_error_500`, etc.), idempotent authorization/capture/refund ledger, runtime chaos injection, and T+1 settlement CSV generator with 6 break injectors.
- **`dashboard` (React 18 + TypeScript + Vite + Tailwind + TanStack Query + Recharts)**: Operational cockpit with keyset-paginated Payments Explorer, side-by-side FSM & Double-Entry Ledger Audit Drawer, Settlements & Reconciliation Break Resolver, Webhooks Console, and live Chaos & Resilience Panel.

---

## Core Engineering Invariants

1. **No Floating-Point Money:** All amounts are `BIGINT` minor units paired with `CHAR(3)` ISO-4217 currencies; platform fee math runs exclusively in Java `MoneyMath` using `BigDecimal` (`RoundingMode.HALF_EVEN`), with non-refundable fees (ADR-006).
2. **No JPA / Hibernate:** Explicit parameterized SQL via Spring `JdbcClient` and versioned Flyway migrations (`V001`–`V005`).
3. **Recovery-Point Pattern (Never Hold DB Transactions Across Network I/O):** Tx 1 commits `PENDING_ACQUIRER` (or refund reservation), the acquirer HTTP call runs outside any DB transaction, and Tx 2 applies conditional `UPDATE ... WHERE status = :expected AND version = :version` (ADR-002).
4. **Database-Enforced Accounting Invariants:** Deferred trigger `trg_enforce_balanced_ledger_txn` rejects unbalanced or mixed-currency ledger transactions at `COMMIT`, and `BEFORE UPDATE OR DELETE` triggers enforce append-only immutability on `ledger_entries` and `payment_events` (ADR-003).
5. **Time-Ordered Keys:** RFC 9562 UUIDv7 (`UuidV7.next()`) for B-tree insert locality across `payments`, `refunds`, `ledger_txns`, `settlements`, `recon_runs`, `recon_breaks`, and `webhook_deliveries`.
6. **Two-Tier Idempotency & Redis Resilience:** Redis accelerates edge rate limiting, idempotency, and versioned status caching (`versioned_cache_set.lua`); PostgreSQL `idempotency_keys` and `gateway` in-process fallback preserve 100% financial correctness even if Redis is wiped or offline (ADR-004).

---

## Windows-Native Quickstart

PayStream runs natively on **Windows** (PowerShell 5.1+ / `pwsh`) using local PostgreSQL 17, JDK 23, Gradle 9.0.0 Wrapper, and Node.js 22.

### Prerequisites
- **PostgreSQL 17** (`C:\Program Files\PostgreSQL\17\bin`)
- **JDK 23** (`C:\Program Files\Java\jdk-23`)
- **Node.js 22+ & npm**

### 1. Start Local PostgreSQL 17 Cluster
```powershell
.\scripts\pg-local.ps1 -Action start
```
This initializes an unprivileged PostgreSQL 17 cluster in `%LOCALAPPDATA%\paystream\pgdata` (`port=5432`, user/db `paystream` + `paystream_test`, `pg_stat_statements` enabled).

### 2. Build & Verify Core (Gradle 9.0.0 Wrapper)
```powershell
.\core\gradlew.bat -p core testClasses bootJar
```

### 3. Start Stack & Run Smoke Test
```powershell
.\scripts\start-stack.ps1
.\scripts\smoke-test.ps1
.\scripts\stop-stack.ps1
```

### Seeded Test Merchants (`V005__dev_seed.sql`)
- **Merchant 1 (`Alpha Commerce`, `fee_bps = 200`):** `Bearer sk_test_m01_alpha_secret_12345`
- **Merchant 2 (`Beta Retail`, `fee_bps = 250`):** `Bearer sk_test_m02_beta_secret_67890`

---

## Documentation & Specifications

- Authoritative Specifications: `specs/00_ARCHITECTURE_REVIEW_AND_MASTER_PLAN.md` – `specs/03_VERIFICATION_BENCHMARKS_AND_CHAOS_SPEC.md`
- Architecture Decision Records: `docs/adr/ADR-001` – `ADR-006`
- OpenAPI 3.1 Contract: `docs/api/openapi.yaml`
- Docker & CI Reference: `docker-compose.yml`, `Makefile`, `.github/workflows/ci.yml`
