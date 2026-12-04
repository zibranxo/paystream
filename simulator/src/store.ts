import type {
  AuthorizeRequest,
  CaptureMethod,
  RefundRecord,
  StoredTransaction,
} from './types.js';

export interface AuthorizeStoreResult {
  replay: boolean;
  transaction: StoredTransaction;
}

export interface CaptureStoreResult {
  ok: true;
  replay: boolean;
  transaction: StoredTransaction;
}

export interface StoreErrorResult {
  ok: false;
  httpStatus: 404 | 409 | 422;
  errorCode: string;
  message: string;
}

export interface RefundStoreResult {
  ok: true;
  replay: boolean;
  refund: RefundRecord;
  transaction: StoredTransaction;
}

export class SimulatorStore {
  private readonly transactions = new Map<string, StoredTransaction>();
  private readonly refundByIdempotencyKey = new Map<string, RefundRecord>();
  private readonly now: () => Date;

  constructor(now?: () => Date) {
    this.now = now ?? (() => new Date());
  }

  private cloneTx(tx: StoredTransaction): StoredTransaction {
    return {
      ...tx,
      refunds: tx.refunds.map((r) => ({ ...r })),
    };
  }

  getTransaction(acquirerRef: string): StoredTransaction | null {
    const tx = this.transactions.get(acquirerRef);
    return tx ? this.cloneTx(tx) : null;
  }

  getAllTransactions(): StoredTransaction[] {
    return Array.from(this.transactions.values(), (tx) => this.cloneTx(tx));
  }

  recordApproved(req: AuthorizeRequest): AuthorizeStoreResult {
    const existing = this.transactions.get(req.acquirer_ref);
    if (existing) {
      return { replay: true, transaction: this.cloneTx(existing) };
    }

    const captureMethod: CaptureMethod = req.capture_method ?? 'MANUAL';
    const nowIso = this.now().toISOString();
    const isAutoCapture = captureMethod === 'AUTOMATIC';

    const tx: StoredTransaction = {
      acquirer_ref: req.acquirer_ref,
      amount_minor: req.amount_minor,
      captured_minor: isAutoCapture ? req.amount_minor : 0,
      refunded_minor: 0,
      fee_bps: req.fee_bps ?? 200,
      currency: req.currency,
      payment_token: req.payment_token,
      capture_method: captureMethod,
      status: isAutoCapture ? 'CAPTURED' : 'APPROVED',
      decline_code: null,
      decline_message: null,
      charge_count: 1,
      created_at: nowIso,
      captured_at: isAutoCapture ? nowIso : null,
      voided_at: null,
      refunds: [],
    };

    this.transactions.set(req.acquirer_ref, tx);
    return { replay: false, transaction: this.cloneTx(tx) };
  }

  recordDeclined(
    req: AuthorizeRequest,
    declineCode: string,
    declineMessage: string,
  ): AuthorizeStoreResult {
    const existing = this.transactions.get(req.acquirer_ref);
    if (existing) {
      return { replay: true, transaction: this.cloneTx(existing) };
    }

    const captureMethod: CaptureMethod = req.capture_method ?? 'MANUAL';
    const nowIso = this.now().toISOString();

    const tx: StoredTransaction = {
      acquirer_ref: req.acquirer_ref,
      amount_minor: req.amount_minor,
      captured_minor: 0,
      refunded_minor: 0,
      fee_bps: req.fee_bps ?? 200,
      currency: req.currency,
      payment_token: req.payment_token,
      capture_method: captureMethod,
      status: 'DECLINED',
      decline_code: declineCode,
      decline_message: declineMessage,
      charge_count: 0,
      created_at: nowIso,
      captured_at: null,
      voided_at: null,
      refunds: [],
    };

    this.transactions.set(req.acquirer_ref, tx);
    return { replay: false, transaction: this.cloneTx(tx) };
  }

