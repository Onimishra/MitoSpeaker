import { FastifyInstance } from "fastify";
import { container } from "tsyringe";
import {
  postClaimIntentBodySchema,
  postCreateAccountBodySchema,
  postCreateAccountUserBodySchema,
  postDeviceCheckInBodySchema,
  postDeviceFinalizeClaimBodySchema,
  PostClaimIntentBody,
  PostCreateAccountBody,
  PostCreateAccountUserBody,
  PostDeviceCheckInBody,
  PostDeviceFinalizeClaimBody,
} from "./schemas";
import { CreateAccountWithOwnerAction } from "../../domain/actions/CreateAccountWithOwnerAction";
import { CreateClaimIntentAction } from "../../domain/actions/CreateClaimIntentAction";
import { CreateUserInAccountAction } from "../../domain/actions/CreateUserInAccountAction";
import { FinalizeDeviceClaimAction } from "../../domain/actions/FinalizeDeviceClaimAction";
import { GetAccountOverviewAction } from "../../domain/actions/GetAccountOverviewAction";
import { GetAuthenticatedUserContextAction } from "../../domain/actions/GetAuthenticatedUserContextAction";
import { GetClaimIntentStatusAction } from "../../domain/actions/GetClaimIntentStatusAction";
import { RegisterDevicePresenceAction } from "../../domain/actions/RegisterDevicePresenceAction";
import { UnauthorizedError } from "../../domain/contracts/IAccountAuthenticator";
import { DomainError } from "../../domain/errors/DomainError";
import { resolveAuthenticatedUserContext } from "./auth/resolveAuthenticatedUserContext";
import { AccountId } from "../../domain/values/AccountId";
import { ClaimIntentId } from "../../domain/values/ClaimIntentId";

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

