// mock-api.js — in-memory implementation of the device API for local
// dev.
//
// Used only when `import.meta.env.DEV` is true (see api.js). Vite's
// tree-shaker drops this module from production builds entirely.
//
// State lives at module scope, which means Vite HMR preserves it
// across hot updates but a hard page-reload resets to the seed. That
// matches the intent: iterating on UI code doesn't wipe your
// fixtures, but you can always ctrl-R for a clean slate.
//
// Endpoint shapes match what Device/src/webui/api.c produces — see
// that file for the real wire format and error semantics. This mock
// returns exactly the same JSON shapes (strings for `resume_mode`,
// `null` for unknown numeric fields, etc).

// ---------- Seed data ---------------------------------------------------

// A trimmed slice of the design handoff's jazz library. Enough albums
// + artists that the "group tracks by album, sort by artist" view has
// real structure to render. Keep track ids small + monotonic so the
// same ids survive HMR reloads.
//
// id scheme: track ids start at 1 and go up; playlist ids are short
// memorable slugs so they don't visually collide with track ids in
// the URL bar while you're debugging.

let _nextTrackId = 1;
const _track = (title, artist, album, year, track_number, duration_ms) => ({
  id: _nextTrackId++,
  title, artist, album, year, track_number, duration_ms,
  sample_rate: 44100,
  channels: 2,
});

let tracks = [
  // Miles Davis — Kind of Blue
  _track('So What',            'Miles Davis', 'Kind of Blue', 1959, 1,  562_000),
  _track('Freddie Freeloader', 'Miles Davis', 'Kind of Blue', 1959, 2,  586_000),
  _track('Blue in Green',      'Miles Davis', 'Kind of Blue', 1959, 3,  337_000),
  _track('All Blues',          'Miles Davis', 'Kind of Blue', 1959, 4,  693_000),
  _track('Flamenco Sketches',  'Miles Davis', 'Kind of Blue', 1959, 5,  566_000),
  // John Coltrane — Giant Steps
  _track('Giant Steps',   'John Coltrane', 'Giant Steps',    1960, 1, 286_000),
  _track('Cousin Mary',   'John Coltrane', 'Giant Steps',    1960, 2, 346_000),
  _track('Naima',         'John Coltrane', 'Giant Steps',    1960, 5, 262_000),
  _track('Mr. P.C.',      'John Coltrane', 'Giant Steps',    1960, 7, 418_000),
  // Dave Brubeck — Time Out
  _track('Take Five',                'Dave Brubeck', 'Time Out', 1959, 3, 324_000),
  _track('Blue Rondo à la Turk',     'Dave Brubeck', 'Time Out', 1959, 1, 404_000),
  // Pink Floyd — Dark Side (first three tracks)
  _track('Speak to Me',         'Pink Floyd', 'The Dark Side of the Moon', 1973, 1, 73_000),
  _track('Breathe (In the Air)','Pink Floyd', 'The Dark Side of the Moon', 1973, 2, 163_000),
  _track('On the Run',          'Pink Floyd', 'The Dark Side of the Moon', 1973, 3, 216_000),
  // One untagged track (just a path, no metadata) to exercise the null-fields UI
  { id: _nextTrackId++, title: null, artist: null, album: null, year: null, track_number: null,
    duration_ms: null, sample_rate: null, channels: null },
];

let _nextPlaylistId = 1;
let playlists = [
  { id: _nextPlaylistId++, name: 'Kind of Blue',
    tracks: [1, 2, 3, 4, 5],
    cards: ['04:A9:B2:1E'],
    config: { resume_mode: 'position', auto_advance: true } },
  { id: _nextPlaylistId++, name: 'Late Drive',
    tracks: [1, 6, 10, 12, 13, 14],
    cards: ['04:C2:21:8F', 'FF:FF:FF:FF'],
    config: { resume_mode: 'track_start', auto_advance: true } },
  { id: _nextPlaylistId++, name: 'Focus',
    tracks: [3, 5, 8],
    cards: [],
    config: { resume_mode: 'position', auto_advance: false } },
  { id: _nextPlaylistId++, name: 'Empty Shelf',
    tracks: [],
    cards: [],
    config: { resume_mode: 'playlist_start', auto_advance: true } },
];

