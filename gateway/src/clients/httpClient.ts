export interface DownstreamResponse {
  status: number;
  body: unknown;
  headers: Record<string, string>;
}

export class DownstreamUnavailableError extends Error {
  constructor(
    public readonly target: 'core' | 'simulator',
    message: string
  ) {
    super(message);
    this.name = 'DownstreamUnavailableError';
  }
}

export interface HttpForwardOptions {
  method: string;
  url: string;
  headers?: Record<string, string>;
  body?: unknown;
  timeoutMs: number;
  target: 'core' | 'simulator';
}

export async function forwardJsonRequest(options: HttpForwardOptions): Promise<DownstreamResponse> {
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), options.timeoutMs);

  const headers: Record<string, string> = {
    Accept: 'application/json',
    ...options.headers,
  };

  let rawBody: string | undefined;
  if (options.body !== undefined && options.method.toUpperCase() !== 'GET' && options.method.toUpperCase() !== 'HEAD') {
    headers['Content-Type'] = 'application/json';
    rawBody = JSON.stringify(options.body);
  }

  try {
    const response = await fetch(options.url, {
      method: options.method.toUpperCase(),
      headers,
      body: rawBody,
      signal: controller.signal,
    });

    const text = await response.text();
    let parsed: unknown = null;
    if (text.length > 0) {
      try {
        parsed = JSON.parse(text);
      } catch {
        parsed = { raw: text };
      }
    }

    const outHeaders: Record<string, string> = {};
    const retryAfter = response.headers.get('retry-after');
    if (retryAfter) outHeaders['Retry-After'] = retryAfter;
    const replay = response.headers.get('x-idempotent-replay');
    if (replay) outHeaders['X-Idempotent-Replay'] = replay;

    return {
      status: response.status,
      body: parsed,
      headers: outHeaders,
    };
  } catch (err) {
    const msg = err instanceof Error ? err.message : String(err);
    throw new DownstreamUnavailableError(options.target, `Failed calling ${options.target}: ${msg}`);
  } finally {
    clearTimeout(timer);
  }
}
