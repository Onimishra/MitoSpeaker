import { inject, injectable } from "tsyringe";
import { IDeviceRepository } from "../contracts/IDeviceRepository";
import { IDeviceOwnershipRepository } from "../contracts/IDeviceOwnershipRepository";
import { IUserRepository } from "../contracts/IUserRepository";
import { DomainRuleViolationError } from "../errors/DomainError";
import { AccountId } from "../values/AccountId";
import { UserId } from "../values/UserId";

export type GetAccountOverviewInput = {
  requesterUserId: UserId;
  accountId: AccountId;
};

@injectable()
export class GetAccountOverviewAction {
  constructor(
    @inject("IUserRepository")
    private readonly userRepository: IUserRepository,
    @inject("IDeviceRepository")
    private readonly deviceRepository: IDeviceRepository,
    @inject("IDeviceOwnershipRepository")
    private readonly deviceOwnershipRepository: IDeviceOwnershipRepository
  ) {}

  public go({ requesterUserId, accountId }: GetAccountOverviewInput) {
    const requester = this.userRepository.fetch(requesterUserId);
    if (requester.accountId.value !== accountId.value) {
      throw new DomainRuleViolationError({
        message: "Requester is not in target account",
        code: "REQUESTER_NOT_IN_TARGET_ACCOUNT",
        data: {
          requesterUserId: requester.id.value,
          requesterAccountId: requester.accountId.value,
          targetAccountId: accountId.value,
        },
      });
    }

    const users = this.userRepository.listByAccount(accountId);
    const devices = this.deviceOwnershipRepository.listByAccount(accountId);
    const onlineThresholdMs = 90_000;
    const now = Date.now();

    const deviceStates = devices.map((deviceId) => {
      const device = this.deviceRepository.find(deviceId);
      const lastSeenAt = device?.lastSeenAt ?? null;
      const isOnline = !!lastSeenAt && now - lastSeenAt.getTime() <= onlineThresholdMs;
      return {
        deviceId: deviceId.value,
        lastSeenAt: lastSeenAt?.toISOString() ?? null,
        isOnline,
      };
    });

    return {
      users,
      deviceIds: devices.map((d) => d.value),
      devices: deviceStates,
    };
  }
}
