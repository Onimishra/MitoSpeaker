// LibraryView — Playlists + Tracks tabs + empty state.
// Ported from the design handoff with our data shape:
//   p.name (not p.title), p.track_count from the list summary,
//   p.cards from the summary, playlist color derived via
//   utils/colors.js (server doesn't persist one — PLAN.md Phase 9
//   follow-up).
//
// Clicking a playlist tile navigates to #/library/playlist/:id and
// PlaylistDetail takes over.

import { useMemo, useState } from 'react';
import { Topbar } from '../components/Topbar.jsx';
import { Badge, Button, Icon, NfcCard } from '../components/Primitives.jsx';
import { TrackPickerModal } from '../components/TrackPicker.jsx';
import { AddToPlaylistMenu } from '../components/AddToPlaylistMenu.jsx';
import { TrackMetadataDialog } from '../components/TrackMetadataDialog.jsx';
import { playlistColor, playlistUsesPaper } from '../utils/colors.js';
import { groupTracksByAlbum } from '../utils/groupTracks.js';
import { fmtDuration, fmtTotalDuration } from '../utils/format.js';
import { api } from '../api.js';

export function LibraryView({ playlists, tracks, navigate, refresh, onMenu }) {
  const [tab, setTab] = useState('playlists');

  if (playlists.length === 0 && tracks.length === 0) {
    return <LibraryEmpty onUpload={() => navigate('upload')} onMenu={onMenu}/>;
  }

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Library"
        title="Everything on this Mito"
        subtitle={`${playlists.length} playlist${playlists.length === 1 ? '' : 's'} · ${tracks.length} track${tracks.length === 1 ? '' : 's'}`}
        actions={
          <Button size="sm" variant="primary" onClick={() => navigate('upload')}>
            <Icon name="upload" size={15}/> Add music
          </Button>
        }
      />

      <div style={{
        display: 'flex', gap: 0,
        borderBottom: '1px solid var(--border)',
        padding: '0 20px',
        background: 'var(--paper-00)',
        position: 'sticky', top: 0, zIndex: 4,
      }}>
        <TabBtn active={tab === 'playlists'} onClick={() => setTab('playlists')} count={playlists.length}>
          Playlists
        </TabBtn>
        <TabBtn active={tab === 'tracks'} onClick={() => setTab('tracks')} count={tracks.length}>
          Tracks
        </TabBtn>
      </div>

      {tab === 'playlists' && (
        <PlaylistsTab
          playlists={playlists}
          tracks={tracks}
          onOpen={(id) => navigate(`library/playlist/${id}`)}
        />
      )}
      {tab === 'tracks' && (
        <TracksTab
          tracks={tracks}
          playlists={playlists}
          refresh={refresh}
          onOpenPlaylist={(id) => navigate(`library/playlist/${id}`)}
        />
      )}
    </div>
  );
}

function TabBtn({ active, onClick, children, count }) {
  return (
    <button onClick={onClick} style={{
      border: 'none', background: 'transparent', cursor: 'pointer',
      padding: '12px 4px', marginRight: 24,
      borderBottom: active ? '2px solid var(--vermilion-0)' : '2px solid transparent',
      color: active ? 'var(--fg)' : 'var(--fg-muted)',
      fontSize: 14, fontWeight: active ? 600 : 500,
      display: 'flex', alignItems: 'center', gap: 8,
      marginBottom: -1,
    }}>
      {children}
      {typeof count === 'number' && (
        <span style={{
          fontFamily: 'var(--font-mono)', fontSize: 11,
          color: 'var(--fg-subtle)',
          letterSpacing: '0.04em',
        }}>{count}</span>
      )}
    </button>
  );
}

/* ---------------- Playlists tab ---------------- */

function PlaylistsTab({ playlists, tracks, onOpen }) {
  // Build a quick {id → track} map so we can total each playlist's
  // duration without re-scanning all tracks every render.
  const trackMap = useMemo(() => {
    const m = new Map();
    for (const t of tracks) m.set(t.id, t);
    return m;
  }, [tracks]);

  return (
    <div style={{ padding: '24px 20px 80px' }}>
      <div className="playlists-grid" style={{
        display: 'grid',
        gridTemplateColumns: 'repeat(auto-fill, minmax(160px, 1fr))',
        gap: 22,
      }}>
        {playlists.map(p => {
          // p.tracks is only on GET /api/playlists/:id (detail).
          // From the list summary we have p.track_count — use that
          // for the card meta line, and resolve the total duration
          // only if the summary happens to include ids (future-proof).
          const count = p.track_count ?? 0;
          const totalDur = (p.tracks || []).length > 0
            ? fmtTotalDuration(p.tracks.map(id => trackMap.get(id)).filter(Boolean))
            : null;
          return (
            <div key={p.id} onClick={() => onOpen(p.id)} style={{ cursor: 'pointer' }}>
              <NfcCard
                title={p.name}
                meta={`${count} track${count === 1 ? '' : 's'}`}
                color={playlistColor(p)}
                paper={playlistUsesPaper(p)}
              />
              <div style={{
                marginTop: 10,
                display: 'flex', justifyContent: 'space-between', alignItems: 'baseline',
                gap: 6, minHeight: 22,
              }}>
                {totalDur ? (
                  <span style={{
                    fontSize: 12, color: 'var(--fg-muted)',
                    fontFamily: 'var(--font-mono)', letterSpacing: '0.04em',
                  }}>{totalDur}</span>
                ) : <span/>}
                {(p.cards && p.cards.length > 0)
                  ? <Badge variant="success" dot>Paired</Badge>
                  : <Badge dot>Unpaired</Badge>}
              </div>
            </div>
          );
        })}
      </div>
    </div>
  );
}

