// App.jsx — Mito management SPA shell.
//
// Phase 9 MVP: proves the Vite+React+singlefile pipeline. Fetches
// playlists on mount to confirm the /api/* proxy (dev) and embedded
// serve (device) both work. Subsequent turns fill in the design
// views (Library / Cards / Upload / Settings / Onboarding) against
// this shell.

import { useEffect, useState } from 'react';
import { api, ApiError } from './api.js';

export default function App() {
  const [status, setStatus] = useState('loading');
  const [playlists, setPlaylists] = useState([]);
  const [tracks, setTracks] = useState([]);
  const [error, setError] = useState(null);

  useEffect(() => {
    let cancelled = false;
    async function load() {
      try {
        const [pls, tks] = await Promise.all([api.listPlaylists(), api.listTracks()]);
        if (cancelled) return;
        setPlaylists(pls);
        setTracks(tks);
        setStatus('ready');
      } catch (e) {
        if (cancelled) return;
        const msg = e instanceof ApiError
          ? `API error ${e.status}`
          : `Can't reach the device. Are you on Mito-Setup WiFi?`;
        setError(msg);
        setStatus('error');
      }
    }
    load();
    return () => { cancelled = true; };
  }, []);

  return (
    <div style={{ padding: 'var(--s-6)', maxWidth: 800, margin: '0 auto' }}>
      <header style={{ marginBottom: 'var(--s-6)' }}>
        <span className="eyebrow">Pipeline probe · Phase 9 scaffold</span>
        <h1 style={{ marginTop: 'var(--s-2)' }}>Mito</h1>
        <p className="lead">Management interface.</p>
      </header>

      {status === 'loading' && (
        <p className="caption">Fetching playlists + tracks…</p>
      )}

      {status === 'error' && (
        <div className="card card--raised" style={{ borderColor: 'var(--danger)', color: 'var(--danger)' }}>
          <span className="label" style={{ color: 'var(--danger)' }}>Error</span>
          <p style={{ margin: 'var(--s-2) 0 0' }}>{error}</p>
        </div>
      )}

      {status === 'ready' && (
        <>
          <section className="card card--raised" style={{ marginBottom: 'var(--s-4)' }}>
            <span className="label">Playlists</span>
            <p style={{ margin: 'var(--s-2) 0 0' }}>
              {playlists.length} playlist{playlists.length === 1 ? '' : 's'} on device.
            </p>
            <ul style={{ margin: 'var(--s-3) 0 0', padding: 0, listStyle: 'none' }}>
              {playlists.map((p) => (
                <li key={p.id} style={{ padding: '6px 0', borderBottom: '1px solid var(--border)' }}>
                  <strong>{p.name}</strong>
                  <span className="caption" style={{ marginLeft: 'var(--s-3)' }}>
                    {p.track_count} track{p.track_count === 1 ? '' : 's'}
                    {p.cards?.length > 0 && ` · ${p.cards.length} card${p.cards.length === 1 ? '' : 's'}`}
                  </span>
                </li>
              ))}
            </ul>
          </section>

          <section className="card card--raised">
            <span className="label">Tracks</span>
            <p style={{ margin: 'var(--s-2) 0 0' }}>
              {tracks.length} track{tracks.length === 1 ? '' : 's'} in library.
            </p>
          </section>

          <div style={{ marginTop: 'var(--s-6)', textAlign: 'center' }}>
            <span className="eyebrow">Scaffold working. Full UI lands next.</span>
          </div>
        </>
      )}
    </div>
  );
}
