import { DomainValidationError } from "../errors/DomainError";

export type UserRole = "guardian" | "child";

export function parseUserRole(input: string): UserRole {
  if (input === "guardian" || input === "child") {
    return input;
  }
  throw new DomainValidationError({
    message: "Invalid user role",
    code: "INVALID_USER_ROLE",
    data: { input },
  });
}
