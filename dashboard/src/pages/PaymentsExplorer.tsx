import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { Zap, Plus, ChevronLeft, ChevronRight, RotateCcw, RefreshCw, Search } from 'lucide-react';
import { useMerchant } from '../context/MerchantContext';
import { ApiError, apiClient, generateIdempotencyKey } from '../lib/api';
import { formatMinorCurrency, parseIntegerInput } from '../lib/money';
import type {
  CaptureMethod,
  IdempotencyStormProgress,
  MagicToken,
  PaymentResponse,
  PaymentStatus,
} from '../types/api';
import { PaymentStatusBadge } from '../components/StatusBadge';
import { PaymentAuditDrawer } from '../components/PaymentAuditDrawer';

const PAYMENT_STATUSES: Array<PaymentStatus | ''> = [
  '',
  'CREATED',
  'PENDING_ACQUIRER',
  'AUTHORIZED',
  'CAPTURED',
  'PARTIALLY_REFUNDED',
  'REFUNDED',
  'VOIDED',
  'EXPIRED',
  'FAILED',
];

const MAGIC_TOKENS: Array<{ value: MagicToken; label: string }> = [
  { value: 'tok_approve', label: 'tok_approve (0ms -> APPROVED)' },
  { value: 'tok_decline_funds', label: 'tok_decline_funds (402 insufficient_funds)' },
  { value: 'tok_decline_generic', label: 'tok_decline_generic (402 do_not_honor)' },
  { value: 'tok_slow_3s', label: 'tok_slow_3s (3000ms -> timeout/slow)' },
  { value: 'tok_timeout_before', label: 'tok_timeout_before (hang 15s, no charge)' },
  { value: 'tok_timeout_after', label: 'tok_timeout_after (record APPROVED, hang 15s)' },
  { value: 'tok_error_500', label: 'tok_error_500 (500 Internal Server Error)' },
  { value: 'tok_flaky_30', label: 'tok_flaky_30 (30% 500 / 70% APPROVED)' },
];

