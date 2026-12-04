const ZERO_DECIMAL_CURRENCIES = new Set(['JPY', 'KRW', 'VND', 'CLP', 'ISK', 'UGX', 'RWF']);
const THREE_DECIMAL_CURRENCIES = new Set(['KWD', 'BHD', 'OMR', 'JOD', 'TND', 'LYD', 'IQD']);

const CURRENCY_SYMBOLS: Record<string, string> = {
  INR: '₹',
  USD: '$',
  EUR: '€',
  GBP: '£',
  JPY: '¥',
};

export function getCurrencyDecimals(currency: string): number {
  const upper = currency.toUpperCase();
  if (ZERO_DECIMAL_CURRENCIES.has(upper)) return 0;
  if (THREE_DECIMAL_CURRENCIES.has(upper)) return 3;
  return 2;
}

export function toBigIntMinor(amountMinor: number | bigint | string): bigint {
  if (typeof amountMinor === 'bigint') {
    return amountMinor;
  }
  if (typeof amountMinor === 'string') {
    const trimmed = amountMinor.trim();
    if (!/^-?\d+$/.test(trimmed)) {
      throw new Error(`Invalid minor-unit integer string: ${amountMinor}`);
    }
    return BigInt(trimmed);
  }
  if (!Number.isFinite(amountMinor)) {
    throw new Error(`Non-finite minor-unit amount: ${amountMinor}`);
  }
  return BigInt(Math.trunc(amountMinor));
}

function groupThousands(digits: string): string {
  return digits.replace(/\B(?=(\d{3})+(?!\d))/g, ',');
}

/**
 * Formats an integer minor-unit amount into a localized currency string
 * using pure BigInt division and remainder arithmetic (zero floating-point math).
 */
export function formatMinorCurrency(
  amountMinor: number | bigint | string | null | undefined,
  currency = 'INR',
  options?: { showCode?: boolean },
): string {
  if (amountMinor === null || amountMinor === undefined) {
    return '—';
  }
  const code = (currency || 'INR').toUpperCase();
  const decimals = getCurrencyDecimals(code);
  const value = toBigIntMinor(amountMinor);
  const isNegative = value < 0n;
  const abs = isNegative ? -value : value;

  let numberStr: string;
  if (decimals === 0) {
    numberStr = groupThousands(abs.toString());
  } else {
    const divisor = 10n ** BigInt(decimals);
    const whole = abs / divisor;
    const remainder = abs % divisor;
    const fracStr = remainder.toString().padStart(decimals, '0');
    numberStr = `${groupThousands(whole.toString())}.${fracStr}`;
  }

  const symbol = CURRENCY_SYMBOLS[code];
  const sign = isNegative ? '-' : '';
  if (symbol) {
    return options?.showCode ? `${sign}${symbol}${numberStr} ${code}` : `${sign}${symbol}${numberStr}`;
  }
  return `${sign}${code} ${numberStr}`;
}

export function sumMinorBigInt(amounts: Array<number | bigint | string>): bigint {
  let total = 0n;
  for (const amt of amounts) {
    total += toBigIntMinor(amt);
  }
  return total;
}

export function parseIntegerInput(raw: string): number | null {
  const trimmed = raw.trim();
  if (!/^\d+$/.test(trimmed)) return null;
  const parsed = Number(trimmed);
  if (!Number.isSafeInteger(parsed) || parsed <= 0) return null;
  return parsed;
}
