// UploadView — four-phase upload flow.
//
//   pick      → file input; selected files become "pending" draft tracks
//   review    → ID3 metadata pre-populated; user cleans up per-group +
//               per-track before committing. Non-MP3 inputs (e.g. iTunes
//               Plus .m4a) are transcoded to MP3 in the background here
//               — review is interactive immediately for ready files,
//               just gated on the Upload button until all transcodes
//               finish. ID3 tags are extracted from the source file
//               (jsmediatags handles MP4 atoms) BEFORE transcoding,
//               then preserved on the encoded MP3 — Web Audio's
//               decodeAudioData would otherwise strip them.
//   uploading → sequential POST /api/tracks per file, then PATCH per
//               file for metadata. Per-file status + overall progress.
//   complete  → three options: new playlist from these, add to existing,
//               or just land them in the library.
//
// Server side stays MP3-only — the firmware's audio actor uses a Helix
// MP3 decoder, no AAC. Browser-side transcoding lets us accept .m4a
// from iTunes purchases without shipping a second decoder on the
// device. Quality target: 192 kbps CBR (see utils/transcode.js).
//
// Server caps uploads at 50 MB per file. We enforce both extension +
// size client-side with clear messages so users don't wait out an
// upload to see a 400.

import { useEffect, useMemo, useRef, useState } from 'react';
import { Topbar } from '../components/Topbar.jsx';
import { Badge, Button, Eyebrow, Icon } from '../components/Primitives.jsx';
import { api, ApiError } from '../api.js';
import { extractId3 } from '../utils/id3.js';
import { fmtDuration } from '../utils/format.js';
import { playlistColor, playlistUsesPaper } from '../utils/colors.js';
import { transcodeToMp3, needsTranscode } from '../utils/transcode.js';

const MAX_FILE_MB       = 50;
const MAX_FILE_BYTES    = MAX_FILE_MB * 1024 * 1024;
const ACCEPTED_EXTS     = ['.mp3', '.m4a'];
const ACCEPTED_MIME     = 'audio/mpeg,audio/mp4,audio/x-m4a,.mp3,.m4a';
const ACCEPTED_HINT     = 'MP3 or M4A · up to 50 MB each';

export function UploadView({ refresh, navigate, onMenu, existingPlaylists }) {
  const [phase,  setPhase]  = useState('pick');    // pick | review | uploading | complete
  // Drafts shape:
  //   { tid, file, title, artist, album, track_number, year,
  //     status, id?, error?, progress?,
  //     transcode: null | { state: 'busy'|'failed', frac: 0..1, error?: string } }
  //   transcode === null means the file is ready (either MP3 to begin
  //   with, or transcoding finished). The Upload button is gated on
  //   every draft having transcode === null.
  const [drafts, setDrafts] = useState([]);
  const inputRef = useRef(null);

  // ---------- phase: pick ----------

  async function onFilesPicked(fileList) {
    const accepted = [];
    const rejected = [];
    for (const f of fileList) {
      const lower = f.name.toLowerCase();
      const okExt = ACCEPTED_EXTS.some(ext => lower.endsWith(ext));
      if (!okExt)                  { rejected.push({ f, reason: 'not an .mp3 or .m4a file' }); continue; }
      if (f.size > MAX_FILE_BYTES) { rejected.push({ f, reason: `over ${MAX_FILE_MB} MB` }); continue; }
      accepted.push(f);
    }
    if (rejected.length && accepted.length === 0) {
      alert(`Can't upload these:\n\n${rejected.map(r => `• ${r.f.name} — ${r.reason}`).join('\n')}`);
      return;
    }
    if (rejected.length) {
      const proceed = confirm(`Skipping ${rejected.length} file${rejected.length === 1 ? '' : 's'} that can't be uploaded:\n\n${rejected.map(r => `• ${r.f.name} — ${r.reason}`).join('\n')}\n\nContinue with the ${accepted.length} remaining?`);
      if (!proceed) return;
    }

    // Build drafts immediately and switch to review. Non-MP3 files
    // get marked transcode='busy' so the row shows a progress bar; the
    // background transcode loop kicks them through to ready.
    const bases = accepted.map((file, i) => ({
      tid:          i + 1,
      file,
      title:        file.name.replace(/\.[^.]+$/, ''),
      artist:       null,
      album:        null,
      track_number: null,
      year:         null,
      status:       'pending',
      progress:     0,
      transcode:    needsTranscode(file) ? { state: 'busy', frac: 0 } : null,
    }));
    setDrafts(bases);
    setPhase('review');

    // ID3 tags from the SOURCE file. jsmediatags handles MP4 atoms,
    // so this works for both .mp3 and .m4a. Crucially we read tags
    // BEFORE transcoding — Web Audio's decodeAudioData strips them.
    accepted.forEach((file, i) => {
      extractId3(file).then(tags => {
        setDrafts(ds => ds.map(d => d.tid === i + 1 ? { ...d, ...tags } : d));
      });
    });

    // Transcode non-MP3 files in series in the background. The user
    // can edit ID3 on already-ready rows while this runs.
    runBackgroundTranscoding(bases);
  }

  // Walk the drafts in tid order, transcoding any whose transcode
  // field is non-null. Series, not parallel: each encode pegs the
  // main thread for several seconds; concurrent encodes would just
  // queue and make per-file progress meaningless. Updates happen via
  // setDrafts so removing a draft mid-encode doesn't crash — we
  // tolerate the matching draft having vanished.
  async function runBackgroundTranscoding(initial) {
    for (const d of initial) {
      if (!d.transcode) continue;
      try {
        const result = await transcodeToMp3(d.file, (p) => {
          setDrafts(ds => ds.map(x => x.tid === d.tid && x.transcode
            ? { ...x, transcode: { ...x.transcode, frac: p.frac } }
            : x));
        });
        setDrafts(ds => ds.map(x => x.tid === d.tid
          ? { ...x, file: result, transcode: null }
          : x));
      } catch (e) {
        console.error('transcode failed', d.file.name, e);
        setDrafts(ds => ds.map(x => x.tid === d.tid && x.transcode
          ? {
              ...x,
              transcode: {
                state: 'failed', frac: 0,
                error: 'Could not convert this file. It may be DRM-protected or corrupt.',
              },
            }
          : x));
      }
    }
  }

  if (phase === 'pick') {
    return (
      <PickPhase
        onMenu={onMenu}
        inputRef={inputRef}
        onChoose={() => inputRef.current?.click()}
        onFiles={e => onFilesPicked(Array.from(e.target.files || []))}
        onDropFiles={(files) => onFilesPicked(files)}
        onCancel={() => navigate('library')}
      />
    );
  }

  // ---------- phase: review ----------

  function patchGroup(key, patch) {
    setDrafts(ds => ds.map(d => (groupKey(d) === key ? { ...d, ...patch } : d)));
  }
  function patchDraft(tid, patch) {
    setDrafts(ds => ds.map(d => (d.tid === tid ? { ...d, ...patch } : d)));
  }
  function removeDraft(tid) {
    setDrafts(ds => ds.filter(d => d.tid !== tid));
  }

  if (phase === 'review') {
    return (
      <ReviewPhase
        drafts={drafts}
        onMenu={onMenu}
        onBack={() => setPhase('pick')}
        onCommit={() => setPhase('uploading')}
        onGroupPatch={patchGroup}
        onTrackPatch={patchDraft}
        onRemoveTrack={removeDraft}
      />
    );
  }

  // ---------- phase: uploading ----------

  if (phase === 'uploading') {
    return (
      <UploadingPhase
        drafts={drafts}
        setDrafts={setDrafts}
        onDone={() => { refresh(); setPhase('complete'); }}
        onMenu={onMenu}
      />
    );
  }

  // ---------- phase: complete ----------

  return (
    <CompletePhase
      drafts={drafts}
      existingPlaylists={existingPlaylists || []}
      refresh={refresh}
      navigate={navigate}
      onMenu={onMenu}
      onStartOver={() => { setDrafts([]); setPhase('pick'); }}
    />
  );
}

