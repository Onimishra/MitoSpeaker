import { DeviceId } from "../values/DeviceId";

export class Device {
  constructor(
    public readonly id: DeviceId,
    public lastSeenAt: Date,
    public isOnline: boolean
  ) {}
}
