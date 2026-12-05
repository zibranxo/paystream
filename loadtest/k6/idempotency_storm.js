import http from 'k6/http';
import { check } from 'k6';

const GATEWAY_URL = (__ENV.GATEWAY_URL || 'http://127.0.0.1:3000').replace(/\/+$/, '');
const API_KEY = __ENV.API_KEY || 'sk_test_m01_alpha_secret_12345';
const SHARED_IDEM_KEY = __ENV.IDEMPOTENCY_KEY || `k6_storm_${Date.now()}`;

export const options = {
  scenarios: {
    idempotency_storm: {
      executor: 'per-vu-iterations',
      vus: 100,
      iterations: 1,
      maxDuration: '30s',
    },
  },
};

export default function () {
  const res = http.post(
    `${GATEWAY_URL}/v1/payments`,
    JSON.stringify({
      order_reference: 'ord_k6_storm_001',
      amount_minor: 25000,
      currency: 'INR',
      capture_method: 'MANUAL',
      payment_token: 'tok_approve',
    }),
    {
      headers: {
        Authorization: `Bearer ${API_KEY}`,
        'Content-Type': 'application/json',
        'Idempotency-Key': SHARED_IDEM_KEY,
      },
    }
  );
  check(res, {
    'valid idempotent outcome (201 or 409)': (r) => r.status === 201 || r.status === 409,
  });
}
