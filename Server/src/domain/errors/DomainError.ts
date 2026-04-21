export type DomainErrorInput = {
  message: string;
  code: string;
  data?: Record<string, unknown>;
};

export abstract class DomainError extends Error {
  public readonly code: string;
  public readonly data?: Record<string, unknown>;

  protected constructor({ message, code, data }: DomainErrorInput) {
    super(message);
    this.name = new.target.name;
    this.code = code;
    this.data = data;
  }
}

export class DomainRuleViolationError extends DomainError {
  constructor(input: DomainErrorInput) {
    super(input);
  }
}

export class DomainValidationError extends DomainError {
  constructor(input: DomainErrorInput) {
    super(input);
  }
}
