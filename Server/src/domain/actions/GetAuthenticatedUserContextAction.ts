import { inject, injectable } from "tsyringe";
import { IAccountRepository } from "../contracts/IAccountRepository";
import { IUserRepository } from "../contracts/IUserRepository";
import { UserId } from "../values/UserId";

export type GetAuthenticatedUserContextInput = {
  userId: UserId;
};

@injectable()
export class GetAuthenticatedUserContextAction {
  constructor(
    @inject("IUserRepository")
    private readonly userRepository: IUserRepository,
    @inject("IAccountRepository")
    private readonly accountRepository: IAccountRepository
  ) {}

  public go({ userId }: GetAuthenticatedUserContextInput) {
    const user = this.userRepository.fetch(userId);
    const account = this.accountRepository.fetch(user.accountId);

    return { user, account };
  }
}
