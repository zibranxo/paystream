import { useState } from 'react';
import { QueryClient, QueryClientProvider } from '@tanstack/react-query';
import { Activity, CreditCard, Scale, Webhook } from 'lucide-react';
import { MERCHANTS, MerchantProvider, useMerchant } from './context/MerchantContext';
import { PaymentsExplorer } from './pages/PaymentsExplorer';
import { SettlementsReconPage } from './pages/SettlementsReconPage';
import { WebhooksConsolePage } from './pages/WebhooksConsolePage';
import { ChaosTelemetryPage } from './pages/ChaosTelemetryPage';

export type CockpitTab = 'payments' | 'settlements' | 'webhooks' | 'chaos';

const TABS: Array<{ id: CockpitTab; label: string; icon: typeof CreditCard }> = [
  { id: 'payments', label: 'Payments', icon: CreditCard },
  { id: 'settlements', label: 'Settlements & Recon', icon: Scale },
  { id: 'webhooks', label: 'Webhooks', icon: Webhook },
  { id: 'chaos', label: 'Chaos & Telemetry', icon: Activity },
];

export function createAppQueryClient(): QueryClient {
  return new QueryClient({
    defaultOptions: {
      queries: {
        retry: 1,
        refetchOnWindowFocus: false,
      },
    },
  });
}

function CockpitShell({ initialTab = 'payments' }: { initialTab?: CockpitTab }) {
  const [activeTab, setActiveTab] = useState<CockpitTab>(initialTab);
  const { merchant, apiKey, setMerchantByKey } = useMerchant();

  return (
    <div className="min-h-screen bg-slate-950 text-slate-100">
      <header className="border-b border-slate-800 bg-slate-900/70 backdrop-blur">
        <div className="mx-auto flex max-w-7xl flex-wrap items-center justify-between gap-4 px-4 py-3 sm:px-6">
          <div className="flex items-center gap-3">
            <div className="flex h-8 w-8 items-center justify-center rounded-lg bg-sky-600 text-sm font-bold text-white">
              PS
            </div>
            <div>
              <h1 className="text-sm font-semibold tracking-tight text-white">
                PayStream Operational Cockpit
              </h1>
              <p className="text-[11px] text-slate-400">
                Gateway (:3000) &rarr; C++ Core (:8080) &rarr; Acquirer Simulator (:4001)
              </p>
            </div>
          </div>

          <div className="flex flex-wrap items-center gap-3">
            <div className="flex items-center gap-2 rounded-lg border border-slate-800 bg-slate-950 px-3 py-1.5 text-xs">
              <label htmlFor="merchant-selector" className="text-slate-400">
                Merchant:
              </label>
              <select
                id="merchant-selector"
                value={apiKey}
                onChange={(e) => setMerchantByKey(e.target.value)}
                className="bg-transparent font-medium text-sky-300 focus:outline-none"
              >
                {MERCHANTS.map((m) => (
                  <option key={m.id} value={m.apiKey} className="bg-slate-900 text-slate-100">
                    {m.name} ({m.id})
                  </option>
                ))}
              </select>
            </div>
            <div className="hidden text-[11px] text-slate-400 sm:block">
              <span className="font-mono text-slate-300">{merchant.feeBps} bps</span>
              <span className="mx-1.5 text-slate-700">|</span>
              <span>{merchant.rateLimitLabel}</span>
            </div>
          </div>
        </div>

        <nav
          aria-label="Cockpit sections"
          className="mx-auto flex max-w-7xl gap-1 overflow-x-auto px-4 sm:px-6"
        >
          {TABS.map((tab) => {
            const Icon = tab.icon;
            const isActive = activeTab === tab.id;
            return (
              <button
                key={tab.id}
                type="button"
                role="tab"
                aria-selected={isActive}
                onClick={() => setActiveTab(tab.id)}
                className={`inline-flex items-center gap-2 border-b-2 px-3 py-2.5 text-xs font-medium whitespace-nowrap transition-colors ${
                  isActive
                    ? 'border-sky-400 text-sky-300'
                    : 'border-transparent text-slate-400 hover:border-slate-700 hover:text-slate-200'
                }`}
              >
                <Icon className="h-3.5 w-3.5" />
                {tab.label}
              </button>
            );
          })}
        </nav>
      </header>

      <main className="mx-auto max-w-7xl px-4 py-6 sm:px-6">
        {activeTab === 'payments' && <PaymentsExplorer />}
        {activeTab === 'settlements' && <SettlementsReconPage />}
        {activeTab === 'webhooks' && <WebhooksConsolePage />}
        {activeTab === 'chaos' && <ChaosTelemetryPage />}
      </main>
    </div>
  );
}

export function App({
  queryClient,
  initialApiKey,
  initialTab = 'payments',
}: {
  queryClient?: QueryClient;
  initialApiKey?: string;
  initialTab?: CockpitTab;
} = {}) {
  const [defaultClient] = useState(createAppQueryClient);

  return (
    <QueryClientProvider client={queryClient ?? defaultClient}>
      <MerchantProvider initialApiKey={initialApiKey}>
        <CockpitShell initialTab={initialTab} />
      </MerchantProvider>
    </QueryClientProvider>
  );
}

export default App;