/* ---------- Phase: pick ---------- */

function PickPhase({ onMenu, inputRef, onChoose, onFiles, onDropFiles, onCancel }) {
  // dragKind: null = no drag in progress
  //           'ok'      = supported audio file(s)
  //           'unknown' = file with empty/unrecognised MIME (browser
  //                       can't tell during dragover; we'll filter on
  //                       drop instead)
  //           'bad'     = explicitly unsupported MIME we recognise
  // dragLabel: short description shown when bad — e.g. "image/png"
  const [dragKind,  setDragKind]  = useState(null);
  const [dragLabel, setDragLabel] = useState('');

  // Drag-and-drop is window-level, not just the card — the user wants
  // to drop anywhere on the viewport while in the pick phase. Counter
  // pattern: dragenter on a child fires dragleave on the parent right
  // after, so we track depth instead of a boolean to avoid the
  // highlight flickering as the cursor moves across child elements.
  //
  // Type sniffing during dragover: browsers expose `dataTransfer.items`
  // with MIME types but NOT filenames or contents (security). So we
  // can early-warn on a clearly-wrong MIME (image, video, document)
  // but not on a wrong extension with an audio MIME, or on files with
  // empty MIME. The actual filter still runs on drop in onFilesPicked.
  useEffect(() => {
    let depth = 0;
    function classify(dt) {
      const items = dt?.items;
      if (!items || items.length === 0) return { kind: 'unknown', label: '' };
      let allOk = true;
      let firstBad = null;
      for (const it of items) {
        if (it.kind !== 'file') continue;
        const mime = (it.type || '').toLowerCase();
        const isOurAudio =
          mime === 'audio/mpeg' || mime === 'audio/mp4' || mime === 'audio/x-m4a';
        if (isOurAudio)            { continue; }
        if (mime === '')           { allOk = false; continue; }   // unknown — let drop decide
        // Recognised but not ours.
        allOk = false;
        if (!firstBad) firstBad = mime;
      }
      if (firstBad) return { kind: 'bad',     label: firstBad };
      if (allOk)    return { kind: 'ok',      label: '' };
      return            { kind: 'unknown', label: '' };
    }

    function onWinDragEnter(e) {
      if (!Array.from(e.dataTransfer?.types || []).includes('Files')) return;
      e.preventDefault();
      depth += 1;
      if (depth === 1) {
        const c = classify(e.dataTransfer);
        setDragKind(c.kind);
        setDragLabel(c.label);
      }
    }
    function onWinDragOver(e) {
      if (!Array.from(e.dataTransfer?.types || []).includes('Files')) return;
      e.preventDefault();
      // Hint the cursor: copy for accepted files, "no-drop" for ones
      // we already know we'll reject.
      e.dataTransfer.dropEffect = 'copy';
    }
    function onWinDragLeave(e) {
      e.preventDefault();
      depth = Math.max(0, depth - 1);
      if (depth === 0) { setDragKind(null); setDragLabel(''); }
    }
    function onWinDrop(e) {
      e.preventDefault();
      depth = 0;
      setDragKind(null); setDragLabel('');
      const files = Array.from(e.dataTransfer?.files || []);
      if (files.length) onDropFiles(files);
    }
    window.addEventListener('dragenter', onWinDragEnter);
    window.addEventListener('dragover',  onWinDragOver);
    window.addEventListener('dragleave', onWinDragLeave);
    window.addEventListener('drop',      onWinDrop);
    return () => {
      window.removeEventListener('dragenter', onWinDragEnter);
      window.removeEventListener('dragover',  onWinDragOver);
      window.removeEventListener('dragleave', onWinDragLeave);
      window.removeEventListener('drop',      onWinDrop);
    };
  }, [onDropFiles]);

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Upload"
        title="Add music to this Mito"
        subtitle={ACCEPTED_HINT}
        actions={<Button size="sm" variant="ghost" onClick={onCancel}>Cancel</Button>}
      />
      {dragKind && (
        <DragOverlay kind={dragKind} label={dragLabel}/>
      )}
      <div style={{ padding: '28px 20px 80px', display: 'flex', justifyContent: 'center' }}>
        <div
          style={{
            width: '100%', maxWidth: 520,
            background: 'var(--paper-00)',
            border: '1.5px solid var(--ink-0)',
            borderRadius: 6,
            boxShadow: '4px 4px 0 var(--ink-0)',
            padding: '44px 24px', textAlign: 'center',
          }}>
          <div style={{
            display: 'inline-flex', padding: 18,
            border: '1.5px solid var(--ink-0)', borderRadius: 4,
            background: 'var(--vermilion-0)', color: 'var(--paper-00)',
            boxShadow: '3px 3px 0 var(--ink-0)',
          }}><Icon name="music" size={28}/></div>
          <h3 style={{
            margin: '20px 0 6px', fontSize: 24,
            fontFamily: 'var(--font-display)', letterSpacing: '-0.01em',
          }}>Pick songs to upload.</h3>
          <p style={{ margin: '0 0 14px', color: 'var(--fg-muted)', fontSize: 15, lineHeight: 1.55 }}>
            Drop songs here, or click below to pick them. We'll read
            the artist, album, and title from each and let you clean
            them up before they land in your library.
          </p>
          <input
            ref={inputRef}
            type="file"
            accept={ACCEPTED_MIME}
            multiple
            style={{ display: 'none' }}
            onChange={onFiles}
          />
          <Button variant="primary" size="lg" onClick={onChoose}>
            <Icon name="music" size={16}/> Choose music
          </Button>
          <p style={{
            margin: '18px 0 0',
            fontFamily: 'var(--font-mono)', fontSize: 11,
            color: 'var(--fg-subtle)',
            letterSpacing: '0.08em', textTransform: 'uppercase',
          }}>
            MP3 or M4A · up to {MAX_FILE_MB} MB each
          </p>
          <div style={{
            marginTop: 24, paddingTop: 16,
            borderTop: '1px dashed var(--border)',
            fontSize: 12, color: 'var(--fg-muted)',
            lineHeight: 1.55, textAlign: 'left',
          }}>
            <strong style={{ color: 'var(--fg)' }}>From Apple Music or iTunes?</strong>{' '}
            Apple keeps those songs tucked away inside their apps.
            Right-click the song → <em>Show in Finder</em>, then drag
            the file from there.
          </div>
        </div>
      </div>
    </div>
  );
}

