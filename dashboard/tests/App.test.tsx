import { QueryClient } from '@tanstack/react-query';
import { fireEvent, render, screen, waitFor } from '@testing-library/react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { App } from '../src/App';

describe('PayStream Dashboard App smoke test', () => {
  beforeEach(() => {
    vi.stubGlobal(
      'fetch',
      vi.fn(async (input: RequestInfo | URL) => {
        const url = String(input);
        if (url.includes('/v1/dev/telemetry')) {
          return new Response(
            JSON.stringify({
              circuit_breaker_state: 'CLOSED',
              ledger_imbalance_minor: 0,
              outbox_lag_seconds: 0,
              cache_hits: 5,
              cache_misses: 1,
              cache_hit_ratio_pct: 83,
            }),
            { status: 200, headers: { 'Content-Type': 'application/json' } }
          );
        }
        if (url.includes('/v1/payments')) {
          return new Response(JSON.stringify({ data: [], next_cursor: null, has_more: false }), {
            status: 200,
            headers: { 'Content-Type': 'application/json' },
          });
        }
        return new Response(JSON.stringify([]), {
          status: 200,
          headers: { 'Content-Type': 'application/json' },
        });
      })
    );
  });

  afterEach(() => {
    vi.unstubAllGlobals();
  });

  it('renders cockpit header, merchant switcher, and navigates across all 4 tabs cleanly', async () => {
    const qc = new QueryClient({ defaultOptions: { queries: { retry: false } } });
    render(<App queryClient={qc} />);

    expect(screen.getByText('PayStream Operational Cockpit')).toBeInTheDocument();
    expect(screen.getByLabelText('Merchant:')).toBeInTheDocument();
    expect(screen.getByLabelText('Search payment ID')).toBeInTheDocument();

    // Switch merchant
    const select = screen.getByLabelText('Merchant:') as HTMLSelectElement;
    fireEvent.change(select, { target: { value: 'sk_test_m02_beta_secret_67890' } });
    expect(screen.getByText('250 bps')).toBeInTheDocument();

    // Navigate to Settlements & Recon
    fireEvent.click(screen.getByRole('tab', { name: /Settlements & Recon/i }));
    await waitFor(() => {
      expect(screen.getByRole('tab', { name: /Settlements & Recon/i })).toHaveAttribute('aria-selected', 'true');
    });

    // Navigate to Webhooks
    fireEvent.click(screen.getByRole('tab', { name: /Webhooks/i }));
    await waitFor(() => {
      expect(screen.getByText('Webhook Endpoints')).toBeInTheDocument();
    });

    // Navigate to Chaos & Telemetry and verify C++ core metric terminology
    fireEvent.click(screen.getByRole('tab', { name: /Chaos & Telemetry/i }));
    await waitFor(() => {
      expect(screen.getByText('Simulator Chaos Controls')).toBeInTheDocument();
      expect(screen.getByTestId('circuit-breaker-state')).toHaveTextContent('CLOSED');
    });
    expect(screen.getByText(/paystream_circuitbreaker_state/i)).toBeInTheDocument();
    expect(screen.queryByText(/Resilience4j/i)).not.toBeInTheDocument();
  });
});
