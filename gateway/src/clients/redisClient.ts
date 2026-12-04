import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { Redis } from 'ioredis';
import type { Logger } from '../telemetry/logger.js';

export interface TokenBucketResult {
  allowed: boolean;
  remainingTokens: number;
  retryAfterMs: number;
}

export interface RedisGatewayClient {
  isAvailable(): boolean;
  evalTokenBucket(key: string, capacity: number, ratePerSec: number, requested?: number): Promise<TokenBucketResult>;
  evalVersionedCacheSet(key: string, version: number, payloadJson: string, ttlSeconds: number): Promise<number>;
  hgetall(key: string): Promise<Record<string, string>>;
  setNxEx(key: string, value: string, ttlSeconds: number): Promise<boolean>;
  setEx(key: string, value: string, ttlSeconds: number): Promise<void>;
  get(key: string): Promise<string | null>;
  del(key: string): Promise<void>;
  flushAll(): Promise<void>;
  ping(): Promise<boolean>;
  close(): Promise<void>;
}

interface InMemoryBucketEntry {
  tokens: number;
  lastMs: number;
  expiresAt: number;
}

interface InMemoryStringEntry {
  value: string;
  expiresAt: number;
}

interface InMemoryVersionedCacheEntry {
  version: number;
  payload: string;
  expiresAt: number;
}

export class InMemoryRedisGatewayClient implements RedisGatewayClient {
  private readonly buckets = new Map<string, InMemoryBucketEntry>();
  private readonly strings = new Map<string, InMemoryStringEntry>();
  private readonly hashes = new Map<string, InMemoryVersionedCacheEntry>();
  private readonly maxEntries: number;
  private closed = false;

  constructor(
    private readonly logger?: Logger,
    options: { maxEntries?: number } = {}
  ) {
    this.maxEntries = options.maxEntries ?? 100_000;
  }

  private ensureOpen(): void {
    if (this.closed) {
      throw new Error('InMemoryRedisGatewayClient is closed');
    }
  }

  private evictIfNeeded<T extends { expiresAt: number }>(map: Map<string, T>, nowMs: number): void {
    if (map.size < this.maxEntries) return;
    for (const [k, v] of map.entries()) {
      if (v.expiresAt <= nowMs) {
        map.delete(k);
      }
    }
    while (map.size >= this.maxEntries) {
      const oldestKey = map.keys().next().value;
      if (oldestKey === undefined) break;
      map.delete(oldestKey);
    }
  }

  isAvailable(): boolean {
    return !this.closed;
  }

  async evalTokenBucket(
    key: string,
    capacity: number,
    ratePerSec: number,
    requested = 1
  ): Promise<TokenBucketResult> {
    this.ensureOpen();
    const nowMs = Date.now();
    const safeRate = ratePerSec > 0 ? ratePerSec : 1;
    const existing = this.buckets.get(key);

    let tokens: number;
    let lastMs = nowMs;
    if (!existing || existing.expiresAt <= nowMs) {
      tokens = capacity;
    } else {
      const elapsedSec = Math.max(0, (nowMs - existing.lastMs) / 1000);
      tokens = Math.min(capacity, existing.tokens + elapsedSec * safeRate);
    }

    let allowed = false;
    let retryAfterMs = 0;
    if (tokens >= requested) {
      tokens -= requested;
      allowed = true;
    } else {
      retryAfterMs = Math.ceil(((requested - tokens) / safeRate) * 1000);
    }

    const ttlSec = Math.max(60, Math.ceil((capacity / safeRate) * 2));
    this.evictIfNeeded(this.buckets, nowMs);
    this.buckets.set(key, {
      tokens,
      lastMs,
      expiresAt: nowMs + ttlSec * 1000,
    });

    return {
      allowed,
      remainingTokens: Math.max(0, Math.floor(tokens)),
      retryAfterMs: Math.max(0, retryAfterMs),
    };
  }

