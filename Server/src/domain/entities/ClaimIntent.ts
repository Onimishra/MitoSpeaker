import { AccountId } from "../values/AccountId";
import { ClaimCode } from "../values/ClaimCode";
import { ClaimIntentId } from "../values/ClaimIntentId";
import { DeviceId } from "../values/DeviceId";

export type ClaimIntentStatus = "pending_device_check_in" | "completed" | "expired";

export class ClaimIntent {
  constructor(
    public readonly id: ClaimIntentId,
    public readonly accountId: AccountId,
    public readonly createdAt: Date,
    public readonly expiresAt: Date,
    public status: ClaimIntentStatus,
    public deviceId: DeviceId | null,
    public claimCode: ClaimCode | null,
    public completedAt: Date | null
  ) {}

  public isExpired(now: Date): boolean {
    return now.getTime() > this.expiresAt.getTime();
  }
}
