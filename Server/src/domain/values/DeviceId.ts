import { DomainValidationError } from "../errors/DomainError";

export class DeviceId {
  private constructor(public readonly value: string) {}

  public static Parse(input: string): DeviceId {
    const normalized = input.trim();
    if (!/^[a-zA-Z0-9_-]{6,64}$/.test(normalized)) {
      throw new DomainValidationError({
        message: "Invalid device id format",
        code: "INVALID_DEVICE_ID",
        data: { input },
      });
    }
    return new DeviceId(normalized);
  }

  public toString(): string {
    return this.value;
  }

  public toJSON(): string {
    return this.value;
  }
}
