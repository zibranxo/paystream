import cors from 'cors';
import express, { type Express, type NextFunction, type Request, type Response } from 'express';
import { ChaosManager } from './chaos.js';
import { StructuredLogger, traceMiddleware, type LogSink, type TracedRequest } from './logger.js';
import { buildSettlementRows, isValidIsoDate, renderSettlementCsv } from './settlement.js';
import { SimulatorStore } from './store.js';
import { resolveMagicToken } from './tokens.js';
import type { AuthorizeRequest, BreakInjector, CaptureMethod, SimulatorTimings } from './types.js';

export interface CreateAppOptions {
  now?: () => Date;
  timings?: SimulatorTimings;
  silentLogs?: boolean;
  logSink?: LogSink;
}

export interface SimulatorAppContext {
  app: Express;
  store: SimulatorStore;
  chaos: ChaosManager;
  logger: StructuredLogger;
}

function isResponseOpen(res: Response): boolean {
  return !res.writableEnded && !res.destroyed && !(res.socket?.destroyed ?? false);
}

function abortableDelay(ms: number, req: Request, res: Response): Promise<boolean> {
  if (ms <= 0) {
    return Promise.resolve(isResponseOpen(res));
  }
  return new Promise((resolve) => {
    let settled = false;
    const onAbort = () => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      req.off('aborted', onAbort);
      res.off('close', onClose);
      resolve(false);
    };
    const onClose = () => {
      if (!res.writableEnded) {
        onAbort();
      }
    };
    const timer = setTimeout(() => {
      if (settled) return;
      settled = true;
      req.off('aborted', onAbort);
      res.off('close', onClose);
      resolve(isResponseOpen(res));
    }, ms);
    timer.unref();

    req.on('aborted', onAbort);
    res.on('close', onClose);
  });
}

function formatChaosResponse(chaos: ChaosManager) {
  const cfg = chaos.getConfig();
  return {
    extraLatencyMs: cfg.extraLatencyMs,
    error5xxRate: cfg.error5xxRate,
    dropResponseRate: cfg.dropResponseRate,
    flakySeed: cfg.flakySeed ?? null,
    timeoutBeforeMs: cfg.timeoutBeforeMs,
    timeoutAfterMs: cfg.timeoutAfterMs,
    slow2000Ms: cfg.slow2000Ms,
    slow8000Ms: cfg.slow8000Ms,
    breakInjectors: cfg.breakInjectors,
    latency_ms: cfg.extraLatencyMs,
    error_rate: cfg.error5xxRate,
    timeout_after_rate: cfg.dropResponseRate,
    break_injectors: cfg.breakInjectors,
  };
}

