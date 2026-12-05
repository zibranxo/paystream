export type PaymentStatus =
  | 'CREATED'
  | 'PENDING_ACQUIRER'
  | 'AUTHORIZED'
  | 'FAILED'
  | 'CAPTURED'
  | 'VOIDED'
  | 'EXPIRED'
  | 'PARTIALLY_REFUNDED'
  | 'REFUNDED';

export type CaptureMethod = 'AUTOMATIC' | 'MANUAL';

export type MagicToken =
  | 'tok_approve'
  | 'tok_decline_funds'
  | 'tok_decline_generic'
  | 'tok_slow_3s'
  | 'tok_timeout_before'
  | 'tok_timeout_after'
  | 'tok_error_500'
  | 'tok_flaky_30';

export interface ErrorEnvelope {
  error: {
    type: string;
    code: string;
    message: string;
    request_id: string;
  };
}

export interface CreatePaymentRequest {
  order_reference: string;
  amount_minor: number;
  currency: string;
  capture_method: CaptureMethod;
  payment_token: string;
  metadata?: Record<string, unknown>;
}

export interface CapturePaymentRequest {
  amount_minor?: number;
}

export interface RefundPaymentRequest {
  amount_minor: number;
  reason?: string;
}

export interface PaymentResponse {
  id: string;
  merchant_id: string;
  order_reference: string;
  amount_minor: number;
  captured_minor: number;
  refunded_minor: number;
  currency: string;
  capture_method: CaptureMethod;
  status: PaymentStatus;
  acquirer_ref: string;
  failure_code?: string | null;
  failure_message?: string | null;
  metadata?: Record<string, unknown>;
  version: number;
  created_at: string;
  updated_at: string;
}

export interface RefundResponse {
  id: string;
  payment_id: string;
  merchant_id: string;
  amount_minor: number;
  currency: string;
  status: 'PENDING' | 'SUCCEEDED' | 'FAILED';
  acquirer_ref: string;
  reason?: string | null;
  created_at: string;
}

export interface PaymentListResponse {
  data: PaymentResponse[];
  next_cursor?: string | null;
  has_more: boolean;
}

export interface PaymentEventResponse {
  id: number;
  payment_id: string;
  from_status?: string | null;
  to_status: string;
  actor: string;
  reason?: string | null;
  request_id?: string | null;
  created_at: string;
}

export type LedgerAccountType = 'ASSET' | 'LIABILITY' | 'REVENUE' | 'EXPENSE';
export type LedgerDirection = 'D' | 'C';
export type LedgerTxnKind =
  | 'CAPTURE'
  | 'REFUND'
  | 'ACQUIRER_SETTLEMENT'
  | 'MERCHANT_PAYOUT'
  | 'RECON_ADJUSTMENT';

export interface LedgerEntryDto {
  id: number;
  txn_id: string;
  account_code: string;
  account_type: LedgerAccountType;
  direction: LedgerDirection;
  amount_minor: number;
  currency: string;
  created_at: string;
}

export interface LedgerTxnDto {
  id: string;
  payment_id?: string | null;
  settlement_id?: string | null;
  kind: LedgerTxnKind;
  idempotency_ref: string;
  description?: string | null;
  created_at: string;
  entries: LedgerEntryDto[];
}

export interface SettlementDateRequest {
  settlement_date: string;
}

export interface SettlementDto {
  id: string;
  merchant_id: string;
  settlement_date: string;
  currency: string;
  gross_capture_minor: number;
  refund_minor: number;
  fee_minor: number;
  net_payout_minor: number;
  status: 'CREATED' | 'PROCESSING' | 'PAID' | 'FAILED';
  created_at: string;
  paid_at?: string | null;
}

export interface ReconRunDto {
  id: string;
  settlement_date: string;
  status: 'RUNNING' | 'COMPLETED' | 'FAILED';
  total_internal_rows: number;
  total_acquirer_rows: number;
  matched_count: number;
  break_count: number;
  started_at: string;
  completed_at?: string | null;
}

export type ReconBreakType =
  | 'MISSING_AT_ACQUIRER'
  | 'MISSING_INTERNALLY'
  | 'AMOUNT_MISMATCH'
  | 'DUPLICATE'
  | 'TIMING_DIFFERENCE'
  | 'FEE_MISMATCH';

export type ReconBreakStatus = 'OPEN' | 'INVESTIGATING' | 'RESOLVED' | 'WRITTEN_OFF';

export interface ReconBreakDto {
  id: string;
  recon_run_id: string;
  settlement_date: string;
  acquirer_ref?: string | null;
  payment_id?: string | null;
  break_type: ReconBreakType;
  internal_amount_minor?: number | null;
  acquirer_amount_minor?: number | null;
  internal_fee_minor?: number | null;
  acquirer_fee_minor?: number | null;
  status: ReconBreakStatus;
  resolution_note?: string | null;
  adjustment_txn_id?: string | null;
  created_at: string;
  resolved_at?: string | null;
}

export interface ResolveBreakRequest {
  status: 'RESOLVED' | 'WRITTEN_OFF';
  resolution_note?: string;
  create_adjustment?: boolean;
  adjustment_amount_minor?: number;
  currency?: string;
}

export interface CreateWebhookEndpointRequest {
  url: string;
  secret_current: string;
  secret_previous?: string;
}

export interface WebhookEndpointDto {
  id: string;
  merchant_id: string;
  url: string;
  enabled: boolean;
  consecutive_failures: number;
  created_at: string;
}

export type WebhookDeliveryStatus = 'PENDING' | 'DELIVERED' | 'RETRYING' | 'DEAD_LETTERED';

export interface WebhookDeliveryDto {
  id: string;
  outbox_event_id: number;
  endpoint_id: string;
  merchant_id: string;
  event_type: string;
  payload: Record<string, unknown>;
  status: WebhookDeliveryStatus;
  attempts: number;
  last_http_status?: number | null;
  last_error?: string | null;
  next_attempt_at: string;
  delivered_at?: string | null;
  created_at: string;
}

export interface ChaosConfigRequest {
  extraLatencyMs?: number;
  error5xxRate?: number;
  dropResponseRate?: number;
}

export interface IdempotencyStormProgress {
  total: number;
  completed: number;
  succeeded: number;
  replayed: number;
  in_flight_409: number;
  errors: number;
  uniquePaymentIds: string[];
  idempotencyKey: string;
}

export interface DevTelemetryDto {
  circuit_breaker_state: 'CLOSED' | 'OPEN' | 'HALF_OPEN' | 'UNKNOWN';
  ledger_imbalance_minor: number;
  outbox_lag_seconds: number;
  cache_hits: number;
  cache_misses: number;
  cache_hit_ratio_pct: number;
}
