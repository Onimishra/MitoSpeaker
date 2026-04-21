import crypto from "node:crypto";
import { DomainValidationError } from "../errors/DomainError";

export class AccountId {
  private constructor(public readonly value: string) {}

  public static New(): AccountId {
    const id = crypto.randomUUID();
    return new AccountId(id);
  }

  public static Parse(input: string): AccountId {
    const normalized = input.trim();
    if (!/^[a-zA-Z0-9_-]{3,64}$/.test(normalized) && !/^[a-f0-9-]{36}$/i.test(normalized)) {
      throw new DomainValidationError({
        message: "Invalid account id format",
        code: "INVALID_ACCOUNT_ID",
        data: { input },
      });
    }
    return new AccountId(normalized);
  }

  public toString(): string {
    return this.value;
  }

  public toJSON(): string {
    return this.value;
  }
}
