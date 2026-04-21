import { randomUUID } from "node:crypto";
import { DomainValidationError } from "../errors/DomainError";

export class ClaimIntentId {
  private constructor(public readonly value: string) {}

  public static New(): ClaimIntentId {
    return new ClaimIntentId(randomUUID());
  }

  public static Parse(input: string): ClaimIntentId {
    const normalized = input.trim();
    if (!/^[a-f0-9-]{36}$/i.test(normalized)) {
      throw new DomainValidationError({
        message: "Invalid claim intent id format",
        code: "INVALID_CLAIM_INTENT_ID",
        data: { input },
      });
    }
    return new ClaimIntentId(normalized);
  }

  public toString(): string {
    return this.value;
  }

  public toJSON(): string {
    return this.value;
  }
}
