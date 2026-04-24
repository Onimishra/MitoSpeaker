// TrackPicker — modal for picking tracks from the library.
// Searchable, grouped by album, multi-select with "select whole
// album" checkboxes. Used by PlaylistDetail for "Add tracks" and by
// the Upload flow for "add these to an existing playlist" later.
//
// Ported from the handoff with field-name changes (t.title/artist/
// album stay, t.track → t.track_number, t.duration → t.duration_ms)
// and null-tolerant rendering.

import { useEffect, useMemo, useState } from 'react';
import { Button, Eyebrow, Icon } from './Primitives.jsx';
import { groupTracksByAlbum } from '../utils/groupTracks.js';
import { fmtDuration } from '../utils/format.js';

export function TrackPickerModal({
  title = 'Add tracks',
  subtitle,
  allTracks,
  excludeIds = [],
  initialSelected = [],
  onCancel,
  onConfirm,
  confirmLabel = 'Add to playlist',
}) {
  const [query, setQuery] = useState('');
  const [selected, setSelected] = useState(() => new Set(initialSelected));
  const excluded = useMemo(() => new Set(excludeIds), [excludeIds]);

  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase();
    return allTracks.filter(t => {
      if (excluded.has(t.id)) return false;
      if (!q) return true;
      const hay = [t.title, t.artist, t.album].filter(Boolean).join(' ').toLowerCase();
      return hay.includes(q);
    });
  }, [allTracks, query, excluded]);

  const groups = useMemo(() => groupTracksByAlbum(filtered), [filtered]);

  function toggle(id) {
    setSelected(s => {
      const next = new Set(s);
      if (next.has(id)) next.delete(id); else next.add(id);
      return next;
    });
  }
  function toggleAlbum(ids) {
    setSelected(s => {
      const next = new Set(s);
      const allIn = ids.every(id => next.has(id));
      if (allIn) ids.forEach(id => next.delete(id));
      else      ids.forEach(id => next.add(id));
      return next;
    });
  }

  useEffect(() => {
    function onKey(e) { if (e.key === 'Escape') onCancel(); }
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [onCancel]);

  return (
    <div onClick={onCancel} style={{
      position: 'fixed', inset: 0,
      background: 'rgba(30, 26, 22, 0.45)',
      zIndex: 100,
      display: 'flex', alignItems: 'center', justifyContent: 'center',
      padding: 16,
    }}>
      <div onClick={e => e.stopPropagation()} className="trackpicker-dialog" style={{
        background: 'var(--paper-00)',
        border: '1.5px solid var(--ink-0)',
        borderRadius: 6,
        boxShadow: '6px 6px 0 var(--ink-0)',
        width: '100%', maxWidth: 640,
        maxHeight: '85vh',
        display: 'flex', flexDirection: 'column',
        overflow: 'hidden',
      }}>
        <div style={{
          padding: '16px 18px 12px',
          borderBottom: '1px solid var(--border)',
          display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 12,
        }}>
          <div style={{ minWidth: 0 }}>
            <Eyebrow>{subtitle || `${allTracks.length - excluded.size} tracks in library`}</Eyebrow>
            <h3 style={{
              margin: '4px 0 0', fontSize: 20,
              fontFamily: 'var(--font-display)',
              letterSpacing: '-0.01em',
            }}>{title}</h3>
          </div>
          <button onClick={onCancel} aria-label="Close" style={{
            border: '1px solid var(--border)', background: 'var(--paper-00)',
            borderRadius: 3, padding: 6, cursor: 'pointer',
            display: 'flex',
          }}><Icon name="x" size={16}/></button>
        </div>

        <div style={{ padding: '10px 18px', borderBottom: '1px solid var(--border)' }}>
          <div style={{
            display: 'flex', alignItems: 'center', gap: 8,
            border: '1px solid var(--ink-0)', borderRadius: 3,
            padding: '7px 10px', background: 'var(--paper-00)',
          }}>
            <Icon name="search" size={14}/>
            <input
              autoFocus
              value={query}
              onChange={e => setQuery(e.target.value)}
              placeholder="Search title, artist or album…"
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
        </div>

        <div style={{ flex: 1, overflowY: 'auto' }}>
          {groups.length === 0 && (
            <div style={{ padding: '40px 18px', textAlign: 'center', color: 'var(--fg-muted)', fontSize: 14 }}>
              {query ? `No tracks match “${query}”.` : 'No tracks available.'}
            </div>
          )}
          {groups.map(g => {
            const allSelected  = g.tracks.every(t => selected.has(t.id));
            const someSelected = g.tracks.some(t => selected.has(t.id));
            return (
              <div key={g.key}>
                <div style={{
                  padding: '8px 18px',
                  background: 'var(--paper-1)',
                  borderBottom: '1px solid var(--border)',
                  borderTop: '1px solid var(--border)',
                  display: 'flex', alignItems: 'center', gap: 10,
                  position: 'sticky', top: 0, zIndex: 1,
                }}>
                  <input
                    type="checkbox"
                    checked={allSelected}
                    ref={el => { if (el) el.indeterminate = someSelected && !allSelected; }}
                    onChange={() => toggleAlbum(g.tracks.map(t => t.id))}
                    style={{ accentColor: 'var(--vermilion-0)', flexShrink: 0 }}
                  />
                  <div style={{ minWidth: 0, flex: 1 }}>
                    <div style={{ fontSize: 13, fontWeight: 600, overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap' }}>
                      {g.album}
                    </div>
                    <div style={{ fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--fg-subtle)', letterSpacing: '0.04em' }}>
                      {g.artist} · {g.tracks.length} track{g.tracks.length === 1 ? '' : 's'}
                    </div>
                  </div>
                </div>
                {g.tracks.map(t => (
                  <label key={t.id} style={{
                    padding: '8px 18px 8px 44px',
                    borderBottom: '1px solid var(--border)',
                    display: 'grid', gridTemplateColumns: '16px 1fr auto', gap: 10,
                    alignItems: 'center', cursor: 'pointer',
                    background: selected.has(t.id) ? 'rgba(217, 119, 87, 0.06)' : 'transparent',
                  }}>
                    <input
                      type="checkbox"
                      checked={selected.has(t.id)}
                      onChange={() => toggle(t.id)}
                      style={{ accentColor: 'var(--vermilion-0)' }}
                    />
                    <span style={{ fontSize: 14, overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap' }}>
                      <span style={{ color: 'var(--fg-subtle)', fontFamily: 'var(--font-mono)', fontSize: 12, marginRight: 8 }}>
                        {t.track_number ? String(t.track_number).padStart(2, '0') : '—'}
                      </span>
                      {t.title || <em style={{ color: 'var(--fg-subtle)' }}>Untitled</em>}
                    </span>
                    <span style={{ fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--fg-muted)' }}>
                      {fmtDuration(t.duration_ms)}
                    </span>
                  </label>
                ))}
              </div>
            );
          })}
        </div>

        <div style={{
          padding: '12px 18px',
          borderTop: '1px solid var(--border)',
          background: 'var(--paper-1)',
          display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 12,
          flexWrap: 'wrap',
        }}>
          <span style={{ fontSize: 13, color: 'var(--fg-muted)' }}>
            <strong style={{ color: 'var(--fg)' }}>{selected.size}</strong> selected
          </span>
          <div style={{ display: 'flex', gap: 8 }}>
            <Button size="sm" variant="ghost" onClick={onCancel}>Cancel</Button>
            <Button
              size="sm"
              variant="primary"
              onClick={() => onConfirm([...selected])}
              {...(selected.size === 0 ? { style: { opacity: 0.5, pointerEvents: 'none' } } : {})}
            >{confirmLabel}</Button>
          </div>
        </div>
      </div>
    </div>
  );
}
