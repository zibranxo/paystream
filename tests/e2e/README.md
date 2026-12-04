# PayStream Black-Box E2E Verification Suite

Self-contained Node.js 22 ESM black-box acceptance harness (`tests/e2e/verify_all.mjs`) exercising the live polyglot stack (`PG17` -> C++ `core-api` & `core-worker` -> Node `gateway` -> Node `simulator`).

## Prerequisites

- Local PostgreSQL 17 running (`./scripts/pg-local.ps1 -Action start`)
- Stack running on default ports (`./scripts/start-stack.ps1`):
  - `simulator` on `:4001`
  - `core-api` on `:8080`
  - `core-worker` on `:8081`
  - `gateway` on `:3000`
- For live local webhook delivery & replay alongside SSRF blocking: start `core-worker` with `WEBHOOK_ALLOW_HOSTS=localhost` so `http://localhost:<port>/webhook` is permitted for the local Node receiver while `http://127.0.0.1:9999/ssrf` and `http://169.254.169.254/latest` remain blocked by `SsrfGuard` (`last_error = 'ssrf_blocked'`, 0 outbound TCP connections).

## Run

```powershell
node --check tests/e2e/verify_all.mjs
node tests/e2e/verify_all.mjs
```

## Environment Overrides

- `GATEWAY_URL` (default `http://127.0.0.1:3000`)
- `CORE_API_URL` (default `http://127.0.0.1:8080`)
- `CORE_WORKER_URL` (default `http://127.0.0.1:8081`)
- `SIMULATOR_URL` (default `http://127.0.0.1:4001`)
- `DATABASE_URL` (default `postgresql://paystream:paystream@127.0.0.1:5432/paystream`)
- `PSQL_PATH` (optional path to `psql.exe`)
- `CB_OPEN_WAIT_SEC` (default `15`), `CB_HALF_OPEN_CALLS` (default `5`)
- `E2E_WEBHOOK_RECEIVER_URL` (optional override for local webhook receiver URL)
