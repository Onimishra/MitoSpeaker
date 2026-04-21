import { AccountId } from "../values/AccountId";
import { UserId } from "../values/UserId";
import { UserRole } from "../values/UserRole";

export class User {
  constructor(
    public readonly id: UserId,
    public readonly accountId: AccountId,
    public readonly displayName: string,
    public readonly role: UserRole,
    public readonly createdAt: Date
  ) {}
}
