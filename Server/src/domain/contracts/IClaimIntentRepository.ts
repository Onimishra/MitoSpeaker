import { ClaimIntent } from "../entities/ClaimIntent";
import { DomainError } from "../errors/DomainError";
import { AccountId } from "../values/AccountId";
import { ClaimCode } from "../values/ClaimCode";
import { ClaimIntentId } from "../values/ClaimIntentId";

export class ClaimIntentNotFoundError extends DomainError {
  constructor(claimIntentId: ClaimIntentId) {
    super({
      message: `Claim intent not found for id: ${claimIntentId.value}`,
      code: "CLAIM_INTENT_NOT_FOUND",
      data: { claimIntentId: claimIntentId.value },
    });
  }
}

export interface IClaimIntentRepository {
  save(claimIntent: ClaimIntent): void;
  find(claimIntentId: ClaimIntentId): ClaimIntent | undefined;
  fetch(claimIntentId: ClaimIntentId): ClaimIntent;
  findByClaimCode(claimCode: ClaimCode): ClaimIntent | undefined;
  listByAccount(accountId: AccountId): ClaimIntent[];
}