function DragOverlay({ kind, label }) {
  // Colour + headline + sub by drag classification. `bad` is for MIMEs
  // we recognise as not-ours (image, video, doc, …). `unknown` covers
  // empty-MIME drags (folders, files with no extension) where we'll
  // decide on drop.
  const isBad = kind === 'bad';
  const accent  = isBad ? 'var(--danger)' : 'var(--vermilion-0)';
  const tint    = isBad ? 'rgba(220, 70, 70, 0.18)' : 'rgba(217, 119, 87, 0.18)';
  const heading = kind === 'ok'      ? 'Drop to upload'
               : kind === 'bad'     ? "We don't support that"
               :                      'Drop to upload';
  const sub = kind === 'bad'
    ? `${label} files can't go on Mito. MP3 or M4A only.`
    : (kind === 'unknown' ? "We'll check the file once you drop it." : null);

  return (
    <div style={{
      position: 'fixed', inset: 0, zIndex: 200,
      pointerEvents: 'none',
      background: tint,
      border: `4px dashed ${accent}`,
      display: 'flex', alignItems: 'center', justifyContent: 'center',
      padding: 16,
    }}>
      <div style={{
        background: 'var(--paper-00)',
        border: `1.5px solid var(--ink-0)`,
        boxShadow: `5px 5px 0 var(--ink-0)`,
        borderRadius: 6,
        padding: '20px 28px',
        textAlign: 'center',
        maxWidth: 420,
      }}>
        <div style={{
          fontFamily: 'var(--font-display)', fontSize: 22,
          letterSpacing: '-0.01em',
          color: isBad ? 'var(--danger)' : 'var(--ink-0)',
        }}>{heading}</div>
        {sub && (
          <div style={{
            marginTop: 8,
            fontSize: 13, lineHeight: 1.5,
            color: 'var(--fg-muted)',
          }}>{sub}</div>
        )}
      </div>
    </div>
  );
}

