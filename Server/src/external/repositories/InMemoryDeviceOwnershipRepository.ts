import { injectable } from "tsyringe";
import { IDeviceOwnershipRepository } from "../../domain/contracts/IDeviceOwnershipRepository";
import { AccountId } from "../../domain/values/AccountId";
import { DeviceId } from "../../domain/values/DeviceId";

@injectable()
export class InMemoryDeviceOwnershipRepository implements IDeviceOwnershipRepository {
  private readonly owners = new Map<string, AccountId>();

  public saveByDevice(deviceId: DeviceId, accountId: AccountId): void {
    this.owners.set(deviceId.value, accountId);
  }

  public findByDevice(deviceId: DeviceId): AccountId | undefined {
    return this.owners.get(deviceId.value);
  }

  public listByAccount(accountId: AccountId): DeviceId[] {
    const devices: DeviceId[] = [];
    for (const [deviceIdRaw, ownerAccountId] of this.owners.entries()) {
      if (ownerAccountId.value === accountId.value) {
        devices.push(DeviceId.Parse(deviceIdRaw));
      }
    }
    return devices;
  }
}
