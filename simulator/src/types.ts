export type CaptureMethod = 'AUTOMATIC' | 'MANUAL';

export type TxStatus = 'APPROVED' | 'DECLINED' | 'CAPTURED' | 'VOIDED';

export type BreakType =
  | 'MISSING_AT_ACQUIRER'
  | 'MISSING_INTERNALLY'
  | 'AMOUNT_MISMATCH'
  | 'DUPLICATE'
  | 'TIMING_DIFFERENCE'
  | 'FEE_MISMATCH'
  | 'MISSING_IN_ACQUIRER'
  | 'MISSING_IN_LEDGER'
  | 'DUPLICATE_SETTLEMENT'
  | 'ORPHAN_REFUND'
  | 'STALE_PENDING';

export type BreakAlias =
  | 'DROP_REF'
  | 'ADD_PHANTOM'
  | 'ALTER_AMOUNT'
  | 'DUPLICATE_ROW'
  | 'SHIFT_DATE'
  | 'ALTER_FEE';

export interface BreakInjector {
  type: BreakType | BreakAlias;
  date?: string;
  acquirer_ref?: string;
  amount_minor?: number;
  fee_minor?: number;
  delta_minor?: number;
  currency?: string;
  tx_type?: 'CAPTURE' | 'REFUND';
  settled_at?: string;
}

export interface ChaosConfig {
  extraLatencyMs: number;
  error5xxRate: number;
  dropResponseRate: number;
  flakySeed?: number;
  timeoutBeforeMs: number;
  timeoutAfterMs: number;
  slow2000Ms: number;
  slow8000Ms: number;
  breakInjectors: BreakInjector[];
}

export interface SimulatorTimings {
  slow2000Ms?: number;
  slow8000Ms?: number;
  timeoutBeforeMs?: number;
  timeoutAfterMs?: number;
}

export interface AuthorizeRequest {
  acquirer_ref: string;
  amount_minor: number;
  currency: string;
  payment_token: string;
  capture_method?: CaptureMethod;
  fee_bps?: number;
}

export interface RefundRecord {
  refund_ref: string;
  acquirer_ref: string;
  amount_minor: number;
  currency: string;
  status: 'SUCCEEDED' | 'DECLINED';
  decline_code: string | null;
  refunded_at: string;
}

export interface StoredTransaction {
  acquirer_ref: string;
  amount_minor: number;
  captured_minor: number;
  refunded_minor: number;
  fee_bps: number;
  currency: string;
  payment_token: string;
  capture_method: CaptureMethod;
  status: TxStatus;
  decline_code: string | null;
  decline_message: string | null;
  charge_count: number;
  created_at: string;
  captured_at: string | null;
  voided_at: string | null;
  refunds: RefundRecord[];
}

export interface SettlementCsvRow {
  acquirer_ref: string;
  type: 'CAPTURE' | 'REFUND' | 'STALE_PENDING';
  amount_minor: number;
  currency: string;
  fee_minor: number;
  settled_at: string;
}
