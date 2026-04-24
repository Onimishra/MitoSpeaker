// AddToPlaylistMenu — small popover shown when the user clicks "add
// to playlist" on a track or album row in the Tracks tab. Anchored
// to the click target.

import { useEffect, useRef } from 'react';
import { Icon } from './Primitives.jsx';
import { playlistColor, playlistUsesPaper } from '../utils/colors.js';

export function AddToPlaylistMenu({ playlists, onPick, onNew, onClose, anchor }) {
  const ref = useRef(null);

  useEffect(() => {
    function onMouseDown(e) { if (ref.current && !ref.current.contains(e.target)) onClose(); }
    function onKey(e)       { if (e.key === 'Escape') onClose(); }
    // Defer one tick so the click that opened us doesn't immediately
    // close us.
    const t = setTimeout(() => {
      document.addEventListener('mousedown', onMouseDown);
      document.addEventListener('keydown',   onKey);
    }, 0);
    return () => {
      clearTimeout(t);
      document.removeEventListener('mousedown', onMouseDown);
      document.removeEventListener('keydown',   onKey);
    };
  }, [onClose]);

  const rect = anchor?.getBoundingClientRect?.();
  const style = rect ? {
    position: 'fixed',
    top:  Math.min(rect.bottom + 6, window.innerHeight - 300),
    left: Math.max(12, rect.right - 260),
    width: 260,
  } : { position: 'fixed', top: 80, right: 24, width: 260 };

  return (
    <div ref={ref} style={{
      ...style,
      zIndex: 90,
      background: 'var(--paper-00)',
      border: '1.5px solid var(--ink-0)',
      borderRadius: 4,
      boxShadow: '4px 4px 0 var(--ink-0)',
      overflow: 'hidden',
    }}>
      <div style={{
        padding: '8px 12px',
        background: 'var(--paper-1)',
        borderBottom: '1px solid var(--border)',
        fontFamily: 'var(--font-mono)', fontSize: 10,
        letterSpacing: '0.1em', textTransform: 'uppercase',
        color: 'var(--fg-subtle)',
      }}>Add to playlist</div>
      <div style={{ maxHeight: 220, overflowY: 'auto' }}>
        {playlists.length === 0 && (
          <div style={{ padding: 12, fontSize: 13, color: 'var(--fg-muted)' }}>
            No playlists yet.
          </div>
        )}
        {playlists.map(p => (
          <button key={p.id} onClick={() => onPick(p.id)} style={{
            display: 'flex', alignItems: 'center', gap: 10,
            width: '100%', padding: '8px 12px',
            border: 'none', background: 'transparent', cursor: 'pointer',
            textAlign: 'left',
            borderBottom: '1px solid var(--border)',
          }}>
            <span style={{
              width: 14, height: 14, borderRadius: 2,
              background: playlistUsesPaper(p) ? 'var(--paper-1)' : playlistColor(p),
              border: '1px solid var(--ink-0)', flexShrink: 0,
            }}/>
            <span style={{
              fontSize: 14, flex: 1,
              overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
            }}>{p.name}</span>
            <span style={{ fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--fg-subtle)' }}>
              {p.track_count ?? 0}
            </span>
          </button>
        ))}
      </div>
      <button onClick={onNew} style={{
        display: 'flex', alignItems: 'center', gap: 10,
        width: '100%', padding: '10px 12px',
        border: 'none', background: 'var(--ink-0)', color: 'var(--paper-00)',
        cursor: 'pointer', textAlign: 'left',
        fontSize: 14, fontWeight: 500,
      }}>
        <Icon name="plus" size={14}/> New playlist…
      </button>
    </div>
  );
}
