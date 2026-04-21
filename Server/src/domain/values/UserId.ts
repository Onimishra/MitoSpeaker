import { randomUUID } from "node:crypto";
import { DomainValidationError } from "../errors/DomainError";

export class UserId {
  private constructor(public readonly value: string) {}

  public static New(): UserId {
    return new UserId(randomUUID());
  }

  public static Parse(input: string): UserId {
    const normalized = input.trim();
    if (!/^[a-f0-9-]{36}$/i.test(normalized)) {
      throw new DomainValidationError({
        message: "Invalid user id format",
        code: "INVALID_USER_ID",
        data: { input },
      });
    }
    return new UserId(normalized);
  }

  public toString(): string {
    return this.value;
  }

  public toJSON(): string {
    return this.value;
  }
}
