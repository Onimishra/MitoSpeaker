// Topbar — section header used by each view. Mobile shows the
// menu-button that opens the drawer (hidden on desktop by the
// `.topbar__menu` CSS rule in manage.html).

import { Icon } from './Primitives.jsx';

export function Topbar({ title, subtitle, eyebrow, actions, onMenu }) {
  return (
    <header className="topbar" style={{
      padding: '28px 32px 20px',
      borderBottom: '1px solid var(--border)',
      display: 'flex',
      alignItems: 'flex-start',
      justifyContent: 'space-between',
      gap: 20,
      background: 'var(--bg-raised)',
    }}>
      <div className="topbar__content" style={{
        minWidth: 0, flex: 1,
        display: 'flex', alignItems: 'flex-start', gap: 14,
      }}>
        {onMenu && (
          <button onClick={onMenu} className="topbar__menu" aria-label="Open menu" style={{
            border: '1px solid var(--border)',
            background: 'var(--paper-00)',
            borderRadius: 3,
            padding: 7,
            cursor: 'pointer',
            display: 'none',        // shown on mobile via CSS
            flexShrink: 0,
          }}><Icon name="menu" size={18}/></button>
        )}
        <div style={{ minWidth: 0, flex: 1 }}>
          {eyebrow && (
            <div style={{ marginBottom: 6 }}>
              <span className="eyebrow">{eyebrow}</span>
            </div>
          )}
          <h2 style={{ margin: 0, lineHeight: 1.1 }}>{title}</h2>
          {subtitle && (
            <p className="caption" style={{ marginTop: 6, marginBottom: 0 }}>
              {subtitle}
            </p>
          )}
        </div>
      </div>
      {actions && (
        <div className="topbar__actions" style={{
          display: 'flex', gap: 10, flexShrink: 0, flexWrap: 'wrap',
          justifyContent: 'flex-end',
        }}>
          {actions}
        </div>
      )}
    </header>
  );
}
