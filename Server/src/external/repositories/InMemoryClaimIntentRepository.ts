import { injectable } from "tsyringe";
import {
  ClaimIntentNotFoundError,
  IClaimIntentRepository,
} from "../../domain/contracts/IClaimIntentRepository";
import { ClaimIntent } from "../../domain/entities/ClaimIntent";
import { AccountId } from "../../domain/values/AccountId";
import { ClaimCode } from "../../domain/values/ClaimCode";
import { ClaimIntentId } from "../../domain/values/ClaimIntentId";

@injectable()
export class InMemoryClaimIntentRepository implements IClaimIntentRepository {
  private readonly intents = new Map<string, ClaimIntent>();

  public save(claimIntent: ClaimIntent): void {
    this.intents.set(claimIntent.id.value, claimIntent);
  }

  public find(claimIntentId: ClaimIntentId): ClaimIntent | undefined {
    return this.intents.get(claimIntentId.value);
  }

  public fetch(claimIntentId: ClaimIntentId): ClaimIntent {
    const claimIntent = this.find(claimIntentId);
    if (!claimIntent) {
      throw new ClaimIntentNotFoundError(claimIntentId);
    }
    return claimIntent;
  }

  public findByClaimCode(claimCode: ClaimCode): ClaimIntent | undefined {
    for (const intent of this.intents.values()) {
      if (intent.claimCode?.value === claimCode.value) {
        return intent;
      }
    }
    return undefined;
  }

  public listByAccount(accountId: AccountId): ClaimIntent[] {
    return [...this.intents.values()].filter((intent) => intent.accountId.value === accountId.value);
  }
}
