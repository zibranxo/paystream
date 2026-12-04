# PayStream — Senior SDE Architecture Review & Master Plan

> **Purpose:** Consolidate six exploratory drafts into a single, contradiction-free, state-of-the-art specification for **PayStream**. This document explains every architectural decision, catches subtle fintech/distributed-systems traps from the drafts, strips out low-signal feature bloat, and sets hard engineering guardrails for the coding agent.

---

## 1. Senior SDE Critique of the Draft Documents

Reviewing the six input drafts side by side reveals strong instincts alongside **eight subtle engineering traps** that would either corrupt financial invariants, create operational bloat, or cause a coding agent to generate brittle code. Here is the resolution for each:

| # | Trap Identified in Drafts | Why It Breaks in Practice | Final Decision for PayStream |
| :--- | :--- | :--- | :--- |
| **1** | **Partitioning `payments` on `created_at` from Day 1** (`database_schema_benchmarking_strategy.md`) | In PostgreSQL, every `PRIMARY KEY` and `UNIQUE` constraint on a partitioned table must include the partition key. Partitioning forces you to drop `UNIQUE (acquirer_ref)` and breaks simple foreign keys from `payment_events`, `refunds`, and `ledger_txns`. | **Keep `payments` unpartitioned** in the core schema. UUIDv7 + covering/partial indexes handle 10M+ rows cleanly while preserving strict foreign keys and `UNIQUE (acquirer_ref)`. Document partitioning as an isolated scaling tradeoff in an ADR. |
| **2** | **5+ Services + Redis Streams Between Outbox and Webhooks** (`paystream_readme.md`, `gemini_task`) | Adding Redis Streams between a Postgres Outbox table and a separate Node webhook consumer introduces an extra stateful failure mode (stream trimming, consumer-group ACK drift, cross-language schema coupling) with zero throughput benefit at this scale. | **3 backend deployables + 1 frontend.** Keep all Postgres-owning background jobs (Outbox Relay + Webhook Delivery, Acquirer Inquiry, Settlement, Reconciliation) inside the **Java codebase** (runnable via `--spring.profiles.active=worker`). Eliminate Redis Streams entirely. |
| **3** | **Holding a DB Transaction Open Across Acquirer HTTP Calls** (implicit risk in all drafts) | Coding agents routinely annotate `authorize()` with `@Transactional` and call the external acquirer inside it. A 3-second acquirer stall holds a Postgres connection and row locks open, exhausting HikariCP under modest load and causing cascading failure. | **Mandate the Recovery-Point Pattern (2 short DB transactions).** Tx 1 reserves the payment (`PENDING_ACQUIRER`) and idempotency record, then commits. The acquirer HTTP call executes with **no DB transaction open**. Tx 2 finalizes state, ledger, and outbox. |
| **4** | **Conflating `SETTLED` with Payment FSM Status** (`gemini_task`, `deep_dive`) | Putting `SETTLED` inside `payments.status` creates an impossible state model: a `CAPTURED` payment can be settled on T+1 and then `PARTIALLY_REFUNDED` on T+3. Overwriting `status = 'SETTLED'` erases refund state. | **Separate Payment Lifecycle from Settlement.** `payments.status` tracks authorization/capture/refund only. Settlement is derived exclusively from immutable `ledger_txns` and tracked via `settlements` / `settlement_items`. |
| **5** | **Conflicting Ledger Charts of Accounts & Missing Fee Policy** (`README.md` vs. `deep_dive`) | One draft uses `MERCHANT_PENDING` / `MERCHANT_AVAILABLE` / `ACQUIRER_PAYABLE`; another uses `acquirer_receivable` / `merchant_payable` / `bank_cash`. Neither locks down whether platform fees are refunded on partial refunds. | **Lock one minimal, textbook 4-account Chart of Accounts** (`ACQUIRER_RECEIVABLE`, `PLATFORM_BANK_CASH`, `MERCHANT_PAYABLE:{id}`, `PLATFORM_FEES`) with an explicit non-refundable fee policy and a deferred SQL balance trigger. |
| **6** | **JPA / Hibernate on Financial Paths** (implied by generic Spring Boot drafts) | ORM dirty-checking, lazy loading, and opaque SQL hide lock scopes and make conditional `UPDATE ... WHERE` invariants and `EXPLAIN ANALYZE` tuning harder to reason about. | **Ban JPA/Hibernate in `core`.** Use **Spring `JdbcClient` / `NamedParameterJdbcTemplate`** with explicit, parameterized SQL and **Flyway** migrations. |
| **7** | **Pre-claiming "~40% Lower p95 Latency"** (`Grok` draft) | Unmeasured resume claims crumble under senior interview scrutiny, and closed-loop load tests suffer from coordinated omission. | **Measure everything empirically** using an open-model k6 (`constant-arrival-rate`) optimization ladder on a seeded 2M-row skewed dataset, archiving `EXPLAIN (ANALYZE, BUFFERS)` plans before and after each step. |
| **8** | **Feature Bloat in Non-Core Areas** (JWT/RBAC/CSRF auth flows, multi-capture, multi-currency FX) | Building user auth, login screens, and FX engines burns weeks without deepening core fintech or distributed-systems mastery. | **Cut dashboard auth CRUD, FX, multi-capture, Kafka, and Kubernetes.** Pre-seed two test merchants (`sk_test_...`) and focus 100% of engineering depth on correctness, concurrency, resilience, accounting, reconciliation, and database performance. |

