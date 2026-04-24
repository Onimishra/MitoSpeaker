// CardsView — pair cards to playlists.
//
// Three stacked sections:
//   1. Pairing ribbon — reacts to card-slot state. No card → "waiting".
//      Unknown UID → "blank card, pick a playlist". Known UID → "already
//      paired with X, rebind or unpair".
//   2. Paired cards list — every UID in every playlist's cards[] array,
//      flattened. One row per card: UID + playlist + unpair button.
//   3. Unpaired playlists grid — playlists with zero cards bound.
//
// Adapted from the design handoff with our data: UIDs only (no short
// card-id vs long chip-id distinction), no lastRead / plays columns
// (server doesn't track them — PLAN.md Phase 9 follow-up).

import { Topbar } from '../components/Topbar.jsx';
import { Badge, Button, Eyebrow, Icon, NfcCard } from '../components/Primitives.jsx';
import { playlistColor, playlistUsesPaper } from '../utils/colors.js';
import { api } from '../api.js';

export function CardsView({ playlists, currentCard, refresh, onMenu }) {
  // Flatten all bindings: one row per card, not per playlist.
  const bindings = playlists.flatMap(p =>
    (p.cards || []).map(uid => ({ uid, playlist: p }))
  );

  const unpaired = playlists.filter(p => !p.cards || p.cards.length === 0);

  async function onAssign(uid, playlistId) {
    try {
      await api.bindCard(uid, playlistId);
      await refresh();
    } catch (e) { alertFail('bind card', e); }
  }
  async function onUnpair(uid) {
    try {
      await api.unbindCard(uid);
      await refresh();
    } catch (e) { alertFail('unpair card', e); }
  }

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Cards"
        title="Pair cards to playlists"
        subtitle={`${bindings.length} card${bindings.length === 1 ? '' : 's'} paired · ${unpaired.length} playlist${unpaired.length === 1 ? '' : 's'} without a card`}
      />
      <div style={{ padding: '28px 32px 80px' }}>
        <PairingRibbon
          currentCard={currentCard}
          playlists={playlists}
          onAssign={onAssign}
          onUnpair={onUnpair}
        />

        <section style={{ marginTop: 36 }}>
          <div style={{
            display: 'flex', alignItems: 'baseline', justifyContent: 'space-between',
            marginBottom: 16, gap: 20, flexWrap: 'wrap',
          }}>
            <div>
              <Eyebrow>Paired cards</Eyebrow>
              <h3 style={{ margin: '6px 0 0', fontSize: 22, fontFamily: 'var(--font-display)' }}>
                {bindings.length} card{bindings.length === 1 ? '' : 's'} in circulation
              </h3>
            </div>
            <span style={{
              fontFamily: 'var(--font-mono)', fontSize: 11,
              color: 'var(--fg-subtle)', letterSpacing: '0.08em', textTransform: 'uppercase',
            }}>
              Music card · NTAG213 / 215 / 216
            </span>
          </div>

          <div className="card cards-table" style={{ padding: 0, overflow: 'hidden' }}>
            <div className="cards-table__head" style={{
              display: 'grid',
              gridTemplateColumns: '1fr 1.4fr 40px',
              padding: '10px 18px',
              background: 'var(--paper-1)',
              borderBottom: '1px solid var(--border)',
              fontFamily: 'var(--font-mono)', fontSize: 11,
              letterSpacing: '0.1em', textTransform: 'uppercase',
              color: 'var(--fg-subtle)',
            }}>
              <span>Card UID</span>
              <span>Playlist</span>
              <span/>
            </div>
            {bindings.map(({ uid, playlist }) => {
              const isInSlot = currentCard?.uid === uid;
              return (
                <div key={uid} className="cards-table__row" style={{
                  display: 'grid',
                  gridTemplateColumns: '1fr 1.4fr 40px',
                  padding: '12px 18px',
                  borderBottom: '1px solid var(--border)',
                  alignItems: 'center',
                  background: isInSlot ? 'var(--paper-1)' : 'transparent',
                }}>
                  <span style={{
                    fontFamily: 'var(--font-mono)', fontSize: 13,
                    color: 'var(--fg)', letterSpacing: '0.04em',
                    display: 'flex', alignItems: 'center', gap: 10,
                  }}>
                    {uid}
                    {isInSlot && <Badge variant="accent" dot>In slot</Badge>}
                  </span>
                  <span style={{ display: 'flex', alignItems: 'center', gap: 10, minWidth: 0 }}>
                    <span style={{
                      width: 12, height: 12, background: playlistColor(playlist),
                      border: '1px solid var(--ink-0)', borderRadius: 2, flexShrink: 0,
                    }}/>
                    <span style={{
                      fontWeight: 500, overflow: 'hidden',
                      textOverflow: 'ellipsis', whiteSpace: 'nowrap',
                    }}>{playlist.name}</span>
                  </span>
                  <button
                    onClick={() => onUnpair(uid)}
                    title="Unpair"
                    style={{
                      border: 'none', background: 'transparent',
                      color: 'var(--fg-subtle)', cursor: 'pointer',
                      display: 'flex', alignItems: 'center', justifyContent: 'center',
                    }}><Icon name="x" size={14}/></button>
                </div>
              );
            })}
            {bindings.length === 0 && (
              <div style={{
                padding: '40px 18px', textAlign: 'center',
                color: 'var(--fg-subtle)', fontStyle: 'italic',
              }}>
                No cards paired yet. Slot a blank card to start.
              </div>
            )}
          </div>
        </section>

        {unpaired.length > 0 && (
          <section style={{ marginTop: 40 }}>
            <Eyebrow>Playlists waiting for a card</Eyebrow>
            <div className="cards-unpaired-grid" style={{
              marginTop: 14,
              display: 'grid', gridTemplateColumns: 'repeat(auto-fill, minmax(180px, 1fr))',
              gap: 20,
            }}>
              {unpaired.map(p => (
                <div key={p.id}>
                  <NfcCard
                    title={p.name}
                    meta="Needs a card"
                    color={playlistColor(p)}
                    paper={playlistUsesPaper(p)}
                  />
                  <div style={{
                    marginTop: 10,
                    fontFamily: 'var(--font-mono)', fontSize: 11,
                    color: 'var(--fg-subtle)',
                    letterSpacing: '0.06em', textTransform: 'uppercase',
                  }}>
                    {p.track_count ?? 0} track{p.track_count === 1 ? '' : 's'}
                  </div>
                </div>
              ))}
            </div>
          </section>
        )}
      </div>
    </div>
  );
}

