import { FastifyRequest } from "fastify";
import { container } from "tsyringe";
import {
  AuthenticatedUserContext,
  IAccountAuthenticator,
} from "../../../domain/contracts/IAccountAuthenticator";

function readHeaderAsString(value: unknown): string | undefined {
  if (typeof value === "string") {
    return value;
  }
  return undefined;
}

export function resolveAuthenticatedUserContext(
  request: FastifyRequest
): AuthenticatedUserContext {
  const authenticator = container.resolve<IAccountAuthenticator>(
    "IAccountAuthenticator"
  );

  return authenticator.authenticate({
    authorizationHeader: readHeaderAsString(request.headers.authorization),
    xUserIdHeader: readHeaderAsString(request.headers["x-user-id"]),
  });
}
