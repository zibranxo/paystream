# ADR-006: Non-Refundable Platform Processing Fees and Ledger-Driven Settlement

- **Status:** Accepted
- **Date:** 2026-12-04

## Context
Draft documents did not specify whether PayStream refunds platform processing fees when a merchant issues a partial or full refund, and some drafts placed `SETTLED` directly inside `payments.status` (which breaks when a settled payment is later refunded).

## Decision
1. **Non-Refundable Fees:** Platform fees are calculated exclusively in C++ `MoneyMath::calculateFee(int64_t amountMinor, int32_t feeBps)` using `__int128` exact integer `HALF_EVEN` rounding at capture time (`D ACQUIRER_RECEIVABLE`, `C MERCHANT_PAYABLE`, `C PLATFORM_FEES`). Customer refunds reverse only the gross refund amount (`D MERCHANT_PAYABLE`, `C ACQUIRER_RECEIVABLE`); platform fees are not refunded.
2. **Decoupled Settlement Lifecycle:** `payments.status` never contains `SETTLED`. `SettlementService` queries unsettled `CAPTURE` and `REFUND` `ledger_txns`, groups by `(merchant_id, currency)` in isolated transactions, records `ACQUIRER_SETTLEMENT` (`D PLATFORM_BANK_CASH`, `C ACQUIRER_RECEIVABLE`), and executes `MERCHANT_PAYOUT` (`D LIABILITY:MERCHANT_PAYABLE`, `C ASSET:PLATFORM_BANK_CASH`) only when `net_payout_minor > 0` (carrying negative balances forward automatically).

## Consequences
- **Positive:** Accounting equation `Assets = Liabilities + Revenue` holds at every point in time; T+1 settlement and T+N refunds compose cleanly without corrupting payment FSM state.
- **Negative:** Merchants with refunds exceeding new captures carry a negative payable balance until subsequent captures offset it.
