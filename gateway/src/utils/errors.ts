import type { Response } from 'express';

export interface ErrorEnvelope {
  error: {
    type: string;
    code: string;
    message: string;
    request_id: string;
  };
}

export function buildErrorEnvelope(
  type: string,
  code: string,
  message: string,
  requestId: string
): ErrorEnvelope {
  return {
    error: {
      type,
      code,
      message,
      request_id: requestId,
    },
  };
}

export function sendError(
  res: Response,
  status: number,
  type: string,
  code: string,
  message: string,
  requestId: string
): void {
  res.status(status).json(buildErrorEnvelope(type, code, message, requestId));
}
