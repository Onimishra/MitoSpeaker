import { AccountId } from "../values/AccountId";
import { ClaimIntentId } from "../values/ClaimIntentId";
import { DeviceId } from "../values/DeviceId";

export type DevicePresenceForAccountEvent = {
  type: "device.presence.updated";
  accountId: AccountId;
  deviceId: DeviceId;
  seenAt: Date;
  isOnline: boolean;
};

export type ClaimStatusChangedEvent = {
  type: "claim.status.changed";
  accountId: AccountId;
  claimIntentId: ClaimIntentId;
  status: "completed";
  deviceId: DeviceId;
  changedAt: Date;
};

export type AccountEvent = DevicePresenceForAccountEvent | ClaimStatusChangedEvent;
