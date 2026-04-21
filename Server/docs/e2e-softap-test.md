# SoftAP Claim E2E Test (Manual)

This is a manual, reproducible test flow for the current server/device contract.

## Preconditions

- Server running on port `3000`.
- Device has firmware that:
  - collects `ssid`, `password`, `claimCode` via SoftAP portal
  - sends `POST /api/devices/check-in` with `deviceId` and `claimCode` after Wi-Fi join

## Test Sequence

1. Create account and owner user:

```bash
curl -X POST http://127.0.0.1:3000/api/accounts \
  -H "content-type: application/json" \
  -d '{"accountDisplayName":"Bench Family","ownerDisplayName":"Parent"}'
```

2. Start claim intent as guardian user:

```bash
curl -X POST http://127.0.0.1:3000/api/claims/intents \
  -H "Authorization: Bearer <dev_user_token>" \
  -H "content-type: application/json" \
  -d '{}'
```

Expected response includes:

- `claimIntentId`
- `claimCode`
- `status = pending_device_check_in`

3. Finalize ownership from device check-in:

```bash
curl -X POST http://127.0.0.1:3000/api/devices/check-in \
  -H "content-type: application/json" \
  -d '{"deviceId":"dev_bench_1","claimCode":"<claim_code>"}'
```

Expected:

- `ownership.ownershipChanged = true`
- `ownership.ownerAccountId = <account_id>`

4. Runtime check-in (no claim code):

```bash
curl -X POST http://127.0.0.1:3000/api/devices/check-in \
  -H "content-type: application/json" \
  -d '{"deviceId":"dev_bench_1"}'
```

Expected:

- `ownership.ownershipChanged = false`
- `ownership.ownerAccountId` remains set

5. Verify account overview contains device:

```bash
curl http://127.0.0.1:3000/api/accounts/<account_id>/overview \
  -H "Authorization: Bearer <dev_user_token>"
```

Expected:

- `deviceIds` includes `dev_bench_1`

## Regression Check

Old BLE-specific bind endpoint should not exist:

```bash
curl -o /dev/null -w "%{http_code}" \
  -X POST http://127.0.0.1:3000/api/claims/bind-local \
  -H "content-type: application/json" \
  -d '{}'
```

Expected status: `404`.