  async evalVersionedCacheSet(
    key: string,
    version: number,
    payloadJson: string,
    ttlSeconds: number
  ): Promise<number> {
    this.ensureOpen();
    const nowMs = Date.now();
    const existing = this.hashes.get(key);
    if (existing && existing.expiresAt <= nowMs) {
      this.hashes.delete(key);
    }

    const current = this.hashes.get(key);
    if (!current || version >= current.version) {
      this.evictIfNeeded(this.hashes, nowMs);
      this.hashes.set(key, {
        version,
        payload: payloadJson,
        expiresAt: nowMs + Math.max(1, ttlSeconds) * 1000,
      });
      return 1;
    }
    return 0;
  }

  async hgetall(key: string): Promise<Record<string, string>> {
    this.ensureOpen();
    const nowMs = Date.now();
    const entry = this.hashes.get(key);
    if (!entry) return {};
    if (entry.expiresAt <= nowMs) {
      this.hashes.delete(key);
      return {};
    }
    return {
      version: String(entry.version),
      payload: entry.payload,
    };
  }

  async setNxEx(key: string, value: string, ttlSeconds: number): Promise<boolean> {
    this.ensureOpen();
    const nowMs = Date.now();
    const existing = this.strings.get(key);
    if (existing) {
      if (existing.expiresAt > nowMs) {
        return false;
      }
      this.strings.delete(key);
    }
    this.evictIfNeeded(this.strings, nowMs);
    this.strings.set(key, {
      value,
      expiresAt: nowMs + Math.max(1, ttlSeconds) * 1000,
    });
    return true;
  }

  async setEx(key: string, value: string, ttlSeconds: number): Promise<void> {
    this.ensureOpen();
    const nowMs = Date.now();
    this.evictIfNeeded(this.strings, nowMs);
    this.strings.set(key, {
      value,
      expiresAt: nowMs + Math.max(1, ttlSeconds) * 1000,
    });
  }

  async get(key: string): Promise<string | null> {
    this.ensureOpen();
    const nowMs = Date.now();
    const existing = this.strings.get(key);
    if (!existing) return null;
    if (existing.expiresAt <= nowMs) {
      this.strings.delete(key);
      return null;
    }
    return existing.value;
  }

  async del(key: string): Promise<void> {
    this.ensureOpen();
    this.strings.delete(key);
    this.hashes.delete(key);
    this.buckets.delete(key);
  }

  async flushAll(): Promise<void> {
    this.ensureOpen();
    this.buckets.clear();
    this.strings.clear();
    this.hashes.clear();
    this.logger?.info('in_memory_redis_flushed');
  }

  async ping(): Promise<boolean> {
    return !this.closed;
  }

  async close(): Promise<void> {
    this.closed = true;
    this.buckets.clear();
    this.strings.clear();
    this.hashes.clear();
  }
}

function resolveLuaDir(customDir?: string): string {
  if (customDir) return customDir;
  const currentDir = path.dirname(fileURLToPath(import.meta.url));
  const candidate = path.resolve(currentDir, '../lua');
  if (fs.existsSync(candidate)) {
    return candidate;
  }
  return path.resolve(process.cwd(), 'src/lua');
}

function sha1Hex(text: string): string {
  return crypto.createHash('sha1').update(text, 'utf8').digest('hex');
}

export class IoRedisGatewayClient implements RedisGatewayClient {
  private readonly client: Redis | null;
  private readonly tokenBucketScript: string;
  private readonly tokenBucketSha: string;
  private readonly versionedCacheScript: string;
  private readonly versionedCacheSha: string;
  private readonly commandTimeoutMs: number;
  private closed = false;