---

## 2. Final System Architecture

PayStream uses a disciplined **polyglot split** where every language owns a distinct workload boundary and **no two runtimes share write ownership of the same database tables**:

```mermaid
flowchart LR
    Client["Merchant API Client / k6"] -->|"HTTPS + Bearer sk_test_..."| GW
    UI["React Ops Cockpit"] -->|"REST (BFF)"| GW

    subgraph Edge["Node.js 20 + TypeScript"]
        GW["api-gateway<br/>Auth, Zod Validation,<br/>Lua Rate Limit, Idempotency Fast-Path,<br/>Versioned Status Cache, Dashboard BFF"]
    end

    subgraph FinancialCore["Java 21 + Spring Boot 3 (Explicit SQL / JdbcClient)"]
        CORE["payment-core (profile: api)<br/>Payment FSM, Recovery-Point Auth,<br/>Double-Entry Ledger, Durable Idempotency,<br/>Resilience4j Acquirer Client"]
        WK["payment-core (profile: worker)<br/>Outbox & Webhook Dispatcher,<br/>Ambiguous-Timeout Inquiry Job,<br/>T+1 Settlement & 3-Way Recon Engine"]
    end

    subgraph Chaos["Node.js 20 + TypeScript"]
        SIM["acquirer-simulator<br/>Deterministic Magic Tokens,<br/>Runtime Chaos Injection,<br/>Settlement CSV & Break Seeder"]
    end

    GW <--> REDIS[("Redis 7<br/>Lua Rate Limit,<br/>Idempotency Fast-Path,<br/>Versioned Status Cache")]
    GW -->|"Internal REST + W3C traceparent"| CORE
    CORE <--> PG[("PostgreSQL 16<br/>System of Record:<br/>Payments, Ledger, Idempotency,<br/>Outbox, Settlements, Recon")]
    WK <--> PG
    CORE -->|"Resilience4j CB + Bulkhead + Retry"| SIM
    WK -->|"Inquiry GET / Settlement CSV"| SIM
    WK -->|"HMAC-SHA256 Signed + SSRF-Checked"| HOOK["Merchant Webhook Endpoint"]
```

### Runtime Ownership Boundaries (Strictly Enforced)

