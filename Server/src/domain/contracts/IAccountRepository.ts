import { Account } from "../entities/Account";
import { DomainError } from "../errors/DomainError";
import { AccountId } from "../values/AccountId";

export class AccountNotFoundError extends DomainError {
  constructor(accountId: AccountId) {
    super({
      message: `Account not found for id: ${accountId.value}`,
      code: "ACCOUNT_NOT_FOUND",
      data: { accountId: accountId.value },
    });
  }
}

export interface IAccountRepository {
  save(account: Account): void;
  find(accountId: AccountId): Account | undefined;
  fetch(accountId: AccountId): Account;
}
