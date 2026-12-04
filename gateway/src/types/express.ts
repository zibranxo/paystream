export interface AuthenticatedMerchant {
  apiKeyId: string;
  merchantId: string;
  keyPrefix: string;
  mode: 'TEST' | 'LIVE';
  rateLimitRps: number;
  burstCapacity: number;
  feeBps: number;
}

declare global {
  namespace Express {
    interface Request {
      requestId: string;
      traceparent: string;
      traceId: string;
      auth?: AuthenticatedMerchant;
      idempotencyKey?: string;
      requestHash?: string;
      paymentIdForLog?: string;
      idempotencyFinalizer?: (status: number, body: unknown, headers?: Record<string, string>) => Promise<void>;
    }
  }
}

export {};