| Deployable | Stack | Owns | Explicitly Forbidden From |
| :--- | :--- | :--- | :--- |
| **`gateway`** | Node.js 20, TypeScript, Express, Zod, `ioredis` | API key lookup (cached), request schema validation, Redis Lua token-bucket rate limiter, Redis idempotency fast-path, versioned `GET /v1/payments/{id}` cache-aside, Dashboard BFF proxy | Writing to PostgreSQL directly; doing money/fee arithmetic; calling `simulator` directly |
| **`core` (`api` profile)** | Java 21 (Virtual Threads), Spring Boot 3, Spring `JdbcClient`, Flyway, Resilience4j | Payment FSM, durable idempotency, double-entry ledger, transactional outbox writes, acquirer client, reconciliation/settlement triggers | Calling Redis for correctness decisions (it may only emit best-effort cache invalidations or return `version` so gateway updates safely) |
| **`core` (`worker` profile)** | Same Java 21 artifact, Spring profile `worker` | Outbox relay + signed webhook delivery (with SSRF guard, backoff, DLQ), `PENDING_ACQUIRER` inquiry poller, T+1 settlement batch, 3-way reconciliation engine, ledger balance auditor | Handling synchronous merchant API traffic |
| **`simulator`** | Node.js 20, TypeScript, Express | Magic-token acquirer responses, runtime chaos toggles (`POST /sim/chaos`), idempotent upstream auth store (`GET /sim/authorizations/{ref}`), settlement CSV generator with seeded breaks | Talking to PayStream's Postgres or Redis |
| **`dashboard`** | React 18, TypeScript, Vite, TanStack Query, Tailwind CSS, Recharts | Operational cockpit: live explorer, payment timeline + ledger side-by-side drawer, interactive capture/void/refund/idempotency tester, webhook replay, recon break resolver, live chaos panel | Bypassing `gateway`; doing floating-point currency math |

> **Redis Resilience Principle:** Redis is strictly an **accelerator and edge protector**, never a source of financial truth. If Redis is flushed or killed mid-flight, PayStream MUST remain 100% financially correct (falling back to Postgres durable idempotency and an in-process gateway rate limiter).

---

## 3. Non-Negotiable Engineering Guardrails for the Coding Agent

The coding agent MUST treat every rule below as an invariant. Violating any rule is a build failure:

1. **No Floating-Point Money:** Never use `float`, `double`, `REAL`, `DOUBLE PRECISION`, or JS floating-point math for amounts or fees. Store all money as `BIGINT` in minor units (`amount_minor`, `captured_minor`, `refunded_minor`, `fee_minor`) paired with `CHAR(3)` ISO-4217 currency. All fee math happens exclusively in Java using exact integer/BigDecimal `RoundingMode.HALF_EVEN` inside a single `MoneyMath` utility.
2. **No JPA / Hibernate:** Use Spring `JdbcClient` or `NamedParameterJdbcTemplate` with explicit SQL queries. All schema changes live in Flyway migrations under `core/src/main/resources/db/migration/`.
3. **Never Hold a DB Transaction Across Network I/O:** No `@Transactional` method may call `acquirer-simulator` or deliver outbound webhooks. Always commit the reservation transaction before the HTTP call, then open a fresh short transaction to persist the outcome.
4. **Database Enforces Financial Invariants, Not Just Code:**
   * State transitions use atomic conditional updates (`UPDATE payments SET ... WHERE id = :id AND status = :expected AND version = :version`).
   * Refund ceilings are enforced via conditional SQL (`refunded_minor + :amount <= captured_minor`) AND table `CHECK` constraints.
   * Ledger balance ($\sum \text{Debits} = \sum \text{Credits}$ per transaction) is enforced by a `DEFERRABLE INITIALLY DEFERRED` PostgreSQL constraint trigger AND `REVOKE UPDATE, DELETE` on `ledger_entries`.
5. **Time-Ordered Keys:** Generate all `payments.id`, `refunds.id`, `ledger_txns.id`, `settlements.id`, `recon_runs.id`, and `recon_breaks.id` as **UUIDv7** in Java (using `uuid-creator` or a clean RFC 9562 generator) for B-tree insert locality.
6. **Structured Logging & End-to-End Traceability:** Every service logs JSON with `trace_id`, `request_id`, `merchant_id`, and `payment_id`. Propagate W3C `traceparent` from `gateway` to `core` to `simulator`. Never log API key secrets or webhook signing secrets.
7. **Phase-Gated Verification:** Never advance to the next implementation phase until every automated unit, Testcontainers integration, and invariant test for the current phase passes cleanly.

