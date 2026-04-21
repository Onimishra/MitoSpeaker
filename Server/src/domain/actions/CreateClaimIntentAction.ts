import { inject, injectable } from "tsyringe";
import { IClaimIntentRepository } from "../contracts/IClaimIntentRepository";
import { ClaimIntent } from "../entities/ClaimIntent";
import { AccountId } from "../values/AccountId";
import { ClaimCode } from "../values/ClaimCode";
import { ClaimIntentId } from "../values/ClaimIntentId";

export type CreateClaimIntentInput = {
  accountId: AccountId;
};

@injectable()
export class CreateClaimIntentAction {
  constructor(
    @inject("IClaimIntentRepository")
    private readonly claimIntentRepository: IClaimIntentRepository
  ) {}

  public go({ accountId }: CreateClaimIntentInput) {
    const now = new Date();
    const expiresAt = new Date(now.getTime() + 30 * 60_000);
    let claimCode = ClaimCode.New();
    while (this.claimIntentRepository.findByClaimCode(claimCode)) {
      claimCode = ClaimCode.New();
    }
    const intent = new ClaimIntent(
      ClaimIntentId.New(),
      accountId,
      now,
      expiresAt,
      "pending_device_check_in",
      null,
      claimCode,
      null
    );
    this.claimIntentRepository.save(intent);

    return {
      claimIntentId: intent.id.value,
      accountId: intent.accountId.value,
      claimCode: intent.claimCode?.value ?? null,
      expiresAt: intent.expiresAt,
      status: intent.status,
    };
  }
}