export async function registerRestRoutes(app: FastifyInstance): Promise<void> {
  app.get("/health", async () => ({ ok: true }));

  app.post<{ Body: PostCreateAccountBody }>("/api/accounts", async (request, reply) => {
    const parsed = postCreateAccountBodySchema.safeParse(request.body);
    if (!parsed.success) {
      reply.code(400);
      return { error: "Invalid payload", details: parsed.error.flatten() };
    }

    try {
      const action = container.resolve(CreateAccountWithOwnerAction);
      const result = action.go({
        accountDisplayName: parsed.data.accountDisplayName,
        ownerDisplayName: parsed.data.ownerDisplayName,
      });

      return {
        account: {
          accountId: result.account.id.value,
          displayName: result.account.displayName,
          createdAt: result.account.createdAt.toISOString(),
        },
        ownerUser: {
          userId: result.owner.id.value,
          displayName: result.owner.displayName,
          role: result.owner.role,
        },
        devAuthToken: result.devAuthToken,
      };
    } catch (error) {
      reply.code(400);
      return { error: toErrorPayload(error) };
    }
  });

  app.get("/api/me", async (request, reply) => {
    try {
      const auth = resolveAuthenticatedUserContext(request);
      const action = container.resolve(GetAuthenticatedUserContextAction);
      const result = action.go({ userId: auth.userId });

      return {
        user: {
          userId: result.user.id.value,
          displayName: result.user.displayName,
          role: result.user.role,
        },
        account: {
          accountId: result.account.id.value,
          displayName: result.account.displayName,
        },
      };
    } catch (error) {
      reply.code(error instanceof UnauthorizedError ? 401 : 400);
      return { error: toErrorPayload(error) };
    }
  });

  app.post<{ Params: { accountId: string }; Body: PostCreateAccountUserBody }>(
    "/api/accounts/:accountId/users",
    async (request, reply) => {
      const parsed = postCreateAccountUserBodySchema.safeParse(request.body);
      if (!parsed.success) {
        reply.code(400);
        return { error: "Invalid payload", details: parsed.error.flatten() };
      }

      try {
        const auth = resolveAuthenticatedUserContext(request);
        if (auth.role !== "guardian") {
          reply.code(403);
          return {
            error: {
              message: "Only guardian users can manage account users",
              code: "GUARDIAN_REQUIRED",
            },
          };
        }

        const action = container.resolve(CreateUserInAccountAction);
        const result = action.go({
          requesterUserId: auth.userId,
          accountId: AccountId.Parse(request.params.accountId),
          displayName: parsed.data.displayName,
          role: parsed.data.role,
        });

        return {
          user: {
            userId: result.user.id.value,
            displayName: result.user.displayName,
            role: result.user.role,
          },
          devAuthToken: result.devAuthToken,
        };
      } catch (error) {
        reply.code(400);
        return { error: toErrorPayload(error) };
      }
    }
  );

  app.get<{ Params: { accountId: string } }>(
    "/api/accounts/:accountId/overview",
    async (request, reply) => {
      try {
        const auth = resolveAuthenticatedUserContext(request);
        const action = container.resolve(GetAccountOverviewAction);
        const result = action.go({
          requesterUserId: auth.userId,
          accountId: AccountId.Parse(request.params.accountId),
        });

        return {
          accountId: request.params.accountId,
          users: result.users.map((user) => ({
            userId: user.id.value,
            displayName: user.displayName,
            role: user.role,
          })),
          deviceIds: result.deviceIds,
          devices: result.devices,
        };
      } catch (error) {
        reply.code(400);
        return { error: toErrorPayload(error) };
      }
    }
  );

  app.post<{ Body: PostClaimIntentBody }>("/api/claims/intents", async (request, reply) => {
    const parsed = postClaimIntentBodySchema.safeParse(request.body);
    if (!parsed.success) {
      reply.code(400);
      return { error: "Invalid payload", details: parsed.error.flatten() };
    }

    try {
      const auth = resolveAuthenticatedUserContext(request);
      if (auth.role !== "guardian") {
        reply.code(403);
        return {
          error: {
            message: "Only guardian users can start claim flows",
            code: "GUARDIAN_REQUIRED",
          },
        };
      }
      const action = container.resolve(CreateClaimIntentAction);
      const result = action.go({ accountId: auth.accountId });

      return {
        claimIntentId: result.claimIntentId,
        claimCode: result.claimCode,
        status: result.status,
        expiresAt: result.expiresAt.toISOString(),
      };
    } catch (error) {
      reply.code(400);
      return { error: toErrorPayload(error) };
    }
  });

  app.get<{ Params: { claimIntentId: string } }>(
    "/api/claims/:claimIntentId/status",
    async (request, reply) => {
      try {
        const auth = resolveAuthenticatedUserContext(request);
        const action = container.resolve(GetClaimIntentStatusAction);
        const result = action.go({
          accountId: auth.accountId,
          claimIntentId: ClaimIntentId.Parse(request.params.claimIntentId),
        });

        return {
          claimIntentId: result.claimIntentId,
          claimCode: result.claimCode,
          status: result.status,
          deviceId: result.deviceId,
          expiresAt: result.expiresAt.toISOString(),
          completedAt: result.completedAt?.toISOString() ?? null,
        };
      } catch (error) {
        reply.code(400);
        return { error: toErrorPayload(error) };
      }
    }
  );

  app.post<{ Body: PostDeviceCheckInBody }>(
    "/api/devices/check-in",
    async (request, reply) => {
      const parsed = postDeviceCheckInBodySchema.safeParse(request.body);
      if (!parsed.success) {
        reply.code(400);
        return { error: "Invalid payload", details: parsed.error.flatten() };
      }

      try {
        const action = container.resolve(RegisterDevicePresenceAction);
        const result = action.go({
          deviceId: parsed.data.deviceId,
        });

        return {
          type: result.type,
          deviceId: result.deviceId,
          seenAt: result.seenAt.toISOString(),
          ownerAccountId: result.ownerAccountId,
        };
      } catch (error) {
        reply.code(400);
        return { error: toErrorPayload(error) };
      }
    }
  );

  app.post<{ Body: PostDeviceFinalizeClaimBody }>(
    "/api/devices/finalize-claim",
    async (request, reply) => {
      const parsed = postDeviceFinalizeClaimBodySchema.safeParse(request.body);
      if (!parsed.success) {
        reply.code(400);
        return { error: "Invalid payload", details: parsed.error.flatten() };
      }

      try {
        const action = container.resolve(FinalizeDeviceClaimAction);
        const result = action.go({
          deviceId: parsed.data.deviceId,
          claimCode: parsed.data.claimCode,
        });
        return { ownership: result };
      } catch (error) {
        reply.code(400);
        return { error: toErrorPayload(error) };
      }
    }
  );
}
