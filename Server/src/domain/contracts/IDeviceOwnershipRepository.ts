import { AccountId } from "../values/AccountId";
import { DeviceId } from "../values/DeviceId";

export interface IDeviceOwnershipRepository {
  saveByDevice(deviceId: DeviceId, accountId: AccountId): void;
  findByDevice(deviceId: DeviceId): AccountId | undefined;
  listByAccount(accountId: AccountId): DeviceId[];
}
