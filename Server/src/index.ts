import fastify from "fastify";
import cors from "@fastify/cors";
import websocket from "@fastify/websocket";
import "./container";
import { registerRestRoutes } from "./delivery/rest/registerRestRoutes";
import { registerDeviceWs } from "./delivery/ws/registerDeviceWs";
import { registerWebEventsWs } from "./delivery/ws/registerWebEventsWs";

async function bootstrap(): Promise<void> {
  const app = fastify({ logger: true });
  const port = Number(process.env.PORT || 3000);
  const corsOrigins = (process.env.CORS_ORIGINS ??
    "http://localhost:5173,http://127.0.0.1:5173").split(",");

  await app.register(cors, {
    origin: (origin, callback) => {
      // Allow same-origin and non-browser clients (curl/device)
      if (!origin) {
        callback(null, true);
        return;
      }
      callback(null, corsOrigins.includes(origin));
    },
    methods: ["GET", "POST", "OPTIONS"],
    allowedHeaders: ["Content-Type", "Authorization", "x-user-id"],
  });

  await app.register(websocket);
  await registerRestRoutes(app);
  await registerDeviceWs(app);
  await registerWebEventsWs(app);

  await app.listen({ host: "0.0.0.0", port });
  app.log.info(`Mito server listening on :${port}`);
}

bootstrap().catch((error) => {
  console.error(error);
  process.exit(1);
});