---

## 4. Target Monorepo Layout

```text
paystream/
├── specs/                                # These 4 specification files
│   ├── 00_ARCHITECTURE_REVIEW_AND_MASTER_PLAN.md
│   ├── 01_DATA_MODEL_LEDGER_AND_CONTRACTS.md
│   ├── 02_AGENT_IMPLEMENTATION_SPEC.md
│   └── 03_VERIFICATION_BENCHMARKS_AND_CHAOS_SPEC.md
├── docs/
│   ├── adr/                              # Architecture Decision Records (ADR-001..008)
│   ├── api/openapi.yaml                  # OpenAPI 3.1 contract
│   └── benchmarks/                       # Archived EXPLAIN ANALYZE plans & k6 outputs
├── gateway/                              # Node.js 20 + TS + Express (Edge & BFF)
│   ├── src/
│   │   ├── config/
│   │   ├── middleware/                   # auth, rateLimit (Lua), idempotency, requestId, errorHandler
│   │   ├── cache/                        # versioned payment status cache + single-flight
│   │   ├── routes/                       # v1 merchant routes + bff dashboard routes
│   │   ├── lua/                          # token_bucket.lua, versioned_cache_set.lua
│   │   └── telemetry/                    # OpenTelemetry + Prometheus metrics
│   ├── tests/
│   └── Dockerfile
├── core/                                 # Java 21 + Spring Boot 3 (api & worker profiles)
│   ├── src/main/java/com/paystream/
│   │   ├── domain/                       # Money, PaymentStatus, StateMachine, FeeCalculator
│   │   ├── idempotency/                  # Durable Postgres idempotency store & payload hasher
│   │   ├── payment/                      # Controller, Service (Tx1/IO/Tx2), Repository
│   │   ├── ledger/                       # LedgerService, LedgerRepository, BalanceAuditJob
│   │   ├── acquirer/                     # Resilience4j client + InquiryJob
│   │   ├── outbox/                       # OutboxRepository, WebhookDispatcher, SsrfGuard, HmacSigner
│   │   ├── settlement/                   # SettlementService, SettlementRepository
│   │   ├── reconciliation/               # ReconService, CsvParser, BreakClassifier
│   │   └── common/                       # UuidV7, ApiExceptionHandler, TraceFilter
│   ├── src/main/resources/
│   │   ├── application.yml
│   │   └── db/migration/                 # Flyway V001..V004
│   ├── src/test/java/com/paystream/      # JUnit 5, jqwik property tests, Testcontainers concurrency tests
│   └── Dockerfile
├── simulator/                            # Node.js 20 + TS (Deterministic Chaos Acquirer)
│   ├── src/
│   │   ├── tokens.ts                     # Magic token routing table
│   │   ├── chaos.ts                      # Runtime fault injection state
│   │   ├── store.ts                      # In-memory idempotent auth/capture/refund ledger
│   │   └── settlement.ts                 # CSV generator + 6 break injectors
│   └── Dockerfile
├── dashboard/                            # React 18 + TS + Vite + Tailwind + TanStack Query + Recharts
│   ├── src/
│   │   ├── api/
│   │   ├── pages/                        # Payments, Settlements, Reconciliation, Webhooks, ChaosHealth
│   │   └── components/                   # PaymentAuditDrawer, LedgerTable, SimulatorModal
│   └── Dockerfile
├── loadtest/
│   ├── seed.sql                          # Fast 2M-row skewed PostgreSQL generator
│   ├── k6/                               # status_read_mix.js, authorize_load.js, idempotency_storm.js
│   └── results/                          # Committed raw benchmark runs
├── ops/
│   ├── prometheus/prometheus.yml
│   ├── prometheus/alerts.yml
│   └── grafana/provisioning/
├── docker-compose.yml                    # Full one-command local stack
├── Makefile                              # make up, make test, make seed, make bench
└── .github/workflows/ci.yml              # Lint, unit, Testcontainers, Docker smoke
```