// --------- pairing ribbon ------------------------------------------

function PairingRibbon({ currentCard, playlists, onAssign, onUnpair }) {
  const inSlot   = !!currentCard?.uid;
  const boundPl  = inSlot && currentCard.playlist_id
    ? playlists.find(p => p.id === currentCard.playlist_id)
    : null;

  if (!inSlot) return <EmptyRibbon/>;
  if (boundPl) return <BoundRibbon uid={currentCard.uid} boundPl={boundPl} playlists={playlists} onAssign={onAssign} onUnpair={onUnpair}/>;
  return <UnboundRibbon uid={currentCard.uid} playlists={playlists} onAssign={onAssign}/>;
}

function EmptyRibbon() {
  return (
    <div className="card card--ink pairing-ribbon" style={{
      padding: 28, display: 'flex', alignItems: 'center', gap: 24,
    }}>
      <div style={{
        width: 64, height: 88,
        border: '1.5px dashed var(--paper-00)',
        borderRadius: 4,
        flexShrink: 0,
        opacity: 0.5,
      }}/>
      <div style={{ flex: 1 }}>
        <div style={{
          fontFamily: 'var(--font-mono)', fontSize: 11,
          letterSpacing: '0.12em', textTransform: 'uppercase',
          color: 'var(--paper-3)',
        }}>Waiting for card</div>
        <div style={{
          fontFamily: 'var(--font-display)', fontSize: 26,
          color: 'var(--paper-00)', marginTop: 4,
          letterSpacing: '-0.01em',
        }}>
          Slot a card into the top of the speaker.
        </div>
        <div style={{ color: 'var(--paper-3)', marginTop: 6, fontSize: 14 }}>
          We'll read its UID and ask which playlist to put on it.
        </div>
      </div>
    </div>
  );
}

function UnboundRibbon({ uid, playlists, onAssign }) {
  return (
    <RibbonShell
      accent="mustard"
      eyebrowText="Unbound card"
      title={<>Card <UidMono>{uid}</UidMono> is blank.</>}
      sub="Pick a playlist below. The next time this card touches the speaker, that playlist plays."
      action={
        <AssignGrid playlists={playlists} onAssign={pid => onAssign(uid, pid)} label="Assign to…"/>
      }
    />
  );
}

