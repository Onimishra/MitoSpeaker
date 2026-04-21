import { Device } from "../entities/Device";
import { DomainError } from "../errors/DomainError";
import { DeviceId } from "../values/DeviceId";

export class DeviceNotFoundError extends DomainError {
  constructor(deviceId: DeviceId) {
    super({
      message: `Device not found for id: ${deviceId.value}`,
      code: "DEVICE_NOT_FOUND",
      data: { deviceId: deviceId.value },
    });
  }
}

export interface IDeviceRepository {
  save(device: Device): void;
  find(deviceId: DeviceId): Device | undefined;
  fetch(deviceId: DeviceId): Device;
}
