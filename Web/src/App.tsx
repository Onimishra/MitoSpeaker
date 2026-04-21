import { useEffect, useMemo, useState } from "react";
import type { FormEvent } from "react";
import "./App.css";

type CreateAccountResponse = {
  account: { accountId: string; displayName: string; createdAt: string };
  ownerUser: { userId: string; displayName: string; role: "guardian" | "child" };
  devAuthToken: string;
};

type ClaimIntentResponse = {
  claimIntentId: string;
  claimCode: string;
  status: string;
  expiresAt: string;
};

type DeviceOverview = {
  deviceId: string;
  lastSeenAt: string | null;
  isOnline: boolean;
};

type OverviewResponse = {
  accountId: string;
  users: { userId: string; displayName: string; role: "guardian" | "child" }[];
  deviceIds: string[];
  devices?: DeviceOverview[];
};

type DeviceState = {
  lastSeenAt: string | null;
  isOnline: boolean;
};

type WsEvent =
  | {
      type: "ws.ready";
      accountId: string;
      userId: string;
    }
  | {
      type: "device.presence.updated";
      accountId: string;
      deviceId: string;
      seenAt: string;
      isOnline: boolean;
    }
  | {
      type: "claim.status.changed";
      accountId: string;
      claimIntentId: string;
      status: "completed";
      deviceId: string;
      changedAt: string;
    }
  | { type: "error"; message: string };

const STORAGE_KEY = "mito-web-session";

type SessionState = {
  serverUrl: string;
  accountId: string;
  authToken: string;
  userId: string;
  userName: string;
};

function loadSession(): SessionState | null {
  const raw = localStorage.getItem(STORAGE_KEY);
  if (!raw) return null;
  try {
    return JSON.parse(raw) as SessionState;
  } catch {
    return null;
  }
}

function saveSession(state: SessionState) {
  localStorage.setItem(STORAGE_KEY, JSON.stringify(state));
}

function clearSession() {
  localStorage.removeItem(STORAGE_KEY);
}

function toWebSocketUrl(serverUrl: string): string {
  if (serverUrl.startsWith("https://")) {
    return `wss://${serverUrl.slice("https://".length)}`;
  }
  if (serverUrl.startsWith("http://")) {
    return `ws://${serverUrl.slice("http://".length)}`;
  }
  return serverUrl;
}

