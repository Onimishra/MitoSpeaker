import { AccountId } from "../values/AccountId";
import { DomainError } from "../errors/DomainError";
import { UserId } from "../values/UserId";
import { UserRole } from "../values/UserRole";

export type AuthenticateUserInput = {
  authorizationHeader?: string;
  xUserIdHeader?: string;
};

export type AuthenticatedUserContext = {
  userId: UserId;
  accountId: AccountId;
  role: UserRole;
};

export class UnauthorizedError extends DomainError {
  constructor(message: string, data?: Record<string, unknown>) {
    super({
      message,
      code: "UNAUTHORIZED",
      data,
    });
  }
}

export interface IAccountAuthenticator {
  authenticate(input: AuthenticateUserInput): AuthenticatedUserContext;
}
