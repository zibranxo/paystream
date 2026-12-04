import type { ChaosConfig } from './types.js';

export type MagicTokenOutcome =
  | { kind: 'APPROVED'; delayMs: number }
  | { kind: 'DECLINED'; httpStatus: 402; declineCode: string; declineMessage: string }
  | { kind: 'TIMEOUT_BEFORE'; delayMs: number }
  | { kind: 'TIMEOUT_AFTER'; delayMs: number }
  | { kind: 'ERROR'; httpStatus: 500 | 503; errorCode: string; errorMessage: string };

export interface TokenResolutionContext {
  chaos: ChaosConfig;
  nextFlakyDecision: () => boolean;
  nextFlaky30Decision?: () => boolean;
}

export const MAGIC_TOKENS = [
  'tok_approve',
  'tok_decline_insufficient',
  'tok_decline_funds',
  'tok_decline_fraud',
  'tok_decline_generic',
  'tok_slow_2000',
  'tok_slow_3s',
  'tok_slow_8000',
  'tok_timeout_before',
  'tok_timeout_after',
  'tok_error_500',
  'tok_flaky_30',
  'tok_flaky_50',
] as const;

export function resolveMagicToken(
  paymentToken: string,
  ctx: TokenResolutionContext,
): MagicTokenOutcome {
  switch (paymentToken) {
    case 'tok_approve':
      return { kind: 'APPROVED', delayMs: 0 };

    case 'tok_decline_insufficient':
    case 'tok_decline_funds':
      return {
        kind: 'DECLINED',
        httpStatus: 402,
        declineCode: 'insufficient_funds',
        declineMessage: 'Insufficient funds',
      };

    case 'tok_decline_fraud':
      return {
        kind: 'DECLINED',
        httpStatus: 402,
        declineCode: 'suspected_fraud',
        declineMessage: 'Suspected fraud',
      };

    case 'tok_decline_generic':
      return {
        kind: 'DECLINED',
        httpStatus: 402,
        declineCode: 'do_not_honor',
        declineMessage: 'Do not honor',
      };

    case 'tok_slow_2000':
      return { kind: 'APPROVED', delayMs: ctx.chaos.slow2000Ms };

    case 'tok_slow_8000':
      return { kind: 'APPROVED', delayMs: ctx.chaos.slow8000Ms };

    case 'tok_slow_3s':
      return { kind: 'APPROVED', delayMs: 3000 };

    case 'tok_timeout_before':
      return { kind: 'TIMEOUT_BEFORE', delayMs: ctx.chaos.timeoutBeforeMs };

    case 'tok_timeout_after':
      return { kind: 'TIMEOUT_AFTER', delayMs: ctx.chaos.timeoutAfterMs };

    case 'tok_error_500':
      return {
        kind: 'ERROR',
        httpStatus: 500,
        errorCode: 'acquirer_internal_error',
        errorMessage: 'Simulated acquirer 500 error',
      };

    case 'tok_flaky_30': {
      const shouldFail = ctx.nextFlaky30Decision
        ? ctx.nextFlaky30Decision()
        : ctx.nextFlakyDecision();
      if (shouldFail) {
        return {
          kind: 'ERROR',
          httpStatus: 500,
          errorCode: 'acquirer_internal_error',
          errorMessage: 'Simulated flaky 500 failure',
        };
      }
      return { kind: 'APPROVED', delayMs: 0 };
    }

    case 'tok_flaky_50': {
      const shouldFail = ctx.nextFlakyDecision();
      if (shouldFail) {
        return {
          kind: 'ERROR',
          httpStatus: 503,
          errorCode: 'acquirer_temporarily_unavailable',
          errorMessage: 'Simulated flaky 503 failure',
        };
      }
      return { kind: 'APPROVED', delayMs: 0 };
    }

    default:
      return { kind: 'APPROVED', delayMs: 0 };
  }
}
