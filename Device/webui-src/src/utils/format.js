// format.js — display formatters. Single source of truth for how
// track durations / totals render across the UI so views stay
// focused on structure.

// Track duration → "m:ss" (e.g. 312_000 → "5:12"). Handles null /
// unknown cleanly by returning an em-dash.
export function fmtDuration(ms) {
  if (ms == null || !Number.isFinite(ms)) return '—';
  const total = Math.round(ms / 1000);
  const m = Math.floor(total / 60);
  const s = total % 60;
  return `${m}:${s.toString().padStart(2, '0')}`;
}

// Sum of a track array's durations → "12 min" or "1 hr 45 min".
// Tracks with unknown duration contribute 0. Returns the summed total
// formatted for a UI summary row, NOT "m:ss".
export function fmtTotalDuration(tracks) {
  if (!tracks || tracks.length === 0) return '—';
  let s = 0;
  for (const t of tracks) if (Number.isFinite(t?.duration_ms)) s += t.duration_ms;
  s = Math.round(s / 1000);
  if (s === 0) return '—';
  const hr  = Math.floor(s / 3600);
  const min = Math.round((s % 3600) / 60);
  return hr > 0 ? `${hr} hr ${min} min` : `${min} min`;
}

// Map our canonical resume_mode strings to the designer's three
// human-facing options. Keep the option list centralised so
// PlaylistDetail isn't the only place that knows the labels.
export const RESUME_MODES = [
  { value: 'playlist_start',
    label: 'Top of playlist',
    sub:   'Always starts from track 1' },
  { value: 'track_start',
    label: 'Top of last-played track',
    sub:   "Restart whatever was playing when you pulled the card" },
  { value: 'position',
    label: 'Pick up where you left off',
    sub:   'Exact position, to the second' },
];
