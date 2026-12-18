# What ReaCollab synchronizes, and what it does not

This page lists every part of a REAPER project and whether ReaCollab shares it with the other
participants of a session (state of M8). Each entry is in one of four groups:

- **Shared:** everyone gets the change.
- **Local by design:** each person keeps their own value, because sharing it would get in the
  way (view, selection) or because it belongs to one machine (audio hardware).
- **Not synchronized yet:** could be shared, but ReaCollab does not do it yet.
- **Cannot be synchronized:** it is outside the project, or sharing it is not allowed.

Entries marked *(verify)* are expected to behave as described but have not been checked in
REAPER itself yet (see the "Verify in REAPER" lists in [ARCHITECTURE.md](../ARCHITECTURE.md)).

How it works, in short: ReaCollab shares a project as a set of objects: each track, the master
track, the track list (order and folders), the tempo map and the markers. In addition, rendered
audio is shared (M8). A track is shared as its whole state chunk (`GetTrackStateChunk`),
minus a list of local fields (see [ARCHITECTURE.md §5.2](../ARCHITECTURE.md)). So everything
REAPER stores inside a track is shared unless it is listed below as local. Settings that REAPER
stores for the project as a whole are not part of any object and are **not** shared.

## Tracks

| Part | Status | Notes |
|---|---|---|
| Name, color, icon, lock state | Shared | The track icon is a file path: it is shared as written and only shows where that file exists. Track notes: *(verify)* whether REAPER keeps them in the track state. |
| Volume, pan, pan mode and pan law of the track, width, phase, mute, solo, channel count, master send | Shared | With remote rendering, the mute of a track is kept on its proxy track (see below). |
| Track automation mode (trim/read/touch/latch/write) | Shared | Setting a track to a write mode sets it for everyone. |
| Envelopes: points, shapes, active/armed/visible, automation items | Shared | Lane height and point selection are local. Pooled automation items: see [Not synchronized yet](#not-synchronized-yet). |
| FX chain, input FX (`FXCHAIN_REC`), FX containers | Shared | With every parameter, bypass/offline state, wet, parameter modulation and the plug-in's own state. |
| FX window position, open/floating/docked state, last selected FX | Local by design | |
| Sends and receives between tracks | Shared | Source tracks are mapped by GUID, so reordering tracks keeps them. A send from a track the receiver does not have is dropped. |
| Hardware outputs (`HWOUT`), MIDI hardware output (`MIDIOUT`) | Local by design | Devices differ per machine. |
| Record arm, record input, monitoring, record mode (`REC`) | Local by design | Each person records on their own inputs. |
| MIDI input quantize (`INQ`), performance flags (`PERF`), free item positioning, fixed lanes | Shared | |
| Track height, selection, folder collapsed state | Local by design | |
| Visibility in the TCP and mixer (`SHOWINMIX`), layouts | Shared | Hiding a track (e.g. in the Track Manager) hides it for everyone. |
| Folder structure (folder depth) and track order | Shared | Through the `tracklist` object. |
| Track group membership (flags in the track) | Shared | Group names and group settings are project settings and are not shared. |
| Frozen tracks | Shared | The frozen audio is media and is transferred like other audio. |
| Extension data stored on the track (`P_EXT`) | Shared | Except ReaCollab's own keys. |

## Items, takes and media

| Part | Status | Notes |
|---|---|---|
| Items: position, length, fades, volume, mute, lock, loop, snap offset, notes, color, timebase | Shared | |
| Takes: active take, take volume/pan/pitch/playrate, take FX, take envelopes, stretch markers, take markers | Shared | |
| MIDI items: notes, CC, sysex, text events, MIDI editor settings stored in the item | Shared | Pooled MIDI items on several tracks: *(verify)* that every instance carries its data. |
| Audio, video and image files used by items | Shared | Transferred by content (SHA-256) into each person's media folder; the host keeps using their own files. Until a file has arrived its items show as offline. |
| Files that do not exist on the sender's machine | Not shared | The path stays as it is; the item is offline for the others too. |
| Recordings and newly imported files | Shared | Uploaded after recording stops (not while recording). |
| Subprojects (`.rpp` items) | Partly | The `.rpp` file is transferred, the media it uses is not. |
| Peak files (`.reapeaks`) | Local by design | REAPER builds them on each machine. |
| Item and take selection | Local by design | Razor edits: *(verify)* that REAPER keeps them out of the track state. |

## Plug-ins

| Part | Status | Notes |
|---|---|---|
| Plug-in state (settings, presets loaded into the plug-in) | Shared | As part of the track. Some plug-ins rewrite their state when their window opens; that is sent as a normal change. |
| The plug-in itself (binaries, bundles) | Only on request | **ReaCollab: Show plugins** → Ask; the owner decides; never automatic. Only for the same operating system and processor (JSFX everywhere). |
| Plug-in licenses, copy protection, activations | Cannot be synchronized | Every machine needs its own license. ReaCollab never transfers or bypasses licenses. |
| Files a plug-in loads by path (samples, impulse responses) | Only when registered | Per FX in **Plugin files**. Works for ReaSamplOmatic5000 and VST/VST3/CLAP plug-ins that store the path as text or JUCE XML. Not for compressed or encrypted states, JSFX, AU, DX, LV2, or FX inside containers. |
| Sample libraries and content installed with a plug-in (e.g. instrument libraries) | Not shared | Each person installs them. Remote rendering covers the sound if someone has them. |
| User preset libraries, FX chain files, track templates in REAPER's resource folder | Not shared | Outside the project. |
| Plug-ins someone does not have | Rendered audio | Someone who has them renders the track; the others hear it on a local `[rendered]` track (see below). |

## Master track

| Part | Status | Notes |
|---|---|---|
| Master volume, pan, mute, FX chain, envelopes, channel count | Shared | *(verify)* that `GetTrackStateChunk` on the master includes its FX chain and envelopes. |
| Master hardware outputs, master record settings | Local by design | |
| Master playrate and its envelope | Not synchronized yet | Project setting. |

## Tempo, time signature and markers

| Part | Status | Notes |
|---|---|---|
| Project tempo (BPM) | Shared | Through the `tempo` object. |
| Tempo/time signature markers: position, BPM, time signature, linear or square shape | Shared | |
| Other properties of tempo envelope points (e.g. curve tension) and the tempo envelope's settings | Not synchronized yet | Only what the tempo marker API offers is shared. |
| Base time signature of the project (Project Settings, without markers) | Not synchronized yet | REAPER's API has no setter for it. Workaround: put a time signature marker at the start. |
| Markers and regions: number, position, end, name, color | Shared | |
| Marker/region ruler lanes, region render matrix | Not synchronized yet | |

## Project settings

None of these are shared; each person keeps the values of their own project. The `project`
object planned for this (ARCHITECTURE.md §5.1) is not implemented yet. Settings that change
the sound are marked **sound**.

| Setting | Status | Notes |
|---|---|---|
| Project sample rate | Not synchronized yet | **sound** for sample-rate dependent plug-ins; audio device rates are local by design. |
| Default pan law and pan mode of the project | Not synchronized yet | **sound** for tracks that use the project default. |
| Default pitch shift mode and stretch settings | Not synchronized yet | **sound** for items that use the project default. |
| Item mix behavior, default item timebase, timebase for tempo changes | Not synchronized yet | Item mix and timebase can change what plays where. |
| Project start time/measure offset, time display settings | Not synchronized yet | Changes only how time and measures are numbered. |
| Global automation override | Not synchronized yet | |
| Track group names and settings | Not synchronized yet | Membership is shared (see Tracks). |
| Project notes, title, author, metadata | Not synchronized yet | |
| Render settings | Not synchronized yet | Each person renders with their own settings. ReaCollab changes them only for a moment while it renders a track (M8). |
| Recording path, recording and "apply FX" file formats | Local by design | |
| Metronome settings | Local by design | |
| Grid, snap, loop and time selection, edit cursor, zoom and scroll | Local by design | The edit cursor and play state are shown to the others as presence, not applied. |
| Project bay | Not synchronized yet | |
| Extension and script data stored in the project (`SetProjExtState`) | Not synchronized yet | Data stored on tracks (`P_EXT`) is shared. |
| Pooled automation items (pool definitions) | Not synchronized yet | REAPER stores the pool at project level; *(verify)* what the other side plays. |

## Outside the project

| Part | Status |
|---|---|
| REAPER preferences (defaults for new items and fades, VST bridging, buffering, themes, actions, shortcuts) | Local by design |
| Audio and MIDI devices, buffer size, latency, ReaRoute | Local by design |
| Screensets, window layout, docker state, mixer window | Local by design |
| REAPER's own undo history | Local by design: ReaCollab's shared history and **ReaCollab: Undo/Redo** replace it in a session. |
| Live audio between participants (jamming, monitoring) | Cannot be synchronized (non-goal; use ReaNINJAM, SonoBus, etc. alongside) |

## Remote rendering (M8)

For a track with plug-ins someone does not have:

- **Shared:** the real track (items, MIDI, envelopes, fader, mute, the plug-ins' state) and the
  rendered audio (`render` object and its file).
- **Local:** the proxy track `<name> [rendered]` at the end of the project. It is never sent,
  does not appear in the track list of the others, and is removed when you leave the session.
  The real track is muted only on your machine.
- **Not heard on the rendered track:** FX on a parent folder, the track's own sends, and
  changes that are not rendered yet (they come after a few seconds). Tracks that send into
  the rendered track are taken into account one level deep.
- If nobody who has the plug-ins is online, the last rendered audio keeps playing (or nothing,
  if there never was a render).

## Temporary differences

Some changes reach the others later, but they are not lost:

- While you play or record, the others' changes wait until you stop (setting
  **Hold others' changes**).
- Changes on a track that uses a new file are sent once the file is hashed; the file arrives
  later on the other side (items are offline meanwhile).
- Changes to a track someone else is editing are undone on your side, with a notice.
