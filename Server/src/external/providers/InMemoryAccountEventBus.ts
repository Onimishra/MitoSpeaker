import { injectable } from "tsyringe";
import {
  AccountEventListener,
  IAccountEventBus,
} from "../../domain/contracts/IAccountEventBus";
import { AccountEvent } from "../../domain/events/AccountEvent";
import { AccountId } from "../../domain/values/AccountId";

@injectable()
export class InMemoryAccountEventBus implements IAccountEventBus {
  private readonly listenersByAccount = new Map<string, Set<AccountEventListener>>();

  public publish(event: AccountEvent): void {
    const listeners = this.listenersByAccount.get(event.accountId.value);
    if (!listeners || listeners.size === 0) {
      return;
    }
    for (const listener of listeners) {
      listener(event);
    }
  }

  public subscribe(accountId: AccountId, listener: AccountEventListener): () => void {
    const key = accountId.value;
    const listeners = this.listenersByAccount.get(key) ?? new Set<AccountEventListener>();
    listeners.add(listener);
    this.listenersByAccount.set(key, listeners);
    return () => {
      const current = this.listenersByAccount.get(key);
      if (!current) {
        return;
      }
      current.delete(listener);
      if (current.size === 0) {
        this.listenersByAccount.delete(key);
      }
    };
  }
}
