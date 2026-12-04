import http from 'node:http';
import request from 'supertest';
import { describe, expect, it } from 'vitest';
import { createApp } from '../src/app.js';
import { calculateFeeHalfEven } from '../src/settlement.js';

describe('HALF_EVEN fee math', () => {
  it('computes exact integer banker rounding', () => {
    expect(calculateFeeHalfEven(10000, 200)).toBe(200);
    // 125 * 200 / 10000 = 2.5 -> 2 (even)
    expect(calculateFeeHalfEven(125, 200)).toBe(2);
    // 175 * 200 / 10000 = 3.5 -> 4 (even)
    expect(calculateFeeHalfEven(175, 200)).toBe(4);
    // 100 * 250 / 10000 = 2.5 -> 2 (even)
    expect(calculateFeeHalfEven(100, 250)).toBe(2);
    // 101 * 250 / 10000 = 2.525 -> 3
    expect(calculateFeeHalfEven(101, 250)).toBe(3);
  });
});

describe('Simulator magic tokens & timeouts', () => {
  it('handles approve, decline, error_500, and flaky_30 (30% 500, 70% APPROVED)', async () => {
    const { app } = createApp({ silentLogs: true });

    const ok = await request(app).post('/sim/authorize').send({
      acquirer_ref: 'acq_ok_1',
      amount_minor: 5000,
      currency: 'INR',
      payment_token: 'tok_approve',
    });
    expect(ok.status).toBe(200);
    expect(ok.body.status).toBe('APPROVED');
    expect(ok.body.charge_count).toBe(1);

    const declined = await request(app).post('/sim/authorize').send({
      acquirer_ref: 'acq_dec_1',
      amount_minor: 5000,
      currency: 'INR',
      payment_token: 'tok_decline_funds',
    });
    expect(declined.status).toBe(402);
    expect(declined.body.status).toBe('DECLINED');
    expect(declined.body.charge_count).toBe(0);

    const err500 = await request(app).post('/sim/authorize').send({
      acquirer_ref: 'acq_err_1',
      amount_minor: 5000,
      currency: 'INR',
      payment_token: 'tok_error_500',
    });
    expect(err500.status).toBe(500);

    let failures = 0;
    let successes = 0;
    for (let i = 0; i < 10; i += 1) {
      const res = await request(app).post('/sim/authorize').send({
        acquirer_ref: `acq_flaky30_${i}`,
        amount_minor: 1000,
        currency: 'INR',
        payment_token: 'tok_flaky_30',
      });
      if (res.status === 500) failures += 1;
      else if (res.status === 200 && res.body.status === 'APPROVED') successes += 1;
    }
    expect(failures).toBe(3);
    expect(successes).toBe(7);
  });

  it('tok_timeout_before stalls and NEVER records charge; tok_timeout_after stalls and DOES record charge', async () => {
    const { app } = createApp({
      silentLogs: true,
      timings: { timeoutBeforeMs: 40, timeoutAfterMs: 40 },
    });

    const server = http.createServer(app);
    await new Promise<void>((resolve) => server.listen(0, '127.0.0.1', () => resolve()));
    const addr = server.address() as { port: number };
    const baseUrl = `http://127.0.0.1:${addr.port}`;

    try {
      await expect(
        fetch(`${baseUrl}/sim/authorize`, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({
            acquirer_ref: 'acq_tb_1',
            amount_minor: 4000,
            currency: 'INR',
            payment_token: 'tok_timeout_before',
          }),
        })
      ).rejects.toThrow();

      const tbStats = await request(app).get('/sim/stats/acq_tb_1');
      expect(tbStats.status).toBe(200);
      expect(tbStats.body.charge_count).toBe(0);
      expect(tbStats.body.status).toBe('NOT_FOUND');

      await expect(
        fetch(`${baseUrl}/sim/authorize`, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({
            acquirer_ref: 'acq_ta_1',
            amount_minor: 4000,
            currency: 'INR',
            payment_token: 'tok_timeout_after',
          }),
        })
      ).rejects.toThrow();

      const taStats = await request(app).get('/sim/stats/acq_ta_1');
      expect(taStats.status).toBe(200);
      expect(taStats.body.charge_count).toBe(1);
      expect(taStats.body.status).toBe('APPROVED');
    } finally {
      await new Promise<void>((resolve) => server.close(() => resolve()));
    }
  });
});

