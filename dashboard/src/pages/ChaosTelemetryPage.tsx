import { useEffect, useState } from 'react';
import { useMutation, useQuery } from '@tanstack/react-query';
import {
  ResponsiveContainer,
  BarChart,
  Bar,
  XAxis,
  YAxis,
  Tooltip,
  CartesianGrid,
  AreaChart,
  Area,
} from 'recharts';
import { Sliders, Activity, AlertOctagon, RotateCcw, ShieldAlert, Scale } from 'lucide-react';
import { useMerchant } from '../context/MerchantContext';
import { ApiError, apiClient } from '../lib/api';
import {
  clearTelemetry,
  getTelemetrySnapshot,
  subscribeTelemetry,
  type RequestTelemetryPoint,
} from '../lib/telemetry';
import type { PaymentStatus } from '../types/api';

const STATUS_ORDER: PaymentStatus[] = [
  'PENDING_ACQUIRER',
  'AUTHORIZED',
  'CAPTURED',
  'PARTIALLY_REFUNDED',
  'REFUNDED',
  'VOIDED',
  'FAILED',
  'EXPIRED',
];

export function ChaosTelemetryPage() {
  const { apiKey } = useMerchant();

  const [extraLatencyMs, setExtraLatencyMs] = useState<number>(0);
  const [error5xxPct, setError5xxPct] = useState<number>(0);
  const [dropResponsePct, setDropResponsePct] = useState<number>(0);
  const [chaosMessage, setChaosMessage] = useState<{ kind: 'ok' | 'err'; text: string } | null>(
    null,
  );
  const [telemetry, setTelemetry] = useState<RequestTelemetryPoint[]>(() =>
    getTelemetrySnapshot(),
  );

  useEffect(() => {
    return subscribeTelemetry(() => {
      setTelemetry(getTelemetrySnapshot());
    });
  }, []);

  const paymentsQuery = useQuery({
    queryKey: ['payments-telemetry', apiKey],
    queryFn: () => apiClient.listPayments(apiKey, { limit: 100 }),
    refetchInterval: 5000,
  });

  const devTelemetryQuery = useQuery({
    queryKey: ['dev-telemetry', apiKey],
    queryFn: () => apiClient.getDevTelemetry(apiKey),
    refetchInterval: 2000,
  });

  const breakerState = devTelemetryQuery.data?.circuit_breaker_state ?? 'UNKNOWN';
  const ledgerImbalance = devTelemetryQuery.data?.ledger_imbalance_minor ?? 0;
  const outboxLagSec = devTelemetryQuery.data?.outbox_lag_seconds ?? 0;
  const cacheHitRatio = devTelemetryQuery.data?.cache_hit_ratio_pct ?? 0;

  const chaosMutation = useMutation({
    mutationFn: (override?: { extraLatencyMs: number; error5xxRate: number; dropResponseRate: number }) =>
      apiClient.updateChaosConfig(
        apiKey,
        override ?? {
          extraLatencyMs,
          error5xxRate: Number((error5xxPct / 100).toFixed(2)),
          dropResponseRate: Number((dropResponsePct / 100).toFixed(2)),
        },
      ),
    onSuccess: (applied) => {
      setChaosMessage({
        kind: 'ok',
        text: `Applied simulator chaos: latency=${applied.extraLatencyMs ?? 0}ms, error5xx=${Math.round(
          (applied.error5xxRate ?? 0) * 100,
        )}%, drop=${Math.round((applied.dropResponseRate ?? 0) * 100)}%`,
      });
    },
    onError: (err) => {
      setChaosMessage({
        kind: 'err',
        text: err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message,
      });
    },
  });

  const applyPreset = (latency: number, errPct: number, dropPct: number) => {
    setExtraLatencyMs(latency);
    setError5xxPct(errPct);
    setDropResponsePct(dropPct);
    chaosMutation.mutate({
      extraLatencyMs: latency,
      error5xxRate: Number((errPct / 100).toFixed(2)),
      dropResponseRate: Number((dropPct / 100).toFixed(2)),
    });
  };

  // Payment volume/status breakdown for Recharts
  const payments = paymentsQuery.data?.data ?? [];
  const statusCounts = STATUS_ORDER.map((status) => ({
    status,
    count: payments.filter((p) => p.status === status).length,
  })).filter((row) => row.count > 0 || ['AUTHORIZED', 'CAPTURED', 'FAILED', 'REFUNDED'].includes(row.status));

  // Telemetry metrics
  const latencies = telemetry.map((t) => t.latencyMs).sort((a, b) => a - b);
  const p95Latency =
    latencies.length > 0 ? latencies[Math.min(latencies.length - 1, Math.floor(latencies.length * 0.95))] : 0;
  const errorCount = telemetry.filter((t) => t.isError).length;
  const errorRatePct =
    telemetry.length > 0 ? Math.round((errorCount / telemetry.length) * 100) : 0;

  return (
    <div className="space-y-6">
      {/* Chaos Controls */}
      <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-5">
        <div className="flex flex-wrap items-center justify-between gap-3 border-b border-slate-800 pb-3">
          <div className="flex items-center gap-2">
            <Sliders className="h-4 w-4 text-amber-400" />
            <div>
              <h2 className="text-base font-semibold text-white">Simulator Chaos Controls</h2>
              <p className="text-xs text-slate-400">
                Calls `POST /v1/dev/chaos` via Gateway BFF to inject acquirer latency, 5xx failures, or silent socket drops.
              </p>
            </div>
          </div>

          <div className="flex flex-wrap items-center gap-2">
            <button
              type="button"
              onClick={() => applyPreset(0, 0, 0)}
              className="rounded-md border border-emerald-700/60 bg-emerald-950/60 px-3 py-1.5 text-xs font-medium text-emerald-200 hover:bg-emerald-900/60"
            >
              Reset Normal
            </button>
            <button
              type="button"
              onClick={() => applyPreset(2000, 0, 0)}
              className="rounded-md border border-amber-700/60 bg-amber-950/60 px-3 py-1.5 text-xs font-medium text-amber-200 hover:bg-amber-900/60"
            >
              2s Latency Spike
            </button>
            <button
              type="button"
              onClick={() => applyPreset(0, 50, 0)}
              className="rounded-md border border-rose-700/60 bg-rose-950/60 px-3 py-1.5 text-xs font-medium text-rose-200 hover:bg-rose-900/60"
            >
              50% 5xx Storm
            </button>
            <button
              type="button"
              onClick={() => applyPreset(0, 0, 30)}
              className="rounded-md border border-purple-700/60 bg-purple-950/60 px-3 py-1.5 text-xs font-medium text-purple-200 hover:bg-purple-900/60"
            >
              30% Socket Drop
            </button>
          </div>
        </div>

        <form
          className="mt-4 grid grid-cols-1 gap-5 sm:grid-cols-3"
          onSubmit={(e) => {
            e.preventDefault();
            chaosMutation.mutate(undefined);
          }}
        >
          <div className="rounded-lg border border-slate-800 bg-slate-950/80 p-4">
            <div className="flex items-center justify-between text-xs">
              <label htmlFor="chaos-latency" className="font-medium text-slate-300">
                Extra Acquirer Latency (ms)
              </label>
              <span className="font-mono font-semibold text-sky-300">{extraLatencyMs} ms</span>
            </div>
            <input
              id="chaos-latency"
              type="range"
              min={0}
              max={10000}
              step={100}
              value={extraLatencyMs}
              onChange={(e) => setExtraLatencyMs(Number(e.target.value))}
              className="mt-3 w-full accent-sky-500"
            />
          </div>

          <div className="rounded-lg border border-slate-800 bg-slate-950/80 p-4">
            <div className="flex items-center justify-between text-xs">
              <label htmlFor="chaos-error-rate" className="font-medium text-slate-300">
                HTTP 5xx Error Rate (%)
              </label>
              <span className="font-mono font-semibold text-rose-300">{error5xxPct}%</span>
            </div>
            <input
              id="chaos-error-rate"
              type="range"
              min={0}
              max={100}
              step={5}
              value={error5xxPct}
              onChange={(e) => setError5xxPct(Number(e.target.value))}
              className="mt-3 w-full accent-rose-500"
            />
          </div>

          <div className="rounded-lg border border-slate-800 bg-slate-950/80 p-4">
            <div className="flex items-center justify-between text-xs">
              <label htmlFor="chaos-drop-rate" className="font-medium text-slate-300">
                Drop Response Rate (%)
              </label>
              <span className="font-mono font-semibold text-amber-300">{dropResponsePct}%</span>
            </div>
            <input
              id="chaos-drop-rate"
              type="range"
              min={0}
              max={100}
              step={5}
              value={dropResponsePct}
              onChange={(e) => setDropResponsePct(Number(e.target.value))}
              className="mt-3 w-full accent-amber-500"
            />
          </div>

          <div className="flex items-center justify-between sm:col-span-3">
            <p className="text-xs text-slate-400">
              Tip: Trigger C++ core circuit breaker (`paystream_circuitbreaker_state` = `OPEN`) using `tok_error_500` or 50%+ 5xx chaos, and test inquiry recovery with `tok_timeout_after`.
            </p>
            <button
              type="submit"
              disabled={chaosMutation.isPending}
              className="rounded-lg bg-amber-600 px-4 py-2 text-xs font-semibold text-white hover:bg-amber-500 disabled:opacity-50"
            >
              {chaosMutation.isPending ? 'Applying...' : 'Apply Chaos Config'}
            </button>
          </div>
        </form>

        {chaosMessage && (
          <div
            className={`mt-3 rounded-lg border px-3 py-2 font-mono text-xs ${
              chaosMessage.kind === 'ok'
                ? 'border-emerald-700/60 bg-emerald-950/60 text-emerald-200'
                : 'border-rose-700/60 bg-rose-950/60 text-rose-200'
            }`}
          >
            {chaosMessage.text}
          </div>
        )}
      </section>

      {/* Live Telemetry Summary Cards */}
      <div className="grid grid-cols-1 gap-4 sm:grid-cols-2 lg:grid-cols-5">
        <div className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
          <div className="flex items-center justify-between text-xs text-slate-400">
            <span>Acquirer Circuit Breaker</span>
            <ShieldAlert className="h-4 w-4 text-amber-400" />
          </div>
          <div
            data-testid="circuit-breaker-state"
            className={`mt-2 font-mono text-2xl font-bold ${
              breakerState === 'OPEN'
                ? 'text-rose-400'
                : breakerState === 'HALF_OPEN'
                  ? 'text-amber-300'
                  : breakerState === 'CLOSED'
                    ? 'text-emerald-400'
                    : 'text-slate-400'
            }`}
          >
            {breakerState}
          </div>
          <div className="mt-1 text-[11px] text-slate-500">Live from C++ core /metrics</div>
        </div>

        <div className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
          <div className="flex items-center justify-between text-xs text-slate-400">
            <span>Ledger Imbalance</span>
            <Scale className="h-4 w-4 text-emerald-400" />
          </div>
          <div
            className={`mt-2 font-mono text-2xl font-bold ${
              ledgerImbalance === 0 ? 'text-emerald-400' : 'text-rose-400'
            }`}
          >
            {ledgerImbalance}
          </div>
          <div className="mt-1 text-[11px] text-slate-500">
            Cache hit: {cacheHitRatio}% • Outbox lag: {outboxLagSec}s
          </div>
        </div>

        <div className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
          <div className="flex items-center justify-between text-xs text-slate-400">
            <span>Observed BFF Requests</span>
            <Activity className="h-4 w-4 text-sky-400" />
          </div>
          <div className="mt-2 font-mono text-2xl font-bold text-white">{telemetry.length}</div>
          <div className="mt-1 text-[11px] text-slate-500">Rolling window (last 60 calls)</div>
        </div>

        <div className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
          <div className="flex items-center justify-between text-xs text-slate-400">
            <span>Client-Observed p95 Latency</span>
            <Activity className="h-4 w-4 text-emerald-400" />
          </div>
          <div className="mt-2 font-mono text-2xl font-bold text-emerald-400">{p95Latency} ms</div>
          <div className="mt-1 text-[11px] text-slate-500">End-to-end BFF roundtrip</div>
        </div>

        <div className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
          <div className="flex items-center justify-between text-xs text-slate-400">
            <span>HTTP 4xx/5xx Error Rate</span>
            <AlertOctagon className="h-4 w-4 text-rose-400" />
          </div>
          <div className="mt-2 font-mono text-2xl font-bold text-rose-300">{errorRatePct}%</div>
          <div className="mt-1 text-[11px] text-slate-500">{errorCount} error response(s)</div>
        </div>
      </div>

      {/* Recharts Live Visualizations */}
      <div className="grid grid-cols-1 gap-6 lg:grid-cols-2">
        <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-5">
          <div className="mb-4 flex items-center justify-between">
            <div>
              <h3 className="text-sm font-semibold text-white">Payment Status Breakdown</h3>
              <p className="text-xs text-slate-400">Live count across latest {payments.length} payments</p>
            </div>
          </div>
          <div className="h-64 w-full" data-testid="status-breakdown-chart">
            <ResponsiveContainer width="100%" height="100%">
              <BarChart data={statusCounts} margin={{ top: 10, right: 16, left: -16, bottom: 10 }}>
                <CartesianGrid strokeDasharray="3 3" stroke="#1e293b" />
                <XAxis dataKey="status" tick={{ fill: '#94a3b8', fontSize: 10 }} />
                <YAxis allowDecimals={false} tick={{ fill: '#94a3b8', fontSize: 11 }} />
                <Tooltip
                  contentStyle={{
                    backgroundColor: '#020617',
                    borderColor: '#334155',
                    fontSize: '12px',
                  }}
                />
                <Bar dataKey="count" fill="#38bdf8" radius={[4, 4, 0, 0]} />
              </BarChart>
            </ResponsiveContainer>
          </div>
        </section>

        <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-5">
          <div className="mb-4 flex items-center justify-between">
            <div>
              <h3 className="text-sm font-semibold text-white">Live BFF Latency &amp; Error Stream</h3>
              <p className="text-xs text-slate-400">Real-time response latency (ms) per gateway call</p>
            </div>
            <button
              type="button"
              onClick={() => clearTelemetry()}
              className="inline-flex items-center gap-1 rounded border border-slate-700 bg-slate-950 px-2 py-1 text-[11px] text-slate-300 hover:bg-slate-800"
            >
              <RotateCcw className="h-3 w-3" />
              Clear
            </button>
          </div>
          <div className="h-64 w-full" data-testid="latency-telemetry-chart">
            <ResponsiveContainer width="100%" height="100%">
              <AreaChart data={telemetry} margin={{ top: 10, right: 16, left: -16, bottom: 10 }}>
                <CartesianGrid strokeDasharray="3 3" stroke="#1e293b" />
                <XAxis dataKey="timestamp" tick={{ fill: '#94a3b8', fontSize: 10 }} />
                <YAxis tick={{ fill: '#94a3b8', fontSize: 11 }} />
                <Tooltip
                  contentStyle={{
                    backgroundColor: '#020617',
                    borderColor: '#334155',
                    fontSize: '12px',
                  }}
                />
                <Area
                  type="monotone"
                  dataKey="latencyMs"
                  stroke="#34d399"
                  fill="#065f46"
                  fillOpacity={0.35}
                />
              </AreaChart>
            </ResponsiveContainer>
          </div>
        </section>
      </div>
    </div>
  );
}
