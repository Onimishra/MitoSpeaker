// App.jsx — top-level shell. Owns the shared state (playlists,
// tracks, currentCard), hash-based routing, and mobile-drawer state.
// Views are stateless consumers — they receive data + mutation
// callbacks as props.

import { useCallback, useEffect, useState } from 'react';
import { api, ApiError, devMock } from './api.js';

import { AppSidebar }   from './components/AppSidebar.jsx';
import { DevToolbar }   from './components/DevToolbar.jsx';
import { Button, Icon } from './components/Primitives.jsx';

import { LibraryView }    from './views/LibraryView.jsx';
import { PlaylistDetail } from './views/PlaylistDetail.jsx';
import { CardsView }      from './views/CardsView.jsx';
import { UploadView }     from './views/UploadView.jsx';
import { SettingsView }   from './views/SettingsView.jsx';
import { Onboarding }     from './views/Onboarding.jsx';
import { Farewell }       from './views/Farewell.jsx';

// localStorage key for the first-run flag. Set once the user clicks
// Skip or Open Mito on the onboarding flow; never cleared from code.
// Owners can reset it from the browser dev tools if they want the
// intro back.
const ONBOARDED_KEY = 'mito.onboarded';

// --------- hash routing ------------------------------------------------

// URL shape: `#/library`, `#/cards`, `#/upload`, `#/settings`, and
// sub-routes like `#/library/playlist/42` that later views will read.
// Everything lives in the hash because the single-file bundle doesn't
// have server-side routing — any path that's not `/manage` is a 404
// on the device.

const DEFAULT_VIEW = 'library';
const KNOWN_VIEWS  = new Set(['library', 'cards', 'upload', 'settings']);