/* ---------- Phase: review ---------- */

function ReviewPhase({ drafts, onMenu, onBack, onCommit, onGroupPatch, onTrackPatch, onRemoveTrack }) {
  const groups = useMemo(() => groupByArtistAlbum(drafts), [drafts]);
  const totalMB = (drafts.reduce((s, d) => s + d.file.size, 0) / 1024 / 1024).toFixed(1);

  // Block Upload while any file is still being transcoded. Failed
  // transcodes also block — the user has to remove the row before
  // committing. Counters drive the subtitle copy.
  const busy   = drafts.filter(d => d.transcode?.state === 'busy').length;
  const failed = drafts.filter(d => d.transcode?.state === 'failed').length;
  const blocked = busy > 0 || failed > 0;

  if (drafts.length === 0) {
    return (
      <div>
        <Topbar onMenu={onMenu} eyebrow="Upload" title="No files selected"/>
        <div style={{ padding: 28 }}>
          <Button onClick={onBack}>Pick files</Button>
        </div>
      </div>
    );
  }

  // Compose the subtitle: include transcoding status when relevant.
  let subtitle = `${drafts.length} song${drafts.length === 1 ? '' : 's'} · ${totalMB} MB · ${groups.length} group${groups.length === 1 ? '' : 's'}`;
  if (busy   > 0) subtitle += ` · converting ${busy} to MP3…`;
  if (failed > 0) subtitle += ` · ${failed} failed to convert`;

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Upload · step 2 of 2"
        title="Check what we read"
        subtitle={subtitle}
        actions={
          <>
            <Button size="sm" variant="ghost" onClick={onBack}>Back</Button>
            <Button size="sm" variant="primary" onClick={onCommit}
              {...(blocked ? { style: { opacity: 0.5, pointerEvents: 'none' } } : {})}
              title={
                busy   > 0 ? 'Wait for the conversion to finish' :
                failed > 0 ? 'Remove the failed conversions first' :
                undefined
              }
            >
              Upload to library <Icon name="arrow-right" size={14}/>
            </Button>
          </>
        }
      />
      <div style={{ padding: '24px 20px 80px', maxWidth: 960 }}>
        <div style={{ display: 'flex', flexDirection: 'column', gap: 16 }}>
          {groups.map(g => (
            <GroupCard
              key={g.key}
              group={g}
              onGroupPatch={(patch) => onGroupPatch(g.key, patch)}
              onTrackPatch={onTrackPatch}
              onRemoveTrack={onRemoveTrack}
            />
          ))}
        </div>
        <div style={{
          marginTop: 18, padding: '10px 14px',
          fontSize: 13, color: 'var(--fg-muted)', fontStyle: 'italic',
          borderLeft: '3px solid var(--vermilion-0)', background: 'var(--paper-1)',
        }}>
          Edits at the top of a group apply to every song in that group —
          great for fixing one typo across an album. Edits on a single row
          only change that song. Songs land in your track library; you can
          add them to any playlist afterwards.
        </div>
      </div>
    </div>
  );
}

function GroupCard({ group, onGroupPatch, onTrackPatch, onRemoveTrack }) {
  const { tracks, unknown } = group;
  return (
    <div style={{
      border: '1.5px solid var(--ink-0)', borderRadius: 4,
      overflow: 'hidden', background: 'var(--paper-00)',
    }}>
      <div style={{ padding: '14px 16px', background: 'var(--paper-1)', borderBottom: '1px solid var(--border)' }}>
        <div style={{
          display: 'flex', alignItems: 'center', justifyContent: 'space-between',
          gap: 10, marginBottom: 12,
        }}>
          <span className="label">
            {unknown ? 'No info found · ' : ''}{tracks.length} song{tracks.length === 1 ? '' : 's'}
          </span>
          {!unknown && group.album && (
            <span style={{
              fontFamily: 'var(--font-mono)', fontSize: 11,
              color: 'var(--fg-subtle)',
              letterSpacing: '0.06em', textTransform: 'uppercase',
            }}>Bulk edit</span>
          )}
        </div>
        <div className="upload-group-fields" style={{
          display: 'grid', gridTemplateColumns: '1fr 1fr auto', gap: 10,
        }}>
          <TagField label="Artist" value={group.artist || ''} placeholder={unknown ? 'Unknown' : 'Mixed'} onChange={(v) => onGroupPatch({ artist: v || null })}/>
          <TagField label="Album"  value={group.album || ''}  placeholder={unknown ? 'Unknown' : 'Mixed'} onChange={(v) => onGroupPatch({ album:  v || null })}/>
          <TagField label="Year"   value={group.year  || ''}  narrow placeholder={unknown ? '—' : ''}   onChange={(v) => onGroupPatch({ year:   parseIntOrNull(v) })}/>
        </div>
      </div>
      <div>
        {tracks.map((t, i) => (
          <TrackRow
            key={t.tid}
            track={t}
            isLast={i === tracks.length - 1}
            onTrackPatch={onTrackPatch}
            onRemoveTrack={onRemoveTrack}
          />
        ))}
      </div>
    </div>
  );
}