  capture(acquirerRef: string, amountMinor?: number, feeBps?: number): CaptureStoreResult | StoreErrorResult {
    const tx = this.transactions.get(acquirerRef);
    if (!tx) {
      return {
        ok: false,
        httpStatus: 404,
        errorCode: 'not_found',
        message: `Transaction ${acquirerRef} not found`,
      };
    }

    if (tx.status === 'CAPTURED') {
      if (amountMinor !== undefined && amountMinor !== tx.captured_minor) {
        return {
          ok: false,
          httpStatus: 409,
          errorCode: 'capture_amount_mismatch',
          message: `Transaction ${acquirerRef} already captured for ${tx.captured_minor}`,
        };
      }
      return { ok: true, replay: true, transaction: this.cloneTx(tx) };
    }

    if (tx.status !== 'APPROVED') {
      return {
        ok: false,
        httpStatus: 409,
        errorCode: 'invalid_state',
        message: `Cannot capture transaction in status ${tx.status}`,
      };
    }

    const targetAmt = amountMinor ?? tx.amount_minor;
    if (!Number.isInteger(targetAmt) || targetAmt <= 0 || targetAmt > tx.amount_minor) {
      return {
        ok: false,
        httpStatus: 422,
        errorCode: 'amount_exceeds_limit',
        message: `Capture amount ${targetAmt} must be between 1 and ${tx.amount_minor}`,
      };
    }

    tx.status = 'CAPTURED';
    tx.captured_minor = targetAmt;
    if (feeBps !== undefined) {
      tx.fee_bps = feeBps;
    }
    tx.captured_at = this.now().toISOString();

    return { ok: true, replay: false, transaction: this.cloneTx(tx) };
  }

  void(acquirerRef: string): CaptureStoreResult | StoreErrorResult {
    const tx = this.transactions.get(acquirerRef);
    if (!tx) {
      return {
        ok: false,
        httpStatus: 404,
        errorCode: 'not_found',
        message: `Transaction ${acquirerRef} not found`,
      };
    }

    if (tx.status === 'VOIDED') {
      return { ok: true, replay: true, transaction: this.cloneTx(tx) };
    }

    if (tx.status !== 'APPROVED') {
      return {
        ok: false,
        httpStatus: 409,
        errorCode: 'invalid_state',
        message: `Cannot void transaction in status ${tx.status}`,
      };
    }

    tx.status = 'VOIDED';
    tx.voided_at = this.now().toISOString();

    return { ok: true, replay: false, transaction: this.cloneTx(tx) };
  }

  getExistingRefund(acquirerRef: string, refundRef?: string): RefundRecord | null {
    const key = this.refundIdempotencyKey(acquirerRef, refundRef);
    const existing = this.refundByIdempotencyKey.get(key);
    return existing ? { ...existing } : null;
  }

  validateRefundEligible(
    acquirerRef: string,
    amountMinor: number,
    currency: string,
    refundRef?: string,
  ):
    | { ok: true; replay: true; refund: RefundRecord; transaction: StoredTransaction }
    | { ok: true; replay: false; transaction: StoredTransaction }
    | StoreErrorResult {
    const tx = this.transactions.get(acquirerRef);
    if (!tx) {
      return {
        ok: false,
        httpStatus: 404,
        errorCode: 'not_found',
        message: `Transaction ${acquirerRef} not found`,
      };
    }

    const existing = this.getExistingRefund(acquirerRef, refundRef);
    if (existing) {
      if (existing.amount_minor !== amountMinor || existing.currency !== currency) {
        return {
          ok: false,
          httpStatus: 422,
          errorCode: 'idempotency_key_reuse',
          message: `Refund ${existing.refund_ref} already exists with different amount/currency`,
        };
      }
      return {
        ok: true,
        replay: true,
        refund: existing,
        transaction: this.cloneTx(tx),
      };
    }

    if (tx.status !== 'CAPTURED') {
      return {
        ok: false,
        httpStatus: 409,
        errorCode: 'invalid_state',
        message: `Cannot refund transaction in status ${tx.status}`,
      };
    }

    if (currency !== tx.currency) {
      return {
        ok: false,
        httpStatus: 422,
        errorCode: 'currency_mismatch',
        message: `Refund currency ${currency} does not match payment currency ${tx.currency}`,
      };
    }

    if (!Number.isInteger(amountMinor) || amountMinor <= 0 || tx.refunded_minor + amountMinor > tx.captured_minor) {
      return {
        ok: false,
        httpStatus: 422,
        errorCode: 'amount_exceeds_limit',
        message: `Refund amount ${amountMinor} exceeds remaining refundable ${tx.captured_minor - tx.refunded_minor}`,
      };
    }

    return { ok: true, replay: false, transaction: this.cloneTx(tx) };
  }

