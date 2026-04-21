import { inject, injectable } from "tsyringe";
import { IUserRepository } from "../contracts/IUserRepository";
import { User } from "../entities/User";
import { DomainRuleViolationError, DomainValidationError } from "../errors/DomainError";
import { AccountId } from "../values/AccountId";
import { UserId } from "../values/UserId";
import { UserRole } from "../values/UserRole";

export type CreateUserInAccountInput = {
  requesterUserId: UserId;
  accountId: AccountId;
  displayName: string;
  role: UserRole;
};

@injectable()
export class CreateUserInAccountAction {
  constructor(
    @inject("IUserRepository")
    private readonly userRepository: IUserRepository
  ) {}

  public go({ requesterUserId, accountId, displayName, role }: CreateUserInAccountInput) {
    if (!displayName.trim()) {
      throw new DomainValidationError({
        message: "Display name is required",
        code: "DISPLAY_NAME_REQUIRED",
      });
    }

    const requester = this.userRepository.fetch(requesterUserId);
    if (requester.accountId.value !== accountId.value) {
      throw new DomainRuleViolationError({
        message: "Requester is not in target account",
        code: "REQUESTER_NOT_IN_TARGET_ACCOUNT",
        data: {
          requesterUserId: requester.id.value,
          requesterAccountId: requester.accountId.value,
          targetAccountId: accountId.value,
        },
      });
    }
    if (requester.role !== "guardian") {
      throw new DomainRuleViolationError({
        message: "Only guardian users can add account users",
        code: "GUARDIAN_REQUIRED",
        data: { requesterUserId: requester.id.value },
      });
    }

    const created = new User(
      UserId.New(),
      requester.accountId,
      displayName,
      role,
      new Date()
    );
    this.userRepository.save(created);

    return {
      user: created,
      devAuthToken: `dev_user_${created.id.value}`,
    };
  }
}
