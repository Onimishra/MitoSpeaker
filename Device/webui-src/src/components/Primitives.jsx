// Primitives — the shared UI building blocks used by every view.
// Styling comes from styles/components.css (`.btn`, `.badge`, etc);
// these components are thin wrappers that pick the right class /
// render slot.
//
// Ported from the Claude Design handoff (src/Primitives.jsx) with
// one substantive change: the `Icon` primitive here uses
// `lucide-react` instead of `<img src="cdn.jsdelivr.net/…">`. The
// captive modal sandbox can't reach external CDNs, and
// `lucide-react` tree-shakes so we only pay bytes for icons we use.

import {
  Library, CreditCard, Upload, SlidersHorizontal, X, Menu,
  ArrowLeft, Plus, Check, Trash2, Search, AlertCircle,
  Pencil, ArrowRight, ChevronRight, ChevronDown, ChevronUp, Music,
} from 'lucide-react';

// Map of name → component. Adding an icon is: import it above, add
// a row here. Names match the design's lucide-static filenames so
// porting any remaining design JSX is a drop-in.
const ICONS = {
  'library':            Library,
  'credit-card':        CreditCard,
  'upload':             Upload,
  'sliders-horizontal': SlidersHorizontal,
  'x':                  X,
  'menu':               Menu,
  'arrow-left':         ArrowLeft,
  'plus':               Plus,
  'check':              Check,
  'trash-2':            Trash2,
  'search':             Search,
  'alert-circle':       AlertCircle,
  'pencil':             Pencil,
  'arrow-right':        ArrowRight,
  'chevron-right':      ChevronRight,
  'chevron-down':       ChevronDown,
  'chevron-up':         ChevronUp,
  'music':              Music,
};

export function Icon({ name, size = 20, strokeWidth = 1.75, style, ...rest }) {
  const Cmp = ICONS[name];
  if (!Cmp) {
    console.warn(`[Icon] unknown icon: "${name}"`);
    return null;
  }
  return (
    <Cmp size={size} strokeWidth={strokeWidth}
      style={{ display: 'inline-block', verticalAlign: 'middle', ...style }}
      {...rest} />
  );
}

export function Button({
  variant = 'default', size, children, onClick, as = 'button', href,
  className = '', ...rest
}) {
  const cls = [
    'btn',
    variant === 'primary' && 'btn--primary',
    variant === 'ink'     && 'btn--ink',
    variant === 'ghost'   && 'btn--ghost',
    size === 'sm' && 'btn--sm',
    size === 'lg' && 'btn--lg',
    className,
  ].filter(Boolean).join(' ');
  const Tag = as;
  return (
    <Tag className={cls} href={href} onClick={onClick} {...rest}>{children}</Tag>
  );
}

export function Badge({ variant, dot, children }) {
  const cls = [
    'badge',
    variant === 'accent'  && 'badge--accent',
    variant === 'ink'     && 'badge--ink',
    variant === 'success' && 'badge--success',
    variant === 'warn'    && 'badge--warn',
    dot && 'badge--dot',
  ].filter(Boolean).join(' ');
  return <span className={cls}>{children}</span>;
}

export function Eyebrow({ children, style }) {
  return <span className="eyebrow" style={style}>{children}</span>;
}

export function Rule() {
  return (
    <div className="rule">
      <span className="rule__stamp" />
      <span className="rule__stamp" />
    </div>
  );
}

// The music card — brand hero object. Small wrapper around the
// `.nfc-card` CSS class. Used for playlist tiles in the library
// grid.
export function NfcCard({ title, meta, color, textColor = '#FBF7EE', paper, onClick, style, children }) {
  const innerStyle = paper
    ? { background: 'var(--paper-1)', color: 'var(--ink-0)' }
    : { background: color || 'var(--vermilion-0)', color: textColor };
  return (
    <div className="nfc-card" onClick={onClick} style={style}>
      <div className="nfc-card__inner" style={innerStyle}>
        <div className="nfc-card__chip" />
        {meta  && <span className="nfc-card__meta">{meta}</span>}
        {children}
        {title && <h3 className="nfc-card__title">{title}</h3>}
      </div>
    </div>
  );
}

// Brand lockup — the little red "M" tile next to "Mito" in display
// font. All CSS, no asset files needed.
export function Logo({ size = 28 }) {
  return (
    <div style={{ display: 'inline-flex', alignItems: 'center', gap: 10 }}>
      <span style={{
        width: size, height: size,
        background: 'var(--vermilion-0)',
        border: '1.5px solid var(--ink-0)',
        borderRadius: 4,
        display: 'inline-flex', alignItems: 'center', justifyContent: 'center',
        color: 'var(--paper-00)',
        fontFamily: 'var(--font-display)',
        fontStyle: 'italic',
        fontSize: size * 0.7,
        lineHeight: 1,
        paddingBottom: 2,
      }}>M</span>
      <span style={{
        fontFamily: 'var(--font-display)',
        fontSize: size * 0.95,
        color: 'var(--ink-0)',
        letterSpacing: '-0.01em',
      }}>Mito</span>
    </div>
  );
}