/* ---------------- Tracks tab ---------------- */

function TracksTab({ tracks, playlists, refresh, onOpenPlaylist }) {
  const [query, setQuery] = useState('');
  const [menu, setMenu]   = useState(null); // { anchor, ids } | null
  const [editing, setEditing] = useState(null); // track object | null

  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase();
    if (!q) return tracks;
    return tracks.filter(t => {
      const hay = [t.title, t.artist, t.album].filter(Boolean).join(' ').toLowerCase();
      return hay.includes(q);
    });
  }, [tracks, query]);

  const groups = useMemo(() => groupTracksByAlbum(filtered), [filtered]);

  let lastArtist = null;

  async function onPickPlaylist(playlistId) {
    if (!menu) return;
    const ids = menu.ids;
    setMenu(null);
    try {
      const pl = await api.getPlaylist(playlistId);
      const existing = new Set(pl.tracks);
      const next = [...pl.tracks];
      for (const id of ids) if (!existing.has(id)) next.push(id);
      await api.setPlaylistTracks(playlistId, next);
      await refresh();
      onOpenPlaylist?.(playlistId);
    } catch (e) {
      console.error('add to playlist failed', e);
      alert('Could not add tracks. Check the console.');
    }
  }

  async function onDeleteTrack(track) {
    const label = track.title || `track #${track.id}`;
    // Which playlists currently reference this track? Warn before deleting
    // so the user understands the blast radius — the server doesn't
    // cascade track deletes into playlist entries (see api.c). The
    // playlist summary lists cards[] but not track_ids; look them up if
    // needed. For now just delete and refresh — the server drops
    // dangling ids on next playback.
    const ok = confirm(`Delete "${label}"?\n\nThis removes it from the device entirely. Any playlists that include it will skip past the missing entry on playback.`);
    if (!ok) return;
    try {
      await api.deleteTrack(track.id);
      await refresh();
    } catch (e) {
      console.error('delete track failed', e);
      alert('Could not delete the track. Check the console.');
    }
  }

  async function onNewPlaylist() {
    if (!menu) return;
    const ids = menu.ids;
    const name = prompt('Name this playlist');
    setMenu(null);
    const trimmed = (name || '').trim();
    if (!trimmed) return;
    try {
      const pl = await api.createPlaylist({ name: trimmed });
      await api.setPlaylistTracks(pl.id, ids);
      await refresh();
      onOpenPlaylist?.(pl.id);
    } catch (e) {
      console.error('create playlist failed', e);
      alert('Could not create the playlist. Check the console.');
    }
  }

  return (
    <div style={{ padding: '20px 20px 80px', maxWidth: 1000 }}>
      <div style={{
        display: 'flex', alignItems: 'center', gap: 8,
        border: '1px solid var(--ink-0)', borderRadius: 3,
        padding: '7px 10px', background: 'var(--paper-00)',
        marginBottom: 20, maxWidth: 360,
      }}>
        <Icon name="search" size={14}/>
        <input
          value={query}
          onChange={e => setQuery(e.target.value)}
          placeholder="Search tracks…"
          style={{
            flex: 1, border: 'none', background: 'transparent', outline: 'none',
            fontFamily: 'var(--font-body)', fontSize: 14, color: 'var(--fg)',
          }}
        />
        {query && (
          <button onClick={() => setQuery('')} style={{
            border: 'none', background: 'transparent', cursor: 'pointer',
            color: 'var(--fg-subtle)', display: 'flex',
          }}><Icon name="x" size={14}/></button>
        )}
      </div>

      {groups.length === 0 && (
        <div style={{ padding: '40px 0', textAlign: 'center', color: 'var(--fg-muted)' }}>
          {query ? `No tracks match “${query}”.` : 'No tracks yet.'}
        </div>
      )}

      {groups.map(g => {
        const artistChanged = g.artist !== lastArtist;
        lastArtist = g.artist;
        return (
          <div key={g.key}>
            {artistChanged && (
              <div style={{
                marginTop: 28, marginBottom: 10,
                display: 'flex', alignItems: 'baseline', gap: 10,
                paddingBottom: 6, borderBottom: '2px solid var(--ink-0)',
              }}>
                <h3 style={{
                  margin: 0,
                  fontFamily: 'var(--font-display)',
                  fontSize: 22, letterSpacing: '-0.01em',
                  fontStyle: 'italic',
                }}>{g.artist}</h3>
              </div>
            )}
            <AlbumBlock
              group={g}
              onAddAlbum={(e) => setMenu({ anchor: e.currentTarget, ids: g.tracks.map(t => t.id) })}
              onAddTrack={(e, id) => setMenu({ anchor: e.currentTarget, ids: [id] })}
              onEditTrack={(t) => setEditing(t)}
              onDeleteTrack={onDeleteTrack}
            />
          </div>
        );
      })}

      {menu && (
        <AddToPlaylistMenu
          playlists={playlists}
          anchor={menu.anchor}
          onClose={() => setMenu(null)}
          onPick={onPickPlaylist}
          onNew={onNewPlaylist}
        />
      )}
      {editing && (
        <TrackMetadataDialog
          track={editing}
          onClose={() => setEditing(null)}
          onSaved={refresh}
        />
      )}
    </div>
  );
}

