import {
  CapturePaymentRequest,
  ChaosConfigRequest,
  CreatePaymentRequest,
  CreateWebhookEndpointRequest,
  DevTelemetryDto,
  ErrorEnvelope,
  IdempotencyStormProgress,
  LedgerTxnDto,
  PaymentEventResponse,
  PaymentListResponse,
  PaymentResponse,
  PaymentStatus,
  ReconBreakDto,
  ReconRunDto,
  RefundPaymentRequest,
  RefundResponse,
  ResolveBreakRequest,
  SettlementDateRequest,
  SettlementDto,
  WebhookDeliveryDto,
  WebhookEndpointDto,
} from '../types/api';
import { recordRequestTelemetry } from './telemetry';

export function getGatewayBaseUrl(): string {
  const raw = (import.meta.env?.VITE_GATEWAY_URL as string | undefined) || 'http://localhost:3000';
  return raw.replace(/\/+$/, '');
}

export function generateIdempotencyKey(prefix = 'idem'): string {
  const rand =
    typeof crypto !== 'undefined' && typeof crypto.randomUUID === 'function'
      ? crypto.randomUUID()
      : `${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 10)}`;
  return `${prefix}_${rand}`;
}

export class ApiError extends Error {
  status: number;
  code: string;
  type: string;
  requestId?: string;

  constructor(status: number, message: string, code = 'api_error', type = 'api_error', requestId?: string) {
    super(message);
    this.name = 'ApiError';
    this.status = status;
    this.code = code;
    this.type = type;
    this.requestId = requestId;
  }
}

interface RequestOptions {
  method?: 'GET' | 'POST';
  path: string;
  apiKey?: string;
  body?: unknown;
  idempotencyKey?: string;
}

async function requestJson<T>(opts: RequestOptions): Promise<{
  data: T;
  status: number;
  headers: Headers;
}> {
  const baseUrl = getGatewayBaseUrl();
  const method = opts.method ?? 'GET';
  const url = `${baseUrl}${opts.path}`;
  const headers: Record<string, string> = {};

  if (opts.apiKey) {
    headers['Authorization'] = `Bearer ${opts.apiKey}`;
  }
  if (opts.idempotencyKey) {
    headers['Idempotency-Key'] = opts.idempotencyKey;
  }
  if (opts.body !== undefined) {
    headers['Content-Type'] = 'application/json';
  }

  const startedAt = performance.now();
  let response: Response;
  try {
    response = await fetch(url, {
      method,
      headers,
      body: opts.body !== undefined ? JSON.stringify(opts.body) : undefined,
    });
  } catch (err) {
    const latencyMs = Math.round(performance.now() - startedAt);
    recordRequestTelemetry({
      path: opts.path,
      method,
      status: 0,
      latencyMs,
      isError: true,
    });
    throw new ApiError(0, err instanceof Error ? err.message : 'Network error', 'network_error', 'network_error');
  }

  const latencyMs = Math.round(performance.now() - startedAt);
  recordRequestTelemetry({
    path: opts.path,
    method,
    status: response.status,
    latencyMs,
    isError: response.status >= 400,
  });

  if (!response.ok) {
    let parsed: ErrorEnvelope | null = null;
    try {
      parsed = (await response.json()) as ErrorEnvelope;
    } catch {
      parsed = null;
    }
    if (parsed?.error) {
      throw new ApiError(
        response.status,
        parsed.error.message,
        parsed.error.code,
        parsed.error.type,
        parsed.error.request_id,
      );
    }
    throw new ApiError(response.status, `HTTP ${response.status} on ${method} ${opts.path}`);
  }

  const text = await response.text();
  const data = (text ? JSON.parse(text) : undefined) as T;
  return { data, status: response.status, headers: response.headers };
}

