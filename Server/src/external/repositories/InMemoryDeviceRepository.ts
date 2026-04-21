import { injectable } from "tsyringe";
import { DeviceNotFoundError, IDeviceRepository } from "../../domain/contracts/IDeviceRepository";
import { Device } from "../../domain/entities/Device";
import { DeviceId } from "../../domain/values/DeviceId";

@injectable()
export class InMemoryDeviceRepository implements IDeviceRepository {
  private readonly devices = new Map<string, Device>();

  public save(device: Device): void {
    this.devices.set(device.id.value, device);
  }

  public find(deviceId: DeviceId): Device | undefined {
    return this.devices.get(deviceId.value);
  }

  public fetch(deviceId: DeviceId): Device {
    const device = this.find(deviceId);
    if (!device) {
      throw new DeviceNotFoundError(deviceId);
    }
    return device;
  }
}
