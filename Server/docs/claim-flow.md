# Claim Flow (SoftAP + Server-Issued Code)

This project uses a no-app onboarding flow where the server issues a claim code and the device finalizes ownership after it joins Wi-Fi.

## Phase A: Guardian starts claim in web UI

1. Authenticated guardian calls `POST /api/claims/intents`.
2. Server creates a pending claim intent and returns:
   - `claimIntentId`
   - server-issued `claimCode`
   - expiry timestamp
3. Guardian enters the claim code in the device SoftAP setup page together with Wi-Fi credentials.

At this point ownership is still **not finalized**.

## Phase B: Device finalizes ownership after Wi-Fi join

1. Device joins home Wi-Fi.
2. Device calls check-in with:
   - `deviceId`
   - `claimCode`
3. Server validates:
   - claim intent exists and is pending
   - claim code is valid and not expired
   - device is not already assigned to a different account
4. Server assigns device ownership to the claim intent account and marks intent `completed`.
5. Device continues normal runtime check-ins and telemetry.

## Why this flow

- Works without publishing a mobile app.
- Works consistently on iOS and Android browsers.
- Keeps account ownership and authorization decisions server-side.
