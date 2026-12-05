import http from 'k6/http';
import { check } from 'k6';
import { Rate, Trend } from 'k6/metrics';

const GATEWAY_URL = (__ENV.GATEWAY_URL || 'http://127.0.0.1:3000').replace(/\/+$/, '');
const API_KEY = __ENV.API_KEY || 'sk_test_bench_secret_benchmark_key_01';
const SAMPLE_ID = __ENV.SAMPLE_PAYMENT_ID || '';

const cacheHitRate = new Rate('paystream_status_cache_hit_rate');
const getLatency = new Trend('paystream_get_payment_ms');
const listLatency = new Trend('paystream_list_payments_ms');

export const options = {
  scenarios: {
    status_read_mix: {
      executor: 'constant-arrival-rate',
      rate: Number(__ENV.ARRIVAL_RATE || 200),
      timeUnit: '1s',
      duration: __ENV.DURATION || '30s',
      preAllocatedVUs: 50,
      maxVUs: 400,
    },
  },
  thresholds: {
    http_req_failed: ['rate<0.01'],
    http_req_duration: ['p(95)<50'],
  },
};

export default function () {
  const headers = { Authorization: `Bearer ${API_KEY}` };
  const roll = Math.random();

  if (roll < 0.70 && SAMPLE_ID) {
    const res = http.get(`${GATEWAY_URL}/v1/payments/${SAMPLE_ID}`, { headers });
    getLatency.add(res.timings.duration);
    cacheHitRate.add(res.headers['X-Cache'] === 'HIT');
    check(res, { 'get 200': (r) => r.status === 200 });
  } else if (roll < 0.95) {
    const res = http.get(`${GATEWAY_URL}/v1/payments?status=CAPTURED&limit=50`, { headers });
    listLatency.add(res.timings.duration);
    check(res, { 'list 200': (r) => r.status === 200 });
  } else {
    const idem = `k6_${__VU}_${__ITER}_${Date.now()}`;
    const res = http.post(
      `${GATEWAY_URL}/v1/payments`,
      JSON.stringify({
        order_reference: `k6_ord_${__VU}_${__ITER}`,
        amount_minor: 10000,
        currency: 'INR',
        capture_method: 'MANUAL',
        payment_token: 'tok_approve',
      }),
      {
        headers: {
          ...headers,
          'Content-Type': 'application/json',
          'Idempotency-Key': idem,
        },
      }
    );
    check(res, { 'create 201': (r) => r.status === 201 });
  }
}
