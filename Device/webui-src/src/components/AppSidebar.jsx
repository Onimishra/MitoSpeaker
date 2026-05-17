// AppSidebar — primary navigation. Off-canvas drawer on mobile (via
// the CSS in manage.html's <style>), sticky left rail on desktop.
//
// Bottom pane is the card-slot indicator: only ambient signal from
// the device itself. Shows the inserted UID when a card is in (and
// whether it's bound to a playlist), "Slot empty" otherwise.

import { Icon, Logo } from './Primitives.jsx';
import { playlistColor } from '../utils/colors.js';

const NAV_ITEMS = [
  { id: 'library',  label: 'Library',  icon: 'library' },
  { id: 'cards',    label: 'Cards',    icon: 'credit-card' },
  { id: 'upload',   label: 'Upload',   icon: 'upload' },
  { id: 'settings', label: 'Settings', icon: 'sliders-horizontal' },
];

export function AppSidebar({
  view, setView,
  playlists,
  currentCard,      // { uid, playlist_id } from /api/current-card (or mock)
  onExit,           // called when the user confirms "leave management mode"
  open, onClose,
  navigate,         // hash-route navigator from App.jsx
  activePlaylistId, // currently-open playlist id, or null — drives highlight
}) {
  function openPlaylist(id) {
    navigate?.(`library/playlist/${id}`);
    onClose?.();    // close mobile drawer if it's open
  }
  return (
    <aside className={'sidebar' + (open ? ' is-open' : '')} style={{
      width: 248,
      flexShrink: 0,
      borderRight: '1px solid var(--border)',
      background: 'var(--paper-00)',
      display: 'flex',
      flexDirection: 'column',
      // height comes from .sidebar in app.css — uses 100dvh with a
      // 100vh fallback so iOS/Android browsers don't extend the
      // drawer behind the bottom toolbar.
      position: 'sticky',
      top: 0,
    }}>
      <div style={{
        padding: '20px 20px 18px',
        display: 'flex',
        alignItems: 'center',
        justifyContent: 'space-between',
        gap: 10,
      }}>
        <Logo size={26} />
        {onClose && (
          // Hidden on desktop via CSS; `display:none` is overridden by the
          // mobile media query in manage.html.
          <button onClick={onClose} className="sidebar__close" aria-label="Close menu" style={{
            border: '1px solid var(--border)',
            background: 'var(--paper-00)',
            borderRadius: 3,
            padding: 6,
            cursor: 'pointer',
            display: 'none',
          }}><Icon name="x" size={14}/></button>
        )}
      </div>

      <div style={{ padding: '0 20px 14px', marginTop: -14 }}>
        <div style={{
          fontFamily: 'var(--font-mono)',
          fontSize: 10,
          letterSpacing: '0.14em',
          textTransform: 'uppercase',
          color: 'var(--fg-subtle)',
        }}>
          Manage · 192.168.4.1
        </div>
      </div>

      <nav style={{ padding: '0 12px' }}>
        {NAV_ITEMS.map(it => {
          const active = view === it.id;
          return (
            <button key={it.id}
              onClick={() => setView(it.id)}
              style={{
                display: 'flex',
                alignItems: 'center',
                gap: 10,
                width: '100%',
                padding: '9px 12px',
                border: 'none',
                background: active ? 'var(--paper-1)' : 'transparent',
                borderRadius: 4,
                fontFamily: 'var(--font-body)',
                fontWeight: active ? 600 : 500,
                fontSize: 15,
                color: 'var(--fg)',
                cursor: 'pointer',
                textAlign: 'left',
                marginBottom: 2,
              }}>
              <Icon name={it.icon} size={18}/>
              {it.label}
            </button>
          );
        })}
      </nav>

      <div style={{
        padding: '22px 20px 8px',
        display: 'flex',
        justifyContent: 'space-between',
        alignItems: 'baseline',
      }}>
        <span className="label">Playlists</span>
        <span style={{
          fontFamily: 'var(--font-mono)',
          fontSize: 11,
          color: 'var(--fg-subtle)',
        }}>{playlists.length}</span>
      </div>

      <div style={{ padding: '0 12px', overflowY: 'auto', flex: 1 }}>
        {playlists.length === 0 && (
          <div style={{
            margin: '4px 8px 0',
            padding: '10px 12px',
            fontSize: 12,
            color: 'var(--fg-subtle)',
            fontStyle: 'italic',
            lineHeight: 1.5,
            border: '1px dashed var(--border)',
            borderRadius: 4,
          }}>
            No playlists yet. Add music to start.
          </div>
        )}
        {playlists.map(p => {
          const active = activePlaylistId === p.id;
          return (
            <button key={p.id}
              onClick={() => openPlaylist(p.id)}
              style={{
                display: 'flex',
                alignItems: 'center',
                gap: 10,
                width: '100%',
                padding: '6px 12px',
                border: 'none',
                background: active ? 'var(--paper-1)' : 'transparent',
                borderRadius: 4,
                fontFamily: 'var(--font-body)',
                fontSize: 14,
                fontWeight: active ? 600 : 500,
                color: active ? 'var(--fg)' : 'var(--fg-muted)',
                cursor: 'pointer',
                textAlign: 'left',
                marginBottom: 2,
              }}>
              <span style={{
                width: 10, height: 10,
                background: playlistColor(p),
                border: '1px solid var(--ink-0)',
                borderRadius: 2,
                flexShrink: 0,
              }}/>
              <span style={{
                flex: 1,
                overflow: 'hidden',
                textOverflow: 'ellipsis',
                whiteSpace: 'nowrap',
              }}>{p.name}</span>
              {p.cards && p.cards.length > 0 && <Icon name="credit-card" size={12}/>}
            </button>
          );
        })}
      </div>

      <CardSlotStatus
        currentCard={currentCard}
        playlists={playlists}
      />

      {onExit && <ExitButton onExit={onExit}/>}
    </aside>
  );
}