function AlbumBlock({ group, onAddAlbum, onAddTrack, onEditTrack, onDeleteTrack }) {
  return (
    <div style={{
      marginTop: 14,
      border: '1px solid var(--border)',
      background: 'var(--paper-00)',
      borderRadius: 4,
      overflow: 'hidden',
    }}>
      <div style={{
        padding: '10px 14px',
        background: 'var(--paper-1)',
        borderBottom: '1px solid var(--border)',
        display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 10,
      }}>
        <div style={{ minWidth: 0 }}>
          <div style={{ fontSize: 15, fontWeight: 600, overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap' }}>
            {group.album}
          </div>
          <div style={{
            fontFamily: 'var(--font-mono)', fontSize: 11,
            color: 'var(--fg-subtle)', letterSpacing: '0.04em',
            marginTop: 2,
          }}>
            {group.year || '—'} · {group.tracks.length} track{group.tracks.length === 1 ? '' : 's'}
          </div>
        </div>
        <Button size="sm" onClick={onAddAlbum}>
          <Icon name="plus" size={14}/> Add to playlist
        </Button>
      </div>
      <div>
        {group.tracks.map((t, i) => (
          <div key={t.id} className="track-row" style={{
            display: 'grid',
            gridTemplateColumns: '32px 1fr 60px auto',
            alignItems: 'center', gap: 12,
            padding: '9px 14px',
            borderBottom: i === group.tracks.length - 1 ? 'none' : '1px solid var(--border)',
            fontSize: 14,
          }}>
            <span style={{ fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--fg-subtle)' }}>
              {t.track_number ? String(t.track_number).padStart(2, '0') : '—'}
            </span>
            <span style={{ overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap' }}>
              {t.title || <em style={{ color: 'var(--fg-subtle)' }}>Untitled</em>}
            </span>
            <span style={{ textAlign: 'right', fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--fg-muted)' }}>
              {fmtDuration(t.duration_ms)}
            </span>
            <div style={{ display: 'flex', gap: 4 }}>
              <TrackRowBtn title="Edit metadata" onClick={() => onEditTrack(t)} icon="pencil"/>
              <TrackRowBtn title="Add to playlist" onClick={(e) => onAddTrack(e, t.id)} icon="plus"/>
              <TrackRowBtn title="Delete" onClick={() => onDeleteTrack(t)} icon="trash-2" danger/>
            </div>
          </div>
        ))}
      </div>
    </div>
  );
}

function TrackRowBtn({ title, onClick, icon, danger }) {
  return (
    <button
      onClick={onClick}
      title={title}
      style={{
        border: '1px solid var(--border)', background: 'var(--paper-00)',
        borderRadius: 3, padding: 4, cursor: 'pointer',
        display: 'flex', alignItems: 'center', justifyContent: 'center',
        color: danger ? 'var(--danger)' : 'var(--fg)',
      }}><Icon name={icon} size={14}/></button>
  );
}

/* ---------------- Empty state ---------------- */

function LibraryEmpty({ onUpload, onMenu }) {
  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Library"
        title="Empty shelf"
        subtitle="0 playlists · 0 tracks"
      />
      <div style={{ padding: '60px 20px', display: 'flex', flexDirection: 'column', alignItems: 'center' }}>
        <div style={{ maxWidth: 520, textAlign: 'center' }}>
          <div style={{ display: 'flex', justifyContent: 'center', marginBottom: 28 }}>
            <div style={{ transform: 'rotate(-3deg)' }}>
              <NfcCard paper meta="Empty · no tracks" title="Your first playlist"/>
            </div>
          </div>
          <h2 style={{
            fontFamily: 'var(--font-display)',
            fontSize: 36, lineHeight: 1.1,
            margin: '0 0 14px',
            letterSpacing: '-0.015em',
          }}>Nothing on the shelf yet.</h2>
          <p style={{ color: 'var(--fg-muted)', fontSize: 16, lineHeight: 1.55, margin: '0 auto 28px', maxWidth: 440 }}>
            Add music from your phone, tablet or computer — files land in your
            track library. Group them into playlists, then bind each playlist
            to a card.
          </p>
          <Button variant="primary" size="lg" onClick={onUpload}>
            <Icon name="upload" size={16}/> Add music
          </Button>
        </div>
      </div>
    </div>
  );
}
