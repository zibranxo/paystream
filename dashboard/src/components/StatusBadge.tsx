import type { PaymentStatus, ReconBreakStatus, ReconBreakType, WebhookDeliveryStatus } from '../types/api';

const PAYMENT_STATUS_CLASSES: Record<PaymentStatus, string> = {
  CREATED: 'bg-slate-800 text-slate-300 border-slate-700',
  PENDING_ACQUIRER: 'bg-amber-950/70 text-amber-300 border-amber-700/60',
  AUTHORIZED: 'bg-sky-950/70 text-sky-300 border-sky-700/60',
  CAPTURED: 'bg-emerald-950/70 text-emerald-300 border-emerald-700/60',
  PARTIALLY_REFUNDED: 'bg-indigo-950/70 text-indigo-300 border-indigo-700/60',
  REFUNDED: 'bg-purple-950/70 text-purple-300 border-purple-700/60',
  VOIDED: 'bg-zinc-800 text-zinc-300 border-zinc-700',
  EXPIRED: 'bg-orange-950/70 text-orange-300 border-orange-700/60',
  FAILED: 'bg-rose-950/70 text-rose-300 border-rose-700/60',
};

const WEBHOOK_STATUS_CLASSES: Record<WebhookDeliveryStatus, string> = {
  PENDING: 'bg-slate-800 text-slate-300 border-slate-700',
  DELIVERED: 'bg-emerald-950/70 text-emerald-300 border-emerald-700/60',
  RETRYING: 'bg-amber-950/70 text-amber-300 border-amber-700/60',
  DEAD_LETTERED: 'bg-rose-950/70 text-rose-300 border-rose-700/60',
};

const BREAK_STATUS_CLASSES: Record<ReconBreakStatus, string> = {
  OPEN: 'bg-rose-950/70 text-rose-300 border-rose-700/60',
  INVESTIGATING: 'bg-amber-950/70 text-amber-300 border-amber-700/60',
  RESOLVED: 'bg-emerald-950/70 text-emerald-300 border-emerald-700/60',
  WRITTEN_OFF: 'bg-slate-800 text-slate-300 border-slate-700',
};

const BREAK_TYPE_CLASSES: Record<ReconBreakType, string> = {
  MISSING_AT_ACQUIRER: 'bg-rose-950/60 text-rose-200 border-rose-700/50',
  MISSING_INTERNALLY: 'bg-orange-950/60 text-orange-200 border-orange-700/50',
  AMOUNT_MISMATCH: 'bg-amber-950/60 text-amber-200 border-amber-700/50',
  DUPLICATE: 'bg-purple-950/60 text-purple-200 border-purple-700/50',
  TIMING_DIFFERENCE: 'bg-sky-950/60 text-sky-200 border-sky-700/50',
  FEE_MISMATCH: 'bg-indigo-950/60 text-indigo-200 border-indigo-700/50',
};

export function PaymentStatusBadge({ status }: { status: PaymentStatus }) {
  return (
    <span
      className={`inline-flex items-center rounded-md border px-2 py-0.5 text-xs font-medium tracking-wide ${PAYMENT_STATUS_CLASSES[status]}`}
    >
      {status}
    </span>
  );
}

export function WebhookStatusBadge({ status }: { status: WebhookDeliveryStatus }) {
  return (
    <span
      className={`inline-flex items-center rounded-md border px-2 py-0.5 text-xs font-medium tracking-wide ${WEBHOOK_STATUS_CLASSES[status]}`}
    >
      {status}
    </span>
  );
}

export function BreakStatusBadge({ status }: { status: ReconBreakStatus }) {
  return (
    <span
      className={`inline-flex items-center rounded-md border px-2 py-0.5 text-xs font-medium tracking-wide ${BREAK_STATUS_CLASSES[status]}`}
    >
      {status}
    </span>
  );
}

export function BreakTypeBadge({ type }: { type: ReconBreakType }) {
  return (
    <span
      className={`inline-flex items-center rounded-md border px-2 py-0.5 text-xs font-medium tracking-wide ${BREAK_TYPE_CLASSES[type]}`}
    >
      {type}
    </span>
  );
}
