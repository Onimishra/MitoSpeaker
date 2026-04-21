import crypto from "node:crypto";
import { DomainValidationError } from "../errors/DomainError";

export class ClaimCode {
  private constructor(public readonly value: string) {}

  public static New(): ClaimCode {
    const alphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    let value = "";
    for (let i = 0; i < 8; i += 1) {
      value += alphabet[crypto.randomInt(0, alphabet.length)];
    }
    return new ClaimCode(value);
  }

  public static Parse(input: string): ClaimCode {
    const normalized = input.trim().toUpperCase();
    if (!/^[A-Z0-9]{6,16}$/.test(normalized)) {
      throw new DomainValidationError({
        message: "Invalid claim code format",
        code: "INVALID_CLAIM_CODE",
        data: { input },
      });
    }
    return new ClaimCode(normalized);
  }

  public toString(): string {
    return this.value;
  }

  public toJSON(): string {
    return this.value;
  }
}