describe('Simulator idempotent charge/capture/void/refund replay', () => {
  it('replays authorize, capture, void, and refund idempotently and rejects mismatched refund amount with 422', async () => {
    const { app } = createApp({ silentLogs: true });

    const auth1 = await request(app).post('/sim/authorize').send({
      acquirer_ref: 'acq_idem_1',
      amount_minor: 10000,
      currency: 'INR',
      payment_token: 'tok_approve',
    });
    expect(auth1.status).toBe(200);
    expect(auth1.body.idempotent_replay).toBe(false);

    const auth2 = await request(app).post('/sim/authorize').send({
      acquirer_ref: 'acq_idem_1',
      amount_minor: 10000,
      currency: 'INR',
      payment_token: 'tok_approve',
    });
    expect(auth2.status).toBe(200);
    expect(auth2.body.idempotent_replay).toBe(true);
    expect(auth2.body.charge_count).toBe(1);

    const cap1 = await request(app).post('/sim/capture').send({
      acquirer_ref: 'acq_idem_1',
      amount_minor: 10000,
    });
    expect(cap1.status).toBe(200);
    expect(cap1.body.idempotent_replay).toBe(false);

    const cap2 = await request(app).post('/sim/capture').send({
      acquirer_ref: 'acq_idem_1',
      amount_minor: 10000,
    });
    expect(cap2.status).toBe(200);
    expect(cap2.body.idempotent_replay).toBe(true);

    const ref1 = await request(app).post('/sim/refund').send({
      acquirer_ref: 'acq_idem_1',
      refund_ref: 'rf_1',
      amount_minor: 2500,
      currency: 'INR',
    });
    expect(ref1.status).toBe(200);
    expect(ref1.body.idempotent_replay).toBe(false);

    // Same refund_ref + same amount -> replay 200
    const ref2 = await request(app).post('/sim/refund').send({
      acquirer_ref: 'acq_idem_1',
      refund_ref: 'rf_1',
      amount_minor: 2500,
      currency: 'INR',
    });
    expect(ref2.status).toBe(200);
    expect(ref2.body.idempotent_replay).toBe(true);
    expect(ref2.body.refunded_minor).toBe(2500);

    // Same refund_ref + different amount -> 422 idempotency_key_reuse (tests store.ts:231 fix)
    const refMismatch = await request(app).post('/sim/refund').send({
      acquirer_ref: 'acq_idem_1',
      refund_ref: 'rf_1',
      amount_minor: 3000,
      currency: 'INR',
    });
    expect(refMismatch.status).toBe(422);
    expect(refMismatch.body.error).toBe('idempotency_key_reuse');
  });
});

