// SettingsView — the two settings the firmware exposes today
// (LED brightness + idle shutdown timeout) + exit action.
//
// Changes are optimistic-then-persisted: the slider / select moves
// to the new value locally, and we PATCH /api/settings in the
// background. If the PATCH fails, we roll back to the last known
// server value and show a toast. Debounced on the slider so we
// don't fire a PATCH per pixel of drag.

import { useEffect, useRef, useState } from 'react';
import { Topbar } from '../components/Topbar.jsx';
import { Button, Eyebrow, Icon } from '../components/Primitives.jsx';
import { api, ApiError } from '../api.js';

// Idle-timeout choices. 0 = disabled.
const IDLE_CHOICES = [
  { value: 60,    label: '1 minute' },
  { value: 300,   label: '5 minutes' },
  { value: 900,   label: '15 minutes' },
  { value: 1800,  label: '30 minutes' },
  { value: 3600,  label: '1 hour' },
  { value: 0,     label: 'Never' },
];

const LED_DEBOUNCE_MS = 300;
const VOL_DEBOUNCE_MS = 300;

export function SettingsView({ onMenu, onExited }) {
  const [status,  setStatus]  = useState('loading'); // loading | ready | error
  const [error,   setError]   = useState(null);
  const [serverS, setServerS] = useState(null);      // last known server state
  const [led,     setLed]     = useState(100);
  const [volMax,  setVolMax]  = useState(100);
  const [idle,    setIdle]    = useState(300);
  const [savingKey, setSavingKey] = useState(null);  // 'led' | 'vol' | 'idle' | null
  const ledTimer = useRef(null);
  const volTimer = useRef(null);

  // --- initial load ---
  useEffect(() => {
    let cancelled = false;
    (async () => {
      try {
        const s = await api.getSettings();
        if (cancelled) return;
        setServerS(s);
        setLed(s.led_brightness_pct);
        setVolMax(s.max_volume_pct ?? 100);
        setIdle(s.idle_timeout_sec);
        setStatus('ready');
      } catch (e) {
        if (cancelled) return;
        setError(e instanceof ApiError ? `API error ${e.status}` : 'Could not reach device');
        setStatus('error');
      }
    })();
    return () => { cancelled = true; };
  }, []);

  // --- LED: debounce so dragging the slider doesn't flood the server ---
  function onLedChange(nextPct) {
    setLed(nextPct);
    if (ledTimer.current) clearTimeout(ledTimer.current);
    ledTimer.current = setTimeout(() => commitLed(nextPct), LED_DEBOUNCE_MS);
  }
  async function commitLed(pct) {
    setSavingKey('led');
    try {
      await api.patchSettings({ led_brightness_pct: pct });
      setServerS(s => s ? { ...s, led_brightness_pct: pct } : s);
    } catch (e) {
      console.error('led patch failed', e);
      setLed(serverS?.led_brightness_pct ?? 100);
      alert('Could not save LED brightness. Check the console.');
    } finally {
      setSavingKey(k => k === 'led' ? null : k);
    }
  }

  // --- Max volume: same debounced pattern as LED ---
  function onVolMaxChange(nextPct) {
    setVolMax(nextPct);
    if (volTimer.current) clearTimeout(volTimer.current);
    volTimer.current = setTimeout(() => commitVolMax(nextPct), VOL_DEBOUNCE_MS);
  }
  async function commitVolMax(pct) {
    setSavingKey('vol');
    try {
      await api.patchSettings({ max_volume_pct: pct });
      setServerS(s => s ? { ...s, max_volume_pct: pct } : s);
    } catch (e) {
      console.error('max volume patch failed', e);
      setVolMax(serverS?.max_volume_pct ?? 100);
      alert('Could not save max volume. Check the console.');
    } finally {
      setSavingKey(k => k === 'vol' ? null : k);
    }
  }

  // --- Idle timeout: commits immediately on change ---
  async function onIdleChange(seconds) {
    const prev = idle;
    setIdle(seconds);
    setSavingKey('idle');
    try {
      await api.patchSettings({ idle_timeout_sec: seconds });
      setServerS(s => s ? { ...s, idle_timeout_sec: seconds } : s);
    } catch (e) {
      console.error('idle patch failed', e);
      setIdle(prev);
      alert('Could not save idle timeout. Check the console.');
    } finally {
      setSavingKey(k => k === 'idle' ? null : k);
    }
  }

  async function exit() {
    if (!confirm('Exit management mode? The device returns to idle and this page stops responding.')) return;
    try {
      await api.exit();
    } catch (e) {
      // Expected on real device — the socket often dies mid-response
      // as the AP tears down. Dev mock: silent.
      console.log('exit:', e);
    }
    // Whether the request 204'd or the socket died mid-response, the
    // AP is on its way down. Hand off to the farewell screen.
    onExited?.();
  }

  if (status === 'loading') {
    return <>
      <Topbar onMenu={onMenu} eyebrow="Settings" title="Device"/>
      <div style={{ padding: 32, color: 'var(--fg-muted)' }}>Loading…</div>
    </>;
  }
  if (status === 'error') {
    return <>
      <Topbar onMenu={onMenu} eyebrow="Settings" title="Device"/>
      <div style={{ padding: 32 }}>
        <div className="card card--raised" style={{ borderColor: 'var(--danger)', maxWidth: 480 }}>
          <span className="label" style={{ color: 'var(--danger)' }}>Error</span>
          <p style={{ margin: '8px 0 0' }}>{error}</p>
        </div>
      </div>
    </>;
  }

  return (
    <>
      <Topbar
        onMenu={onMenu}
        eyebrow="Settings"
        title="Device"
        subtitle="Saved to the Mito itself — survives reboot."
      />
      <div style={{ padding: '28px 32px 80px', maxWidth: 640, display: 'grid', gap: 20 }}>
        <SettingCard
          title="LED brightness"
          sub="Cap on the ring's maximum brightness. Lower values are gentler at night."
          saving={savingKey === 'led'}
        >
          <VolumeSlider value={led} onChange={onLedChange}/>
        </SettingCard>

        <SettingCard
          title="Max volume"
          sub="Hard ceiling on how high the encoder can push playback volume. If the current level is above the new cap, it drops down immediately."
          saving={savingKey === 'vol'}
        >
          <VolumeSlider value={volMax} onChange={onVolMaxChange} min={10}/>
        </SettingCard>

        <SettingCard
          title="Idle shutdown"
          sub="How long the device sits idle before it powers itself down. 'Never' disables the watchdog entirely — device stays on until you unplug or hold the encoder."
          saving={savingKey === 'idle'}
        >
          <IdleSelect value={idle} onChange={onIdleChange}/>
        </SettingCard>

        <SettingCard
          title="Exit management mode"
          sub="Tears down the Wi-Fi AP and returns the device to its idle state. This page stops responding the moment you click."
        >
          <Button variant="primary" onClick={exit}>
            <Icon name="arrow-right" size={14}/> Exit now
          </Button>
        </SettingCard>

        <AboutFooter/>
      </div>
    </>
  );
}

