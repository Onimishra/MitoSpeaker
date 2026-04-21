import { AccountId } from "../values/AccountId";

export class Account {
  constructor(
    public readonly id: AccountId,
    public readonly displayName: string,
    public readonly createdAt: Date
  ) {}
}
