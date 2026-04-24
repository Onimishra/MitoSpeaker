// DevToolbar — small fixed-corner strip visible ONLY during
// `npm run dev`. Lets you flip simulated device state that has no
// local-dev equivalent:
//   - Card in slot / out of slot
//   - (future) inserted-UID picker across known bindings
//
// Rendered conditionally by App.jsx based on import.meta.env.DEV so
// the whole component is tree-shaken out of the production bundle.

import { devMock } from '../api.js';

export function DevToolbar({ currentCard, playlists, onCardChange }) {
  if (!devMock) return null;

  async function setCard(uid) {
    devMock.setCard(uid);
    onCardChange();
  }

  return (
    <div className="dev-toolbar" style={{
      position: 'fixed', bottom: 16, right: 16,
      background: 'var(--paper-00)',
      border: '1.5px solid var(--ink-0)',
      boxShadow: '3px 3px 0 var(--ink-0)',
      borderRadius: 4,
      padding: '10px 14px',
      display: 'flex', alignItems: 'center', gap: 12,
      zIndex: 50,
      fontFamily: 'var(--font-mono)',
      fontSize: 11,
      letterSpacing: '0.08em',
      textTransform: 'uppercase',
      color: 'var(--fg-muted)',
    }}>
      <span>Dev · Card</span>
      <button className={!currentCard?.uid ? 'on' : ''}
        onClick={() => setCard(null)}
        style={toolbarBtnStyle(!currentCard?.uid)}>
        Out
      </button>
      {/* Offer the first 2 known-bound UIDs, plus a wildcard unbound UID,
          so you can exercise bound + unbound paths without typing. */}
      {quickCardChoices(playlists).map(c => (
        <button key={c.uid}
          className={currentCard?.uid === c.uid ? 'on' : ''}
          onClick={() => setCard(c.uid)}
          style={toolbarBtnStyle(currentCard?.uid === c.uid)}
          title={c.label}>
          {c.short}
        </button>
      ))}
    </div>
  );
}

function toolbarBtnStyle(active) {
  return {
    border: '1px solid ' + (active ? 'var(--ink-0)' : 'var(--border)'),
    background: active ? 'var(--ink-0)' : 'var(--paper-00)',
    color: active ? 'var(--paper-00)' : 'var(--fg-muted)',
    padding: '4px 10px',
    borderRadius: 3,
    cursor: 'pointer',
    fontFamily: 'var(--font-mono)',
    fontSize: 11,
    letterSpacing: '0.08em',
    textTransform: 'uppercase',
  };
}

function quickCardChoices(playlists) {
  const boundUids = [];
  for (const p of playlists) {
    for (const uid of p.cards || []) {
      if (!boundUids.find(x => x.uid === uid)) {
        boundUids.push({
          uid,
          short: `Bound · ${shortUid(uid)}`,
          label: `${uid} → ${p.name}`,
        });
        if (boundUids.length >= 2) break;
      }
    }
    if (boundUids.length >= 2) break;
  }
  // Plus one "unknown" UID for the unbound-card flow.
  boundUids.push({
    uid: 'AA:AA:AA:AA',
    short: 'Unbound',
    label: 'AA:AA:AA:AA — not bound to any playlist',
  });
  return boundUids;
}

function shortUid(uid) {
  // Last two bytes — easier to read on the narrow button.
  const parts = uid.split(':');
  return parts.slice(-2).join(':');
}
