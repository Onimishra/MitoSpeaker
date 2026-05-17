// LibraryView — Playlists + Tracks tabs + empty state.
// Ported from the design handoff with our data shape:
//   p.name (not p.title), p.track_count from the list summary,
//   p.cards from the summary, playlist color derived via
//   utils/colors.js (server doesn't persist one — PLAN.md Phase 9
//   follow-up).
//
// Clicking a playlist tile navigates to #/library/playlist/:id and
// PlaylistDetail takes over.

import { useEffect, useMemo, useState } from 'react';
import { Topbar } from '../components/Topbar.jsx';
import { Badge, Button, Icon, NfcCard } from '../components/Primitives.jsx';
import { TrackPickerModal } from '../components/TrackPicker.jsx';
import { AddToPlaylistMenu } from '../components/AddToPlaylistMenu.jsx';
import { TrackMetadataDialog } from '../components/TrackMetadataDialog.jsx';
import { playlistColor, playlistUsesPaper } from '../utils/colors.js';
import { groupTracksByAlbum } from '../utils/groupTracks.js';
import { fmtDuration, fmtTotalDuration } from '../utils/format.js';
import { api, ApiError } from '../api.js';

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

      <AuditBanner refresh={refresh}/>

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
  // Album-bulk-delete state. `deletingIds` is a set of track ids that the
  // user has asked to delete but the server hasn't yet acknowledged —
  // we hide them from the rendered groups optimistically so the album
  // visibly drains. `deletingKey` is the group.key currently being
  // processed so we can show a progress label + disable the button on
  // that one block. Serial loop (UploadView pattern): the device chokes
  // if we fire all deletes in parallel.
  const [deletingIds, setDeletingIds] = useState(() => new Set());
  const [deletingKey, setDeletingKey] = useState(null);
  const [deleteProgress, setDeleteProgress] = useState(null); // { done, total } | null

  const visibleTracks = useMemo(
    () => deletingIds.size === 0 ? tracks : tracks.filter(t => !deletingIds.has(t.id)),
    [tracks, deletingIds],
  );

  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase();
    if (!q) return visibleTracks;
    return visibleTracks.filter(t => {
      const hay = [t.title, t.artist, t.album].filter(Boolean).join(' ').toLowerCase();
      return hay.includes(q);
    });
  }, [visibleTracks, query]);

  const groups = useMemo(() => groupTracksByAlbum(filtered), [filtered]);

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

  async function onDeleteAlbum(group) {
    if (deletingKey) return;
    const ids = group.tracks.map(t => t.id);
    const ok = confirm(
      `Delete the entire album "${group.album}" (${ids.length} track${ids.length === 1 ? '' : 's'})?\n\n`
      + `Tracks are removed one at a time in the background to avoid overloading the device. `
      + `Playlists that include any of these tracks will skip past the missing entries on playback.`,
    );
    if (!ok) return;
    setDeletingKey(group.key);
    setDeleteProgress({ done: 0, total: ids.length });
    // Optimistic hide: mark all ids pending so the album visibly empties
    // as soon as the user confirms. We still issue one DELETE per track
    // sequentially so the server sees the same load it would for any
    // single-track delete.
    setDeletingIds(prev => {
      const next = new Set(prev);
      for (const id of ids) next.add(id);
      return next;
    });
    // Per-track retry on 500: heap pressure during web mode can make
    // tracks.json save fail transiently with ESP_ERR_NO_MEM. The server
    // already retries internally a few times before responding 500;
    // one more attempt here from the client (with a short wait) covers
    // longer pressure windows. 4xx errors don't retry — they reflect
    // a stable state (e.g. 404 because some other tab already deleted).
    let failed = 0;
    let lastError = null;
    for (let i = 0; i < ids.length; i++) {
      let attempt = 0;
      while (true) {
        try { await api.deleteTrack(ids[i]); break; }
        catch (e) {
          const retriable = e instanceof ApiError && e.status >= 500 && attempt < 2;
          if (!retriable) {
            console.error('delete track failed', ids[i], e);
            failed++;
            lastError = e;
            break;
          }
          await new Promise(r => setTimeout(r, 400 * (attempt + 1)));
          attempt++;
        }
      }
      setDeleteProgress({ done: i + 1, total: ids.length });
    }
    setDeletingKey(null);
    setDeleteProgress(null);
    setDeletingIds(new Set());
    await refresh();
    if (failed > 0) {
      const detail = lastError instanceof ApiError
        ? `\n\nLast error: ${lastError.status} ${lastError.body?.error || ''}`
        : '';
      alert(`Deleted ${ids.length - failed} of ${ids.length} tracks. ${failed} failed — try again to retry the rest.${detail}`);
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

      {groups.map(g => (
        <AlbumBlock
          key={g.key}
          group={g}
          onAddAlbum={(e) => setMenu({ anchor: e.currentTarget, ids: g.tracks.map(t => t.id) })}
          onAddTrack={(e, id) => setMenu({ anchor: e.currentTarget, ids: [id] })}
          onEditTrack={(t) => setEditing(t)}
          onDeleteTrack={onDeleteTrack}
          onDeleteAlbum={onDeleteAlbum}
          deleting={deletingKey === g.key}
          deleteBusy={deletingKey != null}
          deleteProgress={deletingKey === g.key ? deleteProgress : null}
        />
      ))}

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

function AlbumBlock({
  group, onAddAlbum, onAddTrack, onEditTrack, onDeleteTrack,
  onDeleteAlbum, deleting, deleteBusy, deleteProgress,
}) {
  return (
    <div style={{
      marginTop: 14,
      border: '1px solid var(--border)',
      background: 'var(--paper-00)',
      borderRadius: 4,
      overflow: 'hidden',
      opacity: deleting ? 0.6 : 1,
      transition: 'opacity 120ms',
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
            fontSize: 13, color: 'var(--fg-muted)',
            overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
            marginTop: 1, fontStyle: 'italic',
          }}>
            {group.artist}
          </div>
          <div style={{
            fontFamily: 'var(--font-mono)', fontSize: 11,
            color: 'var(--fg-subtle)', letterSpacing: '0.04em',
            marginTop: 2,
          }}>
            {group.year || '—'} · {group.tracks.length} track{group.tracks.length === 1 ? '' : 's'}
            {deleting && deleteProgress && (
              <> · deleting {deleteProgress.done}/{deleteProgress.total}…</>
            )}
          </div>
        </div>
        <div style={{ display: 'flex', gap: 6, flexShrink: 0 }}>
          <Button size="sm" onClick={onAddAlbum} disabled={deleteBusy}>
            <Icon name="plus" size={14}/> Add to playlist
          </Button>
          <Button
            size="sm"
            variant="ghost"
            onClick={() => onDeleteAlbum(group)}
            disabled={deleteBusy}
            title="Delete entire album"
            style={{ color: 'var(--danger)' }}
          >
            <Icon name="trash-2" size={14}/>
          </Button>
        </div>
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

/* ---------------- Audit banner ---------------- */

// Shows above the tabs when the server's boot-time consistency
// sweep found anything wrong with the persisted state — usually
// playlist refs pointing at tracks that didn't survive the broken
// upload sessions, or "unknown" track rows whose audio file is
// gone. Repair button hits POST /api/audit/repair which prunes the
// safe subset; truly orphaned audio files on SD are shown for
// awareness but require manual decision.
//
// One fetch per Library mount. Hides itself if everything is clean.
function AuditBanner({ refresh }) {
  const [audit, setAudit]   = useState(null);
  const [busy,  setBusy]    = useState(false);
  const [expanded, setExpanded] = useState(false);
  const [lastFix, setLastFix] = useState(null); // { pruned, dropped } | null

  useEffect(() => {
    let cancelled = false;
    api.getAudit()
      .then(a => { if (!cancelled) setAudit(a); })
      .catch(() => {/* old firmware: endpoint not present → hide */});
    return () => { cancelled = true; };
  }, []);

  if (!audit) return null;
  const total = (audit.unknown_tracks?.length || 0)
              + (audit.dangling_refs?.length || 0)
              + (audit.orphan_sd_files?.length || 0);
  if (total === 0 && !lastFix) return null;

  async function onRepair() {
    if (busy) return;
    setBusy(true);
    try {
      const r = await api.repairAudit();
      setLastFix({ pruned: r.pruned_refs, dropped: r.dropped_tracks });
      // Re-fetch audit so the lists shrink to what wasn't auto-fixed.
      const a = await api.getAudit();
      setAudit(a);
      // Refresh the library so any newly-pruned playlist refs /
      // dropped tracks disappear from the view.
      refresh();
    } catch (e) {
      console.error('audit repair failed', e);
      alert('Repair failed — check the console.');
    } finally {
      setBusy(false);
    }
  }

  const stillBroken = (audit.unknown_tracks?.length || 0)
                    + (audit.dangling_refs?.length || 0)
                    + (audit.orphan_sd_files?.length || 0);

  return (
    <div style={{
      margin: '14px 20px 0',
      border: '1px solid var(--warn, #d4a017)',
      background: 'var(--paper-1)',
      borderRadius: 4,
      padding: '12px 14px',
    }}>
      <div style={{
        display: 'flex', alignItems: 'center', gap: 10,
        justifyContent: 'space-between',
      }}>
        <div style={{ display: 'flex', alignItems: 'center', gap: 10, minWidth: 0 }}>
          <Icon name="alert-triangle" size={16}/>
          <div style={{ minWidth: 0 }}>
            <div style={{ fontWeight: 600, fontSize: 14 }}>
              {stillBroken > 0
                ? `Library has ${stillBroken} unresolved consistency issue${stillBroken === 1 ? '' : 's'}`
                : 'Library consistency restored'}
            </div>
            <div style={{ fontSize: 12, color: 'var(--fg-muted)', marginTop: 2 }}>
              {lastFix && (
                <>
                  Repaired: pruned {lastFix.pruned} playlist ref{lastFix.pruned === 1 ? '' : 's'},
                  dropped {lastFix.dropped} orphan track{lastFix.dropped === 1 ? '' : 's'}.
                  {stillBroken > 0 && ' Some items remain — see details.'}
                </>
              )}
              {!lastFix && (
                <>
                  Carried over from an earlier upload session that failed mid-write.
                  &nbsp;Repair prunes broken playlist links and drops fully-orphaned
                  track rows. Tracks whose audio file is still on SD are listed for
                  your review.
                </>
              )}
            </div>
          </div>
        </div>
        <div style={{ display: 'flex', gap: 6, flexShrink: 0 }}>
          <Button size="sm" onClick={() => setExpanded(e => !e)}>
            {expanded ? 'Hide' : 'Details'}
          </Button>
          {stillBroken > 0 && (
            <Button size="sm" variant="primary" onClick={onRepair} disabled={busy}>
              {busy ? 'Repairing…' : 'Repair'}
            </Button>
          )}
        </div>
      </div>

      {expanded && (
        <div style={{
          marginTop: 12,
          fontSize: 13, lineHeight: 1.5,
          borderTop: '1px solid var(--border)',
          paddingTop: 10,
          fontFamily: 'var(--font-mono)',
        }}>
          {(audit.dangling_refs?.length || 0) > 0 && (
            <details style={{ marginBottom: 8 }}>
              <summary style={{ cursor: 'pointer' }}>
                {audit.dangling_refs.length} dangling playlist ref{audit.dangling_refs.length === 1 ? '' : 's'}
              </summary>
              <ul style={{ margin: '6px 0 0 20px', padding: 0 }}>
                {audit.dangling_refs.map((d, i) => (
                  <li key={i}>playlist&nbsp;{d.playlist_id} → track&nbsp;{d.track_id} (missing)</li>
                ))}
              </ul>
            </details>
          )}
          {(audit.unknown_tracks?.length || 0) > 0 && (
            <details style={{ marginBottom: 8 }}>
              <summary style={{ cursor: 'pointer' }}>
                {audit.unknown_tracks.length} unknown-metadata track{audit.unknown_tracks.length === 1 ? '' : 's'}
              </summary>
              <ul style={{ margin: '6px 0 0 20px', padding: 0 }}>
                {audit.unknown_tracks.map((u, i) => (
                  <li key={i} style={{ wordBreak: 'break-all' }}>
                    #{u.id} — {u.path} {u.file_exists ? '(file present)' : '(file missing → auto-drop)'}
                  </li>
                ))}
              </ul>
            </details>
          )}
          {(audit.orphan_sd_files?.length || 0) > 0 && (
            <details>
              <summary style={{ cursor: 'pointer' }}>
                {audit.orphan_sd_files.length} orphan file{audit.orphan_sd_files.length === 1 ? '' : 's'} on SD
              </summary>
              <ul style={{ margin: '6px 0 0 20px', padding: 0 }}>
                {audit.orphan_sd_files.map((p, i) => (
                  <li key={i} style={{ wordBreak: 'break-all' }}>{p}</li>
                ))}
              </ul>
              <div style={{ marginTop: 6, color: 'var(--fg-muted)', fontFamily: 'var(--font-body)', fontSize: 12 }}>
                These files exist on SD but aren't in the index. Repair leaves them
                alone — the indexer's reindex flow can adopt them, or you can
                delete them manually from a PC.
              </div>
            </details>
          )}
          {audit.truncated && (
            <div style={{ marginTop: 8, color: 'var(--fg-muted)', fontFamily: 'var(--font-body)' }}>
              List truncated — more issues exist beyond what's shown. Repair, then re-open Library.
            </div>
          )}
        </div>
      )}
    </div>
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
