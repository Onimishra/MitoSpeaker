import { AccountId } from "../values/AccountId";
import { AccountEvent } from "../events/AccountEvent";

export type AccountEventListener = (event: AccountEvent) => void;

export interface IAccountEventBus {
  publish(event: AccountEvent): void;
  subscribe(accountId: AccountId, listener: AccountEventListener): () => void;
}