// Persistent exit affordance — every editing session ends with this,
// so it sits as a proper primary-styled button at the bottom of the
// sidebar where the eye lands when scanning for "what's next". The
// vermillion + ink-shadow treatment matches the rest of the app's
// primary CTAs (Add tracks, Upload to library, etc.) — same visual
// weight, same affordance.
function ExitButton({ onExit }) {
  return (
    <div style={{
      padding: '12px 12px 14px',
      borderTop: '1px solid var(--border)',
      background: 'var(--paper-00)',
    }}>
      <button
        onClick={onExit}
        style={{
          display: 'flex', alignItems: 'center', justifyContent: 'center',
          gap: 8,
          width: '100%',
          padding: '12px 16px',
          border: '1.5px solid var(--ink-0)',
          background: 'var(--vermilion-0)',
          color: 'var(--paper-00)',
          borderRadius: 4,
          boxShadow: '2px 2px 0 var(--ink-0)',
          fontFamily: 'var(--font-body)', fontSize: 14, fontWeight: 600,
          cursor: 'pointer', textAlign: 'left',
        }}
        onMouseDown={(e) => { e.currentTarget.style.transform = 'translate(1px, 1px)'; e.currentTarget.style.boxShadow = '1px 1px 0 var(--ink-0)'; }}
        onMouseUp={(e)   => { e.currentTarget.style.transform = ''; e.currentTarget.style.boxShadow = '2px 2px 0 var(--ink-0)'; }}
        onMouseLeave={(e)=> { e.currentTarget.style.transform = ''; e.currentTarget.style.boxShadow = '2px 2px 0 var(--ink-0)'; }}
      >
        <Icon name="arrow-right" size={14}/>
        Leave management mode
      </button>
    </div>
  );
}

function CardSlotStatus({ currentCard, playlists }) {
  const inSlot  = !!currentCard?.uid;
  const boundTo = inSlot && currentCard.playlist_id
    ? playlists.find(p => p.id === currentCard.playlist_id)
    : null;

  // Three states, three visual signals:
  //   empty   → paper card face    · "Slot empty"
  //   bound   → vermilion card face · "Bound · <playlist>" (all good)
  //   unbound → mustard card face   · "Needs pairing"      (action required)
  // Mustard is the design's warn tone — reads as "attention needed"
  // without the alarm of red.
  const state =
    !inSlot              ? 'empty'   :
    boundTo              ? 'bound'   :
                           'unbound';

  const visual = {
    empty:   { face: 'var(--paper-00)',   edge: 'var(--border)',           labelColor: 'var(--fg-subtle)',   label: 'Slot empty',              sub: 'Slot a card to pair' },
    bound:   { face: 'var(--vermilion-0)',edge: 'rgba(251,247,238,0.55)',  labelColor: 'var(--vermilion-1)', label: `Bound · ${boundTo?.name}`, sub: currentCard.uid },
    unbound: { face: 'var(--mustard-0)',  edge: 'rgba(26,22,19,0.35)',     labelColor: 'var(--mustard-1)',   label: 'Needs pairing',           sub: currentCard.uid },
  }[state];

  return (
    <div style={{
      padding: '14px 16px 16px',
      borderTop: '1px solid var(--border)',
      background: inSlot ? 'var(--paper-1)' : 'var(--paper-00)',
      display: 'flex',
      alignItems: 'center',
      gap: 12,
    }}>
      <div style={{
        width: 32, height: 44,
        border: '1.5px solid var(--ink-0)',
        borderRadius: 3,
        background: visual.face,
        position: 'relative',
        flexShrink: 0,
        transition: 'background var(--dur) var(--ease-out)',
      }}>
        <span style={{
          position: 'absolute', inset: 4,
          border: '1px dashed ' + visual.edge,
          borderRadius: 2,
        }}/>
      </div>
      <div style={{ flex: 1, minWidth: 0 }}>
        <div style={{
          fontFamily: 'var(--font-mono)',
          fontSize: 10,
          letterSpacing: '0.12em',
          textTransform: 'uppercase',
          color: visual.labelColor,
        }}>
          {visual.label}
        </div>
        <div style={{
          fontSize: 12,
          color: 'var(--fg-muted)',
          overflow: 'hidden',
          textOverflow: 'ellipsis',
          whiteSpace: 'nowrap',
          marginTop: 2,
          fontFamily: inSlot ? 'var(--font-mono)' : 'var(--font-body)',
        }}>
          {visual.sub}
        </div>
      </div>
    </div>
  );
}
