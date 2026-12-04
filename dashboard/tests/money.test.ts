import { describe, expect, it } from 'vitest';
import {
  formatMinorCurrency,
  getCurrencyDecimals,
  parseIntegerInput,
  sumMinorBigInt,
  toBigIntMinor,
} from '../src/lib/money';

describe('money integer utilities', () => {
  it('formats 2-decimal, 0-decimal, and 3-decimal currencies using exact BigInt arithmetic', () => {
    expect(getCurrencyDecimals('INR')).toBe(2);
    expect(getCurrencyDecimals('JPY')).toBe(0);
    expect(getCurrencyDecimals('KWD')).toBe(3);

    expect(formatMinorCurrency(12500, 'INR')).toBe('₹125.00');
    expect(formatMinorCurrency(1234567, 'USD', { showCode: true })).toBe('$12,345.67 USD');
    expect(formatMinorCurrency(-505, 'EUR')).toBe('-€5.05');
    expect(formatMinorCurrency(1500, 'JPY')).toBe('¥1,500');
    expect(formatMinorCurrency(1234, 'KWD')).toBe('KWD 1.234');
    expect(formatMinorCurrency(null, 'INR')).toBe('—');

    // Large BigInt beyond Number.MAX_SAFE_INTEGER preserves exact precision
    expect(formatMinorCurrency(900719925474099312n, 'USD')).toBe('$9,007,199,254,740,993.12');
  });

  it('parses and sums integer minor units strictly', () => {
    expect(toBigIntMinor('4200')).toBe(4200n);
    expect(sumMinorBigInt([100, '250', 350n])).toBe(700n);
    expect(parseIntegerInput('500')).toBe(500);
    expect(parseIntegerInput('12.34')).toBeNull();
    expect(parseIntegerInput('0')).toBeNull();
    expect(parseIntegerInput('-10')).toBeNull();
  });
});
