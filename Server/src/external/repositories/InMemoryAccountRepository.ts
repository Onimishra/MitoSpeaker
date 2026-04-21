import { injectable } from "tsyringe";
import {
  AccountNotFoundError,
  IAccountRepository,
} from "../../domain/contracts/IAccountRepository";
import { Account } from "../../domain/entities/Account";
import { AccountId } from "../../domain/values/AccountId";

@injectable()
export class InMemoryAccountRepository implements IAccountRepository {
  private readonly accounts = new Map<string, Account>();

  public save(account: Account): void {
    this.accounts.set(account.id.value, account);
  }

  public find(accountId: AccountId): Account | undefined {
    return this.accounts.get(accountId.value);
  }

  public fetch(accountId: AccountId): Account {
    const account = this.find(accountId);
    if (!account) {
      throw new AccountNotFoundError(accountId);
    }
    return account;
  }
}
