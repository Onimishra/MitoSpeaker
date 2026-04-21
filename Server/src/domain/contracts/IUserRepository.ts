import { User } from "../entities/User";
import { DomainError } from "../errors/DomainError";
import { AccountId } from "../values/AccountId";
import { UserId } from "../values/UserId";

export class UserNotFoundError extends DomainError {
  constructor(userId: UserId) {
    super({
      message: `User not found for id: ${userId.value}`,
      code: "USER_NOT_FOUND",
      data: { userId: userId.value },
    });
  }
}

export interface IUserRepository {
  save(user: User): void;
  find(userId: UserId): User | undefined;
  fetch(userId: UserId): User;
  listByAccount(accountId: AccountId): User[];
}
