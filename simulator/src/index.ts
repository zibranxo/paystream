import { createApp } from './app.js';

const port = Number(process.env.PORT ?? 4001);
const { app, logger } = createApp();

const server = app.listen(port, () => {
  logger.info('simulator_started', { port });
});

function shutdown(signal: string): void {
  logger.info('simulator_stopping', { signal });
  server.close(() => {
    process.exit(0);
  });
}

process.on('SIGTERM', () => shutdown('SIGTERM'));
process.on('SIGINT', () => shutdown('SIGINT'));