export const apiClient = {
  async checkReadyz(): Promise<{ ok: boolean; status: number }> {
    try {
      const res = await requestJson<{ status?: string }>({ path: '/readyz' });
      return { ok: true, status: res.status };
    } catch (err) {
      return { ok: false, status: err instanceof ApiError ? err.status : 0 };
    }
  },

  async listPayments(
    apiKey: string,
    params: { status?: PaymentStatus | ''; limit?: number; cursor?: string | null },
  ): Promise<PaymentListResponse> {
    const qs = new URLSearchParams();
    if (params.status) qs.set('status', params.status);
    if (params.limit) qs.set('limit', String(params.limit));
    if (params.cursor) qs.set('cursor', params.cursor);
    const query = qs.toString();
    const res = await requestJson<PaymentListResponse>({
      path: `/v1/payments${query ? `?${query}` : ''}`,
      apiKey,
    });
    return res.data;
  },

  async getPayment(apiKey: string, paymentId: string): Promise<PaymentResponse> {
    const res = await requestJson<PaymentResponse>({
      path: `/v1/payments/${encodeURIComponent(paymentId)}`,
      apiKey,
    });
    return res.data;
  },

  async createPayment(
    apiKey: string,
    body: CreatePaymentRequest,
    idempotencyKey = generateIdempotencyKey('pay'),
  ): Promise<{ payment: PaymentResponse; status: number; replayed: boolean }> {
    const res = await requestJson<PaymentResponse>({
      method: 'POST',
      path: '/v1/payments',
      apiKey,
      idempotencyKey,
      body,
    });
    return {
      payment: res.data,
      status: res.status,
      replayed: res.headers.get('X-Idempotent-Replay') === 'true',
    };
  },

  async capturePayment(
    apiKey: string,
    paymentId: string,
    body: CapturePaymentRequest = {},
    idempotencyKey = generateIdempotencyKey('cap'),
  ): Promise<PaymentResponse> {
    const res = await requestJson<PaymentResponse>({
      method: 'POST',
      path: `/v1/payments/${encodeURIComponent(paymentId)}/capture`,
      apiKey,
      idempotencyKey,
      body,
    });
    return res.data;
  },

  async voidPayment(
    apiKey: string,
    paymentId: string,
    idempotencyKey = generateIdempotencyKey('void'),
  ): Promise<PaymentResponse> {
    const res = await requestJson<PaymentResponse>({
      method: 'POST',
      path: `/v1/payments/${encodeURIComponent(paymentId)}/void`,
      apiKey,
      idempotencyKey,
    });
    return res.data;
  },

  async refundPayment(
    apiKey: string,
    paymentId: string,
    body: RefundPaymentRequest,
    idempotencyKey = generateIdempotencyKey('ref'),
  ): Promise<RefundResponse> {
    const res = await requestJson<RefundResponse>({
      method: 'POST',
      path: `/v1/payments/${encodeURIComponent(paymentId)}/refunds`,
      apiKey,
      idempotencyKey,
      body,
    });
    return res.data;
  },

  async getPaymentEvents(apiKey: string, paymentId: string): Promise<PaymentEventResponse[]> {
    const res = await requestJson<PaymentEventResponse[]>({
      path: `/v1/payments/${encodeURIComponent(paymentId)}/events`,
      apiKey,
    });
    return res.data;
  },

  async getPaymentLedger(apiKey: string, paymentId: string): Promise<LedgerTxnDto[]> {
    const res = await requestJson<LedgerTxnDto[]>({
      path: `/v1/payments/${encodeURIComponent(paymentId)}/ledger`,
      apiKey,
    });
    return res.data;
  },

  async runSettlements(apiKey: string, body: SettlementDateRequest): Promise<SettlementDto[]> {
    const res = await requestJson<SettlementDto[]>({
      method: 'POST',
      path: '/v1/settlements/run',
      apiKey,
      body,
    });
    return res.data;
  },

  async listSettlements(apiKey: string): Promise<SettlementDto[]> {
    const res = await requestJson<SettlementDto[]>({
      path: '/v1/settlements',
      apiKey,
    });
    return res.data;
  },

  async runReconciliation(apiKey: string, body: SettlementDateRequest): Promise<ReconRunDto> {
    const res = await requestJson<ReconRunDto>({
      method: 'POST',
      path: '/v1/reconciliation/run',
      apiKey,
      body,
    });
    return res.data;
  },

  async listReconRuns(apiKey: string): Promise<ReconRunDto[]> {
    const res = await requestJson<ReconRunDto[]>({
      path: '/v1/reconciliation/runs',
      apiKey,
    });
    return res.data;
  },

  async listReconBreaks(apiKey: string, runId: string): Promise<ReconBreakDto[]> {
    const res = await requestJson<ReconBreakDto[]>({
      path: `/v1/reconciliation/runs/${encodeURIComponent(runId)}/breaks`,
      apiKey,
    });
    return res.data;
  },

  async resolveReconBreak(
    apiKey: string,
    breakId: string,
    body: ResolveBreakRequest,
  ): Promise<ReconBreakDto> {
    const res = await requestJson<ReconBreakDto>({
      method: 'POST',
      path: `/v1/reconciliation/breaks/${encodeURIComponent(breakId)}/resolve`,
      apiKey,
      body,
    });
    return res.data;
  },

  async listWebhookEndpoints(apiKey: string): Promise<WebhookEndpointDto[]> {
    const res = await requestJson<WebhookEndpointDto[]>({
      path: '/v1/webhook-endpoints',
      apiKey,
    });
    return res.data;
  },

  async createWebhookEndpoint(
    apiKey: string,
    body: CreateWebhookEndpointRequest,
  ): Promise<WebhookEndpointDto> {
    const res = await requestJson<WebhookEndpointDto>({
      method: 'POST',
      path: '/v1/webhook-endpoints',
      apiKey,
      body,
    });
    return res.data;
  },

  async listWebhookDeliveries(apiKey: string): Promise<WebhookDeliveryDto[]> {
    const res = await requestJson<WebhookDeliveryDto[]>({
      path: '/v1/webhook-deliveries',
      apiKey,
    });
    return res.data;
  },

  async replayWebhookDelivery(apiKey: string, deliveryId: string): Promise<WebhookDeliveryDto> {
    const res = await requestJson<WebhookDeliveryDto>({
      method: 'POST',
      path: `/v1/webhook-deliveries/${encodeURIComponent(deliveryId)}/replay`,
      apiKey,
    });
    return res.data;
  },

  async updateChaosConfig(apiKey: string, body: ChaosConfigRequest): Promise<ChaosConfigRequest> {
    const res = await requestJson<ChaosConfigRequest>({
      method: 'POST',
      path: '/v1/dev/chaos',
      apiKey,
      body,
    });
    return res.data;
  },

  async getDevTelemetry(apiKey: string): Promise<DevTelemetryDto> {
    const res = await requestJson<DevTelemetryDto>({
      path: '/v1/dev/telemetry',
      apiKey,
    });
    return res.data;
  },

  async runIdempotencyStorm(
    apiKey: string,
    payload: CreatePaymentRequest,
    count = 100,
    onProgress?: (progress: IdempotencyStormProgress) => void,
  ): Promise<IdempotencyStormProgress> {
    const baseUrl = getGatewayBaseUrl();
    const idempotencyKey = generateIdempotencyKey('storm');
    const uniqueIds = new Set<string>();
    const state: IdempotencyStormProgress = {
      total: count,
      completed: 0,
      succeeded: 0,
      replayed: 0,
      in_flight_409: 0,
      errors: 0,
      uniquePaymentIds: [],
      idempotencyKey,
    };

    const emit = () => {
      state.uniquePaymentIds = Array.from(uniqueIds);
      onProgress?.({ ...state, uniquePaymentIds: [...state.uniquePaymentIds] });
    };

    emit();

    const tasks = Array.from({ length: count }, async () => {
      const startedAt = performance.now();
      try {
        const res = await fetch(`${baseUrl}/v1/payments`, {
          method: 'POST',
          headers: {
            Authorization: `Bearer ${apiKey}`,
            'Content-Type': 'application/json',
            'Idempotency-Key': idempotencyKey,
          },
          body: JSON.stringify(payload),
        });
        const latencyMs = Math.round(performance.now() - startedAt);
        recordRequestTelemetry({
          path: '/v1/payments',
          method: 'POST',
          status: res.status,
          latencyMs,
          isError: res.status >= 400,
        });

        if (res.status === 409) {
          state.in_flight_409 += 1;
        } else if (res.ok) {
          const isReplay = res.headers.get('X-Idempotent-Replay') === 'true';
          if (isReplay) {
            state.replayed += 1;
          } else {
            state.succeeded += 1;
          }
          try {
            const data = (await res.json()) as Partial<PaymentResponse>;
            if (data?.id) {
              uniqueIds.add(data.id);
            }
          } catch {
            // ignore JSON parse issues on storm body
          }
        } else {
          state.errors += 1;
        }
      } catch {
        const latencyMs = Math.round(performance.now() - startedAt);
        recordRequestTelemetry({
          path: '/v1/payments',
          method: 'POST',
          status: 0,
          latencyMs,
          isError: true,
        });
        state.errors += 1;
      } finally {
        state.completed += 1;
        emit();
      }
    });

    await Promise.all(tasks);
    return { ...state, uniquePaymentIds: Array.from(uniqueIds) };
  },
};
