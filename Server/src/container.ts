import "reflect-metadata";
import { container } from "tsyringe";
import { IAccountAuthenticator } from "./domain/contracts/IAccountAuthenticator";
import { IAccountEventBus } from "./domain/contracts/IAccountEventBus";
import { IAccountRepository } from "./domain/contracts/IAccountRepository";
import { IClaimIntentRepository } from "./domain/contracts/IClaimIntentRepository";
import { IDeviceRepository } from "./domain/contracts/IDeviceRepository";
import { IDeviceOwnershipRepository } from "./domain/contracts/IDeviceOwnershipRepository";
import { IUserRepository } from "./domain/contracts/IUserRepository";
import { DevAccountAuthenticator } from "./external/providers/DevAccountAuthenticator";
import { InMemoryAccountEventBus } from "./external/providers/InMemoryAccountEventBus";
import { InMemoryAccountRepository } from "./external/repositories/InMemoryAccountRepository";
import { InMemoryClaimIntentRepository } from "./external/repositories/InMemoryClaimIntentRepository";
import { InMemoryDeviceRepository } from "./external/repositories/InMemoryDeviceRepository";
import { InMemoryDeviceOwnershipRepository } from "./external/repositories/InMemoryDeviceOwnershipRepository";
import { InMemoryUserRepository } from "./external/repositories/InMemoryUserRepository";

container.registerSingleton<IDeviceRepository>(
  "IDeviceRepository",
  InMemoryDeviceRepository
);
container.registerSingleton<IClaimIntentRepository>(
  "IClaimIntentRepository",
  InMemoryClaimIntentRepository
);
container.registerSingleton<IDeviceOwnershipRepository>(
  "IDeviceOwnershipRepository",
  InMemoryDeviceOwnershipRepository
);
container.registerSingleton<IAccountRepository>(
  "IAccountRepository",
  InMemoryAccountRepository
);
container.registerSingleton<IUserRepository>("IUserRepository", InMemoryUserRepository);
container.registerSingleton<IAccountAuthenticator>(
  "IAccountAuthenticator",
  DevAccountAuthenticator
);
container.registerSingleton<IAccountEventBus>(
  "IAccountEventBus",
  InMemoryAccountEventBus
);

export { container };
