import { inject, injectable } from "tsyringe";
import { IAccountRepository } from "../contracts/IAccountRepository";
import { IUserRepository } from "../contracts/IUserRepository";
import { Account } from "../entities/Account";
import { User } from "../entities/User";
import { DomainValidationError } from "../errors/DomainError";
import { AccountId } from "../values/AccountId";
import { UserId } from "../values/UserId";

export type CreateAccountWithOwnerInput = {
  accountDisplayName: string;
  ownerDisplayName: string;
};

@injectable()
export class CreateAccountWithOwnerAction {
  constructor(
    @inject("IAccountRepository")
    private readonly accountRepository: IAccountRepository,
    @inject("IUserRepository")
    private readonly userRepository: IUserRepository
  ) {}

  public go({ accountDisplayName, ownerDisplayName }: CreateAccountWithOwnerInput) {
    const now = new Date();
    if (!accountDisplayName.trim()) {
      throw new DomainValidationError({
        message: "Account display name is required",
        code: "ACCOUNT_DISPLAY_NAME_REQUIRED",
      });
    }
    if (!ownerDisplayName.trim()) {
      throw new DomainValidationError({
        message: "Owner display name is required",
        code: "OWNER_DISPLAY_NAME_REQUIRED",
      });
    }

    const account = new Account(AccountId.New(), accountDisplayName.trim(), now);
    this.accountRepository.save(account);
    const owner = new User(
      UserId.New(),
      account.id,
      ownerDisplayName.trim(),
      "guardian",
      now
    );
    this.userRepository.save(owner);

    return {
      account,
      owner,
      devAuthToken: `dev_user_${owner.id.value}`,
    };
  }
}
