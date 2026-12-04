import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { Play, Scale, CheckCircle2, RefreshCw } from 'lucide-react';
import { useMerchant } from '../context/MerchantContext';
import { ApiError, apiClient } from '../lib/api';
import { formatMinorCurrency, parseIntegerInput } from '../lib/money';
import type { ReconBreakDto } from '../types/api';
import { BreakStatusBadge, BreakTypeBadge } from '../components/StatusBadge';

function todayIsoDate(): string {
  return new Date().toISOString().slice(0, 10);
}

export function SettlementsReconPage() {
  const { apiKey } = useMerchant();
  const queryClient = useQueryClient();

  const [settlementDate, setSettlementDate] = useState<string>(todayIsoDate);
  const [selectedRunId, setSelectedRunId] = useState<string | null>(null);
  const [statusMessage, setStatusMessage] = useState<string | null>(null);
  const [errorMessage, setErrorMessage] = useState<string | null>(null);

  // Break resolution state
  const [resolvingBreak, setResolvingBreak] = useState<ReconBreakDto | null>(null);
  const [resolveStatus, setResolveStatus] = useState<'RESOLVED' | 'WRITTEN_OFF'>('RESOLVED');
  const [resolutionNote, setResolutionNote] = useState('Verified against acquirer report');
  const [createAdjustment, setCreateAdjustment] = useState(false);
  const [adjustmentAmountInput, setAdjustmentAmountInput] = useState('');
  const [adjustmentCurrency, setAdjustmentCurrency] = useState('INR');

  const settlementsQuery = useQuery({
    queryKey: ['settlements', apiKey],
    queryFn: () => apiClient.listSettlements(apiKey),
  });

  const reconRunsQuery = useQuery({
    queryKey: ['recon-runs', apiKey],
    queryFn: () => apiClient.listReconRuns(apiKey),
  });

  const activeRunId = selectedRunId ?? reconRunsQuery.data?.[0]?.id ?? null;

  const breaksQuery = useQuery({
    queryKey: ['recon-breaks', apiKey, activeRunId],
    queryFn: () => apiClient.listReconBreaks(apiKey, activeRunId!),
    enabled: Boolean(activeRunId),
  });

  const runSettlementMutation = useMutation({
    mutationFn: () => apiClient.runSettlements(apiKey, { settlement_date: settlementDate }),
    onSuccess: async (batches) => {
      setErrorMessage(null);
      setStatusMessage(
        `Settlement run completed for ${settlementDate}: ${batches.length} batch(es) returned.`,
      );
      await queryClient.invalidateQueries({ queryKey: ['settlements'] });
    },
    onError: (err) => {
      setStatusMessage(null);
      setErrorMessage(err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message);
    },
  });

  const runReconMutation = useMutation({
    mutationFn: () => apiClient.runReconciliation(apiKey, { settlement_date: settlementDate }),
    onSuccess: async (run) => {
      setErrorMessage(null);
      setSelectedRunId(run.id);
      setStatusMessage(
        `Reconciliation ${run.id} completed (${run.matched_count} matched, ${run.break_count} break(s)).`,
      );
      await Promise.all([
        queryClient.invalidateQueries({ queryKey: ['recon-runs'] }),
        queryClient.invalidateQueries({ queryKey: ['recon-breaks'] }),
      ]);
    },
    onError: (err) => {
      setStatusMessage(null);
      setErrorMessage(err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message);
    },
  });

  const resolveBreakMutation = useMutation({
    mutationFn: async () => {
      if (!resolvingBreak) throw new Error('No break selected');
      let adjAmount: number | undefined;
      if (createAdjustment) {
        const parsed = parseIntegerInput(adjustmentAmountInput);
        if (!parsed) {
          throw new Error('Adjustment amount must be a positive integer in minor units');
        }
        adjAmount = parsed;
      }
      return apiClient.resolveReconBreak(apiKey, resolvingBreak.id, {
        status: resolveStatus,
        resolution_note: resolutionNote.trim() || undefined,
        create_adjustment: createAdjustment,
        adjustment_amount_minor: adjAmount,
        currency: createAdjustment ? adjustmentCurrency.toUpperCase() : undefined,
      });
    },
    onSuccess: async (updated) => {
      setErrorMessage(null);
      setStatusMessage(`Break ${updated.id} marked ${updated.status}.`);
      setResolvingBreak(null);
      await queryClient.invalidateQueries({ queryKey: ['recon-breaks'] });
    },
    onError: (err) => {
      setStatusMessage(null);
      setErrorMessage(err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message);
    },
  });

  return (
    <div className="space-y-6">
      {/* Action Bar */}
      <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-5">
        <div className="flex flex-wrap items-end justify-between gap-4">
          <div>
            <h2 className="text-base font-semibold text-white">
              T+1 Settlement &amp; 3-Way Reconciliation
            </h2>
            <p className="text-xs text-slate-400">
              Trigger ledger-driven merchant payouts and reconcile internal postings against acquirer CSVs.
            </p>
          </div>
          <div className="flex flex-wrap items-end gap-3">
            <div>
              <label htmlFor="settlement-date-input" className="block text-xs font-medium text-slate-300">
                Settlement Date
              </label>
              <input
                id="settlement-date-input"
                type="date"
                value={settlementDate}
                onChange={(e) => setSettlementDate(e.target.value)}
                className="mt-1 rounded-lg border border-slate-700 bg-slate-950 px-3 py-1.5 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
              />
            </div>

            <button
              type="button"
              disabled={runSettlementMutation.isPending}
              onClick={() => runSettlementMutation.mutate()}
              className="inline-flex items-center gap-1.5 rounded-lg bg-emerald-600 px-4 py-2 text-xs font-semibold text-white hover:bg-emerald-500 disabled:opacity-50"
            >
              <Play className="h-3.5 w-3.5" />
              {runSettlementMutation.isPending ? 'Running Settlement...' : 'Run T+1 Settlement'}
            </button>

            <button
              type="button"
              disabled={runReconMutation.isPending}
              onClick={() => runReconMutation.mutate()}
              className="inline-flex items-center gap-1.5 rounded-lg bg-sky-600 px-4 py-2 text-xs font-semibold text-white hover:bg-sky-500 disabled:opacity-50"
            >
              <Scale className="h-3.5 w-3.5" />
              {runReconMutation.isPending ? 'Running Recon...' : 'Run 3-Way Reconciliation'}
            </button>
          </div>
        </div>

        {statusMessage && (
          <div className="mt-3 rounded-lg border border-emerald-700/60 bg-emerald-950/60 px-3 py-2 text-xs text-emerald-200">
            {statusMessage}
          </div>
        )}
        {errorMessage && (
          <div className="mt-3 rounded-lg border border-rose-700/60 bg-rose-950/60 px-3 py-2 text-xs text-rose-200">
            {errorMessage}
          </div>
        )}
      </section>

      {/* Settlement Batches */}
      <section className="rounded-xl border border-slate-800 bg-slate-900/50">
        <div className="flex items-center justify-between border-b border-slate-800 px-5 py-3">
          <h3 className="text-sm font-semibold text-white">Settlement Batches</h3>
          <button
            type="button"
            onClick={() => settlementsQuery.refetch()}
            className="inline-flex items-center gap-1 rounded-md border border-slate-700 bg-slate-950 px-2.5 py-1 text-xs text-slate-300 hover:bg-slate-800"
          >
            <RefreshCw className="h-3 w-3" />
            Refresh
          </button>
        </div>
        <div className="overflow-x-auto">
          <table className="w-full text-left text-xs">
            <thead className="border-b border-slate-800 bg-slate-950/60 text-[11px] uppercase text-slate-400">
              <tr>
                <th className="px-4 py-2.5">Batch ID</th>
                <th className="px-4 py-2.5">Date</th>
                <th className="px-4 py-2.5">Currency</th>
                <th className="px-4 py-2.5 text-right">Gross Capture</th>
                <th className="px-4 py-2.5 text-right">Refunds</th>
                <th className="px-4 py-2.5 text-right">Platform Fee</th>
                <th className="px-4 py-2.5 text-right">Net Payout</th>
                <th className="px-4 py-2.5">Status</th>
              </tr>
            </thead>
            <tbody className="divide-y divide-slate-800/70">
              {settlementsQuery.isLoading ? (
                <tr>
                  <td colSpan={8} className="px-4 py-6 text-center text-slate-400">
                    Loading settlements...
                  </td>
                </tr>
              ) : (settlementsQuery.data ?? []).length === 0 ? (
                <tr>
                  <td colSpan={8} className="px-4 py-6 text-center text-slate-500">
                    No settlement batches generated yet.
                  </td>
                </tr>
              ) : (
                (settlementsQuery.data ?? []).map((s) => (
                  <tr key={s.id} className="hover:bg-slate-800/40">
                    <td className="px-4 py-2.5 font-mono text-sky-300">{s.id}</td>
                    <td className="px-4 py-2.5 font-mono text-slate-200">{s.settlement_date}</td>
                    <td className="px-4 py-2.5 font-mono text-slate-300">{s.currency}</td>
                    <td className="px-4 py-2.5 text-right font-mono text-slate-200">
                      {formatMinorCurrency(s.gross_capture_minor, s.currency)}
                    </td>
                    <td className="px-4 py-2.5 text-right font-mono text-amber-300">
                      {formatMinorCurrency(s.refund_minor, s.currency)}
                    </td>
                    <td className="px-4 py-2.5 text-right font-mono text-slate-300">
                      {formatMinorCurrency(s.fee_minor, s.currency)}
                    </td>
                    <td className="px-4 py-2.5 text-right font-mono font-semibold text-emerald-400">
                      {formatMinorCurrency(s.net_payout_minor, s.currency)}
                    </td>
                    <td className="px-4 py-2.5">
                      <span className="rounded border border-emerald-700/60 bg-emerald-950/60 px-2 py-0.5 font-mono text-[11px] text-emerald-300">
                        {s.status}
                      </span>
                    </td>
                  </tr>
                ))
              )}
            </tbody>
          </table>
        </div>
      </section>

      {/* Reconciliation Runs & Breaks */}
      <div className="grid grid-cols-1 gap-6 lg:grid-cols-3">
        {/* Runs list */}
        <section className="rounded-xl border border-slate-800 bg-slate-900/50">
          <div className="border-b border-slate-800 px-4 py-3">
            <h3 className="text-sm font-semibold text-white">Reconciliation Runs</h3>
            <p className="text-xs text-slate-400">Select a run to inspect discrepancies</p>
          </div>
          <div className="divide-y divide-slate-800">
            {reconRunsQuery.isLoading ? (
              <p className="p-4 text-xs text-slate-400">Loading runs...</p>
            ) : (reconRunsQuery.data ?? []).length === 0 ? (
              <p className="p-4 text-xs text-slate-500">No reconciliation runs yet.</p>
            ) : (
              (reconRunsQuery.data ?? []).map((run) => {
                const isSelected = run.id === activeRunId;
                return (
                  <button
                    key={run.id}
                    type="button"
                    onClick={() => setSelectedRunId(run.id)}
                    className={`w-full px-4 py-3 text-left transition-colors ${
                      isSelected ? 'bg-sky-950/50' : 'hover:bg-slate-800/40'
                    }`}
                  >
                    <div className="flex items-center justify-between">
                      <span className="font-mono text-xs font-semibold text-white">
                        {run.settlement_date}
                      </span>
                      <span
                        className={`rounded px-2 py-0.5 font-mono text-[11px] ${
                          run.break_count > 0
                            ? 'bg-rose-950 text-rose-300'
                            : 'bg-emerald-950 text-emerald-300'
                        }`}
                      >
                        {run.break_count} break(s)
                      </span>
                    </div>
                    <div className="mt-1 flex items-center justify-between font-mono text-[11px] text-slate-400">
                      <span>
                        Int {run.total_internal_rows} / Acq {run.total_acquirer_rows}
                      </span>
                      <span>Matched: {run.matched_count}</span>
                    </div>
                  </button>
                );
              })
            )}
          </div>
        </section>

        {/* Breaks table */}
        <section className="rounded-xl border border-slate-800 bg-slate-900/50 lg:col-span-2">
          <div className="border-b border-slate-800 px-4 py-3">
            <h3 className="text-sm font-semibold text-white">Reconciliation Breaks Queue</h3>
            <p className="font-mono text-[11px] text-slate-400">
              {activeRunId ? `Run: ${activeRunId}` : 'Select a reconciliation run'}
            </p>
          </div>
          <div className="overflow-x-auto">
            <table className="w-full text-left text-xs">
              <thead className="border-b border-slate-800 bg-slate-950/60 text-[11px] uppercase text-slate-400">
                <tr>
                  <th className="px-3 py-2.5">Type</th>
                  <th className="px-3 py-2.5">Acquirer Ref</th>
                  <th className="px-3 py-2.5 text-right">Internal</th>
                  <th className="px-3 py-2.5 text-right">Acquirer</th>
                  <th className="px-3 py-2.5">Status</th>
                  <th className="px-3 py-2.5 text-right">Action</th>
                </tr>
              </thead>
              <tbody className="divide-y divide-slate-800/70">
                {breaksQuery.isLoading ? (
                  <tr>
                    <td colSpan={6} className="px-4 py-6 text-center text-slate-400">
                      Loading breaks...
                    </td>
                  </tr>
                ) : (breaksQuery.data ?? []).length === 0 ? (
                  <tr>
                    <td colSpan={6} className="px-4 py-6 text-center text-slate-500">
                      {activeRunId ? 'Zero breaks for this run.' : 'No run selected.'}
                    </td>
                  </tr>
                ) : (
                  (breaksQuery.data ?? []).map((brk) => (
                    <tr key={brk.id} className="hover:bg-slate-800/40">
                      <td className="px-3 py-2.5">
                        <BreakTypeBadge type={brk.break_type} />
                      </td>
                      <td className="px-3 py-2.5 font-mono text-slate-200">
                        {brk.acquirer_ref ?? '—'}
                      </td>
                      <td className="px-3 py-2.5 text-right font-mono text-slate-200">
                        {brk.internal_amount_minor ?? '—'}
                      </td>
                      <td className="px-3 py-2.5 text-right font-mono text-slate-200">
                        {brk.acquirer_amount_minor ?? '—'}
                      </td>
                      <td className="px-3 py-2.5">
                        <BreakStatusBadge status={brk.status} />
                      </td>
                      <td className="px-3 py-2.5 text-right">
                        {brk.status === 'OPEN' || brk.status === 'INVESTIGATING' ? (
                          <button
                            type="button"
                            onClick={() => {
                              setResolvingBreak(brk);
                              setResolveStatus('RESOLVED');
                              setCreateAdjustment(false);
                              setAdjustmentAmountInput('');
                            }}
                            className="rounded-md bg-sky-600 px-2.5 py-1 text-[11px] font-semibold text-white hover:bg-sky-500"
                          >
                            Resolve / Write-Off
                          </button>
                        ) : (
                          <span className="inline-flex items-center gap-1 text-[11px] text-slate-400">
                            <CheckCircle2 className="h-3.5 w-3.5 text-emerald-400" />
                            {brk.resolution_note || brk.status}
                          </span>
                        )}
                      </td>
                    </tr>
                  ))
                )}
              </tbody>
            </table>
          </div>
        </section>
      </div>

      {/* Break Resolution Modal / Panel */}
      {resolvingBreak && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center bg-black/70 p-4"
          role="dialog"
          aria-modal="true"
          aria-label="Resolve Reconciliation Break"
        >
          <div className="w-full max-w-lg rounded-xl border border-slate-700 bg-slate-950 p-6 shadow-2xl">
            <h3 className="text-base font-semibold text-white">Resolve Reconciliation Break</h3>
            <p className="mt-1 font-mono text-xs text-slate-400">
              {resolvingBreak.id} • {resolvingBreak.break_type} •{' '}
              {resolvingBreak.acquirer_ref ?? 'No acquirer_ref'}
            </p>

            <div className="mt-4 space-y-3">
              <div>
                <label htmlFor="resolve-status" className="block text-xs font-medium text-slate-300">
                  Resolution Outcome
                </label>
                <select
                  id="resolve-status"
                  value={resolveStatus}
                  onChange={(e) => setResolveStatus(e.target.value as 'RESOLVED' | 'WRITTEN_OFF')}
                  className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-3 py-2 text-xs text-white"
                >
                  <option value="RESOLVED">RESOLVED</option>
                  <option value="WRITTEN_OFF">WRITTEN_OFF</option>
                </select>
              </div>

              <div>
                <label htmlFor="resolve-note" className="block text-xs font-medium text-slate-300">
                  Resolution Note
                </label>
                <input
                  id="resolve-note"
                  type="text"
                  value={resolutionNote}
                  onChange={(e) => setResolutionNote(e.target.value)}
                  className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-3 py-2 text-xs text-white"
                />
              </div>

              <label className="flex items-center gap-2 text-xs text-slate-300">
                <input
                  type="checkbox"
                  checked={createAdjustment}
                  onChange={(e) => setCreateAdjustment(e.target.checked)}
                  className="rounded border-slate-700 bg-slate-900"
                />
                Post balanced RECON_ADJUSTMENT ledger entry
              </label>

              {createAdjustment && (
                <div className="grid grid-cols-2 gap-3">
                  <div>
                    <label
                      htmlFor="adj-amount-minor"
                      className="block text-xs font-medium text-slate-300"
                    >
                      Adjustment Minor Units
                    </label>
                    <input
                      id="adj-amount-minor"
                      type="text"
                      inputMode="numeric"
                      value={adjustmentAmountInput}
                      onChange={(e) => setAdjustmentAmountInput(e.target.value)}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-3 py-2 font-mono text-xs text-white"
                    />
                  </div>
                  <div>
                    <label htmlFor="adj-currency" className="block text-xs font-medium text-slate-300">
                      Currency
                    </label>
                    <input
                      id="adj-currency"
                      type="text"
                      maxLength={3}
                      value={adjustmentCurrency}
                      onChange={(e) => setAdjustmentCurrency(e.target.value.toUpperCase())}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-3 py-2 font-mono text-xs text-white"
                    />
                  </div>
                </div>
              )}
            </div>

            <div className="mt-6 flex justify-end gap-2">
              <button
                type="button"
                onClick={() => setResolvingBreak(null)}
                className="rounded-lg border border-slate-700 px-4 py-2 text-xs font-medium text-slate-300 hover:bg-slate-900"
              >
                Cancel
              </button>
              <button
                type="button"
                disabled={resolveBreakMutation.isPending}
                onClick={() => resolveBreakMutation.mutate()}
                className="rounded-lg bg-sky-600 px-4 py-2 text-xs font-semibold text-white hover:bg-sky-500 disabled:opacity-50"
              >
                {resolveBreakMutation.isPending ? 'Saving...' : 'Confirm Resolution'}
              </button>
            </div>
          </div>
        </div>
      )}
    </div>
  );
}
