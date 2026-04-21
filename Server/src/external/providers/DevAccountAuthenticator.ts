import { inject, injectable } from "tsyringe";
import {
  AuthenticateUserInput,
  AuthenticatedUserContext,
  IAccountAuthenticator,
  UnauthorizedError,
} from "../../domain/contracts/IAccountAuthenticator";
import { IUserRepository, UserNotFoundError } from "../../domain/contracts/IUserRepository";
import { UserId } from "../../domain/values/UserId";

@injectable()
export class DevAccountAuthenticator implements IAccountAuthenticator {
  constructor(
    @inject("IUserRepository")
    private readonly userRepository: IUserRepository
  ) {}

  public authenticate(input: AuthenticateUserInput): AuthenticatedUserContext {
    let userIdRaw: string | null = null;

    if (input.authorizationHeader?.startsWith("Bearer ")) {
      const token = input.authorizationHeader.slice("Bearer ".length).trim();

      // Placeholder token format for local/dev use only.
      // Example: Authorization: Bearer dev_user_<uuid>
      if (token.startsWith("dev_user_")) {
        userIdRaw = token.replace("dev_user_", "");
      }
    }

    if (!userIdRaw && input.xUserIdHeader) {
      userIdRaw = input.xUserIdHeader;
    }

    if (!userIdRaw) {
      throw new UnauthorizedError("Missing user identity", {
        hasAuthorizationHeader: !!input.authorizationHeader,
        hasXUserIdHeader: !!input.xUserIdHeader,
      });
    }

    const userId = UserId.Parse(userIdRaw);
    let user = null;
    try {
      user = this.userRepository.fetch(userId);
    } catch (error) {
      if (error instanceof UserNotFoundError) {
        throw new UnauthorizedError("User not found", { userId: userId.value });
      }
      throw error;
    }

    return {
      userId: user.id,
      accountId: user.accountId,
      role: user.role,
    };
  }
}
