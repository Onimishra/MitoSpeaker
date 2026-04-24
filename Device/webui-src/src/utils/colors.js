// colors.js — deterministic playlist color assignment.
//
// Our server doesn't persist a per-playlist color (see PLAN.md Phase
// 9 follow-ups). The design needs one for the sidebar dot, the NFC
// card face, and various accent surfaces. We derive a stable color
// from the playlist id so:
//   - The same playlist always gets the same color across loads.
//   - Two adjacent playlists rarely collide.
//   - New playlists pick the next-unused palette slot when possible.
//
// Simple approach: pick from a fixed palette keyed by `id % N`. Good
// enough for the typical "handful of playlists" case; when someone
// has 30+ playlists, some colors will repeat and that's fine.

const PALETTE = [
  'var(--vermilion-0)',  // #D94F2E — signature orange
  'var(--mustard-0)',    // #D4A036 — warm yellow
  'var(--ink-0)',        // #1A1613 — deep ink
  'var(--sage-0)',       // #6B7A4E — warm olive green
  '#7A5A3E',             //         — walnut brown
  '#4A5B5F',             //         — muted teal
  'var(--rust-0)',       // #7A2E1A — deep rust
];

export function playlistColor(playlist) {
  if (!playlist || playlist.id == null) return PALETTE[0];
  const n = Number(playlist.id);
  const i = Number.isFinite(n) ? ((n - 1) % PALETTE.length + PALETTE.length) % PALETTE.length : 0;
  return PALETTE[i];
}

// Occasionally a playlist should render with the "paper" card face
// (texture + ink text) instead of a solid color. Roughly every 6th
// playlist, deterministically, for visual variety in the grid.
export function playlistUsesPaper(playlist) {
  if (!playlist || playlist.id == null) return false;
  return (Number(playlist.id) % 6) === 0;
}