// Currently-inserted card state. Flip with mock.setCard(uid) during
// development to exercise the "card detected" UX.
let currentCard = { uid: null, playlist_id: null };

// Device settings. Matches GET/PATCH /api/settings shape on the real
// server. `idle_timeout_sec: 0` means the idle watchdog is disabled.
let settings = {
  led_brightness_pct: 100,
  idle_timeout_sec:   300,
  max_volume_pct:     100,
};

// ---------- Simulated latency -----------------------------------------

// Tiny artificial delay so transitions / loading states are visible
// during dev. 0 means "flush immediately on next microtask" (still
// async-typed so code paths match the real fetch).
const FAKE_LATENCY_MS = 120;
const delay = () => new Promise(r => setTimeout(r, FAKE_LATENCY_MS));

// ---------- Helpers ---------------------------------------------------

function findPlaylist(id) {
  return playlists.find(p => p.id === Number(id));
}
function findTrack(id) {
  return tracks.find(t => t.id === Number(id));
}
function playlistSummary(p) {
  return {
    id: p.id,
    name: p.name,
    track_count: p.tracks.length,
    cards: [...p.cards],
  };
}
function playlistDetail(p) {
  return {
    id: p.id,
    name: p.name,
    tracks: [...p.tracks],
    cards: [...p.cards],
    config: { ...p.config },
  };
}
function stripCardFromAllPlaylists(uid) {
  for (const p of playlists) p.cards = p.cards.filter(u => u !== uid);
}

// Raised to the same shape as src/api.js ApiError so callers don't
// have to distinguish real vs mock failures.
class ApiError extends Error {
  constructor(status, body) {
    super(`API ${status}: ${body?.error || body || 'error'}`);
    this.status = status;
    this.body = body;
  }
}

// ---------- Public API --------------------------------------------

export async function listTracks() {
  await delay();
  return tracks.map(t => ({ ...t }));
}

export async function uploadTrack(filename, blob, metadata = null) {
  await delay();
  // Mock: a "track" is just a name; we don't keep the bytes.
  const byteSize = (blob instanceof Blob) ? blob.size
                 : (blob?.byteLength ?? 0);
  // Atomic metadata path (matches the real server): if the caller
  // provided `metadata`, apply it as part of the upload so the SPA
  // can skip the follow-up PATCH that used to fail independently
  // under heap pressure during large-album batches.
  const m = metadata || {};
  const newTrack = {
    id: _nextTrackId++,
    title:        m.title        || null,
    artist:       m.artist       || null,
    album:        m.album        || null,
    track_number: m.track_number || null,
    year:         m.year         || null,
    duration_ms: null, sample_rate: null, channels: null,
  };
  tracks = [...tracks, newTrack];
  // Echo shape matches the real POST response (id + metadata + bytes).
  return { ...newTrack, bytes: byteSize };
}

export async function patchTrack(id, metadata) {
  await delay();
  const t = findTrack(id);
  if (!t) throw new ApiError(404, { error: 'no such track' });

  // Same semantics as the real server:
  //   field omitted        → leave unchanged
  //   field === ""         → clear (set to null)
  //   numeric null/0       → clear
  //   value                → replace
  const setString = (k) => {
    if (metadata[k] === undefined) return;
    t[k] = metadata[k] === '' ? null : metadata[k];
  };
  const setNumber = (k) => {
    if (!(k in metadata)) return;
    const v = metadata[k];
    t[k] = (v == null || v === 0) ? null : Number(v);
  };
  setString('title');
  setString('artist');
  setString('album');
  setNumber('track_number');
  setNumber('year');
  return null;   // 204
}

export async function deleteTrack(id) {
  await delay();
  const t = findTrack(id);
  if (!t) throw new ApiError(404, { error: 'no such track' });
  tracks = tracks.filter(x => x.id !== t.id);
  // Don't cascade into playlists — matches server behaviour. Dangling
  // ids stay; playback skips them.
  return null;
}

// Playlists ------------------------------------------------------

