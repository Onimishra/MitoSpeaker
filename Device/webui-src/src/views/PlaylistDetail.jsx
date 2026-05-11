// PlaylistDetail — single playlist editor.
//
// Fetches the full playlist on mount (the App's cached summary only
// has `track_count`, not the track id list). Renders the NFC-card
// hero, the "when a card is slotted…" resume-mode controls, and the
// ordered track list. Mutations hit the API directly and call
// `refresh()` to pick up the resulting state.

import { useEffect, useState } from 'react';
import { Topbar } from '../components/Topbar.jsx';
import { Button, Icon, NfcCard } from '../components/Primitives.jsx';
import { TrackPickerModal } from '../components/TrackPicker.jsx';
import { api, ApiError } from '../api.js';
import { playlistColor, playlistUsesPaper } from '../utils/colors.js';
import { fmtDuration, fmtTotalDuration, RESUME_MODES } from '../utils/format.js';

export function PlaylistDetail({
  playlistId,
  allTracks,
  allPlaylists,
  refresh,
  navigate,
  onMenu,
}) {
  const [playlist, setPlaylist] = useState(null);
  const [status,   setStatus]   = useState('loading');
  const [picker,   setPicker]   = useState(false);
  const [renaming, setRenaming] = useState(false);
  const [renameValue, setRenameValue] = useState('');

  // Load (or reload after mutation) the full detail.
  useEffect(() => {
    let cancelled = false;
    async function load() {
      setStatus('loading');
      try {
        const pl = await api.getPlaylist(playlistId);
        if (cancelled) return;
        setPlaylist(pl);
        setStatus('ready');
      } catch (e) {
        if (cancelled) return;
        if (e instanceof ApiError && e.status === 404) setStatus('missing');
        else { console.error(e); setStatus('error'); }
      }
    }
    load();
    return () => { cancelled = true; };
  }, [playlistId]);

  if (status === 'loading') {
    return <SimpleStatus title="Loading…" onMenu={onMenu}/>;
  }
  if (status === 'missing') {
    return (
      <SimpleStatus
        title="Playlist not found"
        body="It may have been deleted. Head back to the library."
        action={<Button onClick={() => navigate('library')}>
          <Icon name="arrow-left" size={14}/> Back to library
        </Button>}
        onMenu={onMenu}
      />
    );
  }
  if (status === 'error') {
    return (
      <SimpleStatus
        title="Could not load playlist"
        body="Something went wrong fetching this playlist. Check the console."
        action={<Button onClick={() => navigate('library')}>
          <Icon name="arrow-left" size={14}/> Back
        </Button>}
        onMenu={onMenu}
      />
    );
  }

  // Resolve track ids → objects from the App's cached tracks list.
  const tracksById = new Map();
  for (const t of allTracks) tracksById.set(t.id, t);
  const resolvedTracks = playlist.tracks
    .map(id => tracksById.get(id))
    .filter(Boolean);
  const missingCount = playlist.tracks.length - resolvedTracks.length;

  const count  = resolvedTracks.length;
  const durStr = fmtTotalDuration(resolvedTracks);
  const bound  = playlist.cards && playlist.cards.length > 0;

  // ---- mutations ----
  async function onAddTracks(ids) {
    setPicker(false);
    try {
      const existing = new Set(playlist.tracks);
      const next = [...playlist.tracks];
      for (const id of ids) if (!existing.has(id)) next.push(id);
      await api.setPlaylistTracks(playlist.id, next);
      await reloadAfterMutation();
    } catch (e) { alertFail('add tracks', e); }
  }

  async function onRemoveTrack(trackId) {
    try {
      const next = playlist.tracks.filter(id => id !== trackId);
      await api.setPlaylistTracks(playlist.id, next);
      await reloadAfterMutation();
    } catch (e) { alertFail('remove track', e); }
  }

  // Move a track up (delta=-1) or down (delta=+1) one slot. Optimistic:
  // we update local state immediately so the row appears to move on
  // tap, then PATCH in the background. Tap-and-revert is rare enough
  // that we just refetch on failure rather than tracking previous
  // ordering. If the user taps multiple times fast, the optimistic
  // updates stack and the server sees one PATCH per tap — fine over
  // localhost / 192.168.4.1 / dev mock alike.
  async function onMoveTrack(trackId, delta) {
    const idx = playlist.tracks.indexOf(trackId);
    if (idx < 0) return;
    const newIdx = idx + delta;
    if (newIdx < 0 || newIdx >= playlist.tracks.length) return;
    const next = [...playlist.tracks];
    [next[idx], next[newIdx]] = [next[newIdx], next[idx]];
    setPlaylist(p => ({ ...p, tracks: next }));
    try {
      await api.setPlaylistTracks(playlist.id, next);
    } catch (e) {
      await reloadAfterMutation();
      alertFail('reorder track', e);
    }
  }

  async function onChangeConfig(patch) {
    try {
      await api.patchPlaylist(playlist.id, { config: { ...playlist.config, ...patch } });
      await reloadAfterMutation();
    } catch (e) { alertFail('update config', e); }
  }

  async function onRenameConfirm() {
    const name = renameValue.trim();
    setRenaming(false);
    if (!name || name === playlist.name) return;
    try {
      await api.patchPlaylist(playlist.id, { name });
      await reloadAfterMutation();
    } catch (e) { alertFail('rename', e); }
  }

  async function onDelete() {
    if (!confirm(`Delete playlist "${playlist.name}"? Any card bindings are removed. The tracks themselves stay in your library.`)) return;
    try {
      await api.deletePlaylist(playlist.id);
      await refresh();
      navigate('library');
    } catch (e) { alertFail('delete playlist', e); }
  }

  async function reloadAfterMutation() {
    const [pl] = await Promise.all([api.getPlaylist(playlist.id), refresh()]);
    setPlaylist(pl);
  }

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow={bound ? `Paired · ${playlist.cards.join(' · ')}` : 'Unpaired playlist'}
        title={renaming ? null : playlist.name}
        subtitle={`${count} track${count === 1 ? '' : 's'} · ${durStr}${missingCount ? ` · ${missingCount} missing` : ''}`}
        actions={
          <>
            <Button size="sm" onClick={() => navigate('library')}>
              <Icon name="arrow-left" size={15}/> Back
            </Button>
            <Button size="sm" onClick={() => setPicker(true)}>
              <Icon name="plus" size={15}/> Add tracks
            </Button>
            <Button variant="primary" size="sm" onClick={() => navigate('cards')}>
              <Icon name="credit-card" size={15}/>
              {bound ? 'Manage card' : 'Assign card'}
            </Button>
          </>
        }
      />

      {renaming && (
        <div style={{
          padding: '10px 32px',
          background: 'var(--paper-1)',
          borderBottom: '1px solid var(--border)',
          display: 'flex', gap: 10, alignItems: 'center',
        }}>
          <input
            autoFocus
            value={renameValue}
            onChange={e => setRenameValue(e.target.value)}
            onKeyDown={e => { if (e.key === 'Enter') onRenameConfirm(); if (e.key === 'Escape') setRenaming(false); }}
            className="input"
            style={{ flex: 1, maxWidth: 360 }}
          />
          <Button size="sm" variant="primary" onClick={onRenameConfirm}>Save</Button>
          <Button size="sm" variant="ghost" onClick={() => setRenaming(false)}>Cancel</Button>
        </div>
      )}

      <div className="detail-grid" style={{
        padding: '24px 32px 80px',
        display: 'grid', gridTemplateColumns: 'minmax(240px, 280px) 1fr', gap: 32,
        alignItems: 'start',
      }}>
        <div>
          <NfcCard
            title={playlist.name}
            meta={`Playlist · ${count} tracks`}
            color={playlistColor(playlist)}
            paper={playlistUsesPaper(playlist)}
          />

          <div style={{ marginTop: 16, display: 'flex', gap: 8 }}>
            <Button size="sm" variant="ghost" onClick={() => {
              setRenameValue(playlist.name);
              setRenaming(true);
            }}>
              <Icon name="pencil" size={14}/> Rename
            </Button>
            <Button size="sm" variant="ghost" onClick={onDelete} style={{ color: 'var(--danger)' }}>
              <Icon name="trash-2" size={14}/> Delete
            </Button>
          </div>

          <div style={{ marginTop: 24, paddingTop: 20, borderTop: '1px dashed var(--border)' }}>
            <span className="label">When a card is slotted…</span>
            <div style={{ marginTop: 10, display: 'flex', flexDirection: 'column', gap: 6 }}>
              {RESUME_MODES.map(opt => {
                const active = playlist.config.resume_mode === opt.value;
                return (
                  <label key={opt.value} style={{
                    display: 'flex', alignItems: 'flex-start', gap: 10,
                    padding: '8px 10px',
                    border: active ? '1.5px solid var(--ink-0)' : '1px solid var(--border)',
                    background: active ? 'var(--paper-1)' : 'var(--paper-00)',
                    borderRadius: 3, cursor: 'pointer',
                    boxShadow: active ? '2px 2px 0 var(--ink-0)' : 'none',
                  }}>
                    <input
                      type="radio"
                      name={`resume-${playlist.id}`}
                      checked={active}
                      onChange={() => onChangeConfig({ resume_mode: opt.value })}
                      style={{ marginTop: 3, accentColor: 'var(--vermilion-0)' }}
                    />
                    <span style={{ minWidth: 0 }}>
                      <span style={{ fontSize: 14, fontWeight: 500, display: 'block' }}>{opt.label}</span>
                      <span style={{ fontSize: 12, color: 'var(--fg-muted)', lineHeight: 1.4 }}>{opt.sub}</span>
                    </span>
                  </label>
                );
              })}
            </div>
          </div>

          <div style={{ marginTop: 20, paddingTop: 20, borderTop: '1px dashed var(--border)' }}>
            <label style={{
              display: 'flex', alignItems: 'flex-start', gap: 10,
              padding: '8px 10px',
              border: '1px solid var(--border)',
              background: 'var(--paper-00)',
              borderRadius: 3, cursor: 'pointer',
            }}>
              <input
                type="checkbox"
                checked={!!playlist.config.auto_advance}
                onChange={e => onChangeConfig({ auto_advance: e.target.checked })}
                style={{ marginTop: 3, accentColor: 'var(--vermilion-0)' }}
              />
              <span style={{ minWidth: 0 }}>
                <span style={{ fontSize: 14, fontWeight: 500, display: 'block' }}>Auto-advance</span>
                <span style={{ fontSize: 12, color: 'var(--fg-muted)', lineHeight: 1.4 }}>
                  Play the next track automatically. Turn off for bedtime mode (one track, then pause).
                </span>
              </span>
            </label>
          </div>
        </div>
        <div>
          {count === 0 ? (
            <EmptyPlaylistPanel onAddTracks={() => setPicker(true)}/>
          ) : (
            <Tracklist tracks={resolvedTracks} onRemove={onRemoveTrack} onMove={onMoveTrack}/>
          )}
          {missingCount > 0 && (
            <div style={{
              marginTop: 12,
              padding: '10px 14px',
              border: '1px dashed var(--warning)',
              background: 'var(--warning-tint)',
              borderRadius: 3,
              display: 'flex', gap: 10, alignItems: 'center',
              fontSize: 13, color: 'var(--mustard-1)',
            }}>
              <Icon name="alert-circle" size={16}/>
              {missingCount} track{missingCount === 1 ? '' : 's'} referenced by this playlist no longer exist in the library.
            </div>
          )}
        </div>
      </div>

      {picker && (
        <TrackPickerModal
          title={`Add tracks to ${playlist.name}`}
          allTracks={allTracks}
          excludeIds={playlist.tracks}
          onCancel={() => setPicker(false)}
          onConfirm={onAddTracks}
        />
      )}
    </div>
  );
}

