# ADR-005: Transactional Outbox and SSRF-Guarded Webhooks

- **Status:** Accepted
- **Date:** 2026-12-04

## Context
Publishing webhooks directly inside or after payment handlers introduces dual-write drift (state committed without notification, or notification sent before rollback). Additionally, merchant-supplied webhook URLs pose Server-Side Request Forgery (SSRF) risks against internal services and cloud metadata endpoints. Earlier drafts also included Redis Streams between the outbox and webhook workers, adding operational complexity.

## Decision
1. Eliminate Redis Streams. Write `outbox_events` inside the exact same PostgreSQL transaction as every significant payment state transition (`OutboxPort`).
2. Run `OutboxRelayJob` and `WebhookDispatcherJob` inside `core` (`--mode worker`) using `FOR UPDATE SKIP LOCKED` and committed leases before HTTP delivery.
3. Sign raw JSON bodies with `PayStream-Signature: t=<unix_seconds>,v1=<hex_hmac_sha256>` over `t + "." + raw_json_body`, supporting dual-secret rotation (`secret_current` and `secret_previous`) and a 300-second replay window using OpenSSL `HMAC(EVP_sha256(), ...)` and constant-time `CRYPTO_memcmp`.
4. Enforce `SsrfGuard::validateAndResolve(url)` immediately before every HTTP connect: allow `http`/`https` only, resolve DNS via WinSock `getaddrinfo`, block loopback/private/link-local (`169.254.0.0/16`, `fe80::/10`)/CGNAT (`100.64.0.0/10`)/multicast/`0.0.0.0`/IPv4-mapped IPv6 (`::ffff:*`) (unless explicitly allowlisted via `WEBHOOK_ALLOW_HOSTS`), disable HTTP redirects, and connect directly to the validated IP with explicit `Host`/SNI.
5. Apply exponential backoff with jitter (`[10s, 30s, 2m, 10m, 30m]`, configurable in test profile), dead-letter after 5 failures, auto-disable endpoint after 20 consecutive failures, and provide `POST /v1/webhook-deliveries/{id}/replay`.

## Consequences
- **Positive:** At-least-once webhook delivery guaranteed without dual-write drift or external broker overhead; pre-connect SSRF protection prevents DNS-rebinding and redirect bypasses.
- **Negative:** Receivers must deduplicate deliveries by `event.id`.