function TrackRow({ track: t, isLast, onTrackPatch, onRemoveTrack }) {
  // Three rendering modes:
  //   - transcoding busy   → progress bar replaces the title input
  //   - transcoding failed → red error block; only the remove button works
  //   - ready              → normal editable row
  const tc = t.transcode;
  const busy   = tc?.state === 'busy';
  const failed = tc?.state === 'failed';

  return (
    <div style={{
      display: 'grid', gridTemplateColumns: '38px 1fr 72px 28px',
      alignItems: 'center', gap: 10,
      padding: '10px 16px',
      borderBottom: isLast ? 'none' : '1px solid var(--border)',
      background: failed ? 'rgba(176, 60, 60, 0.05)' : undefined,
    }}>
      <input
        value={t.track_number ?? ''}
        onChange={e => onTrackPatch(t.tid, { track_number: parseIntOrNull(e.target.value) })}
        placeholder="#"
        disabled={busy || failed}
        style={trackInputStyle({ textAlign: 'center', opacity: (busy || failed) ? 0.5 : 1 })}
      />

      {busy ? (
        <div style={{ display: 'flex', flexDirection: 'column', gap: 4, minWidth: 0 }}>
          <span style={{
            fontSize: 13, fontWeight: 500,
            overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
            color: 'var(--fg-muted)',
          }}>{t.title || t.file.name}</span>
          <div style={{ display: 'flex', alignItems: 'center', gap: 8 }}>
            <div style={{
              flex: 1, height: 4,
              background: 'var(--paper-1)',
              border: '1px solid var(--border)',
              borderRadius: 2, overflow: 'hidden',
            }}>
              <div style={{
                width: `${Math.round((tc.frac || 0) * 100)}%`,
                height: '100%',
                background: 'var(--vermilion-0)',
                transition: 'width 120ms linear',
              }}/>
            </div>
            <span style={{
              fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--vermilion-1)',
              minWidth: 80, textAlign: 'right',
            }}>{Math.round((tc.frac || 0) * 100)}% — converting</span>
          </div>
        </div>
      ) : failed ? (
        <div style={{ minWidth: 0 }}>
          <span style={{
            fontSize: 13, fontWeight: 500, color: 'var(--danger)',
            overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
            display: 'block',
          }}>{t.file.name}</span>
          <span style={{
            fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--danger)',
          }}>{tc.error || 'Conversion failed — remove this track to continue'}</span>
        </div>
      ) : (
        <input
          value={t.title ?? ''}
          onChange={e => onTrackPatch(t.tid, { title: e.target.value })}
          placeholder={t.file.name}
          style={trackInputStyle({ fontWeight: 500 })}
        />
      )}

      <span style={{
        fontFamily: 'var(--font-mono)', fontSize: 12,
        color: 'var(--fg-muted)', textAlign: 'right',
      }}>{busy ? '…' : humanSize(t.file.size)}</span>

      <button onClick={() => onRemoveTrack(t.tid)} title="Remove" style={{
        border: 'none', background: 'transparent',
        color: failed ? 'var(--danger)' : 'var(--fg-subtle)', cursor: 'pointer',
        display: 'flex', alignItems: 'center', justifyContent: 'center',
        padding: 4,
      }}><Icon name="x" size={14}/></button>
    </div>
  );
}

/* ---------- Phase: uploading ---------- */