export function PaymentsExplorer() {
  const { apiKey, merchant } = useMerchant();
  const queryClient = useQueryClient();

  // Keyset pagination state
  const [statusFilter, setStatusFilter] = useState<PaymentStatus | ''>('');
  const [limit, setLimit] = useState<number>(20);
  const [cursorHistory, setCursorHistory] = useState<Array<string | null>>([]);
  const [currentCursor, setCurrentCursor] = useState<string | null>(null);

  // Create payment form state
  const [orderReference, setOrderReference] = useState(() => `ord_${Date.now().toString(36)}`);
  const [amountMinorInput, setAmountMinorInput] = useState('12500');
  const [currency, setCurrency] = useState('INR');
  const [captureMethod, setCaptureMethod] = useState<CaptureMethod>('MANUAL');
  const [paymentToken, setPaymentToken] = useState<MagicToken>('tok_approve');
  const [formFeedback, setFormFeedback] = useState<{ kind: 'ok' | 'err'; text: string } | null>(
    null,
  );

  // Storm state
  const [stormProgress, setStormProgress] = useState<IdempotencyStormProgress | null>(null);
  const [stormRunning, setStormRunning] = useState(false);

  // Audit Drawer & direct ID lookup state
  const [selectedPayment, setSelectedPayment] = useState<PaymentResponse | null>(null);
  const [lookupIdInput, setLookupIdInput] = useState('');
  const [lookupError, setLookupError] = useState<string | null>(null);
  const [lookupPending, setLookupPending] = useState(false);

  const paymentsQuery = useQuery({
    queryKey: ['payments', apiKey, statusFilter, limit, currentCursor],
    queryFn: () =>
      apiClient.listPayments(apiKey, {
        status: statusFilter,
        limit,
        cursor: currentCursor,
      }),
  });

  const createMutation = useMutation({
    mutationFn: async () => {
      const parsedAmount = parseIntegerInput(amountMinorInput);
      if (!parsedAmount) {
        throw new Error('Amount minor must be a positive integer');
      }
      const key = generateIdempotencyKey('pay');
      const result = await apiClient.createPayment(
        apiKey,
        {
          order_reference: orderReference.trim() || `ord_${Date.now().toString(36)}`,
          amount_minor: parsedAmount,
          currency: currency.toUpperCase(),
          capture_method: captureMethod,
          payment_token: paymentToken,
        },
        key,
      );
      return { ...result, key };
    },
    onSuccess: async ({ payment, status, key }) => {
      setFormFeedback({
        kind: 'ok',
        text: `HTTP ${status} -> ${payment.id} (${payment.status}) [Idempotency-Key: ${key}]`,
      });
      setOrderReference(`ord_${Date.now().toString(36)}`);
      await queryClient.invalidateQueries({ queryKey: ['payments'] });
    },
    onError: (err) => {
      setFormFeedback({
        kind: 'err',
        text: err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message,
      });
    },
  });

  const handleStatusChange = (nextStatus: PaymentStatus | '') => {
    setStatusFilter(nextStatus);
    setCursorHistory([]);
    setCurrentCursor(null);
  };

  const handleNextPage = () => {
    const next = paymentsQuery.data?.next_cursor;
    if (!next) return;
    setCursorHistory((prev) => [...prev, currentCursor]);
    setCurrentCursor(next);
  };

  const handlePrevPage = () => {
    if (cursorHistory.length === 0) return;
    const prevStack = [...cursorHistory];
    const previousCursor = prevStack.pop() ?? null;
    setCursorHistory(prevStack);
    setCurrentCursor(previousCursor);
  };

  const handleResetPagination = () => {
    setCursorHistory([]);
    setCurrentCursor(null);
  };

  const handleLookupPayment = async () => {
    const trimmed = lookupIdInput.trim();
    if (!trimmed) {
      setLookupError('Enter a payment UUID to look up.');
      return;
    }
    setLookupPending(true);
    setLookupError(null);
    try {
      const found = await apiClient.getPayment(apiKey, trimmed);
      setSelectedPayment(found);
    } catch (err) {
      setLookupError(err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message);
    } finally {
      setLookupPending(false);
    }
  };

  const handleStorm = async () => {
    const parsedAmount = parseIntegerInput(amountMinorInput) ?? 10000;
    setStormRunning(true);
    setFormFeedback(null);
    try {
      const payload = {
        order_reference: `storm_${Date.now().toString(36)}`,
        amount_minor: parsedAmount,
        currency: currency.toUpperCase(),
        capture_method: captureMethod,
        payment_token: paymentToken,
      };
      const finalResult = await apiClient.runIdempotencyStorm(apiKey, payload, 100, (progress) => {
        setStormProgress(progress);
      });
      setStormProgress(finalResult);
      await queryClient.invalidateQueries({ queryKey: ['payments'] });
    } finally {
      setStormRunning(false);
    }
  };

  const parsedPreview = parseIntegerInput(amountMinorInput);

  return (
    <div className="space-y-6">
      {/* Create Payment + 100x Idempotency Storm */}
      <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-5">
        <div className="flex flex-wrap items-center justify-between gap-3 border-b border-slate-800 pb-3">
          <div>
            <h2 className="text-base font-semibold text-white">Create Payment &amp; Fault Lab</h2>
            <p className="text-xs text-slate-400">
              Active merchant: <span className="font-semibold text-sky-300">{merchant.name}</span> (
              {merchant.feeBps} bps • {merchant.rateLimitLabel})
            </p>
          </div>
          <button
            type="button"
            disabled={stormRunning}
            onClick={handleStorm}
            className="inline-flex items-center gap-2 rounded-lg border border-amber-500/60 bg-amber-950/70 px-3.5 py-2 text-xs font-semibold text-amber-200 hover:bg-amber-900/70 disabled:opacity-50"
          >
            <Zap className="h-4 w-4 text-amber-400" />
            {stormRunning ? 'Storm In Progress...' : 'Trigger 100x Idempotency Storm'}
          </button>
        </div>

        <form
          className="mt-4 grid grid-cols-1 gap-3 sm:grid-cols-2 lg:grid-cols-6"
          onSubmit={(e) => {
            e.preventDefault();
            createMutation.mutate();
          }}
        >
          <div>
            <label htmlFor="create-order-ref" className="block text-xs font-medium text-slate-300">
              Order Reference
            </label>
            <input
              id="create-order-ref"
              type="text"
              required
              value={orderReference}
              onChange={(e) => setOrderReference(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
            />
          </div>

          <div>
            <label htmlFor="create-amount-minor" className="block text-xs font-medium text-slate-300">
              Amount (minor units)
            </label>
            <input
              id="create-amount-minor"
              type="text"
              inputMode="numeric"
              required
              value={amountMinorInput}
              onChange={(e) => setAmountMinorInput(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
            />
            <span className="mt-1 block font-mono text-[11px] text-slate-400">
              {parsedPreview ? formatMinorCurrency(parsedPreview, currency) : 'Invalid integer'}
            </span>
          </div>

          <div>
            <label htmlFor="create-currency" className="block text-xs font-medium text-slate-300">
              Currency
            </label>
            <select
              id="create-currency"
              value={currency}
              onChange={(e) => setCurrency(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
            >
              <option value="INR">INR</option>
              <option value="USD">USD</option>
              <option value="EUR">EUR</option>
              <option value="GBP">GBP</option>
              <option value="JPY">JPY</option>
            </select>
          </div>

          <div>
            <label htmlFor="create-capture-method" className="block text-xs font-medium text-slate-300">
              Capture Method
            </label>
            <select
              id="create-capture-method"
              value={captureMethod}
              onChange={(e) => setCaptureMethod(e.target.value as CaptureMethod)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
            >
              <option value="MANUAL">MANUAL</option>
              <option value="AUTOMATIC">AUTOMATIC</option>
            </select>
          </div>

          <div>
            <label htmlFor="create-payment-token" className="block text-xs font-medium text-slate-300">
              Magic Token
            </label>
            <select
              id="create-payment-token"
              value={paymentToken}
              onChange={(e) => setPaymentToken(e.target.value as MagicToken)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
            >
              {MAGIC_TOKENS.map((t) => (
                <option key={t.value} value={t.value}>
                  {t.label}
                </option>
              ))}
            </select>
          </div>

          <div className="flex items-end">
            <button
              type="submit"
              disabled={createMutation.isPending}
              className="inline-flex w-full items-center justify-center gap-1.5 rounded-lg bg-sky-600 px-4 py-2 text-xs font-semibold text-white hover:bg-sky-500 disabled:opacity-50"
            >
              <Plus className="h-4 w-4" />
              {createMutation.isPending ? 'Creating...' : 'Create Payment'}
            </button>
          </div>
        </form>

        {formFeedback && (
          <div
            className={`mt-3 rounded-lg border px-3 py-2 font-mono text-xs ${
              formFeedback.kind === 'ok'
                ? 'border-emerald-700/60 bg-emerald-950/60 text-emerald-200'
                : 'border-rose-700/60 bg-rose-950/60 text-rose-200'
            }`}
          >
            {formFeedback.text}
          </div>
        )}

        {stormProgress && (
          <div
            data-testid="storm-results"
            className="mt-4 rounded-lg border border-amber-700/50 bg-slate-950/90 p-4"
          >
            <div className="flex flex-wrap items-center justify-between gap-2 text-xs">
              <span className="font-semibold text-amber-300">
                100x Idempotency Storm ({stormProgress.completed}/{stormProgress.total} completed)
              </span>
              <span className="font-mono text-slate-400">
                Key: {stormProgress.idempotencyKey}
              </span>
            </div>
            <div className="mt-3 grid grid-cols-2 gap-3 sm:grid-cols-5">
              <div className="rounded border border-slate-800 bg-slate-900/70 p-2.5">
                <div className="text-[11px] text-slate-400">Succeeded</div>
                <div data-testid="storm-succeeded" className="font-mono text-base font-bold text-emerald-400">
                  {stormProgress.succeeded}
                </div>
              </div>
              <div className="rounded border border-slate-800 bg-slate-900/70 p-2.5">
                <div className="text-[11px] text-slate-400">Replayed</div>
                <div data-testid="storm-replayed" className="font-mono text-base font-bold text-sky-400">
                  {stormProgress.replayed}
                </div>
              </div>
              <div className="rounded border border-slate-800 bg-slate-900/70 p-2.5">
                <div className="text-[11px] text-slate-400">In-Flight (409)</div>
                <div data-testid="storm-in-flight" className="font-mono text-base font-bold text-amber-400">
                  {stormProgress.in_flight_409}
                </div>
              </div>
              <div className="rounded border border-slate-800 bg-slate-900/70 p-2.5">
                <div className="text-[11px] text-slate-400">Errors</div>
                <div data-testid="storm-errors" className="font-mono text-base font-bold text-rose-400">
                  {stormProgress.errors}
                </div>
              </div>
              <div className="rounded border border-slate-800 bg-slate-900/70 p-2.5">
                <div className="text-[11px] text-slate-400">Unique payment_ids</div>
                <div data-testid="storm-unique-ids" className="font-mono text-base font-bold text-white">
                  {stormProgress.uniquePaymentIds.length}
                </div>
              </div>
            </div>
          </div>
        )}
      </section>

      {/* Payments Table (Keyset Paginated) */}
      <section className="rounded-xl border border-slate-800 bg-slate-900/50">
        <div className="flex flex-wrap items-center justify-between gap-3 border-b border-slate-800 px-5 py-4">
          <div>
            <h2 className="text-base font-semibold text-white">Payments Explorer</h2>
            <p className="text-xs text-slate-400">
              Keyset-paginated (`(created_at, id) &lt; cursor`). Click any row for FSM &amp; Ledger Audit.
            </p>
          </div>
          <div className="flex flex-wrap items-center gap-2">
            <form
              className="flex items-center gap-1.5"
              onSubmit={(e) => {
                e.preventDefault();
                void handleLookupPayment();
              }}
            >
              <input
                type="text"
                aria-label="Search payment ID"
                value={lookupIdInput}
                onChange={(e) => setLookupIdInput(e.target.value)}
                placeholder="Search payment_id (UUID)..."
                className="w-56 rounded-lg border border-slate-700 bg-slate-950 px-2.5 py-1.5 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
              />
              <button
                type="submit"
                disabled={lookupPending}
                className="inline-flex items-center gap-1 rounded-lg border border-slate-700 bg-slate-950 px-2.5 py-1.5 text-xs font-medium text-slate-200 hover:bg-slate-800 disabled:opacity-50"
              >
                <Search className="h-3.5 w-3.5" />
                Lookup
              </button>
            </form>

            <label htmlFor="filter-status" className="sr-only">
              Status filter
            </label>
            <select
              id="filter-status"
              aria-label="Filter by status"
              value={statusFilter}
              onChange={(e) => handleStatusChange(e.target.value as PaymentStatus | '')}
              className="rounded-lg border border-slate-700 bg-slate-950 px-3 py-1.5 text-xs text-white focus:border-sky-500 focus:outline-none"
            >
              {PAYMENT_STATUSES.map((st) => (
                <option key={st || 'ALL'} value={st}>
                  {st || 'All Statuses'}
                </option>
              ))}
            </select>

            <select
              aria-label="Page size"
              value={limit}
              onChange={(e) => {
                setLimit(Number(e.target.value));
                handleResetPagination();
              }}
              className="rounded-lg border border-slate-700 bg-slate-950 px-2.5 py-1.5 text-xs text-white focus:border-sky-500 focus:outline-none"
            >
              <option value={10}>10 / page</option>
              <option value={20}>20 / page</option>
              <option value={50}>50 / page</option>
            </select>

            <button
              type="button"
              onClick={() => paymentsQuery.refetch()}
              className="inline-flex items-center gap-1 rounded-lg border border-slate-700 bg-slate-950 px-3 py-1.5 text-xs font-medium text-slate-200 hover:bg-slate-800"
            >
              <RefreshCw className="h-3.5 w-3.5" />
              Refresh
            </button>
          </div>
        </div>

        {lookupError && (
          <div className="border-b border-rose-800/60 bg-rose-950/50 px-5 py-2 font-mono text-xs text-rose-200">
            {lookupError}
          </div>
        )}

        <div className="overflow-x-auto">
          <table className="w-full text-left text-xs">
            <thead className="border-b border-slate-800 bg-slate-950/60 text-[11px] uppercase tracking-wider text-slate-400">
              <tr>
                <th className="px-4 py-3">Payment ID</th>
                <th className="px-4 py-3">Order Ref</th>
                <th className="px-4 py-3">Status</th>
                <th className="px-4 py-3 text-right">Amount</th>
                <th className="px-4 py-3 text-right">Captured</th>
                <th className="px-4 py-3 text-right">Refunded</th>
                <th className="px-4 py-3">Mode</th>
                <th className="px-4 py-3">Created</th>
              </tr>
            </thead>
            <tbody className="divide-y divide-slate-800/70">
              {paymentsQuery.isLoading ? (
                <tr>
                  <td colSpan={8} className="px-4 py-8 text-center text-slate-400">
                    Loading payments...
                  </td>
                </tr>
              ) : paymentsQuery.isError ? (
                <tr>
                  <td colSpan={8} className="px-4 py-8 text-center text-rose-400">
                    {(paymentsQuery.error as Error)?.message ?? 'Failed to load payments'}
                  </td>
                </tr>
              ) : (paymentsQuery.data?.data ?? []).length === 0 ? (
                <tr>
                  <td colSpan={8} className="px-4 py-8 text-center text-slate-500">
                    No payments found for this merchant/filter.
                  </td>
                </tr>
              ) : (
                (paymentsQuery.data?.data ?? []).map((payment) => (
                  <tr
                    key={payment.id}
                    onClick={() => setSelectedPayment(payment)}
                    className="cursor-pointer transition-colors hover:bg-slate-800/50"
                  >
                    <td className="px-4 py-3 font-mono text-sky-300">{payment.id}</td>
                    <td className="px-4 py-3 font-mono text-slate-200">{payment.order_reference}</td>
                    <td className="px-4 py-3">
                      <PaymentStatusBadge status={payment.status} />
                    </td>
                    <td className="px-4 py-3 text-right font-mono font-medium text-white">
                      {formatMinorCurrency(payment.amount_minor, payment.currency)}
                    </td>
                    <td className="px-4 py-3 text-right font-mono text-emerald-300">
                      {formatMinorCurrency(payment.captured_minor, payment.currency)}
                    </td>
                    <td className="px-4 py-3 text-right font-mono text-indigo-300">
                      {formatMinorCurrency(payment.refunded_minor, payment.currency)}
                    </td>
                    <td className="px-4 py-3 font-mono text-slate-400">{payment.capture_method}</td>
                    <td className="px-4 py-3 font-mono text-[11px] text-slate-400">
                      {new Date(payment.created_at).toLocaleString()}
                    </td>
                  </tr>
                ))
              )}
            </tbody>
          </table>
        </div>

        {/* Keyset Cursor Pagination Footer */}
        <div className="flex flex-wrap items-center justify-between gap-3 border-t border-slate-800 px-5 py-3 text-xs">
          <div className="font-mono text-[11px] text-slate-400">
            Page {cursorHistory.length + 1} • Cursor:{' '}
            {currentCursor ? `${currentCursor.slice(0, 24)}...` : 'HEAD (latest)'}
          </div>
          <div className="flex items-center gap-2">
            <button
              type="button"
              onClick={handleResetPagination}
              disabled={cursorHistory.length === 0}
              className="inline-flex items-center gap-1 rounded-md border border-slate-700 bg-slate-950 px-2.5 py-1.5 text-slate-300 hover:bg-slate-800 disabled:opacity-40"
            >
              <RotateCcw className="h-3.5 w-3.5" />
              First
            </button>
            <button
              type="button"
              onClick={handlePrevPage}
              disabled={cursorHistory.length === 0}
              className="inline-flex items-center gap-1 rounded-md border border-slate-700 bg-slate-950 px-3 py-1.5 text-slate-200 hover:bg-slate-800 disabled:opacity-40"
            >
              <ChevronLeft className="h-3.5 w-3.5" />
              Previous
            </button>
            <button
              type="button"
              onClick={handleNextPage}
              disabled={!paymentsQuery.data?.has_more || !paymentsQuery.data?.next_cursor}
              className="inline-flex items-center gap-1 rounded-md border border-slate-700 bg-slate-950 px-3 py-1.5 text-slate-200 hover:bg-slate-800 disabled:opacity-40"
            >
              Next Page
              <ChevronRight className="h-3.5 w-3.5" />
            </button>
          </div>
        </div>
      </section>

      <PaymentAuditDrawer
        payment={selectedPayment}
        onClose={() => setSelectedPayment(null)}
        onPaymentUpdated={(updated) => setSelectedPayment(updated)}
      />
    </div>
  );
}