function parseHash(hash) {
  // "#/library/playlist/42" → { view: "library", rest: ["playlist","42"] }
  const raw = (hash || '').replace(/^#\/?/, '');
  if (!raw) return { view: DEFAULT_VIEW, rest: [] };
  const parts = raw.split('/');
  const view  = KNOWN_VIEWS.has(parts[0]) ? parts[0] : DEFAULT_VIEW;
  return { view, rest: parts.slice(1) };
}

function useHashRoute() {
  const [route, setRoute] = useState(() => parseHash(window.location.hash));
  useEffect(() => {
    function onHash() { setRoute(parseHash(window.location.hash)); }
    window.addEventListener('hashchange', onHash);
    return () => window.removeEventListener('hashchange', onHash);
  }, []);
  const navigate = useCallback((path) => {
    // Always prefix with "/", keep it ergonomic:
    //   navigate('cards')             → #/cards
    //   navigate('library/playlist/42') → #/library/playlist/42
    const clean = String(path || '').replace(/^\/+/, '');
    window.location.hash = '/' + clean;
  }, []);
  return [route, navigate];
}

// --------- component ---------------------------------------------------

export default function App() {
  const [status, setStatus] = useState('loading');   // loading | ready | error
  const [error,  setError]  = useState(null);

  const [playlists,   setPlaylists]   = useState([]);
  const [tracks,      setTracks]      = useState([]);
  const [currentCard, setCurrentCard] = useState({ uid: null, playlist_id: null });

  const [drawerOpen, setDrawerOpen] = useState(false);
  const [route, navigate] = useHashRoute();
  const [onboarded, setOnboarded] = useState(
    () => typeof localStorage !== 'undefined' && localStorage.getItem(ONBOARDED_KEY) === '1'
  );
  function finishOnboarding() {
    try { localStorage.setItem(ONBOARDED_KEY, '1'); } catch { /* ignore quota / private-mode */ }
    setOnboarded(true);
  }

  // Set once the user clicks Exit. The AP tears down within ~1 s so
  // any further API calls will fail — we take over the whole app
  // with a "you can close this tab" screen instead of letting the
  // SPA silently freeze when the next poll / request times out.
  const [exited, setExited] = useState(false);

  // Exit handler — owned here (rather than on the Settings page) so
  // the same callback wires into the persistent sidebar button. Both
  // success and "socket died mid-response" mean the AP is going down,
  // so we always advance to the Farewell screen.
  const handleExit = useCallback(async () => {
    if (!confirm('Leave management mode? Mito turns its WiFi off and this page stops working.')) return;
    try { await api.exit(); }
    catch (e) { console.log('exit:', e); }
    setExited(true);
  }, []);

  // --- fetchers ---
  // Auto-retries up to 3 times with backoff before showing the error
  // screen. Covers the case where a transient server-side failure
  // (heap pressure under Wi-Fi load, a slow SD read, etc.) returns
  // a 5xx — the SPA used to lock into an error state that you could
  // only escape by reloading the browser, which would just re-hit the
  // same broken call. Now we silently retry, and if all attempts
  // fail the error screen has a manual retry button so the user
  // never gets locked out.
  const refresh = useCallback(async () => {
    setError(null);
    setStatus(prev => prev === 'ready' ? prev : 'loading');
    const maxAttempts = 3;
    for (let attempt = 1; attempt <= maxAttempts; attempt++) {
      try {
        const [pls, tks, cc] = await Promise.all([
          api.listPlaylists(),
          api.listTracks(),
          api.currentCard(),
        ]);
        setPlaylists(pls);
        setTracks(tks);
        setCurrentCard(cc);
        setStatus('ready');
        return;
      } catch (e) {
        if (attempt >= maxAttempts) {
          const msg = e instanceof ApiError
            ? `API error ${e.status}${e.body?.error ? `: ${e.body.error}` : ''}`
            : `Can't reach the device. Are you on the Mito-Setup AP?`;
          setError(msg);
          setStatus('error');
          return;
        }
        // Backoff: 600 ms, 1500 ms before the final attempt.
        await new Promise(r => setTimeout(r, 600 * attempt + 300));
      }
    }
  }, []);

  useEffect(() => { refresh(); }, [refresh]);

  // --- poll the card slot once a second while we're awake ---
  // Only matters in production (dev uses the DevToolbar to flip it).
  // Stops polling after exit so we don't hammer a dead AP.
  //
  // setTimeout recursion (not setInterval) so we only ever have one
  // request in flight. If the device is slow to respond, the next
  // tick waits — we don't stack overlapping requests and eat into
  // the HTTPD's 13 open-socket budget.
  useEffect(() => {
    if (devMock) return;
    if (exited)  return;
    let cancelled = false;
    let timer = null;
    async function tick() {
      try { const cc = await api.currentCard(); if (!cancelled) setCurrentCard(cc); }
      catch { /* ignore transient */ }
      if (!cancelled) timer = setTimeout(tick, 1000);
    }
    tick();
    return () => { cancelled = true; if (timer) clearTimeout(timer); };
  }, [exited]);

  // --- derived handlers ---
  function setView(id) {
    navigate(id);
    setDrawerOpen(false);
  }

  // Status gates. Keeping the sidebar + topbar up through loading gives
  // a better perceived-speed feel than a full-screen spinner.
  // Terminal state once the owner has clicked Exit — shown regardless
  // of loading/error status so a socket error raced from the AP
  // tearing down doesn't flash an "error" screen at them.
  if (exited) return <Farewell/>;

  // First-run: empty device + never dismissed → show the walkthrough
  // before the rest of the app. Wait until the initial fetch finishes
  // so we don't flash onboarding before discovering existing content.
  const isEmpty = playlists.length === 0 && tracks.length === 0;
  if (status === 'ready' && isEmpty && !onboarded) {
    return <Onboarding onFinish={finishOnboarding}/>;
  }

  if (status === 'error') {
    return (
      <div className="app" style={{ minHeight: '100vh', display: 'flex' }}>
        <div style={{ margin: 'auto', padding: 32, maxWidth: 480 }}>
          <div className="card card--raised" style={{ borderColor: 'var(--danger)' }}>
            <span className="label" style={{ color: 'var(--danger)' }}>Error</span>
            <h3 style={{ margin: '8px 0 12px' }}>Couldn't load</h3>
            <p style={{ margin: '0 0 18px', color: 'var(--fg-muted)', lineHeight: 1.5 }}>{error}</p>
            <p style={{ margin: '0 0 18px', color: 'var(--fg-muted)', fontSize: 13, lineHeight: 1.5 }}>
              We tried a few times. The device might just be busy — try again, or
              check that you're still connected to the <strong>Mito-Setup</strong> Wi-Fi.
            </p>
            <Button variant="primary" onClick={refresh}>
              <Icon name="arrow-right" size={14}/> Try again
            </Button>
          </div>
        </div>
      </div>
    );
  }

  return (
    <>
      <div className="app" style={{ display: 'flex', minHeight: '100vh' }}>
        <AppSidebar
          view={route.view}
          setView={setView}
          playlists={playlists}
          currentCard={currentCard}
          onExit={handleExit}
          open={drawerOpen}
          onClose={() => setDrawerOpen(false)}
          navigate={navigate}
          activePlaylistId={
            route.view === 'library' && route.rest[0] === 'playlist'
              ? Number(route.rest[1])
              : null
          }
        />
        {drawerOpen && (
          <div className="sidebar-backdrop" onClick={() => setDrawerOpen(false)}/>
        )}
        <main className="main" style={{ flex: 1, minWidth: 0, overflowX: 'hidden' }}>
          {route.view === 'library' && route.rest[0] === 'playlist' && route.rest[1] && (
            <PlaylistDetail
              playlistId={Number(route.rest[1])}
              allTracks={tracks}
              allPlaylists={playlists}
              refresh={refresh}
              navigate={navigate}
              onMenu={() => setDrawerOpen(true)}
            />
          )}
          {route.view === 'library' && route.rest[0] !== 'playlist' && (
            <LibraryView
              playlists={playlists}
              tracks={tracks}
              navigate={navigate}
              refresh={refresh}
              onMenu={() => setDrawerOpen(true)}
            />
          )}
          {route.view === 'cards' && (
            <CardsView
              playlists={playlists}
              currentCard={currentCard}
              refresh={refresh}
              onMenu={() => setDrawerOpen(true)}
            />
          )}
          {route.view === 'upload' && (
            <UploadView
              existingPlaylists={playlists}
              refresh={refresh}
              navigate={navigate}
              onMenu={() => setDrawerOpen(true)}
            />
          )}
          {route.view === 'settings' && (
            <SettingsView
              onMenu={() => setDrawerOpen(true)}
            />
          )}
        </main>
      </div>

      <DevToolbar
        currentCard={currentCard}
        playlists={playlists}
        onCardChange={refresh}
      />
    </>
  );
}