function UploadingPhase({ drafts, setDrafts, onDone, onMenu }) {
  const [failures, setFailures] = useState(0);
  const startedRef = useRef(false);
  // Snapshot the drafts at mount so runUploads captures the exact
  // set of files + their metadata as the user committed from the
  // review phase. Using a ref, not state, because we don't want a
  // re-render when we read it.
  const toUploadRef = useRef(drafts);

  useEffect(() => {
    if (startedRef.current) return;
    startedRef.current = true;
    runUploads(toUploadRef.current);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  async function runUploads(toUpload) {
    let fails = 0;
    for (const draft of toUpload) {
      const tid = draft.tid;

      // Mark this file as uploading. Pure state update — no side
      // effects in the updater.
      setDrafts(ds => ds.map(d => d.tid === tid
        ? { ...d, status: 'uploading', progress: 0 }
        : d));

      try {
        const created = await api.uploadTrackWithProgress(
          draft.file.name,
          draft.file,
          (frac) => setDrafts(ds => ds.map(d => d.tid === tid ? { ...d, progress: frac } : d)),
        );

        // Patch metadata. Send title always (fallback to filename
        // stem was already applied during the pick phase). Send the
        // rest only if set; `null` keeps fields clearable in the
        // server's semantics, but we never actively clear — we only
        // set or leave alone.
        const patch = { title: draft.title || null };
        if (draft.artist)            patch.artist       = draft.artist;
        if (draft.album)             patch.album        = draft.album;
        if (draft.track_number)      patch.track_number = draft.track_number;
        if (draft.year)              patch.year         = draft.year;
        try { await api.patchTrack(created.id, patch); }
        catch (e) {
          // Bytes uploaded, metadata patch failed — log, keep going.
          // User can edit metadata afterward from the Tracks tab.
          console.warn('metadata patch failed for', created.id, e);
        }

        setDrafts(ds => ds.map(d => d.tid === tid
          ? { ...d, status: 'done', id: created.id, progress: 1 }
          : d));
      } catch (e) {
        console.error('upload failed', draft.file.name, e);
        const msg = e instanceof ApiError ? (e.body?.error || `HTTP ${e.status}`) : 'upload error';
        setDrafts(ds => ds.map(d => d.tid === tid
          ? { ...d, status: 'failed', error: msg }
          : d));
        fails++;
      }
    }
    setFailures(fails);
    // Small delay so the user sees the final row flip to "done" before
    // we advance to the complete screen.
    setTimeout(onDone, 400);
  }

  const done  = drafts.filter(d => d.status === 'done').length;
  const total = drafts.length;
  const running = drafts.some(d => d.status === 'uploading');

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow={running ? 'Upload · in progress' : 'Upload · finishing'}
        title={`Uploading ${done}/${total}`}
        subtitle={failures ? `${failures} file${failures === 1 ? '' : 's'} failed` : 'Hold on, this takes a moment.'}
      />
      <div style={{ padding: '24px 20px 80px', maxWidth: 720 }}>
        <div className="card" style={{ padding: 0, overflow: 'hidden' }}>
          {drafts.map((d, i) => {
            const pct = Math.round((d.progress || 0) * 100);
            return (
              <div key={d.tid} style={{
                padding: '12px 16px',
                borderBottom: i === drafts.length - 1 ? 'none' : '1px solid var(--border)',
                display: 'grid', gridTemplateColumns: '22px 1fr auto',
                alignItems: 'center', gap: 12,
              }}>
                <Icon
                  name={d.status === 'done' ? 'check' : d.status === 'failed' ? 'alert-circle' : 'music'}
                  size={16}
                  style={d.status === 'failed' ? { color: 'var(--danger)' } : undefined}
                />
                <div style={{ minWidth: 0 }}>
                  <div style={{
                    fontSize: 14, fontWeight: 500,
                    color: d.status === 'pending' ? 'var(--fg-muted)' : 'var(--fg)',
                    overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
                  }}>{d.title || d.file.name}</div>
                  <div style={{ fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--fg-subtle)', marginTop: 2 }}>
                    {d.artist || 'Unknown'} · {humanSize(d.file.size)}
                    {d.error && <span style={{ color: 'var(--danger)', marginLeft: 8 }}>· {d.error}</span>}
                  </div>
                  {d.status === 'uploading' && (
                    <div style={{
                      marginTop: 6, height: 4, background: 'var(--paper-1)',
                      border: '1px solid var(--border)', borderRadius: 2, overflow: 'hidden',
                    }}>
                      <div style={{ width: pct + '%', height: '100%', background: 'var(--vermilion-0)', transition: 'width 120ms linear' }}/>
                    </div>
                  )}
                </div>
                {d.status === 'done'      && <Badge variant="success" dot>Done</Badge>}
                {d.status === 'uploading' && <span style={{ fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--vermilion-1)' }}>{pct}%</span>}
                {d.status === 'pending'   && <Badge>Queued</Badge>}
                {d.status === 'failed'    && <Badge variant="warn" dot>Failed</Badge>}
              </div>
            );
          })}
        </div>
      </div>
    </div>
  );
}

/* ---------- Phase: complete ---------- */

function CompletePhase({ drafts, existingPlaylists, refresh, navigate, onMenu, onStartOver }) {
  const uploaded   = drafts.filter(d => d.status === 'done');
  const newIds     = uploaded.map(d => d.id);
  const [mode, setMode]     = useState('choose');    // choose | new | existing
  const [name, setName]     = useState(() => suggestName(uploaded));
  const [pickedPid, setPickedPid] = useState(null);

  async function createPlaylistFromUpload() {
    const trimmed = name.trim();
    if (!trimmed) return;
    try {
      const pl = await api.createPlaylist({ name: trimmed });
      if (newIds.length) await api.setPlaylistTracks(pl.id, newIds);
      await refresh();
      navigate(`library/playlist/${pl.id}`);
    } catch (e) {
      console.error(e);
      alert(`Could not create playlist: ${e.message || e}`);
    }
  }

  async function addToExistingPlaylist() {
    if (!pickedPid || newIds.length === 0) return;
    try {
      const pl = await api.getPlaylist(pickedPid);
      const existing = new Set(pl.tracks);
      const next = [...pl.tracks];
      for (const id of newIds) if (!existing.has(id)) next.push(id);
      await api.setPlaylistTracks(pickedPid, next);
      await refresh();
      navigate(`library/playlist/${pickedPid}`);
    } catch (e) {
      console.error(e);
      alert(`Could not add tracks: ${e.message || e}`);
    }
  }

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Upload · complete"
        title={`${uploaded.length} track${uploaded.length === 1 ? '' : 's'} added to your library`}
        subtitle={uploaded.length === drafts.length ? "They're available to any playlist now." : `${drafts.length - uploaded.length} file${drafts.length - uploaded.length === 1 ? '' : 's'} failed — check the list above.`}
        actions={
          <>
            <Button size="sm" variant="ghost" onClick={onStartOver}>Upload more</Button>
            <Button size="sm" variant="ghost" onClick={() => navigate('library')}>Go to library</Button>
          </>
        }
      />
      <div style={{ padding: '28px 20px 80px', display: 'flex', justifyContent: 'center' }}>
        <div style={{ width: '100%', maxWidth: 560 }}>
          {mode === 'choose' && (
            <div style={{
              background: 'var(--paper-00)', border: '1.5px solid var(--ink-0)',
              borderRadius: 6, boxShadow: '4px 4px 0 var(--ink-0)',
              padding: '26px 24px',
            }}>
              <div style={{ display: 'flex', alignItems: 'center', gap: 12, marginBottom: 14 }}>
                <div style={{
                  width: 36, height: 36, borderRadius: 4,
                  background: 'var(--sage-0)', color: 'var(--paper-00)',
                  border: '1.5px solid var(--ink-0)',
                  display: 'flex', alignItems: 'center', justifyContent: 'center',
                  boxShadow: '2px 2px 0 var(--ink-0)', flexShrink: 0,
                }}>
                  <Icon name="check" size={18}/>
                </div>
                <div style={{ minWidth: 0 }}>
                  <div style={{ fontSize: 18, fontWeight: 600, fontFamily: 'var(--font-display)', letterSpacing: '-0.005em' }}>
                    Songs landed on the Mito.
                  </div>
                  <div style={{ fontSize: 13, color: 'var(--fg-muted)', marginTop: 2 }}>
                    Want to group them into a playlist now?
                  </div>
                </div>
              </div>

              <div style={{ display: 'grid', gap: 10, marginTop: 14 }}>
                <ActionRow
                  title={`Create a new playlist from these ${newIds.length}`}
                  sub="Pair it with a card later."
                  icon="plus"
                  accent="var(--vermilion-0)"
                  onClick={() => setMode('new')}
                  disabled={newIds.length === 0}
                />
                <ActionRow
                  title="Add them to an existing playlist"
                  sub={`You have ${existingPlaylists.length} playlist${existingPlaylists.length === 1 ? '' : 's'}.`}
                  icon="music"
                  accent="var(--mustard-0)"
                  onClick={() => setMode('existing')}
                  disabled={existingPlaylists.length === 0 || newIds.length === 0}
                />
                <ActionRow
                  title="Just leave them in the library"
                  sub="Add to a playlist later from the Tracks tab."
                  icon="check"
                  onClick={() => navigate('library')}
                />
              </div>
            </div>
          )}

          {mode === 'new' && (
            <div style={{
              background: 'var(--paper-00)', border: '1.5px solid var(--ink-0)',
              borderRadius: 6, boxShadow: '4px 4px 0 var(--ink-0)',
              padding: 24,
            }}>
              <Eyebrow>New playlist</Eyebrow>
              <h3 style={{ margin: '6px 0 16px', fontFamily: 'var(--font-display)', fontSize: 22, letterSpacing: '-0.01em' }}>
                Name your playlist
              </h3>
              <input
                autoFocus
                value={name}
                onChange={e => setName(e.target.value)}
                onKeyDown={e => { if (e.key === 'Enter') createPlaylistFromUpload(); }}
                className="input"
                placeholder="e.g. Sunday Morning"
              />
              <p style={{ fontSize: 13, color: 'var(--fg-muted)', margin: '12px 0 20px' }}>
                {newIds.length} track{newIds.length === 1 ? '' : 's'} will be added to this playlist in upload order.
              </p>
              <div style={{ display: 'flex', gap: 8, justifyContent: 'flex-end' }}>
                <Button size="sm" variant="ghost" onClick={() => setMode('choose')}>Back</Button>
                <Button size="sm" variant="primary"
                  onClick={createPlaylistFromUpload}
                  {...(name.trim() === '' ? { style: { opacity: 0.5, pointerEvents: 'none' } } : {})}
                >Create playlist</Button>
              </div>
            </div>
          )}

          {mode === 'existing' && (
            <div style={{
              background: 'var(--paper-00)', border: '1.5px solid var(--ink-0)',
              borderRadius: 6, boxShadow: '4px 4px 0 var(--ink-0)',
              padding: 0, overflow: 'hidden',
            }}>
              <div style={{ padding: '20px 24px 12px', borderBottom: '1px solid var(--border)' }}>
                <Eyebrow>Pick a playlist</Eyebrow>
                <h3 style={{ margin: '6px 0 0', fontFamily: 'var(--font-display)', fontSize: 22, letterSpacing: '-0.01em' }}>
                  Add these {newIds.length} track{newIds.length === 1 ? '' : 's'} to…
                </h3>
              </div>
              <div style={{ maxHeight: 320, overflowY: 'auto' }}>
                {existingPlaylists.map(p => (
                  <label key={p.id} style={{
                    display: 'flex', alignItems: 'center', gap: 12,
                    padding: '10px 24px', cursor: 'pointer',
                    borderBottom: '1px solid var(--border)',
                    background: pickedPid === p.id ? 'rgba(217, 119, 87, 0.08)' : 'transparent',
                  }}>
                    <input
                      type="radio"
                      name="pl"
                      checked={pickedPid === p.id}
                      onChange={() => setPickedPid(p.id)}
                      style={{ accentColor: 'var(--vermilion-0)' }}
                    />
                    <span style={{
                      width: 18, height: 18, borderRadius: 2,
                      background: playlistUsesPaper(p) ? 'var(--paper-1)' : playlistColor(p),
                      border: '1px solid var(--ink-0)', flexShrink: 0,
                    }}/>
                    <span style={{ flex: 1, minWidth: 0 }}>
                      <span style={{
                        fontSize: 14, fontWeight: 500, display: 'block',
                        overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
                      }}>{p.name}</span>
                      <span style={{ fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--fg-subtle)' }}>
                        {p.track_count ?? 0} track{p.track_count === 1 ? '' : 's'}
                      </span>
                    </span>
                  </label>
                ))}
              </div>
              <div style={{ padding: '14px 24px', display: 'flex', gap: 8, justifyContent: 'space-between', background: 'var(--paper-1)' }}>
                <Button size="sm" variant="ghost" onClick={() => setMode('choose')}>Back</Button>
                <Button size="sm" variant="primary"
                  onClick={addToExistingPlaylist}
                  {...(pickedPid ? {} : { style: { opacity: 0.5, pointerEvents: 'none' } })}
                >Add to playlist</Button>
              </div>
            </div>
          )}
        </div>
      </div>
    </div>
  );
}

/* ---------- helpers ---------- */

function TagField({ label, value, onChange, placeholder, narrow }) {
  return (
    <label style={{ display: 'block' }}>
      <span style={{
        display: 'block',
        fontFamily: 'var(--font-mono)', fontSize: 10,
        letterSpacing: '0.1em', textTransform: 'uppercase',
        color: 'var(--fg-subtle)', marginBottom: 3,
      }}>{label}</span>
      <input
        value={value}
        onChange={e => onChange(e.target.value)}
        placeholder={placeholder}
        style={{
          width: narrow ? 80 : '100%',
          padding: '7px 10px', border: '1px solid var(--ink-0)',
          background: 'var(--paper-00)', borderRadius: 3,
          fontFamily: 'var(--font-body)', fontSize: 14, color: 'var(--fg)',
          boxSizing: 'border-box',
        }}
      />
    </label>
  );
}

function trackInputStyle(extra) {
  return {
    border: '1px solid transparent', background: 'transparent',
    padding: '4px 6px', borderRadius: 2,
    fontFamily: 'var(--font-body)', fontSize: 14, color: 'var(--fg)',
    width: '100%', minWidth: 0, boxSizing: 'border-box', ...extra,
  };
}

function ActionRow({ title, sub, icon, accent, onClick, disabled }) {
  return (
    <button onClick={disabled ? undefined : onClick} style={{
      display: 'flex', alignItems: 'center', gap: 14,
      padding: '14px 16px', textAlign: 'left', width: '100%',
      border: '1px solid var(--border)', background: 'var(--paper-00)',
      borderRadius: 4, cursor: disabled ? 'not-allowed' : 'pointer',
      opacity: disabled ? 0.5 : 1,
    }}>
      <span style={{
        width: 34, height: 34, borderRadius: 3,
        background: accent || 'var(--paper-1)',
        color: accent ? 'var(--paper-00)' : 'var(--fg)',
        border: '1px solid var(--ink-0)',
        display: 'flex', alignItems: 'center', justifyContent: 'center', flexShrink: 0,
      }}>
        <Icon name={icon} size={16}/>
      </span>
      <span style={{ flex: 1, minWidth: 0 }}>
        <span style={{ display: 'block', fontSize: 15, fontWeight: 500 }}>{title}</span>
        <span style={{ display: 'block', fontSize: 12, color: 'var(--fg-muted)', marginTop: 2 }}>{sub}</span>
      </span>
      <Icon name="arrow-right" size={16}/>
    </button>
  );
}

function suggestName(tracks) {
  const albums = new Set(tracks.map(t => t.album).filter(Boolean));
  if (albums.size === 1) return [...albums][0];
  const artists = new Set(tracks.map(t => t.artist).filter(Boolean));
  if (artists.size === 1) return `${[...artists][0]} — mix`;
  return '';
}

function groupKey(t) {
  return (t.artist || '').trim().toLowerCase() + '\u0000' + (t.album || '').trim().toLowerCase();
}
function groupByArtistAlbum(tracks) {
  const map = new Map();
  for (const t of tracks) {
    const k = groupKey(t);
    if (!map.has(k)) map.set(k, { key: k, tracks: [] });
    map.get(k).tracks.push(t);
  }
  return [...map.values()].map(g => {
    const first = g.tracks[0];
    const sameArtist = g.tracks.every(t => t.artist === first.artist);
    const sameAlbum  = g.tracks.every(t => t.album  === first.album);
    const sameYear   = g.tracks.every(t => t.year   === first.year);
    return {
      ...g,
      artist:  sameArtist ? (first.artist ?? null) : null,
      album:   sameAlbum  ? (first.album  ?? null) : null,
      year:    sameYear   ? (first.year   ?? null) : null,
      unknown: !first.artist && !first.album,
    };
  });
}

function parseIntOrNull(s) {
  const n = parseInt(String(s).trim(), 10);
  return Number.isFinite(n) && n > 0 ? n : null;
}

function humanSize(bytes) {
  if (bytes < 1024) return `${bytes} B`;
  const mb = bytes / 1024 / 1024;
  if (mb < 10)   return `${mb.toFixed(1)} MB`;
  return `${Math.round(mb)} MB`;
}
