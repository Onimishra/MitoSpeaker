// Farewell — shown after POST /api/exit fires.
//
// Once the device receives the exit request it tears down the AP
// within a second or two, which kills the socket and leaves the
// browser tab pointed at an unreachable IP. Any further calls from
// the SPA will time out. Rather than silently freeze, we replace
// the whole app with a terminal "you can close this" screen so the
// owner knows the handoff is complete.
//
// We enter this state optimistically the moment exit() is called —
// success and "socket died mid-response" are indistinguishable from
// the SPA's side and both mean "AP is going away".

import { Eyebrow, Logo } from '../components/Primitives.jsx';

export function Farewell() {
  return (
    <div style={{
      minHeight: '100vh',
      display: 'flex', alignItems: 'center', justifyContent: 'center',
      padding: '40px 24px',
      background: 'var(--paper-0)',
      position: 'relative',
      overflow: 'hidden',
    }}>
      <div style={{
        position: 'absolute', inset: 0, pointerEvents: 'none',
        backgroundImage: 'radial-gradient(circle at center, var(--ink-0) 1.2px, transparent 1.6px)',
        backgroundSize: '22px 22px',
        opacity: 0.04,
      }}/>

      <div style={{
        position: 'relative',
        width: '100%', maxWidth: 520,
        background: 'var(--paper-00)',
        border: '1.5px solid var(--ink-0)',
        boxShadow: '6px 6px 0 var(--ink-0)',
        borderRadius: 6,
        padding: '36px 32px',
        textAlign: 'center',
      }}>
        <div style={{ display: 'flex', justifyContent: 'center', marginBottom: 24 }}>
          <Logo size={28}/>
        </div>

        <Eyebrow>Signed off</Eyebrow>
        <h1 style={{
          margin: '8px 0 16px',
          fontFamily: 'var(--font-display)',
          fontSize: 32, lineHeight: 1.1,
          letterSpacing: '-0.015em',
        }}>You can close this tab.</h1>
        <p style={{
          margin: '0 auto',
          maxWidth: 400,
          fontSize: 15, color: 'var(--fg-muted)', lineHeight: 1.6,
        }}>
          Mito has left management mode and turned its WiFi off, so
          this page can't reach the device any more. Slot a card
          into Mito whenever you're ready to listen.
        </p>
        <p style={{
          margin: '22px 0 0',
          fontFamily: 'var(--font-mono)', fontSize: 11,
          color: 'var(--fg-subtle)',
          letterSpacing: '0.08em', textTransform: 'uppercase',
        }}>
          Hold prev + next for 5 s to open this page again
        </p>
      </div>
    </div>
  );
}
