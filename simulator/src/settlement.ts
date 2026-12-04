import type { BreakInjector, SettlementCsvRow, StoredTransaction } from './types.js';

const DATE_REGEX = /^\d{4}-\d{2}-\d{2}$/;

export function isValidIsoDate(dateStr: string): boolean {
  if (!DATE_REGEX.test(dateStr)) return false;
  const parsed = new Date(`${dateStr}T00:00:00.000Z`);
  return !Number.isNaN(parsed.getTime()) && parsed.toISOString().slice(0, 10) === dateStr;
}

export function calculateFeeHalfEven(amountMinor: number, feeBps: number): number {
  const num = BigInt(amountMinor) * BigInt(feeBps);
  const denom = 10000n;
  const q = num / denom;
  const r = num % denom;
  const twoR = r * 2n;
  let rounded = q;
  if (twoR > denom || (twoR === denom && (q & 1n) === 1n)) {
    rounded += 1n;
  }
  return Number(rounded);
}

function shiftDate(dateStr: string, deltaDays: number): string {
  const dt = new Date(`${dateStr}T00:00:00.000Z`);
  dt.setUTCDate(dt.getUTCDate() + deltaDays);
  return dt.toISOString().slice(0, 10);
}

function normalizeBreakType(type: BreakInjector['type']): string {
  switch (type) {
    case 'DROP_REF':
    case 'MISSING_IN_ACQUIRER':
    case 'MISSING_AT_ACQUIRER':
      return 'MISSING_AT_ACQUIRER';
    case 'ADD_PHANTOM':
    case 'MISSING_IN_LEDGER':
    case 'MISSING_INTERNALLY':
      return 'MISSING_INTERNALLY';
    case 'ALTER_AMOUNT':
    case 'AMOUNT_MISMATCH':
      return 'AMOUNT_MISMATCH';
    case 'DUPLICATE_ROW':
    case 'DUPLICATE_SETTLEMENT':
    case 'DUPLICATE':
      return 'DUPLICATE';
    case 'SHIFT_DATE':
    case 'STALE_PENDING':
    case 'TIMING_DIFFERENCE':
      return 'TIMING_DIFFERENCE';
    case 'ALTER_FEE':
    case 'FEE_MISMATCH':
      return 'FEE_MISMATCH';
    default:
      return type;
  }
}

