import { inject, injectable } from "tsyringe";
import { IAccountEventBus } from "../contracts/IAccountEventBus";
import { IDeviceOwnershipRepository } from "../contracts/IDeviceOwnershipRepository";
import { IDeviceRepository } from "../contracts/IDeviceRepository";
import { Device } from "../entities/Device";
import { DeviceId } from "../values/DeviceId";

export type RegisterDevicePresenceInput = {
  deviceId: DeviceId;
};

export type RegisterDevicePresenceResult = {
  type: "device.presence.updated";
  deviceId: string;
  seenAt: Date;
  ownerAccountId: string | null;
};

@injectable()
export class RegisterDevicePresenceAction {
  constructor(
    @inject("IDeviceRepository")
    private readonly deviceRepository: IDeviceRepository,
    @inject("IDeviceOwnershipRepository")
    private readonly deviceOwnershipRepository: IDeviceOwnershipRepository,
    @inject("IAccountEventBus")
    private readonly accountEventBus: IAccountEventBus
  ) {}

  public go({ deviceId }: RegisterDevicePresenceInput): RegisterDevicePresenceResult {
    const seenAt = new Date();
    const existingDevice = this.deviceRepository.find(deviceId);
    if (existingDevice) {
      existingDevice.lastSeenAt = seenAt;
      existingDevice.isOnline = true;
      this.deviceRepository.save(existingDevice);
    } else {
      this.deviceRepository.save(new Device(deviceId, seenAt, true));
    }

    const owner = this.deviceOwnershipRepository.findByDevice(deviceId);
    if (owner) {
      this.accountEventBus.publish({
        type: "device.presence.updated",
        accountId: owner,
        deviceId,
        seenAt,
        isOnline: true,
      });
    }

    return {
      type: "device.presence.updated",
      deviceId: deviceId.value,
      seenAt,
      ownerAccountId: owner?.value ?? null,
    };
  }
}