function SettingCard({ title, sub, saving, children }) {
  return (
    <div className="card card--raised">
      <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'baseline', gap: 14 }}>
        <h3 style={{ margin: 0, fontFamily: 'var(--font-display)', fontSize: 20 }}>{title}</h3>
        {saving && <span className="label" style={{ color: 'var(--vermilion-1)' }}>Saving…</span>}
      </div>
      <p style={{
        margin: '6px 0 16px', color: 'var(--fg-muted)', fontSize: 14, lineHeight: 1.55,
      }}>{sub}</p>
      {children}
    </div>
  );
}

function VolumeSlider({ value, onChange, min = 0 }) {
  return (
    <div style={{ display: 'flex', alignItems: 'center', gap: 14 }}>
      <input
        type="range"
        min={min} max={100} step={5}
        value={value}
        onChange={e => onChange(Number(e.target.value))}
        className="paper-slider"
        style={{
          flex: 1,
          appearance: 'none',
          height: 8,
          background: 'var(--paper-1)',
          border: '1px solid var(--ink-0)',
          borderRadius: 999,
          outline: 'none',
        }}
      />
      <span style={{
        minWidth: 48, textAlign: 'right',
        fontFamily: 'var(--font-mono)', fontSize: 13,
        color: 'var(--fg)',
      }}>{value}%</span>
    </div>
  );
}

function IdleSelect({ value, onChange }) {
  return (
    <select
      value={value}
      onChange={e => onChange(Number(e.target.value))}
      style={{
        width: '100%', padding: '10px 12px',
        border: '1.5px solid var(--ink-0)',
        background: 'var(--paper-00)',
        borderRadius: 3,
        fontFamily: 'var(--font-body)', fontSize: 14, color: 'var(--fg)',
        boxSizing: 'border-box',
        cursor: 'pointer',
      }}
    >
      {/* If the current server value doesn't match a preset, render
          it as a synthetic "Custom" option so the select doesn't
          surprise-reset the user's stored value. */}
      {!IDLE_CHOICES.find(c => c.value === value) && value != null && (
        <option value={value}>Custom · {value}s</option>
      )}
      {IDLE_CHOICES.map(c => (
        <option key={c.value} value={c.value}>{c.label}</option>
      ))}
    </select>
  );
}

function AboutFooter() {
  return (
    <div style={{
      marginTop: 20, paddingTop: 20,
      borderTop: '1px dashed var(--border)',
      fontFamily: 'var(--font-mono)', fontSize: 11,
      color: 'var(--fg-subtle)',
      letterSpacing: '0.08em',
      textTransform: 'uppercase',
      textAlign: 'center',
    }}>
      <div>Mito · Open hardware</div>
      <div style={{ marginTop: 4 }}>Served from 192.168.4.1</div>
    </div>
  );
}