  constructor(
    redisUrl: string | undefined,
    private readonly logger: Logger,
    options: { luaDir?: string; commandTimeoutMs?: number } = {}
  ) {
    const luaDir = resolveLuaDir(options.luaDir);
    this.tokenBucketScript = fs.readFileSync(path.join(luaDir, 'token_bucket.lua'), 'utf8');
    this.tokenBucketSha = sha1Hex(this.tokenBucketScript);
    this.versionedCacheScript = fs.readFileSync(path.join(luaDir, 'versioned_cache_set.lua'), 'utf8');
    this.versionedCacheSha = sha1Hex(this.versionedCacheScript);
    this.commandTimeoutMs = options.commandTimeoutMs ?? 500;

    if (!redisUrl) {
      this.client = null;
      return;
    }

    this.client = new Redis(redisUrl, {
      enableOfflineQueue: false,
      maxRetriesPerRequest: 1,
      connectTimeout: 1000,
      commandTimeout: this.commandTimeoutMs,
      lazyConnect: false,
      retryStrategy: (times: number) => {
        if (this.closed) return null;
        return Math.min(times * 250, 3000);
      },
    });

    this.client.on('error', (err: Error) => {
      this.logger.warn('redis connection error; fallback mode active if disconnected', {
        error: err.message,
      });
    });
  }

  isAvailable(): boolean {
    return !this.closed && this.client !== null && this.client.status === 'ready';
  }

  private getReadyClient(): Redis {
    if (this.closed || !this.client || this.client.status !== 'ready') {
      throw new Error(`Redis unavailable (status=${this.client?.status ?? 'disabled'})`);
    }
    return this.client;
  }

  private async evalWithShaFallback(
    script: string,
    sha: string,
    keys: string[],
    args: Array<string | number>
  ): Promise<unknown> {
    const client = this.getReadyClient();
    const stringArgs = args.map((a) => String(a));
    try {
      return await client.evalsha(sha, keys.length, ...keys, ...stringArgs);
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      if (msg.includes('NOSCRIPT')) {
        return await client.eval(script, keys.length, ...keys, ...stringArgs);
      }
      throw err;
    }
  }

  async evalTokenBucket(
    key: string,
    capacity: number,
    ratePerSec: number,
    requested = 1
  ): Promise<TokenBucketResult> {
    const raw = (await this.evalWithShaFallback(
      this.tokenBucketScript,
      this.tokenBucketSha,
      [key],
      [capacity, ratePerSec, requested]
    )) as [number | string, number | string, number | string];

    return {
      allowed: Number(raw[0]) === 1,
      remainingTokens: Math.max(0, Number(raw[1])),
      retryAfterMs: Math.max(0, Number(raw[2])),
    };
  }

  async evalVersionedCacheSet(
    key: string,
    version: number,
    payloadJson: string,
    ttlSeconds: number
  ): Promise<number> {
    const res = await this.evalWithShaFallback(
      this.versionedCacheScript,
      this.versionedCacheSha,
      [key],
      [version, payloadJson, ttlSeconds]
    );
    return Number(res);
  }

  async hgetall(key: string): Promise<Record<string, string>> {
    const client = this.getReadyClient();
    return await client.hgetall(key);
  }

  async setNxEx(key: string, value: string, ttlSeconds: number): Promise<boolean> {
    const client = this.getReadyClient();
    const res = await client.set(key, value, 'EX', ttlSeconds, 'NX');
    return res === 'OK';
  }

  async setEx(key: string, value: string, ttlSeconds: number): Promise<void> {
    const client = this.getReadyClient();
    await client.set(key, value, 'EX', ttlSeconds);
  }

  async get(key: string): Promise<string | null> {
    const client = this.getReadyClient();
    return await client.get(key);
  }

  async del(key: string): Promise<void> {
    const client = this.getReadyClient();
    await client.del(key);
  }

  async flushAll(): Promise<void> {
    const client = this.getReadyClient();
    await client.flushall();
  }

  async ping(): Promise<boolean> {
    if (!this.isAvailable() || !this.client) return false;
    try {
      const pong = await this.client.ping();
      return pong === 'PONG';
    } catch {
      return false;
    }
  }

  async close(): Promise<void> {
    this.closed = true;
    if (!this.client) return;
    try {
      await this.client.quit();
    } catch {
      this.client.disconnect();
    }
  }
}
