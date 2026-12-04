import { createGatewayApp } from './app.js';

const ctx = createGatewayApp();

const server = ctx.app.listen(ctx.config.port, () => {
  ctx.logger.info('gateway_started', {
    port: ctx.config.port,
    core_base_url: ctx.config.coreBaseUrl,
    simulator_base_url: ctx.config.simulatorBaseUrl,
    redis_configured: Boolean(ctx.config.redisUrl),
  });
});

let shuttingDown = false;
async function shutdown(signal: string) {
  if (shuttingDown) return;
  shuttingDown = true;
  ctx.logger.info('gateway_shutting_down', { signal });

  server.close(async () => {
    await ctx.close();
    process.exit(0);
  });

  setTimeout(() => {
    process.exit(1);
  }, 5000).unref();
}

process.on('SIGINT', () => void shutdown('SIGINT'));
process.on('SIGTERM', () => void shutdown('SIGTERM'));