  recordRefundSucceeded(
    acquirerRef: string,
    amountMinor: number,
    currency: string,
    refundRef?: string,
  ): RefundStoreResult | StoreErrorResult {
    const check = this.validateRefundEligible(acquirerRef, amountMinor, currency, refundRef);
    if (!check.ok) return check;
    if (check.replay) {
      return {
        ok: true,
        replay: true,
        refund: check.refund,
        transaction: check.transaction,
      };
    }

    const tx = this.transactions.get(acquirerRef)!;
    const resolvedRefundRef = refundRef ?? `rf_${acquirerRef}_${tx.refunds.length + 1}`;
    const record: RefundRecord = {
      refund_ref: resolvedRefundRef,
      acquirer_ref: acquirerRef,
      amount_minor: amountMinor,
      currency,
      status: 'SUCCEEDED',
      decline_code: null,
      refunded_at: this.now().toISOString(),
    };

    tx.refunded_minor += amountMinor;
    tx.refunds.push(record);
    this.refundByIdempotencyKey.set(this.refundIdempotencyKey(acquirerRef, refundRef), record);

    return {
      ok: true,
      replay: false,
      refund: { ...record },
      transaction: this.cloneTx(tx),
    };
  }

  recordRefundDeclined(
    acquirerRef: string,
    amountMinor: number,
    currency: string,
    declineCode: string,
    refundRef?: string,
  ): RefundStoreResult | StoreErrorResult {
    const check = this.validateRefundEligible(acquirerRef, amountMinor, currency, refundRef);
    if (!check.ok) return check;
    if (check.replay) {
      return {
        ok: true,
        replay: true,
        refund: check.refund,
        transaction: check.transaction,
      };
    }

    const tx = this.transactions.get(acquirerRef)!;
    const resolvedRefundRef = refundRef ?? `rf_${acquirerRef}_${tx.refunds.length + 1}`;
    const record: RefundRecord = {
      refund_ref: resolvedRefundRef,
      acquirer_ref: acquirerRef,
      amount_minor: amountMinor,
      currency,
      status: 'DECLINED',
      decline_code: declineCode,
      refunded_at: this.now().toISOString(),
    };

    this.refundByIdempotencyKey.set(this.refundIdempotencyKey(acquirerRef, refundRef), record);

    return {
      ok: true,
      replay: false,
      refund: { ...record },
      transaction: this.cloneTx(tx),
    };
  }

  private refundIdempotencyKey(acquirerRef: string, refundRef?: string): string {
    return refundRef ? `${acquirerRef}::${refundRef}` : `${acquirerRef}::__default__`;
  }

  getStats(): {
    total_transactions: number;
    total_charges: number;
    total_refunds: number;
    charge_count_by_ref: Record<string, number>;
    status_counts: Record<string, number>;
  } {
    const chargeCountByRef: Record<string, number> = {};
    const statusCounts: Record<string, number> = {
      APPROVED: 0,
      DECLINED: 0,
      CAPTURED: 0,
      VOIDED: 0,
    };
    let totalCharges = 0;
    let totalRefunds = 0;

    for (const tx of this.transactions.values()) {
      chargeCountByRef[tx.acquirer_ref] = tx.charge_count;
      totalCharges += tx.charge_count;
      statusCounts[tx.status] = (statusCounts[tx.status] ?? 0) + 1;
      totalRefunds += tx.refunds.filter((r) => r.status === 'SUCCEEDED').length;
    }

    return {
      total_transactions: this.transactions.size,
      total_charges: totalCharges,
      total_refunds: totalRefunds,
      charge_count_by_ref: chargeCountByRef,
      status_counts: statusCounts,
    };
  }

  reset(): void {
    this.transactions.clear();
    this.refundByIdempotencyKey.clear();
  }
}
