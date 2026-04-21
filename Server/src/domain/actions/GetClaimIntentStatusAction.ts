import { inject, injectable } from "tsyringe";
import { IClaimIntentRepository } from "../contracts/IClaimIntentRepository";
import { DomainRuleViolationError } from "../errors/DomainError";
import { AccountId } from "../values/AccountId";
import { ClaimIntentId } from "../values/ClaimIntentId";

export type GetClaimIntentStatusInput = {
  accountId: AccountId;
  claimIntentId: ClaimIntentId;
};

@injectable()
export class GetClaimIntentStatusAction {
  constructor(
    @inject("IClaimIntentRepository")
    private readonly claimIntentRepository: IClaimIntentRepository
  ) {}

  public go({ accountId, claimIntentId }: GetClaimIntentStatusInput) {
    const intent = this.claimIntentRepository.fetch(claimIntentId);
    if (intent.accountId.value !== accountId.value) {
      throw new DomainRuleViolationError({
        message: "Claim intent does not belong to account",
        code: "CLAIM_INTENT_ACCOUNT_MISMATCH",
        data: {
          claimIntentId: intent.id.value,
          claimIntentAccountId: intent.accountId.value,
          requesterAccountId: accountId.value,
        },
      });
    }
    if (intent.isExpired(new Date()) && intent.status !== "completed") {
      intent.status = "expired";
      this.claimIntentRepository.save(intent);
    }

    return {
      claimIntentId: intent.id.value,
      claimCode: intent.claimCode?.value ?? null,
      status: intent.status,
      deviceId: intent.deviceId?.value ?? null,
      expiresAt: intent.expiresAt,
      completedAt: intent.completedAt,
    };
  }
}
