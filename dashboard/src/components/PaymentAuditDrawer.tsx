import { useEffect, useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { X, CheckCircle2, AlertTriangle, ArrowRight, RefreshCw } from 'lucide-react';
import { useMerchant } from '../context/MerchantContext';
import { ApiError, apiClient, generateIdempotencyKey } from '../lib/api';
import { formatMinorCurrency, parseIntegerInput, sumMinorBigInt, toBigIntMinor } from '../lib/money';
import type { LedgerEntryDto, PaymentResponse } from '../types/api';
import { PaymentStatusBadge } from './StatusBadge';

interface PaymentAuditDrawerProps {
  payment: PaymentResponse | null;
  onClose: () => void;
  onPaymentUpdated?: (updated: PaymentResponse) => void;
}

export function PaymentAuditDrawer({
  payment,
  onClose,
  onPaymentUpdated,
}: PaymentAuditDrawerProps) {
  const { apiKey } = useMerchant();
  const queryClient = useQueryClient();

  const [captureAmountInput, setCaptureAmountInput] = useState('');
  const [refundAmountInput, setRefundAmountInput] = useState('');
  const [refundReason, setRefundReason] = useState('Customer requested partial refund');
  const [actionError, setActionError] = useState<string | null>(null);
  const [actionSuccess, setActionSuccess] = useState<string | null>(null);

  useEffect(() => {
    if (payment) {
      setCaptureAmountInput(String(payment.amount_minor));
      const remainingRefundable = toBigIntMinor(payment.captured_minor) - toBigIntMinor(payment.refunded_minor);
      setRefundAmountInput(remainingRefundable > 0n ? remainingRefundable.toString() : '');
      setActionError(null);
      setActionSuccess(null);
    }
  }, [payment?.id, payment?.status, payment?.captured_minor, payment?.refunded_minor]);

  const paymentQuery = useQuery({
    queryKey: ['payment', apiKey, payment?.id],
    queryFn: () => apiClient.getPayment(apiKey, payment!.id),
    enabled: Boolean(payment),
    initialData: payment ?? undefined,
  });

  const activePayment = paymentQuery.data ?? payment;

  const eventsQuery = useQuery({
    queryKey: ['payment-events', apiKey, payment?.id],
    queryFn: () => apiClient.getPaymentEvents(apiKey, payment!.id),
    enabled: Boolean(payment),
  });

  const ledgerQuery = useQuery({
    queryKey: ['payment-ledger', apiKey, payment?.id],
    queryFn: () => apiClient.getPaymentLedger(apiKey, payment!.id),
    enabled: Boolean(payment),
  });

  const invalidateAll = async () => {
    if (!payment) return;
    await Promise.all([
      queryClient.invalidateQueries({ queryKey: ['payments'] }),
      queryClient.invalidateQueries({ queryKey: ['payment', apiKey, payment.id] }),
      queryClient.invalidateQueries({ queryKey: ['payment-events', apiKey, payment.id] }),
      queryClient.invalidateQueries({ queryKey: ['payment-ledger', apiKey, payment.id] }),
    ]);
  };

  const captureMutation = useMutation({
    mutationFn: async () => {
      if (!activePayment) throw new Error('No payment selected');
      const trimmed = captureAmountInput.trim();
      const body = trimmed ? { amount_minor: parseIntegerInput(trimmed) ?? 0 } : {};
      if (trimmed && (!body.amount_minor || body.amount_minor <= 0)) {
        throw new Error('Capture amount must be a positive integer in minor units');
      }
      const key = generateIdempotencyKey('cap');
      const updated = await apiClient.capturePayment(apiKey, activePayment.id, body, key);
      return { updated, key };
    },
    onSuccess: async ({ updated, key }) => {
      setActionError(null);
      setActionSuccess(`Captured via Idempotency-Key ${key}`);
      onPaymentUpdated?.(updated);
      await invalidateAll();
    },
    onError: (err) => {
      setActionSuccess(null);
      setActionError(err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message);
    },
  });

  const voidMutation = useMutation({
    mutationFn: async () => {
      if (!activePayment) throw new Error('No payment selected');
      const key = generateIdempotencyKey('void');
      const updated = await apiClient.voidPayment(apiKey, activePayment.id, key);
      return { updated, key };
    },
    onSuccess: async ({ updated, key }) => {
      setActionError(null);
      setActionSuccess(`Voided via Idempotency-Key ${key}`);
      onPaymentUpdated?.(updated);
      await invalidateAll();
    },
    onError: (err) => {
      setActionSuccess(null);
      setActionError(err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message);
    },
  });

  const refundMutation = useMutation({
    mutationFn: async () => {
      if (!activePayment) throw new Error('No payment selected');
      const parsed = parseIntegerInput(refundAmountInput);
      if (!parsed) {
        throw new Error('Refund amount must be a positive integer in minor units');
      }
      const key = generateIdempotencyKey('ref');
      const refund = await apiClient.refundPayment(
        apiKey,
        activePayment.id,
        {
          amount_minor: parsed,
          reason: refundReason.trim() || undefined,
        },
        key,
      );
      return { refund, key };
    },
    onSuccess: async ({ refund, key }) => {
      setActionError(null);
      setActionSuccess(`Refund ${refund.status} (${refund.id}) via Idempotency-Key ${key}`);
      await invalidateAll();
      if (activePayment) {
        const refreshed = await apiClient.getPayment(apiKey, activePayment.id);
        onPaymentUpdated?.(refreshed);
      }
    },
    onError: (err) => {
      setActionSuccess(null);
      setActionError(err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message);
    },
  });

  if (!activePayment) {
    return null;
  }

  const allEntries: LedgerEntryDto[] = (ledgerQuery.data ?? []).flatMap((txn) => txn.entries);
  const debitTotal = sumMinorBigInt(
    allEntries.filter((e) => e.direction === 'D').map((e) => e.amount_minor),
  );
  const creditTotal = sumMinorBigInt(
    allEntries.filter((e) => e.direction === 'C').map((e) => e.amount_minor),
  );
  const isBalanced = debitTotal === creditTotal;

  const canCaptureOrVoid = activePayment.status === 'AUTHORIZED';
  const canRefund =
    activePayment.status === 'CAPTURED' || activePayment.status === 'PARTIALLY_REFUNDED';
  const isBusy =
    captureMutation.isPending || voidMutation.isPending || refundMutation.isPending;

  return (
    <div
      className="fixed inset-0 z-50 flex justify-end bg-black/70 backdrop-blur-sm"
      role="dialog"
      aria-modal="true"
      aria-label="Payment Audit Drawer"
    >
      <div className="flex h-full w-full max-w-5xl flex-col border-l border-slate-800 bg-slate-950 shadow-2xl">
        {/* Header */}
        <div className="flex items-start justify-between border-b border-slate-800 px-6 py-4">
          <div>
            <div className="flex items-center gap-3">
              <h2 className="text-lg font-semibold text-white">Payment Audit Drawer</h2>
              <PaymentStatusBadge status={activePayment.status} />
              <span className="rounded bg-slate-900 px-2 py-0.5 font-mono text-xs text-slate-400">
                v{activePayment.version}
              </span>
            </div>
            <p className="mt-1 font-mono text-xs text-slate-400">
              ID: {activePayment.id} • Acquirer Ref: {activePayment.acquirer_ref} • Order:{' '}
              {activePayment.order_reference}
            </p>
          </div>
          <div className="flex items-center gap-2">
            <button
              type="button"
              onClick={() => invalidateAll()}
              className="inline-flex items-center gap-1 rounded-lg border border-slate-700 bg-slate-900 px-3 py-1.5 text-xs font-medium text-slate-200 hover:bg-slate-800"
            >
              <RefreshCw className="h-3.5 w-3.5" />
              Refresh
            </button>
            <button
              type="button"
              onClick={onClose}
              aria-label="Close Audit Drawer"
              className="rounded-lg border border-slate-700 bg-slate-900 p-1.5 text-slate-300 hover:bg-slate-800 hover:text-white"
            >
              <X className="h-4 w-4" />
            </button>
          </div>
        </div>

        {/* Summary & Contextual Actions */}
        <div className="border-b border-slate-800 bg-slate-900/50 px-6 py-4">
          <div className="grid grid-cols-2 gap-4 sm:grid-cols-4">
            <div className="rounded-lg border border-slate-800 bg-slate-950/80 p-3">
              <div className="text-xs text-slate-400">Authorized Amount</div>
              <div className="mt-1 font-mono text-base font-semibold text-white">
                {formatMinorCurrency(activePayment.amount_minor, activePayment.currency)}
              </div>
              <div className="font-mono text-[11px] text-slate-500">
                {activePayment.amount_minor} minor ({activePayment.currency})
              </div>
            </div>
            <div className="rounded-lg border border-slate-800 bg-slate-950/80 p-3">
              <div className="text-xs text-slate-400">Captured</div>
              <div className="mt-1 font-mono text-base font-semibold text-emerald-400">
                {formatMinorCurrency(activePayment.captured_minor, activePayment.currency)}
              </div>
              <div className="font-mono text-[11px] text-slate-500">
                {activePayment.captured_minor} minor • {activePayment.capture_method}
              </div>
            </div>
            <div className="rounded-lg border border-slate-800 bg-slate-950/80 p-3">
              <div className="text-xs text-slate-400">Refunded</div>
              <div className="mt-1 font-mono text-base font-semibold text-indigo-300">
                {formatMinorCurrency(activePayment.refunded_minor, activePayment.currency)}
              </div>
              <div className="font-mono text-[11px] text-slate-500">
                {activePayment.refunded_minor} minor
              </div>
            </div>
            <div className="rounded-lg border border-slate-800 bg-slate-950/80 p-3">
              <div className="text-xs text-slate-400">Failure Info</div>
              <div className="mt-1 font-mono text-xs text-slate-200">
                {activePayment.failure_code ?? 'None'}
              </div>
              <div className="truncate text-[11px] text-slate-500">
                {activePayment.failure_message ?? 'Healthy'}
              </div>
            </div>
          </div>

          {/* Action Controls */}
          <div className="mt-4 flex flex-wrap items-end gap-3">
            {canCaptureOrVoid && (
              <>
                <div className="flex items-end gap-2">
                  <div>
                    <label
                      htmlFor="drawer-capture-amount"
                      className="block text-[11px] font-medium text-slate-400"
                    >
                      Capture Amount (minor)
                    </label>
                    <input
                      id="drawer-capture-amount"
                      type="text"
                      inputMode="numeric"
                      value={captureAmountInput}
                      onChange={(e) => setCaptureAmountInput(e.target.value)}
                      className="mt-1 w-36 rounded-md border border-slate-700 bg-slate-950 px-2.5 py-1.5 font-mono text-xs text-white focus:border-emerald-500 focus:outline-none"
                    />
                  </div>
                  <button
                    type="button"
                    disabled={isBusy}
                    onClick={() => captureMutation.mutate()}
                    className="rounded-md bg-emerald-600 px-3 py-1.5 text-xs font-semibold text-white hover:bg-emerald-500 disabled:opacity-50"
                  >
                    {captureMutation.isPending ? 'Capturing...' : 'Capture'}
                  </button>
                </div>

                <button
                  type="button"
                  disabled={isBusy}
                  onClick={() => voidMutation.mutate()}
                  className="rounded-md border border-amber-600/60 bg-amber-950/60 px-3 py-1.5 text-xs font-semibold text-amber-200 hover:bg-amber-900/60 disabled:opacity-50"
                >
                  {voidMutation.isPending ? 'Voiding...' : 'Void'}
                </button>
              </>
            )}

            {canRefund && (
              <div className="flex flex-wrap items-end gap-2">
                <div>
                  <label
                    htmlFor="drawer-refund-amount"
                    className="block text-[11px] font-medium text-slate-400"
                  >
                    Refund Amount (minor)
                  </label>
                  <input
                    id="drawer-refund-amount"
                    type="text"
                    inputMode="numeric"
                    value={refundAmountInput}
                    onChange={(e) => setRefundAmountInput(e.target.value)}
                    className="mt-1 w-32 rounded-md border border-slate-700 bg-slate-950 px-2.5 py-1.5 font-mono text-xs text-white focus:border-indigo-500 focus:outline-none"
                  />
                </div>
                <div>
                  <label
                    htmlFor="drawer-refund-reason"
                    className="block text-[11px] font-medium text-slate-400"
                  >
                    Reason
                  </label>
                  <input
                    id="drawer-refund-reason"
                    type="text"
                    value={refundReason}
                    onChange={(e) => setRefundReason(e.target.value)}
                    className="mt-1 w-56 rounded-md border border-slate-700 bg-slate-950 px-2.5 py-1.5 text-xs text-white focus:border-indigo-500 focus:outline-none"
                  />
                </div>
                <button
                  type="button"
                  disabled={isBusy}
                  onClick={() => refundMutation.mutate()}
                  className="rounded-md bg-indigo-600 px-3 py-1.5 text-xs font-semibold text-white hover:bg-indigo-500 disabled:opacity-50"
                >
                  {refundMutation.isPending ? 'Refunding...' : 'Refund'}
                </button>
              </div>
            )}

            {!canCaptureOrVoid && !canRefund && (
              <p className="text-xs text-slate-400">
                No capture/void/refund transitions available in <span className="font-mono">{activePayment.status}</span> state.
              </p>
            )}
          </div>

          {actionError && (
            <div className="mt-3 rounded-md border border-rose-700/60 bg-rose-950/60 px-3 py-2 text-xs text-rose-200">
              {actionError}
            </div>
          )}
          {actionSuccess && (
            <div className="mt-3 rounded-md border border-emerald-700/60 bg-emerald-950/60 px-3 py-2 text-xs text-emerald-200">
              {actionSuccess}
            </div>
          )}
        </div>

        {/* Side-by-side FSM Timeline & Double-Entry Ledger */}
        <div className="grid flex-1 grid-cols-1 gap-6 overflow-y-auto p-6 lg:grid-cols-2">
          {/* Left: FSM Event Timeline */}
          <section className="flex flex-col rounded-xl border border-slate-800 bg-slate-900/40">
            <div className="border-b border-slate-800 px-4 py-3">
              <h3 className="text-sm font-semibold text-white">FSM Event Timeline</h3>
              <p className="text-xs text-slate-400">Immutable state transitions (`payment_events`)</p>
            </div>
            <div className="flex-1 p-4">
              {eventsQuery.isLoading ? (
                <p className="text-xs text-slate-400">Loading FSM events...</p>
              ) : eventsQuery.isError ? (
                <p className="text-xs text-rose-400">Failed to load payment events.</p>
              ) : (eventsQuery.data ?? []).length === 0 ? (
                <p className="text-xs text-slate-500">No events recorded.</p>
              ) : (
                <ol className="space-y-3">
                  {(eventsQuery.data ?? []).map((evt) => (
                    <li
                      key={evt.id}
                      className="rounded-lg border border-slate-800 bg-slate-950/70 p-3"
                    >
                      <div className="flex items-center justify-between gap-2">
                        <div className="flex items-center gap-1.5 font-mono text-xs font-semibold text-slate-100">
                          <span className="text-slate-400">{evt.from_status ?? 'NULL'}</span>
                          <ArrowRight className="h-3 w-3 text-sky-400" />
                          <span className="text-sky-300">{evt.to_status}</span>
                        </div>
                        <span className="font-mono text-[11px] text-slate-500">
                          {new Date(evt.created_at).toLocaleString()}
                        </span>
                      </div>
                      <div className="mt-1.5 flex flex-wrap items-center gap-3 text-[11px] text-slate-400">
                        <span>Actor: {evt.actor}</span>
                        {evt.reason && <span>Reason: {evt.reason}</span>}
                        {evt.request_id && (
                          <span className="font-mono text-slate-500">req: {evt.request_id}</span>
                        )}
                      </div>
                    </li>
                  ))}
                </ol>
              )}
            </div>
          </section>

          {/* Right: Double-Entry Ledger Table */}
          <section className="flex flex-col rounded-xl border border-slate-800 bg-slate-900/40">
            <div className="flex items-center justify-between border-b border-slate-800 px-4 py-3">
              <div>
                <h3 className="text-sm font-semibold text-white">Double-Entry Ledger</h3>
                <p className="text-xs text-slate-400">Balanced journal postings (`ledger_entries`)</p>
              </div>
              {allEntries.length > 0 && (
                <span
                  data-testid="ledger-balance-badge"
                  className={`inline-flex items-center gap-1.5 rounded-full border px-2.5 py-1 text-xs font-semibold ${
                    isBalanced
                      ? 'border-emerald-700/70 bg-emerald-950/70 text-emerald-300'
                      : 'border-rose-700/70 bg-rose-950/70 text-rose-300'
                  }`}
                >
                  {isBalanced ? (
                    <>
                      <CheckCircle2 className="h-3.5 w-3.5" />
                      Balanced (D == C)
                    </>
                  ) : (
                    <>
                      <AlertTriangle className="h-3.5 w-3.5" />
                      Imbalanced
                    </>
                  )}
                </span>
              )}
            </div>

            <div className="flex-1 p-4">
              {ledgerQuery.isLoading ? (
                <p className="text-xs text-slate-400">Loading ledger postings...</p>
              ) : ledgerQuery.isError ? (
                <p className="text-xs text-rose-400">Failed to load ledger entries.</p>
              ) : (ledgerQuery.data ?? []).length === 0 ? (
                <p className="text-xs text-slate-500">
                  No ledger transactions posted yet (ledger posts on CAPTURE / REFUND).
                </p>
              ) : (
                <div className="space-y-4">
                  {(ledgerQuery.data ?? []).map((txn) => (
                    <div
                      key={txn.id}
                      className="overflow-hidden rounded-lg border border-slate-800 bg-slate-950/80"
                    >
                      <div className="flex items-center justify-between border-b border-slate-800 bg-slate-900/70 px-3 py-2">
                        <div className="flex items-center gap-2">
                          <span className="rounded bg-sky-950 px-2 py-0.5 font-mono text-[11px] font-semibold text-sky-300">
                            {txn.kind}
                          </span>
                          <span className="font-mono text-[11px] text-slate-400">
                            {txn.idempotency_ref}
                          </span>
                        </div>
                        <span className="font-mono text-[11px] text-slate-500">
                          {new Date(txn.created_at).toLocaleTimeString()}
                        </span>
                      </div>
                      <table className="w-full text-left text-xs">
                        <thead className="border-b border-slate-800/80 text-[11px] uppercase text-slate-400">
                          <tr>
                            <th className="px-3 py-2">Account</th>
                            <th className="px-3 py-2">Type</th>
                            <th className="px-3 py-2 text-right">Debit (D)</th>
                            <th className="px-3 py-2 text-right">Credit (C)</th>
                          </tr>
                        </thead>
                        <tbody className="divide-y divide-slate-800/60">
                          {txn.entries.map((entry) => (
                            <tr key={entry.id}>
                              <td className="px-3 py-2 font-mono text-[11px] text-slate-200">
                                {entry.account_code}
                              </td>
                              <td className="px-3 py-2 text-[11px] text-slate-400">
                                {entry.account_type}
                              </td>
                              <td className="px-3 py-2 text-right font-mono text-emerald-300">
                                {entry.direction === 'D'
                                  ? formatMinorCurrency(entry.amount_minor, entry.currency)
                                  : '—'}
                              </td>
                              <td className="px-3 py-2 text-right font-mono text-indigo-300">
                                {entry.direction === 'C'
                                  ? formatMinorCurrency(entry.amount_minor, entry.currency)
                                  : '—'}
                              </td>
                            </tr>
                          ))}
                        </tbody>
                      </table>
                    </div>
                  ))}

                  {/* Global D vs C Totals */}
                  <div className="flex items-center justify-between rounded-lg border border-slate-800 bg-slate-900/70 px-4 py-3 text-xs">
                    <span className="font-semibold text-slate-300">Total Posted (All Txns)</span>
                    <div className="flex items-center gap-6 font-mono">
                      <span data-testid="ledger-total-debit" className="text-emerald-300">
                        D: {formatMinorCurrency(debitTotal, activePayment.currency)}
                      </span>
                      <span data-testid="ledger-total-credit" className="text-indigo-300">
                        C: {formatMinorCurrency(creditTotal, activePayment.currency)}
                      </span>
                    </div>
                  </div>
                </div>
              )}
            </div>
          </section>
        </div>
      </div>
    </div>
  );
}
