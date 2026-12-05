import http from 'k6/http';
import { check } from 'k6';

const GATEWAY_URL = (__ENV.GATEWAY_URL || 'http://127.0.0.1:3000').replace(/\/+$/, '');
const API_KEY = __ENV.API_KEY || 'sk_test_bench_secret_benchmark_key_01';

export const options = {
  scenarios: {
    authorize_load: {
      executor: 'constant-arrival-rate',
      rate: Number(__ENV.ARRIVAL_RATE || 50),
      timeUnit: '1s',
      duration: __ENV.DURATION || '30s',
      preAllocatedVUs: 25,
      maxVUs: 200,
    },
  },
  thresholds: {
    http_req_failed: ['rate<0.01'],
    http_req_duration: ['p(95)<250'],
  },
};

export default function () {
  const idem = `k6_auth_${__VU}_${__ITER}_${Date.now()}`;
  const res = http.post(
    `${GATEWAY_URL}/v1/payments`,
    JSON.stringify({
      order_reference: `k6_auth_ord_${__VU}_${__ITER}`,
      amount_minor: 49900,
      currency: 'INR',
      capture_method: 'MANUAL',
      payment_token: __ENV.PAYMENT_TOKEN || 'tok_approve',
    }),
    {
      headers: {
        Authorization: `Bearer ${API_KEY}`,
        'Content-Type': 'application/json',
        'Idempotency-Key': idem,
      },
    }
  );
  check(res, { 'auth 201': (r) => r.status === 201 });
}