function EmptyPlaylistPanel({ onAddTracks }) {
  return (
    <div style={{
      border: '1.5px dashed var(--border)', borderRadius: 4,
      padding: '40px 24px', textAlign: 'center',
      background: 'var(--paper-00)',
    }}>
      <div style={{
        fontFamily: 'var(--font-display)',
        fontSize: 22, letterSpacing: '-0.01em', margin: '0 0 8px',
      }}>
        No tracks on this playlist yet.
      </div>
      <p style={{ color: 'var(--fg-muted)', fontSize: 14, margin: '0 auto 20px', maxWidth: 360 }}>
        Pull songs from your library, or upload new ones — they'll be
        available to any playlist.
      </p>
      <Button variant="primary" size="sm" onClick={onAddTracks}>
        <Icon name="plus" size={14}/> Add tracks
      </Button>
    </div>
  );
}

function Tracklist({ tracks, onRemove, onMove }) {
  // Last column hosts three small buttons (up / down / remove).
  // ~26px each + 4px gap = 86px on desktop, tightened to ~80px on
  // mobile via the .tracklist-row override in app.css.
  const rowGrid = {
    display: 'grid',
    gridTemplateColumns: '34px 1fr minmax(120px, 200px) 60px 86px',
    gap: 12,
    alignItems: 'center',
  };
  return (
    <div className="card" style={{ padding: 0, overflow: 'hidden' }}>
      <div className="tracklist-row" style={{
        ...rowGrid,
        padding: '10px 14px', borderBottom: '1px solid var(--border)',
        fontFamily: 'var(--font-mono)', fontSize: 11, letterSpacing: '0.1em',
        textTransform: 'uppercase', color: 'var(--fg-subtle)', background: 'var(--paper-1)',
      }}>
        <span>#</span>
        <span>Title</span>
        <span className="col-artist">Artist</span>
        <span style={{ textAlign: 'right' }}>Time</span>
        <span/>
      </div>
      {tracks.map((t, i) => {
        const isFirst = i === 0;
        const isLast  = i === tracks.length - 1;
        return (
          // Compound key: if the playlist's track_ids array contains a
          // duplicate (shouldn't happen after the dedup in
          // content_replace_playlist_tracks / setPlaylistTracks, but
          // could in legacy data) React would otherwise collapse both
          // rows into one visible row. Index disambiguates.
          <div key={`${t.id}-${i}`} className="tracklist-row" style={{
            ...rowGrid,
            padding: '10px 14px',
            borderBottom: isLast ? 'none' : '1px solid var(--border)',
            fontSize: 14,
          }}>
            <span style={{ fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--fg-subtle)' }}>
              {String(i + 1).padStart(2, '0')}
            </span>
            <span style={{ fontWeight: 500, overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap' }}>
              {t.title || <em style={{ color: 'var(--fg-subtle)' }}>Untitled</em>}
            </span>
            <span className="col-artist" style={{
              color: 'var(--fg-muted)',
              overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
            }}>
              {t.artist || '—'}
            </span>
            <span style={{ textAlign: 'right', fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--fg-muted)' }}>
              {fmtDuration(t.duration_ms)}
            </span>
            <div style={{ display: 'flex', justifyContent: 'flex-end', gap: 4 }}>
              <RowBtn icon="chevron-up"   title="Move up"   disabled={isFirst} onClick={() => onMove(t.id, -1)}/>
              <RowBtn icon="chevron-down" title="Move down" disabled={isLast}  onClick={() => onMove(t.id, +1)}/>
              <RowBtn icon="x"            title="Remove from playlist" onClick={() => onRemove(t.id)}/>
            </div>
          </div>
        );
      })}
    </div>
  );
}

function RowBtn({ icon, title, disabled, onClick }) {
  return (
    <button
      onClick={onClick}
      title={title}
      disabled={disabled}
      style={{
        width: 26, height: 26,
        border: '1px solid var(--border)',
        background: 'var(--paper-00)',
        borderRadius: 3,
        padding: 0,
        cursor: disabled ? 'default' : 'pointer',
        display: 'flex', alignItems: 'center', justifyContent: 'center',
        color: disabled ? 'var(--fg-disabled)' : 'var(--fg-subtle)',
        opacity: disabled ? 0.4 : 1,
      }}
    >
      <Icon name={icon} size={14}/>
    </button>
  );
}

function SimpleStatus({ title, body, action, onMenu }) {
  return (
    <div>
      <Topbar onMenu={onMenu} title={title || '\u00A0'} />
      <div style={{ padding: '60px 32px', display: 'flex', flexDirection: 'column', alignItems: 'center' }}>
        <div style={{ maxWidth: 420, textAlign: 'center' }}>
          {body && <p style={{ color: 'var(--fg-muted)', marginBottom: 20 }}>{body}</p>}
          {action}
        </div>
      </div>
    </div>
  );
}

function alertFail(label, e) {
  console.error(`[PlaylistDetail] ${label} failed`, e);
  alert(`Could not ${label}. Check the console for details.`);
}
