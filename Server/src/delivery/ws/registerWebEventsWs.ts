import { FastifyInstance } from "fastify";
import { container } from "tsyringe";
import { WebSocket } from "ws";
import { IAccountAuthenticator } from "../../domain/contracts/IAccountAuthenticator";
import { IAccountEventBus } from "../../domain/contracts/IAccountEventBus";
import { DomainError } from "../../domain/errors/DomainError";
import { AccountEvent } from "../../domain/events/AccountEvent";

type EventsWsQuery = {
  authToken?: string;
  userId?: string;
};

function toErrorPayload(error: unknown): { message: string; code: string; data?: Record<string, unknown> } {
  if (error instanceof DomainError) {
    return {
      message: error.message,
      code: error.code,
      data: error.data,
    };
  }
  return {
    message: (error as Error).message,
    code: "UNEXPECTED_ERROR",
  };
}

export async function registerWebEventsWs(app: FastifyInstance): Promise<void> {
  app.get<{ Querystring: EventsWsQuery }>(
    "/ws/events",
    { websocket: true },
    (socket: WebSocket, request) => {
      const authenticator = container.resolve<IAccountAuthenticator>("IAccountAuthenticator");
      const { authToken, userId } = request.query ?? {};

      try {
        const context = authenticator.authenticate({
          authorizationHeader: authToken ? `Bearer ${authToken}` : undefined,
          xUserIdHeader: userId,
        });
        const eventBus = container.resolve<IAccountEventBus>("IAccountEventBus");
        const unsubscribe = eventBus.subscribe(context.accountId, (event: AccountEvent) => {
          if (socket.readyState !== WebSocket.OPEN) {
            return;
          }
          if (event.type === "device.presence.updated") {
            socket.send(
              JSON.stringify({
                type: event.type,
                accountId: event.accountId.value,
                deviceId: event.deviceId.value,
                seenAt: event.seenAt.toISOString(),
                isOnline: event.isOnline,
              })
            );
            return;
          }
          socket.send(
            JSON.stringify({
              type: event.type,
              accountId: event.accountId.value,
              claimIntentId: event.claimIntentId.value,
              status: event.status,
              deviceId: event.deviceId.value,
              changedAt: event.changedAt.toISOString(),
            })
          );
        });
        socket.on("close", unsubscribe);
        socket.on("error", unsubscribe);
        socket.send(
          JSON.stringify({
            type: "ws.ready",
            accountId: context.accountId.value,
            userId: context.userId.value,
          })
        );
      } catch (error) {
        socket.send(
          JSON.stringify({
            type: "error",
            error: toErrorPayload(error),
          })
        );
        socket.close();
      }
    }
  );
}