export function buildSettlementRows(
  date: string,
  transactions: StoredTransaction[],
  injectors: BreakInjector[],
): SettlementCsvRow[] {
  const rows: SettlementCsvRow[] = [];

  for (const tx of transactions) {
    if (tx.status === 'CAPTURED' && tx.captured_at && tx.captured_at.slice(0, 10) === date) {
      rows.push({
        acquirer_ref: tx.acquirer_ref,
        type: 'CAPTURE',
        amount_minor: tx.captured_minor,
        currency: tx.currency,
        fee_minor: calculateFeeHalfEven(tx.captured_minor, tx.fee_bps ?? 200),
        settled_at: tx.captured_at,
      });
    }

    for (const refund of tx.refunds) {
      if (refund.status === 'SUCCEEDED' && refund.refunded_at.slice(0, 10) === date) {
        rows.push({
          acquirer_ref: tx.acquirer_ref,
          type: 'REFUND',
          amount_minor: refund.amount_minor,
          currency: refund.currency,
          fee_minor: 0,
          settled_at: refund.refunded_at,
        });
      }
    }
  }

  rows.sort((a, b) => {
    if (a.settled_at !== b.settled_at) return a.settled_at.localeCompare(b.settled_at);
    if (a.acquirer_ref !== b.acquirer_ref) return a.acquirer_ref.localeCompare(b.acquirer_ref);
    return a.type.localeCompare(b.type);
  });

  const activeInjectors = injectors.filter((inj) => !inj.date || inj.date === date);

  for (const inj of activeInjectors) {
    const kind = normalizeBreakType(inj.type);

    switch (kind) {
      case 'MISSING_AT_ACQUIRER': {
        if (inj.acquirer_ref) {
          for (let i = rows.length - 1; i >= 0; i -= 1) {
            const r = rows[i];
            if (r.acquirer_ref === inj.acquirer_ref && (!inj.tx_type || r.type === inj.tx_type)) {
              rows.splice(i, 1);
            }
          }
        } else if (rows.length > 0) {
          rows.shift();
        }
        break;
      }

      case 'MISSING_INTERNALLY': {
        const txType = inj.tx_type ?? 'CAPTURE';
        const amountMinor = inj.amount_minor ?? 10000;
        rows.push({
          acquirer_ref: inj.acquirer_ref ?? 'acq_phantom_001',
          type: txType,
          amount_minor: amountMinor,
          currency: inj.currency ?? 'INR',
          fee_minor: inj.fee_minor ?? (txType === 'CAPTURE' ? calculateFeeHalfEven(amountMinor, 200) : 0),
          settled_at: inj.settled_at ?? `${date}T12:00:00.000Z`,
        });
        break;
      }

      case 'AMOUNT_MISMATCH': {
        const target = inj.acquirer_ref
          ? rows.find((r) => r.acquirer_ref === inj.acquirer_ref && (!inj.tx_type || r.type === inj.tx_type))
          : rows[0];
        if (target) {
          target.amount_minor =
            inj.amount_minor ?? Math.max(1, target.amount_minor + (inj.delta_minor ?? 500));
        }
        break;
      }

      case 'FEE_MISMATCH': {
        const target = inj.acquirer_ref
          ? rows.find((r) => r.acquirer_ref === inj.acquirer_ref && (!inj.tx_type || r.type === inj.tx_type))
          : (rows.find((r) => r.type === 'CAPTURE') ?? rows[0]);
        if (target) {
          target.fee_minor =
            inj.fee_minor ?? Math.max(0, target.fee_minor + (inj.delta_minor ?? 100));
        }
        break;
      }

      case 'DUPLICATE': {
        const idx = inj.acquirer_ref
          ? rows.findIndex(
              (r) => r.acquirer_ref === inj.acquirer_ref && (!inj.tx_type || r.type === inj.tx_type),
            )
          : rows.length > 0
            ? 0
            : -1;
        if (idx >= 0) {
          rows.splice(idx + 1, 0, { ...rows[idx] });
        } else if (inj.acquirer_ref) {
          const txType = inj.tx_type ?? 'CAPTURE';
          const amountMinor = inj.amount_minor ?? 10000;
          const synthetic: SettlementCsvRow = {
            acquirer_ref: inj.acquirer_ref,
            type: txType,
            amount_minor: amountMinor,
            currency: inj.currency ?? 'INR',
            fee_minor: inj.fee_minor ?? (txType === 'CAPTURE' ? calculateFeeHalfEven(amountMinor, 200) : 0),
            settled_at: inj.settled_at ?? `${date}T12:00:00.000Z`,
          };
          rows.push(synthetic, { ...synthetic });
        }
        break;
      }

      case 'ORPHAN_REFUND': {
        rows.push({
          acquirer_ref: inj.acquirer_ref ?? 'acq_orphan_refund_001',
          type: 'REFUND',
          amount_minor: inj.amount_minor ?? 5000,
          currency: inj.currency ?? 'INR',
          fee_minor: 0,
          settled_at: inj.settled_at ?? `${date}T12:00:00.000Z`,
        });
        break;
      }

      case 'TIMING_DIFFERENCE': {
        const existingRow = inj.acquirer_ref
          ? rows.find((r) => r.acquirer_ref === inj.acquirer_ref && (!inj.tx_type || r.type === inj.tx_type))
          : undefined;

        if (existingRow) {
          existingRow.settled_at = inj.settled_at ?? `${shiftDate(date, -1)}T12:00:00.000Z`;
        } else {
          const pendingTx = inj.acquirer_ref
            ? transactions.find((t) => t.acquirer_ref === inj.acquirer_ref)
            : transactions.find((t) => t.status === 'APPROVED');
          rows.push({
            acquirer_ref: inj.acquirer_ref ?? pendingTx?.acquirer_ref ?? 'acq_stale_pending_001',
            type: 'STALE_PENDING',
            amount_minor: inj.amount_minor ?? pendingTx?.amount_minor ?? 10000,
            currency: inj.currency ?? pendingTx?.currency ?? 'INR',
            fee_minor: inj.fee_minor ?? 0,
            settled_at: inj.settled_at ?? `${shiftDate(date, -2)}T00:00:00.000Z`,
          });
        }
        break;
      }

      default:
        break;
    }
  }

  return rows;
}

function escapeCsvField(value: string | number): string {
  const str = String(value);
  if (str.includes(',') || str.includes('"') || str.includes('\n')) {
    return `"${str.replace(/"/g, '""')}"`;
  }
  return str;
}

export function renderSettlementCsv(rows: SettlementCsvRow[]): string {
  const header = 'acquirer_ref,type,amount_minor,currency,fee_minor,settled_at';
  const lines = rows.map((row) =>
    [
      escapeCsvField(row.acquirer_ref),
      escapeCsvField(row.type),
      escapeCsvField(row.amount_minor),
      escapeCsvField(row.currency),
      escapeCsvField(row.fee_minor),
      escapeCsvField(row.settled_at),
    ].join(','),
  );
  return `${[header, ...lines].join('\n')}\n`;
}
