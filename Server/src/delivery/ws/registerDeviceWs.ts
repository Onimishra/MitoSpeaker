import { FastifyInstance } from "fastify";
import { RawData, WebSocket } from "ws";
import { z } from "zod";
import { container } from "tsyringe";
import { FinalizeDeviceClaimAction } from "../../domain/actions/FinalizeDeviceClaimAction";
import { RegisterDevicePresenceAction } from "../../domain/actions/RegisterDevicePresenceAction";
import { DomainError } from "../../domain/errors/DomainError";
import { ClaimCode } from "../../domain/values/ClaimCode";
import { DeviceId } from "../../domain/values/DeviceId";

const deviceIdSchema = z.string().transform((value, ctx) => {
  try {
    return DeviceId.Parse(value);
  } catch (error) {
    ctx.addIssue({
      code: z.ZodIssueCode.custom,
      message: (error as Error).message,
    });
    return z.NEVER;
  }
});

const claimCodeSchema = z.string().transform((value, ctx) => {
  try {
    return ClaimCode.Parse(value);
  } catch (error) {
    ctx.addIssue({
      code: z.ZodIssueCode.custom,
      message: (error as Error).message,
    });
    return z.NEVER;
  }
});

const wsEnvelopeSchema = z.discriminatedUnion("type", [
  z.object({
    type: z.literal("device.check_in"),
    deviceId: deviceIdSchema,
    claimCode: claimCodeSchema,
  }),
  z.object({
    type: z.literal("device.heartbeat"),
    deviceId: deviceIdSchema,
  }),
]);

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

export async function registerDeviceWs(app: FastifyInstance): Promise<void> {
  app.get("/ws/device", { websocket: true }, (socket: WebSocket) => {
    socket.on("message", (raw: RawData) => {
      let payload: unknown;
      try {
        payload = JSON.parse(raw.toString());
      } catch {
        socket.send(
          JSON.stringify({
            type: "error",
            error: { message: "Invalid JSON", code: "INVALID_JSON" },
          })
        );
        return;
      }

      const parsed = wsEnvelopeSchema.safeParse(payload);
      if (!parsed.success) {
        socket.send(
          JSON.stringify({
            type: "error",
            error: { message: "Invalid message shape", code: "INVALID_MESSAGE_SHAPE" },
          })
        );
        return;
      }

      try {
        if (parsed.data.type === "device.check_in") {
          const action = container.resolve(FinalizeDeviceClaimAction);
          const result = action.go({
            deviceId: parsed.data.deviceId,
            claimCode: parsed.data.claimCode,
          });
          socket.send(
            JSON.stringify({
              type: "ack",
              event: "device.claim.finalized",
              ownership: result,
            })
          );
          return;
        }

        const action = container.resolve(RegisterDevicePresenceAction);
        const result = action.go({
          deviceId: parsed.data.deviceId,
        });

        socket.send(
          JSON.stringify({
            type: "ack",
            event: "device.presence.updated",
            deviceId: result.deviceId,
            seenAt: result.seenAt.toISOString(),
            ownerAccountId: result.ownerAccountId,
          })
        );
      } catch (error) {
        socket.send(
          JSON.stringify({
            type: "error",
            error: toErrorPayload(error),
          })
        );
      }
    });
  });
}
