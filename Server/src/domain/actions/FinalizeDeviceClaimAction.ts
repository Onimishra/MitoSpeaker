import { inject, injectable } from "tsyringe";
import { IAccountEventBus } from "../contracts/IAccountEventBus";
import { IClaimIntentRepository } from "../contracts/IClaimIntentRepository";
import { IDeviceOwnershipRepository } from "../contracts/IDeviceOwnershipRepository";
import { DomainRuleViolationError } from "../errors/DomainError";
import { ClaimCode } from "../values/ClaimCode";
import { DeviceId } from "../values/DeviceId";

export type FinalizeDeviceClaimInput = {
  deviceId: DeviceId;
  claimCode: ClaimCode;
};

export type FinalizeDeviceClaimResult = {
  ownershipChanged: boolean;
  ownerAccountId: string;
  claimIntentId: string;
};

@injectable()
export class FinalizeDeviceClaimAction {
  constructor(
    @inject("IClaimIntentRepository")
    private readonly claimIntentRepository: IClaimIntentRepository,
    @inject("IDeviceOwnershipRepository")
    private readonly deviceOwnershipRepository: IDeviceOwnershipRepository,
    @inject("IAccountEventBus")
    private readonly accountEventBus: IAccountEventBus
  ) {}

  public go({ deviceId, claimCode }: FinalizeDeviceClaimInput): FinalizeDeviceClaimResult {
    const existingOwner = this.deviceOwnershipRepository.findByDevice(deviceId);
    const claimIntent = this.claimIntentRepository.findByClaimCode(claimCode);
    if (!claimIntent) {
      throw new DomainRuleViolationError({
        message: "Claim intent not found",
        code: "CLAIM_INTENT_NOT_FOUND_FOR_CODE",
        data: { claimCode: claimCode.value },
      });
    }
    if (claimIntent.isExpired(new Date())) {
      claimIntent.status = "expired";
      this.claimIntentRepository.save(claimIntent);
      throw new DomainRuleViolationError({
        message: "Claim intent expired",
        code: "CLAIM_INTENT_EXPIRED",
        data: { claimIntentId: claimIntent.id.value },
      });
    }
    if (claimIntent.status !== "pending_device_check_in") {
      throw new DomainRuleViolationError({
        message: "Claim intent not ready for device check-in",
        code: "CLAIM_INTENT_NOT_READY",
        data: { claimIntentId: claimIntent.id.value, status: claimIntent.status },
      });
    }
    if (!claimIntent.claimCode || claimIntent.claimCode.value !== claimCode.value) {
      throw new DomainRuleViolationError({
        message: "Claim code mismatch",
        code: "CLAIM_CODE_MISMATCH",
        data: { claimIntentId: claimIntent.id.value },
      });
    }
    if (existingOwner && existingOwner.value !== claimIntent.accountId.value) {
      throw new DomainRuleViolationError({
        message: "Device is already assigned to another account",
        code: "DEVICE_ACCOUNT_CONFLICT",
        data: {
          deviceId: deviceId.value,
          existingAccountId: existingOwner.value,
          requestedAccountId: claimIntent.accountId.value,
        },
      });
    }

    claimIntent.deviceId = deviceId;
    this.deviceOwnershipRepository.saveByDevice(deviceId, claimIntent.accountId);
    claimIntent.status = "completed";
    claimIntent.completedAt = new Date();
    this.claimIntentRepository.save(claimIntent);

    this.accountEventBus.publish({
      type: "claim.status.changed",
      accountId: claimIntent.accountId,
      claimIntentId: claimIntent.id,
      status: "completed",
      deviceId,
      changedAt: new Date(),
    });

    return {
      ownershipChanged: true,
      ownerAccountId: claimIntent.accountId.value,
      claimIntentId: claimIntent.id.value,
    };
  }
}
