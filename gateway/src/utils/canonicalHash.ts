import crypto from 'node:crypto';

export function sortJsonValue(value: unknown): unknown {
  if (value === null || typeof value !== 'object') {
    return value;
  }
  if (Array.isArray(value)) {
    return value.map((item) => sortJsonValue(item));
  }
  const obj = value as Record<string, unknown>;
  const sorted: Record<string, unknown> = {};
  for (const key of Object.keys(obj).sort()) {
    const prop = obj[key];
    if (prop !== undefined) {
      sorted[key] = sortJsonValue(prop);
    }
  }
  return sorted;
}

export function canonicalJson(value: unknown): string {
  const normalized = value === undefined || value === null ? {} : value;
  return JSON.stringify(sortJsonValue(normalized));
}

export function computeCanonicalRequestHash(method: string, path: string, body: unknown): string {
  const payload = `${method.toUpperCase()}:${path}:${canonicalJson(body)}`;
  return crypto.createHash('sha256').update(payload, 'utf8').digest('hex');
}
