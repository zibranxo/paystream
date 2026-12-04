export interface RequestTelemetryPoint {
  id: number;
  timestamp: string;
  path: string;
  method: string;
  status: number;
  latencyMs: number;
  isError: boolean;
}

type Listener = () => void;

const MAX_POINTS = 60;
let seq = 0;
let buffer: RequestTelemetryPoint[] = [];
const listeners = new Set<Listener>();

export function recordRequestTelemetry(point: Omit<RequestTelemetryPoint, 'id' | 'timestamp'>): void {
  const entry: RequestTelemetryPoint = {
    ...point,
    id: ++seq,
    timestamp: new Date().toLocaleTimeString('en-US', {
      hour12: false,
      hour: '2-digit',
      minute: '2-digit',
      second: '2-digit',
    }),
  };
  buffer = [...buffer.slice(-(MAX_POINTS - 1)), entry];
  listeners.forEach((fn) => fn());
}

export function getTelemetrySnapshot(): RequestTelemetryPoint[] {
  return buffer;
}

export function clearTelemetry(): void {
  buffer = [];
  listeners.forEach((fn) => fn());
}

export function subscribeTelemetry(listener: Listener): () => void {
  listeners.add(listener);
  return () => {
    listeners.delete(listener);
  };
}
