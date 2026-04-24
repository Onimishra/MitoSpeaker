// TrackMetadataDialog — modal for editing a single track's ID3
// metadata after upload. Fields: title, artist, album, track number,
// year. Blank strings clear the field server-side (PATCH semantics
// from api.c). Save calls api.patchTrack + refresh; Cancel closes
// without touching anything.

import { useEffect, useState } from 'react';
import { Button, Eyebrow, Icon } from './Primitives.jsx';
import { api, ApiError } from '../api.js';

export function TrackMetadataDialog({ track, onClose, onSaved }) {
  const [title,  setTitle]  = useState(track.title  ?? '');
  const [artist, setArtist] = useState(track.artist ?? '');
  const [album,  setAlbum]  = useState(track.album  ?? '');
  const [tn,     setTn]     = useState(track.track_number != null ? String(track.track_number) : '');
  const [year,   setYear]   = useState(track.year != null ? String(track.year) : '');
  const [saving, setSaving] = useState(false);
  const [error,  setError]  = useState(null);

  useEffect(() => {
    function onKey(e) { if (e.key === 'Escape' && !saving) onClose(); }
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [onClose, saving]);

  async function save() {
    setSaving(true);
    setError(null);
    // Server: empty string clears, integer 0/negative treated as "clear"
    // per the PATCH semantics. We send trimmed values; empty input →
    // empty string so the user can explicitly clear a tag.
    const patch = {
      title:        title.trim(),
      artist:       artist.trim(),
      album:        album.trim(),
      track_number: parseIntOrZero(tn),
      year:         parseIntOrZero(year),
    };
    try {
      await api.patchTrack(track.id, patch);
      await onSaved?.();
      onClose();
    } catch (e) {
      const msg = e instanceof ApiError
        ? (e.body?.error || `HTTP ${e.status}`)
        : (e.message || 'save failed');
      setError(msg);
      setSaving(false);
    }
  }

  return (
    <div onClick={saving ? undefined : onClose} style={{
      position: 'fixed', inset: 0,
      background: 'rgba(30, 26, 22, 0.45)',
      zIndex: 100,
      display: 'flex', alignItems: 'center', justifyContent: 'center',
      padding: 16,
    }}>
      <div onClick={e => e.stopPropagation()} className="metadata-dialog" style={{
        background: 'var(--paper-00)',
        border: '1.5px solid var(--ink-0)',
        borderRadius: 6,
        boxShadow: '6px 6px 0 var(--ink-0)',
        width: '100%', maxWidth: 480,
        display: 'flex', flexDirection: 'column',
        overflow: 'hidden',
      }}>
        <div style={{
          padding: '18px 22px 14px',
          borderBottom: '1px solid var(--border)',
          background: 'var(--paper-1)',
        }}>
          <Eyebrow>Edit track</Eyebrow>
          <h3 style={{
            margin: '6px 0 0',
            fontFamily: 'var(--font-display)',
            fontSize: 20, letterSpacing: '-0.01em',
            overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
          }}>{track.title || <em style={{ color: 'var(--fg-muted)' }}>Untitled</em>}</h3>
        </div>

        <div style={{ padding: '18px 22px', display: 'flex', flexDirection: 'column', gap: 12 }}>
          <Field label="Title"  value={title}  onChange={setTitle}  autoFocus/>
          <Field label="Artist" value={artist} onChange={setArtist}/>
          <Field label="Album"  value={album}  onChange={setAlbum}/>
          <div style={{ display: 'grid', gridTemplateColumns: '1fr 1fr', gap: 12 }}>
            <Field label="Track #" value={tn}   onChange={setTn}   inputMode="numeric"/>
            <Field label="Year"    value={year} onChange={setYear} inputMode="numeric"/>
          </div>
          <p style={{
            margin: '4px 0 0',
            fontSize: 12, color: 'var(--fg-muted)', lineHeight: 1.5,
          }}>
            Leave a field blank to clear that tag. Saving writes the
            metadata back to the track on the device — the underlying
            MP3 file is not modified.
          </p>
          {error && (
            <div style={{
              marginTop: 4, padding: '8px 10px',
              border: '1px solid var(--danger)',
              color: 'var(--danger)', fontSize: 13,
              borderRadius: 3, display: 'flex', alignItems: 'center', gap: 8,
            }}>
              <Icon name="alert-circle" size={14}/> {error}
            </div>
          )}
        </div>

        <div style={{
          padding: '14px 22px',
          borderTop: '1px solid var(--border)',
          background: 'var(--paper-1)',
          display: 'flex', justifyContent: 'flex-end', gap: 8,
        }}>
          <Button size="sm" variant="ghost" onClick={onClose} disabled={saving}>Cancel</Button>
          <Button size="sm" variant="primary" onClick={save} disabled={saving}>
            {saving ? 'Saving…' : 'Save'}
          </Button>
        </div>
      </div>
    </div>
  );
}

function Field({ label, value, onChange, inputMode, autoFocus }) {
  return (
    <label style={{ display: 'block' }}>
      <span style={{
        display: 'block',
        fontFamily: 'var(--font-mono)', fontSize: 10,
        letterSpacing: '0.1em', textTransform: 'uppercase',
        color: 'var(--fg-subtle)', marginBottom: 4,
      }}>{label}</span>
      <input
        autoFocus={autoFocus}
        className="input"
        value={value}
        onChange={e => onChange(e.target.value)}
        inputMode={inputMode}
      />
    </label>
  );
}

function parseIntOrZero(s) {
  const n = parseInt(String(s).trim(), 10);
  return Number.isFinite(n) && n > 0 ? n : 0;
}
