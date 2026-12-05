# PayStream Windows-Native Performance Benchmark Results

> **Strict Empiricism Notice:** Every latency, throughput, error rate, cache hit ratio, and query execution plan below was empirically measured on this Windows host against local PostgreSQL 17, C++20 `paystream_core.exe`, Node.js 22 `gateway`, and Node.js 22 `simulator`. Zero numbers are extrapolated or fabricated.

---

## 1. Host Environment & Tooling

| Component | Observed Configuration / Version |
| :--- | :--- |
| **OS** | Microsoft Windows 11 Home Single Language (`10.0.26300`) |
| **CPU** | AMD Ryzen 7 7840HS w/ Radeon 780M Graphics (8 cores / 16 logical threads) |
| **RAM** | 15.29 GiB |
| **Database** | PostgreSQL `17.6` (`postgresql-x64-17`, default `shared_buffers = 128MB`, `pg_stat_statements` enabled) |
| **Core Service** | C++20 `paystream_core.exe` compiled with MSYS2 `g++.exe` `14.2.0` (`-DCMAKE_BUILD_TYPE=Release`, `httplib` 64-thread pool) |
| **Gateway & Simulator** | Node.js `v22.11.0` (Express + Zod + `InMemoryRedisGatewayClient` when `REDIS_URL` unset) |
| **Load Driver** | `loadtest/bench_driver.mjs` (Windows-native open-model `constant-arrival-rate` via Node 22 `fetch`, zero coordinated omission) |

---

## 2. Skewed Dataset Seeder (`loadtest/seed.sql`)

To keep local Windows PG17 seeding + `VACUUM ANALYZE` + Step 0/Step 1 index rebuilds well under 60 seconds (inserting `2,000,000` `payments` rows alone took `121.69s` on default `128MB` `shared_buffers`), `loadtest/seed.sql` seeds **500,000 `payments`** and **500,000 `payment_events`** (`1,000,000` rows total) while preserving the exact Pareto/Zipf merchant skew across 500 merchants:

- **Top 5 merchants (`40%` of volume):** Merchant 1 (`Alpha Commerce`) holds **20% (`100,000` rows)**; Merchants 2–5 hold **5% (`25,000` rows)** each.
- **Long tail (`60%` of volume):** Merchants 6–500 share the remaining 60% (`~606` rows each).
- **Status mix:** `75% CAPTURED`, `10% AUTHORIZED`, `5% FAILED`, `5% REFUNDED`, `5% VOIDED`.
- **Measured seed timing (`psql -f loadtest/seed.sql`):**
  - `INSERT 0 500000` (`payments`): **`30.382 s`**
  - `INSERT 0 500000` (`payment_events`): **`14.153 s`**
  - `VACUUM ANALYZE payments` + `VACUUM ANALYZE payment_events`: **`0.607 s`** + **`0.291 s`**
  - Total end-to-end seed time: **`45.96 s`**

> A dedicated benchmark API key (`sk_test_bench`, `rate_limit_rps = 100000`, `burst_capacity = 100000`) is provisioned for Merchant 1 in `seed.sql` so gateway edge rate-limiting does not distort latency measurements, while `sk_test_m01` (`50 rps / 100 burst`) and `sk_test_m02` (`20 rps / 40 burst`) remain untouched.

---

## 3. Open-Model 4-Step Optimization Ladder (`200 req/s`)

**Workload mix (70 / 25 / 5):**
- **70%** `GET /v1/payments/{id}` (sampled across a 200-ID working set of Merchant 1 `CAPTURED` payments)
- **25%** `GET /v1/payments?status=CAPTURED&limit=50`
- **5%** `POST /v1/payments` (`MANUAL`, `tok_approve`)

**Schedule:** Open-model `constant-arrival-rate` at **`200 req/s`** (`10 s` warmup = 2,000 requests, followed by **`30 s` measurement = 6,000 requests** per step; `maxInFlight = 1500`, `requestTimeout = 10,000 ms`).