export async function listPlaylists() {
  await delay();
  return playlists.map(playlistSummary);
}
export async function getPlaylist(id) {
  await delay();
  const p = findPlaylist(id);
  if (!p) throw new ApiError(404, { error: 'no such playlist' });
  return playlistDetail(p);
}
export async function createPlaylist({ name, config } = {}) {
  await delay();
  if (!name || !name.trim()) throw new ApiError(400, { error: 'name required' });
  const p = {
    id: _nextPlaylistId++,
    name: name.trim(),
    tracks: [],
    cards: [],
    config: {
      resume_mode:  config?.resume_mode ?? 'position',
      auto_advance: config?.auto_advance ?? true,
    },
  };
  playlists = [...playlists, p];
  return playlistDetail(p);
}
export async function patchPlaylist(id, patch) {
  await delay();
  const p = findPlaylist(id);
  if (!p) throw new ApiError(404, { error: 'no such playlist' });
  if (patch.name != null) p.name = patch.name;
  if (patch.config) {
    if (patch.config.resume_mode  !== undefined) p.config.resume_mode  = patch.config.resume_mode;
    if (patch.config.auto_advance !== undefined) p.config.auto_advance = !!patch.config.auto_advance;
  }
  return null;
}
export async function deletePlaylist(id) {
  await delay();
  const p = findPlaylist(id);
  if (!p) throw new ApiError(404, { error: 'no such playlist' });
  playlists = playlists.filter(x => x.id !== p.id);
  // Also detach card reference — same cascade behaviour as the server.
  if (currentCard.playlist_id === p.id) {
    currentCard = { ...currentCard, playlist_id: null };
  }
  return null;
}
export async function setPlaylistTracks(id, trackIds) {
  await delay();
  const p = findPlaylist(id);
  if (!p) throw new ApiError(404, { error: 'no such playlist' });
  p.tracks = trackIds.map(Number);
  return null;
}

// Cards ----------------------------------------------------------

export async function currentCardGet() {
  await delay();
  return { ...currentCard };
}
export async function bindCard(uid, playlistId) {
  await delay();
  const p = findPlaylist(playlistId);
  if (!p) throw new ApiError(404, { error: 'no such playlist' });
  // Server enforces one-card-one-playlist; mirror that.
  stripCardFromAllPlaylists(uid);
  p.cards.push(uid);
  if (currentCard.uid === uid) {
    currentCard = { ...currentCard, playlist_id: p.id };
  }
  return null;
}
export async function unbindCard(uid) {
  await delay();
  stripCardFromAllPlaylists(uid);
  if (currentCard.uid === uid) {
    currentCard = { ...currentCard, playlist_id: null };
  }
  return null;
}

// Settings -------------------------------------------------------

export async function getSettings() {
  await delay();
  return { ...settings };
}
export async function patchSettings(patch) {
  await delay();
  if (patch.led_brightness_pct != null) {
    const v = Number(patch.led_brightness_pct);
    if (v < 0 || v > 100) throw new ApiError(400, { error: 'led_brightness_pct must be 0..100' });
    settings.led_brightness_pct = v;
  }
  if (patch.idle_timeout_sec != null) {
    const v = Number(patch.idle_timeout_sec);
    if (v < 0 || v > 65535) throw new ApiError(400, { error: 'idle_timeout_sec must be 0..65535' });
    // Mirror the server clamp: 0 (disabled) or ≥10 seconds.
    settings.idle_timeout_sec = (v === 0) ? 0 : Math.max(10, v);
  }
  if (patch.max_volume_pct != null) {
    const v = Number(patch.max_volume_pct);
    if (v < 0 || v > 100) throw new ApiError(400, { error: 'max_volume_pct must be 0..100' });
    settings.max_volume_pct = v;
  }
  return null;
}

// Lifecycle ------------------------------------------------------

export async function exit() {
  await delay();
  // In dev: no-op. Real server tears down the AP.
  console.log('[mock-api] POST /api/exit — no-op in dev');
  return null;
}

// ---------- Dev-only hatches --------------------------------------

// Programmatic "the user slotted / pulled a card" for dev — wired to
// a dev toolbar in App.jsx so UI states that depend on card presence
// can be exercised without the physical hardware.
//
// Setting a UID that's bound to a playlist picks up that binding too;
// unknown UIDs show as "inserted but unbound".
export function setCard(uid) {
  if (!uid) { currentCard = { uid: null, playlist_id: null }; return; }
  const bound = playlists.find(p => p.cards.includes(uid));
  currentCard = { uid, playlist_id: bound ? bound.id : null };
}