export default function App() {
  const initialSession = loadSession();
  const [serverUrl, setServerUrl] = useState(initialSession?.serverUrl ?? "http://localhost:3000");
  const [accountName, setAccountName] = useState("Hansen Family");
  const [ownerName, setOwnerName] = useState("Mom");
  const [session, setSession] = useState<SessionState | null>(initialSession);
  const [claim, setClaim] = useState<ClaimIntentResponse | null>(null);
  const [overview, setOverview] = useState<OverviewResponse | null>(null);
  const [deviceStateById, setDeviceStateById] = useState<Record<string, DeviceState>>({});
  const [wsStatus, setWsStatus] = useState<"disconnected" | "connecting" | "connected">(
    "disconnected"
  );
  const [statusMessage, setStatusMessage] = useState<string>("");
  const [isBusy, setIsBusy] = useState(false);

  const canManage = useMemo(() => !!session?.authToken && !!session?.accountId, [session]);

  useEffect(() => {
    if (!session) {
      setWsStatus("disconnected");
      return;
    }

    setWsStatus("connecting");
    const wsBase = toWebSocketUrl(session.serverUrl);
    const wsUrl = `${wsBase}/ws/events?authToken=${encodeURIComponent(session.authToken)}`;
    const socket = new WebSocket(wsUrl);

    socket.onopen = () => setWsStatus("connected");
    socket.onerror = () => setWsStatus("disconnected");
    socket.onclose = () => setWsStatus("disconnected");
    socket.onmessage = (event) => {
      let data: WsEvent;
      try {
        data = JSON.parse(event.data) as WsEvent;
      } catch {
        return;
      }

      if (data.type === "device.presence.updated") {
        setDeviceStateById((prev) => ({
          ...prev,
          [data.deviceId]: { lastSeenAt: data.seenAt, isOnline: data.isOnline },
        }));
        setOverview((prev) => {
          if (!prev) return prev;
          const hasDevice = prev.deviceIds.includes(data.deviceId);
          const deviceIds = hasDevice ? prev.deviceIds : [...prev.deviceIds, data.deviceId];
          const nextDevices = [...(prev.devices ?? [])];
          const idx = nextDevices.findIndex((d) => d.deviceId === data.deviceId);
          if (idx >= 0) {
            nextDevices[idx] = {
              ...nextDevices[idx],
              lastSeenAt: data.seenAt,
              isOnline: data.isOnline,
            };
          } else {
            nextDevices.push({
              deviceId: data.deviceId,
              lastSeenAt: data.seenAt,
              isOnline: data.isOnline,
            });
          }
          return { ...prev, deviceIds, devices: nextDevices };
        });
        return;
      }

      if (data.type === "claim.status.changed") {
        setClaim((prev) => {
          if (!prev || prev.claimIntentId !== data.claimIntentId) return prev;
          return { ...prev, status: data.status };
        });
        setDeviceStateById((prev) => ({
          ...prev,
          [data.deviceId]: { lastSeenAt: data.changedAt, isOnline: true },
        }));
        setOverview((prev) => {
          if (!prev) return prev;
          const hasDevice = prev.deviceIds.includes(data.deviceId);
          const deviceIds = hasDevice ? prev.deviceIds : [...prev.deviceIds, data.deviceId];
          const nextDevices = [...(prev.devices ?? [])];
          const idx = nextDevices.findIndex((d) => d.deviceId === data.deviceId);
          if (idx >= 0) {
            nextDevices[idx] = {
              ...nextDevices[idx],
              lastSeenAt: data.changedAt,
              isOnline: true,
            };
          } else {
            nextDevices.push({
              deviceId: data.deviceId,
              lastSeenAt: data.changedAt,
              isOnline: true,
            });
          }
          return { ...prev, deviceIds, devices: nextDevices };
        });
        setStatusMessage(`Claim completed. Device ${data.deviceId} linked.`);
        return;
      }

      if (data.type === "error") {
        setStatusMessage(`WS error: ${data.message}`);
      }
    };

    return () => socket.close();
  }, [session]);

  useEffect(() => {
    const timer = window.setInterval(() => {
      const now = Date.now();
      setDeviceStateById((prev) => {
        let changed = false;
        const next: Record<string, DeviceState> = {};
        for (const [deviceId, state] of Object.entries(prev)) {
          const isOnline =
            !!state.lastSeenAt && now - new Date(state.lastSeenAt).getTime() <= 90_000;
          next[deviceId] = { ...state, isOnline };
          if (isOnline !== state.isOnline) changed = true;
        }
        return changed ? next : prev;
      });
    }, 5000);
    return () => window.clearInterval(timer);
  }, []);

  async function createFamilyAccount(event: FormEvent) {
    event.preventDefault();
    setIsBusy(true);
    setStatusMessage("");
    try {
      const response = await fetch(`${serverUrl}/api/accounts`, {
        method: "POST",
        headers: { "content-type": "application/json" },
        body: JSON.stringify({
          accountDisplayName: accountName,
          ownerDisplayName: ownerName,
        }),
      });
      const data = (await response.json()) as CreateAccountResponse | { error: string };
      if (!response.ok || "error" in data) {
        throw new Error("error" in data ? data.error : "Failed creating account");
      }

      const nextSession: SessionState = {
        serverUrl,
        accountId: data.account.accountId,
        authToken: data.devAuthToken,
        userId: data.ownerUser.userId,
        userName: data.ownerUser.displayName,
      };
      setSession(nextSession);
      saveSession(nextSession);
      setStatusMessage(
        `Created account "${data.account.displayName}" and owner "${data.ownerUser.displayName}".`
      );
      setClaim(null);
      setOverview(null);
    } catch (error) {
      setStatusMessage((error as Error).message);
    } finally {
      setIsBusy(false);
    }
  }

  async function refreshOverview() {
    if (!session) return;
    setIsBusy(true);
    setStatusMessage("");
    try {
      const response = await fetch(`${session.serverUrl}/api/accounts/${session.accountId}/overview`, {
        headers: { Authorization: `Bearer ${session.authToken}` },
      });
      const data = (await response.json()) as OverviewResponse | { error: string };
      if (!response.ok || "error" in data) {
        throw new Error("error" in data ? data.error : "Failed loading overview");
      }
      setOverview(data);
      const states: Record<string, DeviceState> = {};
      for (const device of data.devices ?? []) {
        states[device.deviceId] = {
          lastSeenAt: device.lastSeenAt,
          isOnline: device.isOnline,
        };
      }
      setDeviceStateById(states);
    } catch (error) {
      setStatusMessage((error as Error).message);
    } finally {
      setIsBusy(false);
    }
  }

  async function startClaim() {
    if (!session) return;
    setIsBusy(true);
    setStatusMessage("");
    try {
      const response = await fetch(`${session.serverUrl}/api/claims/intents`, {
        method: "POST",
        headers: {
          Authorization: `Bearer ${session.authToken}`,
          "content-type": "application/json",
        },
        body: "{}",
      });
      const data = (await response.json()) as ClaimIntentResponse | { error: string };
      if (!response.ok || "error" in data) {
        throw new Error("error" in data ? data.error : "Failed creating claim code");
      }
      setClaim(data);
      setStatusMessage(
        `Claim code ready. Expires at ${new Date(data.expiresAt).toLocaleTimeString()}.`
      );
    } catch (error) {
      setStatusMessage((error as Error).message);
    } finally {
      setIsBusy(false);
    }
  }

  async function refreshClaimStatus() {
    if (!session || !claim) return;
    setIsBusy(true);
    setStatusMessage("");
    try {
      const response = await fetch(
        `${session.serverUrl}/api/claims/${claim.claimIntentId}/status`,
        { headers: { Authorization: `Bearer ${session.authToken}` } }
      );
      const data = (await response.json()) as
        | (ClaimIntentResponse & { deviceId: string | null; completedAt: string | null })
        | { error: string };
      if (!response.ok || "error" in data) {
        throw new Error("error" in data ? data.error : "Failed loading claim status");
      }
      setClaim({
        claimIntentId: data.claimIntentId,
        claimCode: data.claimCode,
        status: data.status,
        expiresAt: data.expiresAt,
      });
      if (data.deviceId) {
        setStatusMessage(`Device ${data.deviceId} linked successfully.`);
      }
    } catch (error) {
      setStatusMessage((error as Error).message);
    } finally {
      setIsBusy(false);
    }
  }

  function resetSession() {
    clearSession();
    setSession(null);
    setClaim(null);
    setOverview(null);
    setDeviceStateById({});
    setStatusMessage("Session cleared.");
  }

  return (
    <main className="page">
      <section className="hero card">
        <h1>Mito Setup Console</h1>
        <p>
          Create a family account, generate claim codes, and connect devices from a browser.
          No app required.
        </p>
        <ol>
          <li>Create family account (guardian user)</li>
          <li>Generate claim code</li>
          <li>Enter code on device SoftAP page</li>
          <li>Refresh claim/account status</li>
        </ol>
      </section>

      <section className="card">
        <h2>Backend</h2>
        <label>
          Server URL
          <input
            value={serverUrl}
            onChange={(event) => setServerUrl(event.target.value)}
            placeholder="http://localhost:3000"
          />
        </label>
      </section>

      {!session && (
        <section className="card">
          <h2>Create Family Account</h2>
          <form onSubmit={createFamilyAccount} className="stack">
            <label>
              Family name
              <input
                value={accountName}
                onChange={(event) => setAccountName(event.target.value)}
                required
              />
            </label>
            <label>
              First guardian name
              <input
                value={ownerName}
                onChange={(event) => setOwnerName(event.target.value)}
                required
              />
            </label>
            <button disabled={isBusy} type="submit">
              {isBusy ? "Creating..." : "Create account"}
            </button>
          </form>
        </section>
      )}

      {session && (
        <>
          <section className="card">
            <h2>Current Session</h2>
            <p>
              <strong>Account:</strong> {session.accountId}
            </p>
            <p>
              <strong>User:</strong> {session.userName} ({session.userId})
            </p>
            <p>
              <strong>Events:</strong>{" "}
              <span className={`wsBadge ws-${wsStatus}`}>{wsStatus}</span>
            </p>
            <button className="secondary" onClick={resetSession}>
              Clear session
            </button>
          </section>

          <section className="card">
            <h2>Claim a Device</h2>
            <p>
              Generate a claim code, then enter it on the device at{" "}
              <code>http://192.168.4.1</code>.
            </p>
            <div className="actions">
              <button disabled={isBusy} onClick={startClaim}>
                {isBusy ? "Please wait..." : "Generate claim code"}
              </button>
              <button className="secondary" disabled={isBusy || !claim} onClick={refreshClaimStatus}>
                Refresh claim status
              </button>
            </div>
            {claim && (
              <div className="claimPanel">
                <div className="claimCode">{claim.claimCode}</div>
                <p>
                  Status: <strong>{claim.status}</strong>
                </p>
                <p>Intent: {claim.claimIntentId}</p>
                <p>Expires: {new Date(claim.expiresAt).toLocaleString()}</p>
              </div>
            )}
          </section>

          <section className="card">
            <h2>Account Overview</h2>
            <button className="secondary" disabled={isBusy} onClick={refreshOverview}>
              Refresh overview
            </button>
            {overview && (
              <div className="overviewGrid">
                <div>
                  <h3>Users</h3>
                  <ul>
                    {overview.users.map((user) => (
                      <li key={user.userId}>
                        {user.displayName} ({user.role})
                      </li>
                    ))}
                  </ul>
                </div>
                <div>
                  <h3>Devices</h3>
                  {overview.deviceIds.length === 0 ? (
                    <p>No devices yet.</p>
                  ) : (
                    <ul>
                      {overview.deviceIds.map((deviceId) => (
                        <li key={deviceId}>
                          <span
                            className={`dot ${
                              deviceStateById[deviceId]?.isOnline ? "dot-online" : "dot-offline"
                            }`}
                          />
                          {deviceId}
                        </li>
                      ))}
                    </ul>
                  )}
                </div>
              </div>
            )}
          </section>
        </>
      )}

      {statusMessage && <p className="status">{statusMessage}</p>}
      {canManage && (
        <p className="hint">
          Tip: keep this page open while onboarding multiple devices; each new claim code links one
          device.
        </p>
      )}
    </main>
  );
}