export function createApp(options: CreateAppOptions = {}): SimulatorAppContext {
  const app = express();
  const store = new SimulatorStore(options.now);
  const chaos = new ChaosManager(options.timings);
  const logger = new StructuredLogger({
    silent: options.silentLogs,
    sink: options.logSink,
  });

  app.disable('x-powered-by');
  app.use(cors());
  app.use(express.json());
  app.use(traceMiddleware(logger));

  app.use((err: unknown, _req: Request, res: Response, next: NextFunction) => {
    if (err instanceof SyntaxError && 'status' in err) {
      res.status(400).json({ error: 'validation_failed', message: 'Malformed JSON body' });
      return;
    }
    next(err);
  });

  app.get('/healthz', (_req: Request, res: Response) => {
    res.status(200).json({ status: 'ok', service: 'simulator' });
  });

  app.get('/readyz', (_req: Request, res: Response) => {
    res.status(200).json({ status: 'ok', service: 'simulator' });
  });

  app.post('/sim/authorize', async (req: TracedRequest, res: Response) => {
    const body = req.body as Record<string, unknown> | undefined;
    if (!body || typeof body !== 'object') {
      res.status(400).json({ error: 'validation_failed', message: 'Request body must be JSON object' });
      return;
    }

    const acquirerRef = body.acquirer_ref;
    const amountMinor = body.amount_minor;
    const currency = body.currency;
    const paymentToken = body.payment_token;
    const captureMethodRaw = body.capture_method ?? 'MANUAL';
    const feeBpsRaw = body.fee_bps;

    if (typeof acquirerRef !== 'string' || acquirerRef.trim().length === 0) {
      res.status(400).json({ error: 'validation_failed', message: 'acquirer_ref is required' });
      return;
    }
    if (typeof amountMinor !== 'number' || !Number.isInteger(amountMinor) || amountMinor <= 0) {
      res.status(400).json({
        error: 'validation_failed',
        message: 'amount_minor must be a positive integer',
      });
      return;
    }
    if (typeof currency !== 'string' || !/^[A-Z]{3}$/.test(currency)) {
      res.status(400).json({ error: 'validation_failed', message: 'currency must be ISO-4217 3-letter uppercase' });
      return;
    }
    if (typeof paymentToken !== 'string' || paymentToken.trim().length === 0) {
      res.status(400).json({ error: 'validation_failed', message: 'payment_token is required' });
      return;
    }
    if (captureMethodRaw !== 'AUTOMATIC' && captureMethodRaw !== 'MANUAL') {
      res.status(400).json({
        error: 'validation_failed',
        message: 'capture_method must be AUTOMATIC or MANUAL',
      });
      return;
    }
    if (
      feeBpsRaw !== undefined &&
      (typeof feeBpsRaw !== 'number' || !Number.isInteger(feeBpsRaw) || feeBpsRaw < 0 || feeBpsRaw > 10000)
    ) {
      res.status(400).json({
        error: 'validation_failed',
        message: 'fee_bps must be an integer between 0 and 10000',
      });
      return;
    }

    const authReq: AuthorizeRequest = {
      acquirer_ref: acquirerRef,
      amount_minor: amountMinor,
      currency,
      payment_token: paymentToken,
      capture_method: captureMethodRaw as CaptureMethod,
      fee_bps: feeBpsRaw as number | undefined,
    };

    const existing = store.getTransaction(acquirerRef);
    if (existing) {
      const cfg = chaos.getConfig();
      if (cfg.extraLatencyMs > 0) {
        const stillOpen = await abortableDelay(cfg.extraLatencyMs, req, res);
        if (!stillOpen) return;
      }
      const httpStatus = existing.status === 'DECLINED' ? 402 : 200;
      res.status(httpStatus).json({
        acquirer_ref: existing.acquirer_ref,
        status: existing.status,
        amount_minor: existing.amount_minor,
        captured_minor: existing.captured_minor,
        currency: existing.currency,
        capture_method: existing.capture_method,
        decline_code: existing.decline_code,
        decline_message: existing.decline_message,
        charge_count: existing.charge_count,
        captured_at: existing.captured_at,
        idempotent_replay: true,
      });
      return;
    }

    const cfg = chaos.getConfig();
    if (cfg.extraLatencyMs > 0) {
      const stillOpen = await abortableDelay(cfg.extraLatencyMs, req, res);
      if (!stillOpen) return;
    }

    if (chaos.shouldInjectError500()) {
      res.status(500).json({
        error: 'acquirer_internal_error',
        message: 'Injected chaos 500 error',
        acquirer_ref: acquirerRef,
      });
      return;
    }

    const outcome = resolveMagicToken(paymentToken, {
      chaos: cfg,
      nextFlakyDecision: () => chaos.nextFlakyShouldFail(),
      nextFlaky30Decision: () => chaos.nextFlaky30ShouldFail(),
    });

    if (outcome.kind === 'ERROR') {
      res.status(outcome.httpStatus).json({
        error: outcome.errorCode,
        message: outcome.errorMessage,
        acquirer_ref: acquirerRef,
      });
      return;
    }

    if (outcome.kind === 'TIMEOUT_BEFORE') {
      logger.warn('acquirer_timeout_before_charge', {
        acquirer_ref: acquirerRef,
        delay_ms: outcome.delayMs,
        trace_id: req.trace?.trace_id,
      });
      const stillOpen = await abortableDelay(outcome.delayMs, req, res);
      if (stillOpen && !res.writableEnded) {
        if (res.socket && !res.socket.destroyed) {
          res.socket.destroy();
        } else {
          res.status(504).end();
        }
      }
      return;
    }

    if (outcome.kind === 'DECLINED') {
      const recorded = store.recordDeclined(authReq, outcome.declineCode, outcome.declineMessage);
      const tx = recorded.transaction;
      res.status(outcome.httpStatus).json({
        acquirer_ref: tx.acquirer_ref,
        status: tx.status,
        amount_minor: tx.amount_minor,
        captured_minor: tx.captured_minor,
        currency: tx.currency,
        capture_method: tx.capture_method,
        decline_code: tx.decline_code,
        decline_message: tx.decline_message,
        charge_count: tx.charge_count,
        captured_at: tx.captured_at,
        idempotent_replay: recorded.replay,
      });
      return;
    }

    const injectTimeoutAfter = outcome.kind === 'TIMEOUT_AFTER' || chaos.shouldInjectTimeoutAfter();
    if (injectTimeoutAfter) {
      const recorded = store.recordApproved(authReq);
      logger.warn('acquirer_timeout_after_approval', {
        acquirer_ref: acquirerRef,
        status: recorded.transaction.status,
        charge_count: recorded.transaction.charge_count,
        trace_id: req.trace?.trace_id,
      });

      const stallMs = outcome.kind === 'TIMEOUT_AFTER' ? outcome.delayMs : cfg.timeoutAfterMs;
      const stillOpen = await abortableDelay(stallMs, req, res);
      if (stillOpen && !res.writableEnded) {
        if (res.socket && !res.socket.destroyed) {
          res.socket.destroy();
        } else {
          res.status(504).end();
        }
      }
      return;
    }

    if (outcome.delayMs > 0) {
      const stillOpen = await abortableDelay(outcome.delayMs, req, res);
      if (!stillOpen) return;
    }

    const recorded = store.recordApproved(authReq);
    const tx = recorded.transaction;
    res.status(200).json({
      acquirer_ref: tx.acquirer_ref,
      status: tx.status,
      amount_minor: tx.amount_minor,
      captured_minor: tx.captured_minor,
      currency: tx.currency,
      capture_method: tx.capture_method,
      decline_code: tx.decline_code,
      decline_message: tx.decline_message,
      charge_count: tx.charge_count,
      captured_at: tx.captured_at,
      idempotent_replay: recorded.replay,
    });
  });

  app.post('/sim/capture', async (req: Request, res: Response) => {
    const body = req.body as Record<string, unknown> | undefined;
    const acquirerRef = body?.acquirer_ref;
    const amountMinor = body?.amount_minor;
    const feeBpsRaw = body?.fee_bps;

    if (typeof acquirerRef !== 'string' || acquirerRef.trim().length === 0) {
      res.status(400).json({ error: 'validation_failed', message: 'acquirer_ref is required' });
      return;
    }
    if (
      amountMinor !== undefined &&
      (typeof amountMinor !== 'number' || !Number.isInteger(amountMinor) || amountMinor <= 0)
    ) {
      res.status(400).json({
        error: 'validation_failed',
        message: 'amount_minor must be a positive integer',
      });
      return;
    }
    if (
      feeBpsRaw !== undefined &&
      (typeof feeBpsRaw !== 'number' || !Number.isInteger(feeBpsRaw) || feeBpsRaw < 0 || feeBpsRaw > 10000)
    ) {
      res.status(400).json({
        error: 'validation_failed',
        message: 'fee_bps must be an integer between 0 and 10000',
      });
      return;
    }

    const cfg = chaos.getConfig();
    if (cfg.extraLatencyMs > 0) {
      const stillOpen = await abortableDelay(cfg.extraLatencyMs, req, res);
      if (!stillOpen) return;
    }

    const existing = store.getTransaction(acquirerRef);
    if ((!existing || existing.status === 'APPROVED') && chaos.shouldInjectError500()) {
      res.status(500).json({
        error: 'acquirer_internal_error',
        message: 'Injected chaos 500 error',
        acquirer_ref: acquirerRef,
      });
      return;
    }

    const result = store.capture(acquirerRef, amountMinor, feeBpsRaw as number | undefined);
    if (!result.ok) {
      res.status(result.httpStatus).json({
        error: result.errorCode,
        message: result.message,
        acquirer_ref: acquirerRef,
      });
      return;
    }

    const tx = result.transaction;
    res.status(200).json({
      acquirer_ref: tx.acquirer_ref,
      status: tx.status,
      amount_minor: tx.amount_minor,
      captured_minor: tx.captured_minor,
      currency: tx.currency,
      captured_at: tx.captured_at,
      idempotent_replay: result.replay,
    });
  });

  app.post('/sim/void', async (req: Request, res: Response) => {
    const body = req.body as Record<string, unknown> | undefined;
    const acquirerRef = body?.acquirer_ref;

    if (typeof acquirerRef !== 'string' || acquirerRef.trim().length === 0) {
      res.status(400).json({ error: 'validation_failed', message: 'acquirer_ref is required' });
      return;
    }

    const cfg = chaos.getConfig();
    if (cfg.extraLatencyMs > 0) {
      const stillOpen = await abortableDelay(cfg.extraLatencyMs, req, res);
      if (!stillOpen) return;
    }

    const existing = store.getTransaction(acquirerRef);
    if ((!existing || existing.status === 'APPROVED') && chaos.shouldInjectError500()) {
      res.status(500).json({
        error: 'acquirer_internal_error',
        message: 'Injected chaos 500 error',
        acquirer_ref: acquirerRef,
      });
      return;
    }

    const result = store.void(acquirerRef);
    if (!result.ok) {
      res.status(result.httpStatus).json({
        error: result.errorCode,
        message: result.message,
        acquirer_ref: acquirerRef,
      });
      return;
    }

    const tx = result.transaction;
    res.status(200).json({
      acquirer_ref: tx.acquirer_ref,
      status: tx.status,
      amount_minor: tx.amount_minor,
      captured_minor: tx.captured_minor,
      currency: tx.currency,
      voided_at: tx.voided_at,
      idempotent_replay: result.replay,
    });
  });

  app.post('/sim/refund', async (req: TracedRequest, res: Response) => {
    const body = req.body as Record<string, unknown> | undefined;
    const acquirerRef = body?.acquirer_ref;
    const refundRef = body?.refund_ref;
    const amountMinor = body?.amount_minor;
    const currency = body?.currency;
    const paymentToken = body?.payment_token;

    if (typeof acquirerRef !== 'string' || acquirerRef.trim().length === 0) {
      res.status(400).json({ error: 'validation_failed', message: 'acquirer_ref is required' });
      return;
    }
    if (refundRef !== undefined && (typeof refundRef !== 'string' || refundRef.trim().length === 0)) {
      res.status(400).json({ error: 'validation_failed', message: 'refund_ref must be a non-empty string' });
      return;
    }
    if (typeof amountMinor !== 'number' || !Number.isInteger(amountMinor) || amountMinor <= 0) {
      res.status(400).json({
        error: 'validation_failed',
        message: 'amount_minor must be a positive integer',
      });
      return;
    }
    if (typeof currency !== 'string' || !/^[A-Z]{3}$/.test(currency)) {
      res.status(400).json({ error: 'validation_failed', message: 'currency must be ISO-4217 3-letter uppercase' });
      return;
    }
    if (paymentToken !== undefined && typeof paymentToken !== 'string') {
      res.status(400).json({ error: 'validation_failed', message: 'payment_token must be a string' });
      return;
    }

    const preCheck = store.validateRefundEligible(acquirerRef, amountMinor, currency, refundRef);
    if (!preCheck.ok) {
      res.status(preCheck.httpStatus).json({
        error: preCheck.errorCode,
        message: preCheck.message,
        acquirer_ref: acquirerRef,
      });
      return;
    }

    const cfg = chaos.getConfig();
    if (cfg.extraLatencyMs > 0) {
      const stillOpen = await abortableDelay(cfg.extraLatencyMs, req, res);
      if (!stillOpen) return;
    }

    if (preCheck.replay) {
      const httpStatus = preCheck.refund.status === 'SUCCEEDED' ? 200 : 402;
      res.status(httpStatus).json({
        acquirer_ref: preCheck.refund.acquirer_ref,
        refund_ref: preCheck.refund.refund_ref,
        status: preCheck.refund.status,
        amount_minor: preCheck.refund.amount_minor,
        currency: preCheck.refund.currency,
        refunded_minor: preCheck.transaction.refunded_minor,
        decline_code: preCheck.refund.decline_code,
        refunded_at: preCheck.refund.refunded_at,
        idempotent_replay: true,
      });
      return;
    }

    if (chaos.shouldInjectError500()) {
      res.status(500).json({
        error: 'acquirer_internal_error',
        message: 'Injected chaos 500 error',
        acquirer_ref: acquirerRef,
      });
      return;
    }

    const tokenOutcome = paymentToken
      ? resolveMagicToken(paymentToken, {
          chaos: cfg,
          nextFlakyDecision: () => chaos.nextFlakyShouldFail(),
          nextFlaky30Decision: () => chaos.nextFlaky30ShouldFail(),
        })
      : { kind: 'APPROVED' as const, delayMs: 0 };

    if (tokenOutcome.kind === 'ERROR') {
      res.status(tokenOutcome.httpStatus).json({
        error: tokenOutcome.errorCode,
        message: tokenOutcome.errorMessage,
        acquirer_ref: acquirerRef,
      });
      return;
    }

    if (tokenOutcome.kind === 'TIMEOUT_BEFORE') {
      logger.warn('acquirer_timeout_before_refund', {
        acquirer_ref: acquirerRef,
        delay_ms: tokenOutcome.delayMs,
        trace_id: req.trace?.trace_id,
      });
      const stillOpen = await abortableDelay(tokenOutcome.delayMs, req, res);
      if (stillOpen && !res.writableEnded) {
        if (res.socket && !res.socket.destroyed) {
          res.socket.destroy();
        } else {
          res.status(504).end();
        }
      }
      return;
    }

    if (tokenOutcome.kind === 'DECLINED') {
      const declined = store.recordRefundDeclined(
        acquirerRef,
        amountMinor,
        currency,
        tokenOutcome.declineCode,
        refundRef,
      );
      if (!declined.ok) {
        res.status(declined.httpStatus).json({
          error: declined.errorCode,
          message: declined.message,
          acquirer_ref: acquirerRef,
        });
        return;
      }
      res.status(402).json({
        acquirer_ref: declined.refund.acquirer_ref,
        refund_ref: declined.refund.refund_ref,
        status: declined.refund.status,
        amount_minor: declined.refund.amount_minor,
        currency: declined.refund.currency,
        refunded_minor: declined.transaction.refunded_minor,
        decline_code: declined.refund.decline_code,
        refunded_at: declined.refund.refunded_at,
        idempotent_replay: declined.replay,
      });
      return;
    }

    const injectTimeoutAfter = tokenOutcome.kind === 'TIMEOUT_AFTER' || chaos.shouldInjectTimeoutAfter();
    if (injectTimeoutAfter) {
      const succeeded = store.recordRefundSucceeded(acquirerRef, amountMinor, currency, refundRef);
      if (!succeeded.ok) {
        res.status(succeeded.httpStatus).json({
          error: succeeded.errorCode,
          message: succeeded.message,
          acquirer_ref: acquirerRef,
        });
        return;
      }
      logger.warn('acquirer_timeout_after_refund', {
        acquirer_ref: acquirerRef,
        refund_ref: succeeded.refund.refund_ref,
        trace_id: req.trace?.trace_id,
      });
      const stallMs = tokenOutcome.kind === 'TIMEOUT_AFTER' ? tokenOutcome.delayMs : cfg.timeoutAfterMs;
      const stillOpen = await abortableDelay(stallMs, req, res);
      if (stillOpen && !res.writableEnded) {
        if (res.socket && !res.socket.destroyed) {
          res.socket.destroy();
        } else {
          res.status(504).end();
        }
      }
      return;
    }

    if (tokenOutcome.delayMs > 0) {
      const stillOpen = await abortableDelay(tokenOutcome.delayMs, req, res);
      if (!stillOpen) return;
    }

    const result = store.recordRefundSucceeded(acquirerRef, amountMinor, currency, refundRef);
    if (!result.ok) {
      res.status(result.httpStatus).json({
        error: result.errorCode,
        message: result.message,
        acquirer_ref: acquirerRef,
      });
      return;
    }

    res.status(200).json({
      acquirer_ref: result.refund.acquirer_ref,
      refund_ref: result.refund.refund_ref,
      status: result.refund.status,
      amount_minor: result.refund.amount_minor,
      currency: result.refund.currency,
      refunded_minor: result.transaction.refunded_minor,
      decline_code: null,
      refunded_at: result.refund.refunded_at,
      idempotent_replay: result.replay,
    });
  });

  const statusHandler = (req: Request, res: Response) => {
    const acquirerRef = String(req.params.acquirerRef ?? '');
    const tx = store.getTransaction(acquirerRef);
    if (!tx) {
      res.status(200).json({
        acquirer_ref: acquirerRef,
        status: 'NOT_FOUND',
        amount_minor: 0,
        captured_minor: 0,
        refunded_minor: 0,
        charge_count: 0,
        decline_code: null,
      });
      return;
    }

    res.status(200).json({
      acquirer_ref: tx.acquirer_ref,
      status: tx.status,
      amount_minor: tx.amount_minor,
      captured_minor: tx.captured_minor,
      refunded_minor: tx.refunded_minor,
      currency: tx.currency,
      capture_method: tx.capture_method,
      charge_count: tx.charge_count,
      decline_code: tx.decline_code,
      created_at: tx.created_at,
      captured_at: tx.captured_at,
      voided_at: tx.voided_at,
    });
  };

  app.get('/sim/status/:acquirerRef', statusHandler);
  app.get('/sim/authorizations/:acquirerRef', statusHandler);

  app.get('/sim/settlements/:date.csv', (req: Request, res: Response) => {
    const date = String(req.params.date ?? '');
    if (!isValidIsoDate(date)) {
      res.status(400).json({
        error: 'validation_failed',
        message: 'Settlement date must be YYYY-MM-DD',
      });
      return;
    }

    const rows = buildSettlementRows(
      date,
      store.getAllTransactions(),
      chaos.getConfig().breakInjectors,
    );
    const csv = renderSettlementCsv(rows);
    res.status(200).type('text/csv; charset=utf-8').send(csv);
  });

  app.post('/sim/settlements/seed-breaks', (req: Request, res: Response) => {
    const body = req.body as Record<string, unknown> | BreakInjector[] | undefined;
    let injectors: BreakInjector[] = [];
    let replace = false;

    if (Array.isArray(body)) {
      injectors = body;
    } else if (body && typeof body === 'object') {
      const list = body.breaks ?? body.break_injectors ?? body.breakInjectors;
      if (!Array.isArray(list)) {
        res.status(400).json({
          error: 'validation_failed',
          message: 'breaks array is required',
        });
        return;
      }
      const date = typeof body.date === 'string' ? body.date : undefined;
      injectors = (list as BreakInjector[]).map((item) => ({
        ...item,
        date: item.date ?? date,
      }));
      replace = body.replace === true;
    } else {
      res.status(400).json({ error: 'validation_failed', message: 'Invalid break payload' });
      return;
    }

    chaos.addBreakInjectors(injectors, replace);
    res.status(200).json(formatChaosResponse(chaos));
  });

  app.get('/sim/chaos', (_req: Request, res: Response) => {
    res.status(200).json(formatChaosResponse(chaos));
  });

  app.post('/sim/chaos', (req: Request, res: Response) => {
    const body = req.body as Record<string, unknown> | undefined;
    if (!body || typeof body !== 'object' || Array.isArray(body)) {
      res.status(400).json({ error: 'validation_failed', message: 'Chaos payload must be an object' });
      return;
    }
    try {
      chaos.update(body);
      res.status(200).json(formatChaosResponse(chaos));
    } catch (err) {
      res.status(400).json({
        error: 'validation_failed',
        message: err instanceof Error ? err.message : 'Invalid chaos config',
      });
    }
  });

  app.post('/sim/chaos/reset', (_req: Request, res: Response) => {
    chaos.reset();
    res.status(200).json(formatChaosResponse(chaos));
  });

  app.get('/sim/stats', (_req: Request, res: Response) => {
    res.status(200).json({
      ...store.getStats(),
      flaky_attempts: chaos.getFlakyAttempts(),
    });
  });

  app.get('/sim/stats/:acquirerRef', (req: Request, res: Response) => {
    const acquirerRef = String(req.params.acquirerRef ?? '');
    const tx = store.getTransaction(acquirerRef);
    res.status(200).json({
      acquirer_ref: acquirerRef,
      charge_count: tx?.charge_count ?? 0,
      status: tx?.status ?? 'NOT_FOUND',
    });
  });

  app.post('/sim/reset', (_req: Request, res: Response) => {
    store.reset();
    chaos.reset();
    res.status(200).json({ status: 'reset' });
  });

  return { app, store, chaos, logger };
}
