// Onboarding — three-step first-run walkthrough.
//
// Shown when the device is empty (no playlists, no tracks) and the
// user hasn't dismissed it before. Dismiss is persisted in
// localStorage so reopening /manage mid-setup doesn't re-show the
// intro once the owner has started adding content.
//
// Ported from the design handoff (mito-speaker/project/src/manage/
// Onboarding.jsx) — same copy, same illustrations, same pacing.

import { useState } from 'react';
import { Button, Eyebrow, Icon, Logo } from '../components/Primitives.jsx';

export function Onboarding({ onFinish }) {
  const [step, setStep] = useState(0);

  const steps = [
    {
      eyebrow: 'Step 01 · Hi there',
      title: "You're connected to Mito.",
      body: "This page is served by the speaker itself — not the internet. Whenever you want to change what's on your Mito, join the Mito-Setup WiFi and come back to 192.168.4.1.",
      illo: <IlloAntenna/>,
    },
    {
      eyebrow: 'Step 02 · Load your music',
      title: 'Upload some songs.',
      body: "Pick music from your phone or laptop. We'll read the artist and album from each song — you can tidy it up before it lands on Mito.",
      illo: <IlloFolder/>,
    },
    {
      eyebrow: 'Step 03 · Pair a card',
      title: 'Slot a blank card into Mito.',
      body: "Any blank music card works. We'll read its chip ID and ask which playlist to put on it. Once paired, that card is the playlist — slot it in, music plays.",
      illo: <IlloCard/>,
    },
  ];
  const s = steps[step];
  const last = step === steps.length - 1;

  return (
    <div className="onboarding-wrap" style={{
      minHeight: '100vh',
      display: 'flex', alignItems: 'center', justifyContent: 'center',
      padding: '40px 32px',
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

      <div className="onboarding-card" style={{
        position: 'relative',
        width: '100%', maxWidth: 880,
        background: 'var(--paper-00)',
        border: '1.5px solid var(--ink-0)',
        boxShadow: '6px 6px 0 var(--ink-0)',
        borderRadius: 6,
        padding: 0,
        overflow: 'hidden',
      }}>
        <div style={{
          padding: '14px 22px',
          borderBottom: '1px solid var(--border)',
          display: 'flex', alignItems: 'center', justifyContent: 'space-between',
          background: 'var(--paper-1)',
        }}>
          <Logo size={22}/>
          <span style={{
            fontFamily: 'var(--font-mono)', fontSize: 11,
            letterSpacing: '0.12em', textTransform: 'uppercase',
            color: 'var(--fg-subtle)',
          }}>First-run setup · {step + 1} / {steps.length}</span>
        </div>

        <div className="onboarding-split" style={{
          display: 'grid', gridTemplateColumns: '1fr 1fr',
          minHeight: 420,
        }}>
          <div style={{
            padding: '44px 40px',
            display: 'flex', flexDirection: 'column', justifyContent: 'center',
          }}>
            <Eyebrow>{s.eyebrow}</Eyebrow>
            <h1 style={{
              margin: '10px 0 18px',
              fontFamily: 'var(--font-display)',
              fontSize: 44, lineHeight: 1.05,
              letterSpacing: '-0.018em',
              textWrap: 'balance',
            }}>{s.title}</h1>
            <p style={{
              margin: 0,
              fontSize: 16, color: 'var(--fg-muted)',
              lineHeight: 1.6, maxWidth: 380,
            }}>{s.body}</p>
          </div>
          <div className="onboarding-illo" style={{
            borderLeft: '1px solid var(--border)',
            background: 'var(--paper-1)',
            display: 'flex', alignItems: 'center', justifyContent: 'center',
            padding: 32,
          }}>
            {s.illo}
          </div>
        </div>

        <div className="onboarding-footer" style={{
          padding: '14px 22px',
          borderTop: '1px solid var(--border)',
          display: 'flex', alignItems: 'center', justifyContent: 'space-between',
          gap: 12,
        }}>
          <div style={{ display: 'flex', gap: 6 }}>
            {steps.map((_, i) => (
              <span key={i} style={{
                width: i === step ? 22 : 8, height: 8,
                borderRadius: 2,
                background: i <= step ? 'var(--ink-0)' : 'var(--paper-1)',
                border: '1px solid var(--ink-0)',
                transition: 'width 180ms cubic-bezier(0.2, 0, 0, 1)',
              }}/>
            ))}
          </div>
          <div style={{ display: 'flex', gap: 10 }}>
            {step > 0 && (
              <Button size="sm" onClick={() => setStep(step - 1)}>
                <Icon name="arrow-left" size={14}/> Back
              </Button>
            )}
            <Button size="sm" variant="ghost" onClick={onFinish}>Skip</Button>
            <Button size="sm" variant="primary" onClick={() => last ? onFinish() : setStep(step + 1)}>
              {last ? 'Open Mito' : 'Next'} <Icon name="arrow-right" size={14}/>
            </Button>
          </div>
        </div>
      </div>
    </div>
  );
}

function IlloAntenna() {
  return (
    <svg viewBox="0 0 200 200" width="220" height="220" fill="none">
      <circle cx="100" cy="130" r="30" fill="var(--vermilion-0)" stroke="var(--ink-0)" strokeWidth="2"/>
      <rect x="96" y="40" width="8" height="70" fill="var(--ink-0)"/>
      <circle cx="100" cy="40" r="6" fill="var(--ink-0)"/>
      {[30, 50, 70].map((r, i) => (
        <path key={i}
          d={`M ${100 - r} 40 A ${r} ${r} 0 0 1 ${100 + r} 40`}
          stroke="var(--ink-0)" strokeWidth="1.5" fill="none"
          strokeDasharray={i === 0 ? '0' : '3 4'}
          opacity={1 - i * 0.25}
        />
      ))}
    </svg>
  );
}

function IlloFolder() {
  return (
    <svg viewBox="0 0 200 200" width="220" height="220" fill="none">
      <path d="M 30 70 L 80 70 L 95 60 L 170 60 L 170 150 L 30 150 Z"
        fill="var(--mustard-0)" stroke="var(--ink-0)" strokeWidth="2"/>
      <rect x="50" y="95" width="60" height="4" fill="var(--ink-0)" opacity="0.3"/>
      <rect x="50" y="108" width="90" height="4" fill="var(--ink-0)" opacity="0.3"/>
      <rect x="50" y="121" width="70" height="4" fill="var(--ink-0)" opacity="0.3"/>
      <circle cx="145" cy="45" r="10" fill="var(--vermilion-0)" stroke="var(--ink-0)" strokeWidth="2"/>
      <path d="M 145 40 L 145 50 M 140 45 L 150 45" stroke="var(--paper-00)" strokeWidth="2" strokeLinecap="round"/>
    </svg>
  );
}

function IlloCard() {
  return (
    <svg viewBox="0 0 200 200" width="220" height="220" fill="none">
      <rect x="50" y="30" width="100" height="140" rx="4"
        fill="var(--vermilion-0)" stroke="var(--ink-0)" strokeWidth="2"
        transform="rotate(-6 100 100)"/>
      <rect x="60" y="40" width="80" height="120" rx="2"
        fill="none" stroke="var(--paper-00)" strokeWidth="1" strokeDasharray="3 4"
        transform="rotate(-6 100 100)"/>
      <circle cx="100" cy="100" r="14" fill="var(--paper-00)" stroke="var(--ink-0)" strokeWidth="1.5"
        transform="rotate(-6 100 100)"/>
      <circle cx="100" cy="100" r="5" fill="var(--ink-0)"
        transform="rotate(-6 100 100)"/>
    </svg>
  );
}