| Step | Configuration | Achieved rps | p50 (ms) | p95 (ms) | p99 (ms) | Mean (ms) | Error % | Cache Hit % |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **0: Baseline** | `V003` only (`V004` dropped), `DB_POOL_SIZE=10`, cache OFF | `150.38` | `6021.92` | `10011.38` | `10025.36` | `5763.18` | `75.300%` | `0.00%` |
| **1: Covering + Keyset** | `V004` indexes + Keyset pagination, `DB_POOL_SIZE=10`, cache OFF | `199.95` | `3.37` | `10.16` | `22.46` | `4.48` | `0.000%` | `0.00%` |
| **2: Pool Tuned** | `V004` + Keyset + `DB_POOL_SIZE=32`, cache OFF | `199.90` | `3.29` | `9.68` | `22.04` | `4.32` | `0.000%` | `0.00%` |
| **3: Versioned Cache** | `V004` + Keyset + `DB_POOL_SIZE=32` + Versioned Gateway Cache | `199.88` | `1.60` | `10.08` | `22.84` | `3.30` | `0.000%` | `100.00%` |

### Per-Endpoint Breakdown (`p50 / p95 / p99 ms` during 30s measurement)

| Step | `GET /v1/payments/{id}` (70%) | `GET /v1/payments` (25%) | `POST /v1/payments` (5%) |
| :--- | :--- | :--- | :--- |
| **0: Baseline** | `6057.26 / 10006.94 / 10023.28` | `3032.90 / 10015.52 / 10027.04` | `10001.04 / 10019.47 / 10027.03` |
| **1: Covering + Keyset** | `2.96 / 4.82 / 6.82` | `5.35 / 8.45 / 10.92` | `15.24 / 25.11 / 26.58` |
| **2: Pool Tuned** | `2.86 / 4.83 / 7.28` | `5.03 / 8.29 / 11.73` | `13.27 / 24.20 / 27.90` |
| **3: Versioned Cache** | `1.38 / 2.55 / 3.80` | `5.20 / 8.84 / 13.18` | `13.26 / 24.78 / 27.13` |

### Key Empirical Findings

1. **Step 0 Collapse Without `V004` Covering Indexes:** Under open-model `200 req/s` (`50` list queries/s), each unindexed `V003` list query scanned all `~100,000` rows of Merchant 1 (`165.924–210.233 ms` PG execution), saturating the `10`-connection pool (`50 * 0.21 s ≈ 10.5` active connections), causing severe queueing (`p50 = 6021.92 ms`), `2968` HTTP `503`s, `1434` 10-second timeouts, and `115` overload drops (`75.3%` error rate).
2. **Step 1 (`V004` + Keyset) Eliminates Queueing Collapse:** Adding `idx_payments_merchant_status_cover` reduced list execution time by **>100x** in Postgres (`165.924 ms -> 1.607 ms` for page 1; `157.805 ms -> 1.292 ms` at offset 5000), dropping overall `p50` from **`6021.92 ms` -> `3.37 ms`**, `p99` from **`10025.36 ms` -> `22.46 ms`**, and errors from **`75.3%` -> `0.000%`**.
3. **Step 2 (`DB_POOL_SIZE=32`) Smooths Warmup & Read Tails:** Increasing `DB_POOL_SIZE` from `10` to `32` reduced warmup tail latency (`p99: 116.03 ms -> 76.77 ms`) and lowered steady-state `p95` (`10.16 ms -> 9.68 ms`). At `200 rps` with `1–3 ms` queries, concurrency sits well below 10 connections, so the primary gain is burst absorption during warmup/JIT.
4. **Step 3 (Versioned Gateway Cache) Halves `GET /v1/payments/{id}` Latency:** Enabling `InMemoryRedisGatewayClient` (`evalVersionedCacheSet` + single-flight) achieved **`90.00%`** cache hit rate during the 10s warmup and **`100.00%`** (`4200 / 4200`) during the 30s measurement window, cutting `GET /v1/payments/{id}` **`p50` by 51.8%** (`2.86 ms -> 1.38 ms`) and **`p99` by 47.9%** (`7.28 ms -> 3.80 ms`), and dropping overall workload `p50` from `3.29 ms` to **`1.60 ms`**.

---

## 4. `OFFSET 5000` vs. Keyset Cursor Micro-Benchmark (`25 req/s`, `10 s`)

To isolate pagination cost without Step 0's `200 req/s` queue backlog, `core-api`'s `/internal/v1/payments` endpoint was measured at `25 req/s` (`250` requests) with `BENCH_BASELINE_OFFSET=true` (`V003`, `OFFSET 5000`) vs. `V004` Keyset cursor at row `5,000`:

| Mode | Achieved rps | Error % | p50 (ms) | p95 (ms) | p99 (ms) | Mean (ms) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **`OFFSET 5000` (`V003`, `step0_offset_micro.json`)** | `24.24` | `0.000%` | `337.70` | `503.94` | `575.72` | `355.87` |
| **Keyset Cursor (`V004`, `step1_covering_keyset_summary.json`)** | `25.09` | `0.000%` | `3.77` | `5.66` | `9.79` | `3.97` |

- **Speedup:** Keyset cursor + `V004` reduced `p50` by **`89.5x`** (`337.70 ms -> 3.77 ms`) and `p99` by **`58.8x`** (`575.72 ms -> 9.79 ms`).

---

## 5. `EXPLAIN (ANALYZE, BUFFERS)` Comparison

Raw plans are archived in `loadtest/results/step0_baseline_explain.txt`, `step1_covering_keyset_explain.txt`, `step2_pool_tuned_explain.txt`, and `step3_versioned_cache_explain.txt`.

| Query | Step 0 (`V003` Only) Plan & Buffers | Step 1/2/3 (`V004` + `VACUUM ANALYZE`) Plan & Buffers | PG Execution Delta (Step 0 -> Step 1) |
| :--- | :--- | :--- | :--- |
| **List `OFFSET 5000`** | `Parallel Bitmap Heap Scan` (`idx_payments_merchant_basic`) + `Sort` (`top-N heapsort Memory: 4097kB`; `Worker 0: external merge Disk: 5792kB`, `Worker 1: external merge Disk: 5112kB`), `shared hit=7810, temp read=969 written=1367` | `Index Scan` (`idx_payments_merchant_status_cover`) + `Incremental Sort` (`Peak Memory: 41kB`), `shared hit=559` (Step 1/2/3) | **`210.233 ms -> 19.701 ms`** (`10.7x`; Step 2: `17.755 ms`, Step 3: `25.808 ms`) |
| **List Keyset at Row 5,000** | `Parallel Bitmap Heap Scan` (`idx_payments_merchant_basic`) + `Sort`, `shared hit=7810` | `Index Scan` (`idx_payments_merchant_status_cover`) + `Incremental Sort`, `shared hit=17 read=1` (Step 1) / `shared hit=18` (Step 2/3) | **`157.805 ms -> 1.292 ms`** (**`122.1x`**; Step 2: `1.860 ms`, Step 3: `1.230 ms`) |
| **List Keyset Page 1** | `Parallel Bitmap Heap Scan` (`idx_payments_merchant_basic`) + `Sort`, `shared hit=7810` | `Index Scan` (`idx_payments_merchant_status_cover`) + `Incremental Sort`, `shared hit=19` (Step 1/2/3) | **`165.924 ms -> 1.607 ms`** (**`103.3x`**; Step 2: `1.172 ms`, Step 3: `1.477 ms`) |
| **`GET /v1/payments/{id}`** | `Index Scan using payments_pkey`, `shared hit=1 read=3` | `Index Scan using payments_pkey`, `shared hit=4` (Step 1/2/3) | `1.760 ms -> 1.084 ms` (Step 2: `1.657 ms`, Step 3: `1.245 ms`) |

> **Query Plan Observation:** Initially, `PaymentRepository::kPaymentColumns` projected columns outside `V004`'s `INCLUDE` list and sorted by the un-qualified `id::text` output alias, causing an `Index Scan` + `Incremental Sort` (`1.172–1.860 ms`). After extending `V004`'s `INCLUDE` list (`capture_method`, `acquirer_ref`, `updated_at`), projecting `kPaymentListColumns` (`p.*` covered columns only), and qualifying `ORDER BY p.created_at DESC, p.id DESC`, PostgreSQL executes a pure **`Index Only Scan using idx_payments_merchant_status_cover on payments p`** with **zero `Incremental Sort`** (`Execution Time: 1.320 ms`, `Buffers: shared read=12` on the 500k-payment seeded dataset).

---

## 6. Archived Raw Artifacts

- `loadtest/seed.sql`
- `loadtest/bench_driver.mjs`
- `loadtest/results/step0_baseline_summary.json` & `step0_baseline_explain.txt`
- `loadtest/results/step0_offset_micro.json`
- `loadtest/results/step1_covering_keyset_summary.json` & `step1_covering_keyset_explain.txt`
- `loadtest/results/step2_pool_tuned_summary.json` & `step2_pool_tuned_explain.txt`
- `loadtest/results/step3_versioned_cache_summary.json` & `step3_versioned_cache_explain.txt`
