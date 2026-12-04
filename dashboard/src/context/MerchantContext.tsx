import React, { createContext, useContext, useMemo, useState } from 'react';

export interface MerchantOption {
  id: 'm01' | 'm02';
  name: string;
  apiKey: string;
  feeBps: number;
  rateLimitLabel: string;
}

export const MERCHANTS: MerchantOption[] = [
  {
    id: 'm01',
    name: 'Alpha Commerce',
    apiKey: 'sk_test_m01_alpha_secret_12345',
    feeBps: 200,
    rateLimitLabel: '50 rps / 100 burst',
  },
  {
    id: 'm02',
    name: 'Beta Retail',
    apiKey: 'sk_test_m02_beta_secret_67890',
    feeBps: 250,
    rateLimitLabel: '20 rps / 40 burst',
  },
];

interface MerchantContextValue {
  merchant: MerchantOption;
  apiKey: string;
  setMerchantByKey: (apiKey: string) => void;
}

const MerchantContext = createContext<MerchantContextValue | undefined>(undefined);

function getInitialApiKey(): string {
  const envKey = import.meta.env?.VITE_API_KEY as string | undefined;
  if (envKey && MERCHANTS.some((m) => m.apiKey === envKey)) {
    return envKey;
  }
  return MERCHANTS[0].apiKey;
}

export function MerchantProvider({
  children,
  initialApiKey,
}: {
  children: React.ReactNode;
  initialApiKey?: string;
}) {
  const [apiKey, setApiKey] = useState<string>(() => initialApiKey ?? getInitialApiKey());

  const value = useMemo<MerchantContextValue>(() => {
    const merchant =
      MERCHANTS.find((m) => m.apiKey === apiKey) ?? {
        id: 'm01',
        name: 'Custom Merchant',
        apiKey,
        feeBps: 200,
        rateLimitLabel: 'Configured via VITE_API_KEY',
      };

    return {
      merchant,
      apiKey,
      setMerchantByKey: (nextKey: string) => setApiKey(nextKey),
    };
  }, [apiKey]);

  return <MerchantContext.Provider value={value}>{children}</MerchantContext.Provider>;
}

export function useMerchant(): MerchantContextValue {
  const ctx = useContext(MerchantContext);
  if (!ctx) {
    throw new Error('useMerchant must be used inside MerchantProvider');
  }
  return ctx;
}