function BoundRibbon({ uid, boundPl, playlists, onAssign, onUnpair }) {
  return (
    <RibbonShell
      accent="vermilion"
      eyebrowText="Card in slot"
      title={<>Card <UidMono>{uid}</UidMono> plays {boundPl.name}.</>}
      sub="Reassign it to a different playlist, or unpair the card entirely."
      action={
        <>
          <AssignGrid
            playlists={playlists.filter(p => p.id !== boundPl.id)}
            onAssign={pid => onAssign(uid, pid)}
            label="Reassign to…"
          />
          <div style={{ marginTop: 14 }}>
            <Button size="sm" variant="ghost" onClick={() => onUnpair(uid)} style={{ color: 'var(--danger)' }}>
              <Icon name="trash-2" size={14}/> Unpair this card
            </Button>
          </div>
        </>
      }
    />
  );
}

function RibbonShell({ accent, eyebrowText, title, sub, action }) {
  const paletteMap = {
    vermilion: {
      border: 'var(--vermilion-0)',
      shadow: '4px 4px 0 var(--vermilion-0)',
      background: 'var(--vermilion-3)',
      eyebrowColor: 'var(--vermilion-1)',
      face: 'var(--vermilion-0)',
    },
    mustard: {
      border: 'var(--mustard-0)',
      shadow: '4px 4px 0 var(--mustard-0)',
      background: 'var(--warning-tint)',
      eyebrowColor: 'var(--mustard-1)',
      face: 'var(--mustard-0)',
    },
  };
  const p = paletteMap[accent];
  return (
    <div className="card pairing-ribbon" style={{
      padding: 24,
      border: `1.5px solid ${p.border}`,
      boxShadow: p.shadow,
      background: p.background,
    }}>
      <div style={{ display: 'flex', alignItems: 'center', gap: 20, flexWrap: 'wrap' }}>
        <div style={{
          width: 56, height: 76,
          background: p.face,
          border: '1.5px solid var(--ink-0)',
          borderRadius: 4,
          boxShadow: '3px 3px 0 var(--ink-0)',
          flexShrink: 0,
          position: 'relative',
        }}>
          <span style={{
            position: 'absolute', inset: 6,
            border: '1px dashed rgba(251,247,238,0.55)',
            borderRadius: 2,
          }}/>
        </div>
        <div style={{ flex: 1, minWidth: 0 }}>
          <div style={{
            fontFamily: 'var(--font-mono)', fontSize: 11,
            letterSpacing: '0.12em', textTransform: 'uppercase',
            color: p.eyebrowColor,
          }}>{eyebrowText}</div>
          <div style={{
            fontFamily: 'var(--font-display)', fontSize: 26,
            color: 'var(--ink-0)', marginTop: 4,
            letterSpacing: '-0.01em',
            lineHeight: 1.2,
          }}>{title}</div>
          <div style={{ color: 'var(--fg-muted)', marginTop: 6, fontSize: 14 }}>{sub}</div>
        </div>
      </div>
      <div style={{ marginTop: 20, paddingTop: 18, borderTop: '1px dashed var(--ink-0)' }}>
        {action}
      </div>
    </div>
  );
}

function AssignGrid({ playlists, onAssign, label }) {
  if (playlists.length === 0) {
    return (
      <div style={{ fontSize: 14, color: 'var(--fg-muted)', fontStyle: 'italic' }}>
        No playlists to choose from. Create one in the Library tab first.
      </div>
    );
  }
  return (
    <>
      <div className="label" style={{ marginBottom: 12 }}>{label}</div>
      <div style={{
        display: 'grid',
        gridTemplateColumns: 'repeat(auto-fill, minmax(220px, 1fr))',
        gap: 10,
      }}>
        {playlists.map(p => (
          <button key={p.id}
            onClick={() => onAssign(p.id)}
            style={{
              display: 'flex', alignItems: 'center', gap: 12,
              padding: '10px 14px',
              background: 'var(--paper-00)',
              border: '1px solid var(--ink-0)',
              borderRadius: 4,
              cursor: 'pointer',
              textAlign: 'left',
            }}>
            <span style={{
              width: 14, height: 14, background: playlistColor(p),
              border: '1px solid var(--ink-0)', borderRadius: 2, flexShrink: 0,
            }}/>
            <span style={{
              flex: 1, fontWeight: 500, fontSize: 14,
              overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
            }}>{p.name}</span>
            <span style={{
              fontFamily: 'var(--font-mono)', fontSize: 11,
              color: 'var(--fg-subtle)',
            }}>{p.track_count ?? 0}</span>
          </button>
        ))}
      </div>
    </>
  );
}

function UidMono({ children }) {
  return (
    <span style={{ fontFamily: 'var(--font-mono)', fontSize: 18 }}>
      {children}
    </span>
  );
}

function alertFail(label, e) {
  console.error(`[CardsView] ${label} failed`, e);
  alert(`Could not ${label}. Check the console for details.`);
}
