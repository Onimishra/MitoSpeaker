import { injectable } from "tsyringe";
import { IUserRepository, UserNotFoundError } from "../../domain/contracts/IUserRepository";
import { User } from "../../domain/entities/User";
import { AccountId } from "../../domain/values/AccountId";
import { UserId } from "../../domain/values/UserId";

@injectable()
export class InMemoryUserRepository implements IUserRepository {
  private readonly users = new Map<string, User>();

  public save(user: User): void {
    this.users.set(user.id.value, user);
  }

  public find(userId: UserId): User | undefined {
    return this.users.get(userId.value);
  }

  public fetch(userId: UserId): User {
    const user = this.find(userId);
    if (!user) {
      throw new UserNotFoundError(userId);
    }
    return user;
  }

  public listByAccount(accountId: AccountId): User[] {
    return [...this.users.values()].filter((u) => u.accountId.value === accountId.value);
  }
}
