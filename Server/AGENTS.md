# AGENTS.md — Server

## Scope

`Server/` is the backend for device ownership, command routing, sync orchestration, and account authorization.

## Architecture Rules (adapted from Animal Kingdom)

### 3-Layer Architecture: Delivery / Domain / External

Use a strict 3-layer model because server business logic is expected to grow.

- **Delivery**
  - HTTP (REST) routes and WebSocket handlers
  - Validates/parses input (Zod)
  - Maps raw payloads into Domain values
  - Calls Domain actions

- **Domain**
  - Actions (single `go` method)
  - Entities
  - Value types (`Parse` static constructor)
  - Contracts (interfaces implemented by External)
  - Domain events

- **External**
  - Repositories
  - Providers/adapters (database, cache, message transport)
  - Implementations of Domain contracts

### Dependency Rule

- Domain depends only on Domain.
- Delivery and External may import Domain.
- Delivery must not import External directly.

### Endpoint-to-Action Rule

- Each Delivery endpoint/handler must call exactly one Domain Action.
- Action entrypoint methods are named `go` (lowercase `g`).
- Actions must not call other Actions.
- If multiple actions would duplicate execution logic, extract shared execution into a Domain Operation.
- Keep Actions as orchestrators and Operations as reusable execution units.
- Do not create Operations speculatively. Keep logic in the Action until there are at least two real consumers that need the same business execution logic.
- If an Action needs internal steps, use private methods. Only promote shared logic to an Operation when another Action actually needs it.

### Flow Ownership Rule

- Flow/business logic belongs in Domain Actions, not in Delivery.
- Delivery is responsible for transport concerns only: parse/validate input, map transport values, call one Action, map Action output.
- Event emission must happen through Domain contracts (implemented in External), never directly from Delivery handlers.

### Value Type Boundaries

- If an Action input uses a Value Type, Delivery must construct/validate that Value Type before calling the Action (prefer Zod transforms so parse failures become validation errors).
- Value Types must implement `toString()` and `toJSON()` and both must serialize to the raw underlying value (never object-shaped serialization).

### Repository Naming Conventions

- `find*` methods are search methods and may return `undefined`.
- `fetch*` methods assume existence; if missing, they throw a typed `*NotFoundError`.
- `list*` methods return arrays (find-many).
- Prefer `save*` for persistence (upsert semantics). Only add separate `create`/`update` methods when that distinction is explicitly required by behavior.
- Method suffixes may use `BySomething` (for example `listByAccount`); without a suffix, the default lookup key is id.

### Error Conventions

- Use typed domain errors with a consistent shape.
- Error classes must include:
  - `message` (developer-facing)
  - `code` (stable machine-readable identifier, e.g. `DEVICE_NOT_FOUND`)
  - optional `data` (context payload such as ids/reasons)
- Repository `fetch*` errors should be defined in the corresponding contract file (for example `DeviceNotFoundError` in `IDeviceRepository`).

## Protocol Responsibilities

- **REST (app/web -> server)**
  - account auth endpoints
  - claim/ownership APIs
  - historical/query endpoints
  - command intent APIs (play/pause/sync requests)

- **WebSocket (device <-> server)**
  - device auth/check-in
  - heartbeat/presence
  - command delivery
  - device telemetry/events (playback state, card scans, progress)

Claim lifecycle reference: `Server/docs/claim-flow.md` (SoftAP claim code entry + server finalization).

## Suggested Directory Layout

```
Server/
├── src/
│   ├── delivery/
│   │   ├── rest/
│   │   └── ws/
│   ├── domain/
│   │   ├── actions/
│   │   ├── entities/
│   │   ├── values/
│   │   ├── contracts/
│   │   └── events/
│   ├── external/
│   │   ├── repositories/
│   │   └── providers/
│   ├── container.ts
│   └── index.ts
└── AGENTS.md
```

## Initial Domain Focus

- Account
- User
- Device
- OwnershipClaim
- PlaybackSession
- CardMapping
- CommandEnvelope