describe('Simulator 6-column settlement CSV & all 6 seeded break types', () => {
  const FIXED_DATE = '2026-12-04';
  const FIXED_NOW = () => new Date(`${FIXED_DATE}T10:00:00.000Z`);

  it('outputs 6-column CSV with HALF_EVEN fee_minor on CAPTURE (respecting fee_bps) and 0 on REFUND', async () => {
    const { app } = createApp({ silentLogs: true, now: FIXED_NOW });

    await request(app).post('/sim/authorize').send({
      acquirer_ref: 'acq_m1',
      amount_minor: 10000,
      currency: 'INR',
      payment_token: 'tok_approve',
      capture_method: 'AUTOMATIC',
      fee_bps: 200,
    });

    await request(app).post('/sim/authorize').send({
      acquirer_ref: 'acq_m2',
      amount_minor: 10000,
      currency: 'USD',
      payment_token: 'tok_approve',
      capture_method: 'MANUAL',
    });
    await request(app).post('/sim/capture').send({
      acquirer_ref: 'acq_m2',
      amount_minor: 10000,
      fee_bps: 250,
    });
    await request(app).post('/sim/refund').send({
      acquirer_ref: 'acq_m2',
      refund_ref: 'rf_m2_1',
      amount_minor: 3000,
      currency: 'USD',
    });

    const csvRes = await request(app).get(`/sim/settlements/${FIXED_DATE}.csv`);
    expect(csvRes.status).toBe(200);
    const lines = csvRes.text.trim().split('\n');
    expect(lines[0]).toBe('acquirer_ref,type,amount_minor,currency,fee_minor,settled_at');
    expect(lines).toHaveLength(4);
    expect(lines[1]).toBe(`acq_m1,CAPTURE,10000,INR,200,${FIXED_DATE}T10:00:00.000Z`);
    expect(lines[2]).toBe(`acq_m2,CAPTURE,10000,USD,250,${FIXED_DATE}T10:00:00.000Z`);
    expect(lines[3]).toBe(`acq_m2,REFUND,3000,USD,0,${FIXED_DATE}T10:00:00.000Z`);
  });

  it('seeds all 6 break types using both V001 canonical names and alias names', async () => {
    const { app } = createApp({ silentLogs: true, now: FIXED_NOW });

    const refs = ['acq_1', 'acq_2', 'acq_3', 'acq_4', 'acq_5'];
    for (const ref of refs) {
      await request(app).post('/sim/authorize').send({
        acquirer_ref: ref,
        amount_minor: 10000,
        currency: 'INR',
        payment_token: 'tok_approve',
        capture_method: 'AUTOMATIC',
        fee_bps: 200,
      });
    }

    // Seed with V001 canonical names
    await request(app)
      .post('/sim/settlements/seed-breaks')
      .send({
        date: FIXED_DATE,
        replace: true,
        breaks: [
          { type: 'MISSING_AT_ACQUIRER', acquirer_ref: 'acq_1' },
          { type: 'MISSING_INTERNALLY', acquirer_ref: 'acq_phantom_canon', amount_minor: 7777, currency: 'INR' },
          { type: 'AMOUNT_MISMATCH', acquirer_ref: 'acq_2', delta_minor: 500 },
          { type: 'DUPLICATE', acquirer_ref: 'acq_3' },
          { type: 'TIMING_DIFFERENCE', acquirer_ref: 'acq_4' },
          { type: 'FEE_MISMATCH', acquirer_ref: 'acq_5', fee_minor: 999 },
        ],
      });

    const canonCsv = await request(app).get(`/sim/settlements/${FIXED_DATE}.csv`);
    expect(canonCsv.status).toBe(200);
    const canonLines = canonCsv.text.trim().split('\n').slice(1);
    expect(canonLines.some((l) => l.startsWith('acq_1,'))).toBe(false);
    expect(canonLines.some((l) => l.startsWith('acq_phantom_canon,CAPTURE,7777,INR,'))).toBe(true);
    expect(canonLines.some((l) => l.startsWith('acq_2,CAPTURE,10500,INR,200,'))).toBe(true);
    expect(canonLines.filter((l) => l.startsWith('acq_3,CAPTURE,'))).toHaveLength(2);
    expect(canonLines.some((l) => l.startsWith('acq_4,CAPTURE,10000,INR,200,2026-12-03'))).toBe(true);
    expect(canonLines.some((l) => l.startsWith('acq_5,CAPTURE,10000,INR,999,'))).toBe(true);

    // Seed with alias names
    await request(app)
      .post('/sim/settlements/seed-breaks')
      .send({
        date: FIXED_DATE,
        replace: true,
        breaks: [
          { type: 'DROP_REF', acquirer_ref: 'acq_1' },
          { type: 'ADD_PHANTOM', acquirer_ref: 'acq_phantom_alias', amount_minor: 8888, currency: 'INR' },
          { type: 'ALTER_AMOUNT', acquirer_ref: 'acq_2', delta_minor: 300 },
          { type: 'DUPLICATE_ROW', acquirer_ref: 'acq_3' },
          { type: 'SHIFT_DATE', acquirer_ref: 'acq_4' },
          { type: 'ALTER_FEE', acquirer_ref: 'acq_5', delta_minor: 50 },
        ],
      });

    const aliasCsv = await request(app).get(`/sim/settlements/${FIXED_DATE}.csv`);
    expect(aliasCsv.status).toBe(200);
    const aliasLines = aliasCsv.text.trim().split('\n').slice(1);
    expect(aliasLines.some((l) => l.startsWith('acq_1,'))).toBe(false);
    expect(aliasLines.some((l) => l.startsWith('acq_phantom_alias,CAPTURE,8888,INR,'))).toBe(true);
    expect(aliasLines.some((l) => l.startsWith('acq_2,CAPTURE,10300,INR,200,'))).toBe(true);
    expect(aliasLines.filter((l) => l.startsWith('acq_3,CAPTURE,'))).toHaveLength(2);
    expect(aliasLines.some((l) => l.startsWith('acq_4,CAPTURE,10000,INR,200,2026-12-03'))).toBe(true);
    expect(aliasLines.some((l) => l.startsWith('acq_5,CAPTURE,10000,INR,250,'))).toBe(true);
  });
});
