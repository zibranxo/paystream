import { useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { RotateCw, Plus, ShieldCheck, RefreshCw, Eye } from 'lucide-react';
import { useMerchant } from '../context/MerchantContext';
import { ApiError, apiClient } from '../lib/api';
import type { WebhookDeliveryDto } from '../types/api';
import { WebhookStatusBadge } from '../components/StatusBadge';

export function WebhooksConsolePage() {
  const { apiKey } = useMerchant();
  const queryClient = useQueryClient();

  const [url, setUrl] = useState('https://webhook.site/paystream-demo');
  const [secretCurrent, setSecretCurrent] = useState('whsec_paystream_secret_key_123456');
  const [secretPrevious, setSecretPrevious] = useState('');
  const [selectedDelivery, setSelectedDelivery] = useState<WebhookDeliveryDto | null>(null);
  const [feedback, setFeedback] = useState<{ kind: 'ok' | 'err'; text: string } | null>(null);

  const endpointsQuery = useQuery({
    queryKey: ['webhook-endpoints', apiKey],
    queryFn: () => apiClient.listWebhookEndpoints(apiKey),
  });

  const deliveriesQuery = useQuery({
    queryKey: ['webhook-deliveries', apiKey],
    queryFn: () => apiClient.listWebhookDeliveries(apiKey),
  });

  const registerMutation = useMutation({
    mutationFn: () => {
      const trimmedSecret = secretCurrent.trim();
      if (trimmedSecret.length < 16) {
        throw new Error('Signing secret must be at least 16 characters');
      }
      return apiClient.createWebhookEndpoint(apiKey, {
        url: url.trim(),
        secret_current: trimmedSecret,
        secret_previous: secretPrevious.trim() || undefined,
      });
    },
    onSuccess: async (ep) => {
      setFeedback({ kind: 'ok', text: `Registered webhook endpoint ${ep.id} (${ep.url})` });
      await queryClient.invalidateQueries({ queryKey: ['webhook-endpoints'] });
    },
    onError: (err) => {
      setFeedback({
        kind: 'err',
        text: err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message,
      });
    },
  });

  const replayMutation = useMutation({
    mutationFn: (deliveryId: string) => apiClient.replayWebhookDelivery(apiKey, deliveryId),
    onSuccess: async (updated) => {
      setFeedback({
        kind: 'ok',
        text: `Delivery ${updated.id} re-enqueued (status: ${updated.status})`,
      });
      setSelectedDelivery(updated);
      await queryClient.invalidateQueries({ queryKey: ['webhook-deliveries'] });
    },
    onError: (err) => {
      setFeedback({
        kind: 'err',
        text: err instanceof ApiError ? `${err.code}: ${err.message}` : (err as Error).message,
      });
    },
  });

  return (
    <div className="space-y-6">
      {/* Register Endpoint */}
      <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-5">
        <div className="flex items-center justify-between border-b border-slate-800 pb-3">
          <div>
            <h2 className="text-base font-semibold text-white">Webhook Endpoints</h2>
            <p className="text-xs text-slate-400">
              Outbound deliveries use `PayStream-Signature: t=&lt;unix&gt;,v1=&lt;hmac_sha256&gt;` and SSRF pre-connect validation.
            </p>
          </div>
          <span className="inline-flex items-center gap-1 rounded-md border border-sky-700/50 bg-sky-950/60 px-2.5 py-1 text-[11px] text-sky-300">
            <ShieldCheck className="h-3.5 w-3.5" />
            SSRF Guard + Dual-Secret Rotation
          </span>
        </div>

        <form
          className="mt-4 grid grid-cols-1 gap-3 sm:grid-cols-4"
          onSubmit={(e) => {
            e.preventDefault();
            registerMutation.mutate();
          }}
        >
          <div className="sm:col-span-2">
            <label htmlFor="wh-url" className="block text-xs font-medium text-slate-300">
              Endpoint URL
            </label>
            <input
              id="wh-url"
              type="url"
              required
              value={url}
              onChange={(e) => setUrl(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
            />
          </div>

          <div>
            <label htmlFor="wh-secret-current" className="block text-xs font-medium text-slate-300">
              Current Secret (&gt;= 16 chars)
            </label>
            <input
              id="wh-secret-current"
              type="text"
              required
              minLength={16}
              value={secretCurrent}
              onChange={(e) => setSecretCurrent(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
            />
          </div>

          <div className="flex items-end gap-2">
            <div className="flex-1">
              <label htmlFor="wh-secret-prev" className="block text-xs font-medium text-slate-300">
                Previous Secret (optional)
              </label>
              <input
                id="wh-secret-prev"
                type="text"
                value={secretPrevious}
                onChange={(e) => setSecretPrevious(e.target.value)}
                placeholder="optional"
                className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-xs text-white focus:border-sky-500 focus:outline-none"
              />
            </div>
            <button
              type="submit"
              disabled={registerMutation.isPending}
              className="inline-flex items-center gap-1 rounded-lg bg-sky-600 px-3.5 py-2 text-xs font-semibold text-white hover:bg-sky-500 disabled:opacity-50"
            >
              <Plus className="h-4 w-4" />
              Register
            </button>
          </div>
        </form>

        {feedback && (
          <div
            className={`mt-3 rounded-lg border px-3 py-2 text-xs ${
              feedback.kind === 'ok'
                ? 'border-emerald-700/60 bg-emerald-950/60 text-emerald-200'
                : 'border-rose-700/60 bg-rose-950/60 text-rose-200'
            }`}
          >
            {feedback.text}
          </div>
        )}

        {/* Registered Endpoints List */}
        <div className="mt-4 overflow-x-auto rounded-lg border border-slate-800">
          <table className="w-full text-left text-xs">
            <thead className="border-b border-slate-800 bg-slate-950/60 text-[11px] uppercase text-slate-400">
              <tr>
                <th className="px-3 py-2">Endpoint ID</th>
                <th className="px-3 py-2">Target URL</th>
                <th className="px-3 py-2">Enabled</th>
                <th className="px-3 py-2 text-right">Consecutive Failures</th>
              </tr>
            </thead>
            <tbody className="divide-y divide-slate-800/70">
              {(endpointsQuery.data ?? []).length === 0 ? (
                <tr>
                  <td colSpan={4} className="px-3 py-4 text-center text-slate-500">
                    No webhook endpoints registered yet.
                  </td>
                </tr>
              ) : (
                (endpointsQuery.data ?? []).map((ep) => (
                  <tr key={ep.id}>
                    <td className="px-3 py-2 font-mono text-sky-300">{ep.id}</td>
                    <td className="px-3 py-2 font-mono text-slate-200">{ep.url}</td>
                    <td className="px-3 py-2">
                      <span
                        className={`rounded px-2 py-0.5 text-[11px] font-medium ${
                          ep.enabled
                            ? 'bg-emerald-950 text-emerald-300'
                            : 'bg-rose-950 text-rose-300'
                        }`}
                      >
                        {ep.enabled ? 'ENABLED' : 'DISABLED'}
                      </span>
                    </td>
                    <td className="px-3 py-2 text-right font-mono text-slate-300">
                      {ep.consecutive_failures}
                    </td>
                  </tr>
                ))
              )}
            </tbody>
          </table>
        </div>
      </section>

      {/* Deliveries & Inspector */}
      <div className="grid grid-cols-1 gap-6 lg:grid-cols-3">
        <section className="rounded-xl border border-slate-800 bg-slate-900/50 lg:col-span-2">
          <div className="flex items-center justify-between border-b border-slate-800 px-5 py-3">
            <div>
              <h3 className="text-sm font-semibold text-white">Webhook Deliveries &amp; DLQ</h3>
              <p className="text-xs text-slate-400">
                Dead-lettered after 5 failed attempts. Click Replay to re-enqueue immediately.
              </p>
            </div>
            <button
              type="button"
              onClick={() => deliveriesQuery.refetch()}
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
                  <th className="px-3 py-2.5">Event Type</th>
                  <th className="px-3 py-2.5">Status</th>
                  <th className="px-3 py-2.5 text-right">Attempts</th>
                  <th className="px-3 py-2.5 text-right">HTTP</th>
                  <th className="px-3 py-2.5">Last Error</th>
                  <th className="px-3 py-2.5 text-right">Actions</th>
                </tr>
              </thead>
              <tbody className="divide-y divide-slate-800/70">
                {deliveriesQuery.isLoading ? (
                  <tr>
                    <td colSpan={6} className="px-4 py-6 text-center text-slate-400">
                      Loading deliveries...
                    </td>
                  </tr>
                ) : (deliveriesQuery.data ?? []).length === 0 ? (
                  <tr>
                    <td colSpan={6} className="px-4 py-6 text-center text-slate-500">
                      No webhook deliveries recorded yet.
                    </td>
                  </tr>
                ) : (
                  (deliveriesQuery.data ?? []).map((del) => (
                    <tr key={del.id} className="hover:bg-slate-800/40">
                      <td className="px-3 py-2.5 font-mono text-sky-300">{del.event_type}</td>
                      <td className="px-3 py-2.5">
                        <WebhookStatusBadge status={del.status} />
                      </td>
                      <td className="px-3 py-2.5 text-right font-mono text-slate-200">
                        {del.attempts}
                      </td>
                      <td className="px-3 py-2.5 text-right font-mono text-slate-300">
                        {del.last_http_status ?? '—'}
                      </td>
                      <td className="max-w-[180px] truncate px-3 py-2.5 font-mono text-[11px] text-rose-300">
                        {del.last_error ?? '—'}
                      </td>
                      <td className="px-3 py-2.5 text-right">
                        <div className="inline-flex items-center gap-1.5">
                          <button
                            type="button"
                            onClick={() => setSelectedDelivery(del)}
                            aria-label={`Inspect delivery ${del.id}`}
                            className="inline-flex items-center gap-1 rounded border border-slate-700 bg-slate-950 px-2 py-1 text-[11px] text-slate-200 hover:bg-slate-800"
                          >
                            <Eye className="h-3 w-3" />
                            Inspect
                          </button>
                          <button
                            type="button"
                            disabled={replayMutation.isPending}
                            onClick={() => replayMutation.mutate(del.id)}
                            aria-label={`Replay delivery ${del.id}`}
                            className="inline-flex items-center gap-1 rounded bg-indigo-600 px-2.5 py-1 text-[11px] font-semibold text-white hover:bg-indigo-500 disabled:opacity-50"
                          >
                            <RotateCw className="h-3 w-3" />
                            Replay
                          </button>
                        </div>
                      </td>
                    </tr>
                  ))
                )}
              </tbody>
            </table>
          </div>
        </section>

        {/* Payload & Signature Inspector */}
        <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
          <h3 className="text-sm font-semibold text-white">Delivery &amp; Signature Inspector</h3>
          {!selectedDelivery ? (
            <p className="mt-3 text-xs text-slate-500">
              Select &ldquo;Inspect&rdquo; on any delivery row to view its attempts, DLQ status, signing contract, and JSON payload.
            </p>
          ) : (
            <div className="mt-3 space-y-3 text-xs">
              <div className="rounded-lg border border-slate-800 bg-slate-950 p-3 font-mono text-[11px]">
                <div className="text-slate-400">Delivery ID: {selectedDelivery.id}</div>
                <div className="mt-1 text-slate-300">
                  Endpoint: {selectedDelivery.endpoint_id}
                </div>
                <div className="mt-1 text-slate-300">
                  Attempts: {selectedDelivery.attempts} • Status: {selectedDelivery.status}
                </div>
                <div className="mt-1 text-slate-400">
                  Next Attempt: {new Date(selectedDelivery.next_attempt_at).toLocaleString()}
                </div>
                {selectedDelivery.last_error && (
                  <div className="mt-1 text-rose-300">
                    Error: {selectedDelivery.last_error}
                  </div>
                )}
              </div>

              <div className="rounded-lg border border-slate-800 bg-slate-950 p-3">
                <div className="text-[11px] font-semibold text-sky-300">
                  PayStream-Signature Header Contract
                </div>
                <p className="mt-1 font-mono text-[11px] text-slate-400">
                  t=&lt;unix_seconds&gt;,v1=HMAC_SHA256(secret, &quot;t.&quot; + raw_body)
                </p>
                <p className="mt-1 text-[11px] text-slate-500">
                  Replay window: |now - t| &lt;= 300s
                </p>
              </div>

              <div>
                <div className="mb-1 text-[11px] font-semibold text-slate-300">Event Payload</div>
                <pre className="max-h-72 overflow-auto rounded-lg border border-slate-800 bg-slate-950 p-3 font-mono text-[11px] text-emerald-300">
                  {JSON.stringify(selectedDelivery.payload, null, 2)}
                </pre>
              </div>
            </div>
          )}
        </section>
      </div>
    </div>
  );
}
