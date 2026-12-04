import type { NextFunction, Request, RequestHandler, Response } from 'express';
import { z, type ZodTypeAny } from 'zod';
import { sendError } from '../utils/errors.js';

const positiveMinorInt = z
  .number({
    required_error: 'amount_minor is required',
    invalid_type_error: 'amount_minor must be an integer',
  })
  .refine((val) => Number.isInteger(val) && Number.isSafeInteger(val), {
    message: 'amount_minor must be a safe integer (no floats)',
  })
  .refine((val) => val > 0, {
    message: 'amount_minor must be positive',
  });

const currencyIso4217 = z
  .string({ required_error: 'currency is required' })
  .regex(/^[A-Z]{3}$/, 'currency must be a 3-letter uppercase ISO-4217 code');

export const UuidParamSchema = z
  .object({
    id: z.string().uuid('id must be a valid UUID'),
  })
  .strict();

export const CreatePaymentBodySchema = z
  .object({
    order_reference: z.string().min(1).max(128),
    amount_minor: positiveMinorInt,
    currency: currencyIso4217,
    capture_method: z.enum(['AUTOMATIC', 'MANUAL']).optional(),
    payment_token: z.string().min(1).max(128),
    metadata: z.record(z.unknown()).optional(),
  })
  .strict();

export const CapturePaymentBodySchema = z
  .object({
    amount_minor: positiveMinorInt.optional(),
  })
  .strict();

export const VoidPaymentBodySchema = z.object({}).strict();

export const RefundPaymentBodySchema = z
  .object({
    amount_minor: positiveMinorInt,
    reason: z.string().max(256).optional(),
  })
  .strict();

export const ListPaymentsQuerySchema = z
  .object({
    status: z
      .enum([
        'CREATED',
        'PENDING_ACQUIRER',
        'AUTHORIZED',
        'FAILED',
        'CAPTURED',
        'VOIDED',
        'EXPIRED',
        'PARTIALLY_REFUNDED',
        'REFUNDED',
      ])
      .optional(),
    limit: z
      .string()
      .regex(/^\d+$/, 'limit must be a positive integer')
      .transform((val) => Number(val))
      .refine((n) => Number.isInteger(n) && n >= 1 && n <= 100, 'limit must be between 1 and 100')
      .optional(),
    cursor: z.string().min(1).max(512).optional(),
  })
  .strict();

export const SettlementDateBodySchema = z
  .object({
    settlement_date: z.string().regex(/^\d{4}-\d{2}-\d{2}$/, 'settlement_date must be YYYY-MM-DD'),
  })
  .strict();

export const ResolveBreakBodySchema = z
  .object({
    status: z.enum(['RESOLVED', 'WRITTEN_OFF']),
    resolution_note: z.string().max(500).optional(),
    create_adjustment: z.boolean().optional(),
    adjustment_amount_minor: positiveMinorInt.optional(),
    currency: currencyIso4217.optional(),
  })
  .strict();

export const CreateWebhookEndpointBodySchema = z
  .object({
    url: z.string().url('url must be a valid URI'),
    secret_current: z.string().min(16).max(256),
    secret_previous: z.string().min(16).max(256).optional(),
  })
  .strict();

export const ChaosConfigBodySchema = z
  .object({
    extraLatencyMs: z
      .number()
      .refine((v) => Number.isInteger(v), 'extraLatencyMs must be an integer')
      .refine((v) => v >= 0 && v <= 30_000, 'extraLatencyMs must be between 0 and 30000')
      .optional(),
    error5xxRate: z.number().min(0).max(1).optional(),
    dropResponseRate: z.number().min(0).max(1).optional(),
  })
  .strict();

export interface ValidationSchemas {
  params?: ZodTypeAny;
  query?: ZodTypeAny;
  body?: ZodTypeAny;
  allowEmptyBody?: boolean;
}

export function zodValidationMiddleware(schemas: ValidationSchemas): RequestHandler {
  return (req: Request, res: Response, next: NextFunction): void => {
    if (schemas.params) {
      const parsedParams = schemas.params.safeParse(req.params);
      if (!parsedParams.success) {
        const msg = parsedParams.error.issues.map((i) => `${i.path.join('.') || 'params'}: ${i.message}`).join('; ');
        sendError(res, 400, 'invalid_request', 'validation_failed', msg, req.requestId);
        return;
      }
    }

    if (schemas.query) {
      const parsedQuery = schemas.query.safeParse(req.query);
      if (!parsedQuery.success) {
        const msg = parsedQuery.error.issues.map((i) => `${i.path.join('.') || 'query'}: ${i.message}`).join('; ');
        sendError(res, 400, 'invalid_request', 'validation_failed', msg, req.requestId);
        return;
      }
    }

    if (schemas.body) {
      const rawBody =
        req.body === undefined || req.body === null
          ? schemas.allowEmptyBody
            ? {}
            : req.body
          : req.body;

      if (typeof rawBody !== 'object' || Array.isArray(rawBody) || rawBody === null) {
        sendError(res, 400, 'invalid_request', 'validation_failed', 'Request body must be a JSON object.', req.requestId);
        return;
      }

      const parsedBody = schemas.body.safeParse(rawBody);
      if (!parsedBody.success) {
        const msg = parsedBody.error.issues.map((i) => `${i.path.join('.') || 'body'}: ${i.message}`).join('; ');
        sendError(res, 400, 'invalid_request', 'validation_failed', msg, req.requestId);
        return;
      }
    }

    next();
  };
}
