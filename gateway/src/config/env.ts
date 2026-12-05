export interface GatewayConfig {
  port: number;
  coreBaseUrl: string;
  coreWorkerBaseUrl: string;
  simulatorBaseUrl: string;
  redisUrl?: string;
  corsOrigin: string;
  authCacheTtlMs: number;
  coreTimeoutMs: number;
  simulatorTimeoutMs: number;
  statusCacheTtlSec: number;
  luaDir?: string;
}

export function loadConfig(overrides: Partial<GatewayConfig> = {}): GatewayConfig {
  const port = Number(process.env.PORT ?? 3000);
  return {
    port: Number.isFinite(port) && port > 0 ? port : 3000,
    coreBaseUrl: (process.env.CORE_BASE_URL ?? 'http://127.0.0.1:8080').replace(/\/+$/, ''),
    coreWorkerBaseUrl: (process.env.CORE_WORKER_BASE_URL ?? 'http://127.0.0.1:8081').replace(/\/+$/, ''),
    simulatorBaseUrl: (process.env.SIMULATOR_BASE_URL ?? 'http://127.0.0.1:4001').replace(/\/+$/, ''),
    redisUrl: process.env.REDIS_URL && process.env.REDIS_URL.trim().length > 0 ? process.env.REDIS_URL.trim() : undefined,
    corsOrigin: process.env.CORS_ORIGIN ?? 'http://localhost:5173',
    authCacheTtlMs: Number(process.env.AUTH_CACHE_TTL_MS ?? 60_000),
    coreTimeoutMs: Number(process.env.CORE_TIMEOUT_MS ?? 10_000),
    simulatorTimeoutMs: Number(process.env.SIMULATOR_TIMEOUT_MS ?? 5_000),
    statusCacheTtlSec: Number(process.env.REDIS_STATUS_CACHE_TTL_SEC ?? 300),
    ...overrides,
  };
}
