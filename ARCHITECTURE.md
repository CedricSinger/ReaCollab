# ReaCollab – Architecture & Implementation Plan

> Working title: **ReaCollab** (rename freely). License: **MIT** (can be changed before first release).
> This document is the single source of truth for implementing the project. It is written to be handed to a coding agent. Work milestone by milestone (see §15) and keep this file updated when decisions change.

---

## 1. Goal

Real-time collaboration for **REAPER**: two or more people work remotely on the **same REAPER project**, with changes synchronized live (similar to Code Together / Live Share for code).

### Core principles
1. **No merge conflicts by design** – every object being edited is locked to one user.
2. **No disruption while listening** – incoming changes are held back during playback/recording and applied after stop.
3. **Shared, linear history** – every synchronized change is recorded; per-user undo/redo works on top of that history instead of REAPER's native undo.
4. **Plugins can be exchanged** between participants (user responsibility for licensing).
5. **Self-hosted server** – one participant hosts; typical setup is a home server reached via **Tailscale**.

### Non-goals (v1)
- Real-time audio streaming / jamming (use ReaNINJAM, SonoBus etc. alongside).
- Merging concurrent edits on the same object.
- Bypassing plugin copy protection or license checks in any way.
- Cross-DAW support.

---

## 2. Assumptions & constraints

- REAPER 7.x on Windows x64, macOS (arm64 + x86_64), Linux x64.
- 2–5 simultaneous users per session.
- Network: Tailscale (primary) or public HTTPS via reverse proxy (secondary). Clients only make **outgoing** connections; only the server must be reachable.
- All REAPER API calls must happen on REAPER's **main thread**.
- **Do not guess REAPER API signatures.** Verify every function against `reaper_plugin_functions.h` from the REAPER SDK (and the ReaImGui API for UI) before using it.

---

## 3. System overview

```
┌──────────────────────────── REAPER (each user) ────────────────────────────┐
│  reaper_reacollab extension (C++)                                          │
│   ├─ CSurf hooks (play state, selection, track list changes)              │
│   ├─ ChangeDetector ── ChunkNormalizer ── OpBuilder                        │
│   ├─ Applier (+ PlaybackQueue)                                             │
│   ├─ LockTable · HistoryMirror · CollabUndo                                │
│   ├─ MediaSync · PluginManager                                             │
│   ├─ UI (ReaImGui windows)                                                 │
│   └─ Net thread: WebSocket client + HTTP blob client                       │
└──────────────────────────────┬─────────────────────────────────────────────┘
                               │  WebSocket (JSON)  +  HTTP (blobs)
                               │  over Tailscale (ws://) or proxy (wss://)
┌──────────────────────────────▼─────────────────────────────────────────────┐
│  reacollab-server (Go)                                                     │
│   ├─ Auth / sessions / presence                                            │
│   ├─ LockManager (authoritative)                                           │
│   ├─ OpLog (authoritative sequence, SQLite)                                │
│   ├─ Materialized state (latest version of every object)                   │
│   └─ BlobStore (content-addressed: media, chunks, plugin packages)         │
└────────────────────────────────────────────────────────────────────────────┘
```

The **server is authoritative** for: lock ownership, operation order (sequence numbers), and the current state of every object. Clients are optimistic but must accept rejections and resync.

---

## 4. Tech stack

### Extension (client)
| Concern | Choice |
|---|---|
| Language | C++20 |
| REAPER integration | REAPER extension SDK + WDL (git submodules) |
| Events | `IReaperControlSurface` (CSurf) callbacks + `timer` callback (main thread) |
| UI | ReaImGui (use its C++ API binding; verify current integration method in the ReaImGui repo) |
| WebSocket + HTTP | IXWebSocket (TLS via mbedTLS or OpenSSL, needed only for `wss://`) |
| JSON | nlohmann/json |
| Hashing | SHA-256 (e.g. picosha2 or the TLS library's implementation) |
| Compression | zstd (chunks, optional in v1) |
| Zip (plugin packages) | miniz |
| Build | CMake + CMakePresets |
| CI | GitHub Actions matrix: win-x64, macos-universal, linux-x64 (for now Windows only; Linux and macOS are re-enabled once their builds work, at the latest for M9) |
| Distribution | ReaPack repository (type `extension`) + GitHub Releases |

### Server
| Concern | Choice |
|---|---|
| Language | Go (single static binary) |
| WebSocket | `github.com/coder/websocket` |
| HTTP | Go standard library `net/http` |
| Database | SQLite (`modernc.org/sqlite`, pure Go, no CGO) |
| Blob storage | Local filesystem, content-addressed by SHA-256 |
| Auth | Session password (bcrypt) → short-lived bearer token |
| Packaging | Dockerfile + `docker-compose.yml`, plain binary releases |
| Optional later | `tailscale.com/tsnet` to run the server as its own tailnet node |

---

## 5. Data model

### 5.1 Synced object types
Every synced object has a stable ID and a **state** (normalized text) whose SHA-256 is its **version hash**.

| Type | ID | State source | Notes |
|---|---|---|---|
| `track` | track GUID | track state chunk (includes items, takes, envelopes, FX chain, sends/receives) | Main unit of sync and locking in v1 |
| `master` | fixed `master` | master track chunk | |
| `tracklist` | fixed `tracklist` | ordered list of track GUIDs + folder depth | Changes on add/delete/reorder |
| `tempo` | fixed `tempo` | tempo/time-signature markers | Global |
| `markers` | fixed `markers` | markers and regions | Global |
| `project` | fixed `project` | selected project settings (sample rate, timebase, etc.) | Global, rarely changed. **Not implemented yet** (the server accepts the type, clients do not send it) |
| `media` | SHA-256 | file content | Not locked; immutable blobs |
| `render` | track GUID | rendered audio of a track for participants without its plugins (§12.5) | Implicit lock with a TTL like the global objects (M8); written only by the renderer |

State formats of the global objects *(M3)* (text, one record per line, numbers as `%.12g`):
- `tracklist`: `TRACKLIST 1`, then `T <guid> <folder depth>` per track (`I_FOLDERDEPTH`).
- `tempo`: `TEMPO 1`, `BPM <project tempo>`, then `M <time> <bpm> <num> <denom> <linear>` per tempo/time signature marker. The project's base time signature (without markers) has no setter in the API and is not synced.
- `markers`: `MARKERS 1`, then `M|R <number> <pos> <end> <color> <name>` per marker/region.
- `master`: the master track chunk, normalized like a track.

### 5.2 Chunk normalization (critical)
Raw chunks contain machine-specific and UI-only data. `ChunkNormalizer` must, on **send**:
- Strip/neutralize UI-only fields that would cause noise diffs (selection state, etc.). Build the list empirically by diffing chunks before/after pure UI actions.
- Rewrite **media file paths** (`FILE "..."` in `<SOURCE ...>` blocks) to a portable reference: `media/<sha256>/<original-filename>`.
- Rewrite **send/receive references**: `AUXRECV` references the source track **by index**, not GUID. Convert to GUID on send, back to the receiver's local index on apply. Applying `tracklist` must happen before tracks that reference it.

And on **apply**: reverse those rewrites for the local machine.

Write unit tests with real sample chunks (store under `extension/tests/fixtures/`).

*(M3)* Fields found by diffing chunks before/after UI actions in REAPER 7.39 (fixtures in `extension/tests/fixtures/`):
- Removed, local value kept on apply (track level): `SEL`, `TRACKHEIGHT` (height, also changes with envelope selection), `BUSCOMP` (folder collapsed), `ISBUS` (folder structure lives in `tracklist`), and the machine-specific `REC` (arm, input), `HWOUT`, `MIDIOUT`. For the master also `TRACKID` (differs per project).
- Removed, not restored: `WNDRECT`, `SHOW`, `LASTSEL`, `DOCKED`, `FLOAT`, `FLOATPOS` in FX chains; `SEL` in items; `LANEHEIGHT` in envelopes; the selection flag of envelope points (`PT`, 6th field) is cleared and trailing default fields dropped.
- Known noise: some plugins change their own state when their window opens (ReaEQ does). It syncs as a normal edit of the track.
- `GetTrackStateChunk`→`SetTrackStateChunk`→`GetTrackStateChunk` does not always return the same text (plugins re-serialize their state). The client therefore keeps, per object, the hash of the local state read back after applying (`localBase`) and compares against that, not against the server's hash.
- Media paths are rewritten since M5: `FILE` lines inside `<SOURCE` blocks (any nesting, e.g. `SECTION` sources) become `media/<sha256>/<file name>`; quoting follows REAPER (`"`, or `'`/`` ` `` when the name contains `"`), anything after the path on the line is kept. Paths of files that do not exist (and were never hashed) stay as they are.

### 5.3 Operations
An **op** is a state-based change of one object. State-based (full snapshot of the object after the change) keeps ops idempotent and simple.

```json
{
  "op_id": "uuid",
  "tx_id": "uuid",
  "seq": 1042,
  "author": "user-id",
  "ts": "2026-12-14T18:00:00Z",
  "kind": "edit | create | delete | undo | redo | restore",
  "object_type": "track",
  "object_id": "{GUID}",
  "before_hash": "sha256 | null",
  "after_hash": "sha256 | null",
  "after_state": "normalized state text (optional, inline)",
  "reverts_op_id": "uuid | null",
  "media_refs": ["sha256", "..."],
  "fx_refs": [{"format": "VST3", "id": "...", "name": "..."}]
}
```

- `seq` is assigned by the server only.
- States are stored as blobs (deduplicated by hash); `after_hash` is both the state's hash and its blob key. The state is sent inline (`after_state`) or uploaded first via `PUT /blobs/{hash}`. *(Changed in M1: the separate `after_state_ref` was dropped because states are stored uncompressed, so it always equaled `after_hash`.)*
- A **transaction** (`tx_id`) groups ops detected in the same detection tick (e.g. moving an item between tracks changes two tracks). Undo works on whole transactions.

### 5.4 What is not synchronized
Everything inside a track's state chunk is shared except the local fields of §5.2; settings REAPER keeps for the project as a whole are shared only where an object covers them (`tempo`, `markers`, `tracklist`; `project` is not implemented). The complete list per part of a project (tracks, items and media, plug-ins, master, tempo and markers, project settings, outside the project, remote rendering), with what is local by design, not synchronized yet, or cannot be synchronized, is in [docs/sync-coverage.md](docs/sync-coverage.md). Keep it up to date when an object or a normalizer rule changes.

---

## 6. Change detection (client)

1. `timer` callback on the main thread (~30 Hz) checks `GetProjectStateChangeCount`. If unchanged, return.
2. If changed: snapshot **only objects locked by me** plus the global objects (`tracklist`, `tempo`, `markers`, `master`, `project` (not implemented yet)). Normalize, hash, compare with last known hash.
3. Debounce: wait ~150 ms after the last change count increment before building ops (avoids flooding during fader drags). Coalesce per object.
4. Changed objects → one transaction → send `op.submit`.
5. Change on an object **not** locked by me (e.g. native undo affecting someone else's track, or a plugin changing state on its own): request the lock; if denied, **revert** the object to the server's state and show a notice.

Known noise source: some plugins change their state blob without user interaction (e.g. on GUI open). Mitigation: scanning only locked objects + debounce; add an ignore-list later if needed.

*(M3)* Implementation notes (`core/sync_engine`):
- Step 2 scans **all** tracks, not only locked ones: editing a track without selecting it (e.g. a fader in the mixer) is common. A change on a track nobody holds takes an implicit lock (released after the grace period like a deselected track); a change on a track someone else holds is reverted (step 5). A full scan also runs every 3 s, because not every change bumps the change count (e.g. some API calls without an undo point).
- Reverting includes what is tied to the denied object: the `tracklist` and tracks created/deleted with it, and both tracks an item moved between (matched by item GUID). Reverting only one side would lose data.
- States are sent inline in `op.submit` unless they exceed 16 MiB or are not valid UTF-8 (JSON strings must be); those are uploaded with `PUT /blobs` first.
- Joining: the client sends `sync.since -1`. If the session has content, the snapshot **replaces** the open project (local tracks the session does not have are deleted). If the session is empty, the host's project becomes its content (every local object is sent as `create`), and other clients wait until the host's first transaction arrives, then take it the same way. Until media sync (M5) a joiner should open a new project tab first.
- Remote states are applied right away, except during playback (§8, since M4).

---

## 7. Locking

### Rules
- **Tracks: lock on selection.** Selecting tracks (CSurf `OnTrackSelection`) requests locks for all selected tracks. Deselecting releases them after a 2 s grace period.
- **Items** belong to their track's lock. Moving an item to another track requires both locks.
- **Global objects** (`tempo`, `markers`, `tracklist`, `master`, `project` (not implemented yet), and since M8 `render`): optimistic, implicit locks. On detecting a local change, request the lock; the server grants it if free (held until 2 s after the last change). If denied → revert locally + notice.
- The server is the only authority. Lock requests are first-come-first-served.
- Local edits made between request and grant are held in a pending buffer; on deny they are reverted.
- Disconnect: heartbeat every 5 s; server releases all locks of a client after 15 s without heartbeat.
  *(REAPER test)* REAPER does not call extension timers while some modal dialogs are open (seen with its "New Version Notification"), and rendering blocks the main thread. The main thread's pings stopped and the server dropped the session while REAPER still showed "In sync". The WebSocket transport therefore has a keepalive thread: once the session is up (after `welcome`) it sends a `ping` whenever nothing was sent for 5 s, as long as the main thread polled within the last 180 s. A REAPER that really hangs still loses its session and locks after 180 s + 15 s.
- Implicit locks are requested with `ttl_ms` (2000); the server expires them unless a commit on the object renews them. Multi-object locks (item moves) use `atomic: true`. *(M1)*
- The selection is read on the main thread from the timer: on every CSurf notification (`OnTrackSelection`, `SetSurfaceSelected`, `SetTrackListChange`) and additionally polled every 250 ms, because not every selection change reaches the CSurf. A track that is selected but locked by someone else gets a notice ("locked by …"); if its lock is freed while it is still selected, the client requests it automatically. Re-selecting a track within the grace period cancels the pending release. *(M2)*
- ReaCollab does not block editing of foreign-locked tracks; since M3 such edits are reverted right after they are detected (with a notice), see §6. *(M2, M3)*

### UI feedback
Lock state is shown in the ReaImGui panel (list of tracks with owner name/color). Do **not** encode locks into track names or colors, since that would change the chunk and get synced.

---

## 8. Playback deferral

- Track play state via CSurf `SetPlayState(play, pause, rec)`.
- While playing **or recording**, incoming ops are put into `PlaybackQueue` instead of being applied. Queue is coalesced per object (only the latest state matters).
- On stop: apply the queue in `seq` order inside one `PreventUIRefresh` block.
- Outgoing changes are still sent immediately during playback.
- Setting (per user): `defer_mode = always | recording_only | never`. Default `always`.
- UI shows "N pending changes" during playback.

*(M4)* Implementation notes (`core/sync_engine`):
- Play state is read with `GetPlayState` on every timer tick. "Playing" means playing and not paused; recording counts also while paused. The setting is stored in ExtState (`defer_mode`).
- Only once the client is in sync: joining a session and catching up after a reconnect are applied right away, also during playback.
- Held-back transactions are merged into one that keeps only the latest op per object (memory stays bounded during long playback); its seq covers the replaced ops. Their states are downloaded during playback, so applying after stop only costs the `SetTrackStateChunk` calls, all in one `PreventUIRefresh` block.
- Local edits are still detected and sent during playback. An edit is only safe if it is based on the newest version, so held-back changes are applied at once (all of them, to keep `seq` order) when:
  - we hold the lock of an object with held-back changes (e.g. the user selected a track someone else changed since playback started): applied before the user edits it;
  - a local edit touches an object with held-back changes: the other person's version wins (they committed first), the local edit is replaced and the user gets a notice.
- The client's `seq` means "everything up to here is applied". The author gets `op.ack` but no `op.broadcast`, and others' lower seqs can still be on their way (downloading, held back), so own acked seqs only advance it once the gap below is closed. *(This also fixes an M3 race: a broadcast immediately followed by our own ack was skipped as already applied.)*

---

## 9. History & undo

### Shared history
- The server's OpLog is the shared history. Clients keep a local mirror (`HistoryMirror`) with the last N transactions and fetch older ones on demand.
- History window (ReaImGui): list of transactions (author, time, description, affected objects).

### Collab undo/redo (replaces native undo)
- The extension registers actions **"ReaCollab: Undo"** and **"ReaCollab: Redo"**. Setup docs instruct binding them to Ctrl+Z / Ctrl+Shift+Z (Cmd on macOS).
- **Undo:** find my most recent transaction that is not yet undone. For each op, check that the object's current hash == `after_hash`.
  - All match → acquire locks if needed, submit a new transaction with `kind: undo`, `after_state = before_state`, `reverts_op_id` set.
  - Any mismatch (someone else changed it since) → refuse and tell the user which object and who changed it.
- **Redo:** same logic in reverse, restricted to transactions undone by me and not superseded.
- Undo/redo are regular ops: they sync to everyone and appear in the history (like `git revert`).
- **Native undo** stays available but is not recommended: its effect is detected as a normal change, so on own locked tracks it just syncs; on others' tracks it gets reverted (§6.5).

### Restore to point in history
- "Restore project to transaction X" requires **all** locks to be free (or all other users to confirm via a prompt). Creates one `restore` transaction containing every changed object.
  *(M6, changed)* Only the objects that differ from the state at X must be free (or held by the user restoring); locks on other objects do not matter. There is no confirmation prompt for the others: a restore is a normal transaction they see in the history, and it can be undone.

*(M6)* Implementation notes (`core/history`, `core/sync_engine`, `ui/session_window`):
- **Labels:** every transaction carries an optional `label`, REAPER's undo description (`Undo_CanUndo2`) when the change is detected. Best effort: not every change makes an undo point, so a label can be that of an earlier action. Undo/redo/restore transactions are labeled "Undo: …", "Redo: …", "Restore to #seq (…)".
- **History mirror:** filled from `history.request` after joining (newest 200, more on demand from the history window), from acks of own transactions, broadcasts and `sync.ops`. A snapshot on reconnect clears it and loads it again (there may be a gap). At most 5000 transactions are kept.
- **Undo steps** are derived from the mirror, the same on every client: consecutive transactions of one user with the same label and the same objects within 3 s form one step (one fader drag that was sent in several transactions). Per user there is a done stack and a redo stack; `undo` moves a step to the redo stack, `redo` back, any other transaction of that user clears the redo stack. Undo only reaches steps in the loaded history.
- **Undo flow (engine):** unsent local changes are detected and sent first (Ctrl+Z right after an edit undoes that edit). Then for each object of the step: its current hash must be the step's `after` (otherwise "X changed … since"; changes that arrived but are held back during playback count), the target states are fetched (or taken from the project if they are still there), locks are taken atomically (someone else holding one refuses the undo). The states are applied locally, then sent as one transaction of kind `undo` (`reverts_op_id`: the step's last op on that object; for `redo`: the undo's op). A reject puts the server's states back. Gives up after 15 s.
- **Server rule:** `reverts_op_id` must name an op of the same author on the same object, so a client cannot undo someone else's change.
- **Restore:** `state.request` returns every object's hash right after seq X; objects that differ are put back (tracks that did not exist are deleted, deleted ones created). Global objects are never deleted.
- The history window (ReaImGui, own window in the same context) lists the newest 500 entries: time, person, change (undone steps marked), objects; undo/redo buttons; **Restore** per entry with a confirmation dialog.
- Verified in REAPER 7.39 (Windows, two instances): applying remote changes, including created tracks on join, leaves no REAPER undo point (`Undo_CanUndo2` is empty afterwards). Labels are REAPER's undo descriptions, e.g. "Recorded media"; the label of the first transaction after publishing is whatever was last on REAPER's undo stack ("Add FX: …"). Undo, redo, a refused undo (with the notice naming the other person), a refused restore (track held by someone) and a restore (deleting a recorded item and shortening another) worked as described.

---

## 10. Sessions, joining, reconnect

- **Create session (host):** user opens an existing project, chooses "Start session". The extension uploads all media and every object's state; server creates the session with `seq = 0` baseline.
- **Join:** user enters server URL + session password. The client downloads the materialized state + media into a local folder `<CollabRoot>/<session-name>/` (configurable), builds a `.rpp` from it, and opens it. The local `.rpp` is only a cache; saving locally is allowed.
  *(M5, changed)* No `.rpp` is generated: joining replaces the content of the open project (tracks, tempo map, markers; see §6) and the media goes to `<media folder>/<session>/media/`. Opening a new project tab first and saving it is up to the user. This avoids a second project-opening path and keeps project settings that are not synced yet (`project` object) under the user's control.
- **Reconnect:** client sends `last_seq`. Server replies with ops since then, or a full snapshot if too far behind (> 1000 ops or log compacted).
- **Presence:** each client broadcasts user name, color, play state, edit cursor position, selected tracks (for UI only).

---

## 11. Media sync

- When an outgoing op references a media file not yet known to the server: hash it, upload via `PUT /blobs/{sha256}` (chunked, resumable), then submit the op (or submit with `media_refs`, server holds the broadcast until blobs exist).
- Receivers: before applying an op, ensure all `media_refs` exist locally under `<CollabRoot>/<session>/media/<sha256>/<filename>`; download missing ones. If the op is ready but media is still downloading, apply it anyway (item shows offline) and refresh when the download finishes.
- Recording: new files are uploaded after recording stops.
- Never sync `.reapeaks` files; REAPER regenerates them.
- Frozen tracks: the frozen audio is regular media and syncs the same way.

*(M5)* Implementation notes (`net/media_library`, `core/media`, `core/sync_engine`):
- **Hashing** runs on a background thread. Until a file is hashed, the track that uses it is marked incomplete and nothing is sent (the engine looks again every 0.5 s). Results are cached by path, size and modification time, also on disk (`<media folder>/hash-cache.tsv`), so a restart does not hash everything again. While recording nothing is hashed (the files are still being written); recorded files are hashed and uploaded once recording stops.
- **Upload before submit:** the engine lists every media hash of an op's state in `media_refs` and uploads those not known to be on the server before sending the transaction (the server rejects `missing_media` otherwise; on that reject the client uploads again). Hashes are known to be on the server once they were in a committed op (ours or anyone's).
- **Transfers** run one after another on a second thread, streamed (no file is held in memory) and resumable: uploads go in 32 MiB pieces with `Content-Range` (see [docs/protocol.md](docs/protocol.md)), `HEAD` tells where an interrupted upload continues; downloads go to `<file>.part` and continue with `Range`. Downloads are verified (SHA-256) before they are renamed into place. Failures are retried with backoff (2 s … 60 s).
- **Paths on the receiving side:** a reference maps to a local file with that content if this machine has one (the host keeps using its own files), otherwise to `<media folder>/<session>/media/<sha256>/<file name>`. A path of that shape is recognized as a reference without hashing, also while the download is still running. File and folder names are made safe for all platforms (reserved characters, device names).
- **Offline until downloaded:** states are applied without waiting for their media (the items show as offline); when a download finishes, the objects using it are applied again (not during playback, and not while they have unsent local edits).
- If a hashed file disappears locally, its reference stays in the state (others still have the file).
- Media folder: setting in the session window, default `<REAPER resource path>/ReaCollab`.
- Not handled: file paths inside plugin states (e.g. samplers like ReaSamplOmatic5000 store their sample path in the plugin state; since M7 for files registered per FX, §12.4) and the media of subprojects (an `.rpp` source syncs as one file, not the files it uses).

---

## 12. Plugins

### 12.1 Manifest
Each client builds a plugin manifest on connect (and on rescan) by parsing REAPER's plugin cache files in the resource path (`reaper-vstplugins64.ini`, CLAP and AU cache files; verify exact filenames per platform) plus the JSFX folder. Entry: `{format, name, uid, filename, version (if available), platform, arch}`. Manifests are shared via the server.

### 12.2 Missing plugin detection
When an applied op's `fx_refs` contains a plugin missing from the local manifest: list it in the **Plugins** window with who has it.

### 12.3 Direct transfer (user-initiated)
1. Receiver clicks **Request**.
2. Owner gets a prompt: plugin name, file path(s), size, requester. **Never sends automatically.** Owner can add extra folders (presets/data) manually.
3. Owner's client zips the plugin (VST3/CLAP/AU/`.vst` are bundle directories → zip the whole bundle) and uploads it as a blob.
4. Receiver gets a prompt showing sender, size, SHA-256, platform compatibility. On confirm, it extracts into the configured plugin folder for that format, then triggers a plugin rescan (find the correct REAPER action/API; do not hardcode an unverified action ID).
5. Compatibility check before step 1: OS and architecture must match; otherwise the request button is disabled with an explanation.

Safeguards:
- One-time disclaimer on first use: the user is responsible for licenses; plugins are executable code; only accept from people you trust.
- Size limit (configurable, default 2 GB).
- Plugin packages are deleted from the server after download (or after 24 h).
- No code that touches license files, activation, iLok or similar.
- JSFX (plain text) use the same flow but are small; still require confirmation.

### 12.4 Plugin data files (samples, impulse responses, presets)
Plugins such as samplers or convolution reverbs keep the path of a data file in their state. Without help the receiver's plugin looks for the sender's path. ReaCollab does not parse plugin formats; instead the user names the files and ReaCollab rewrites exactly those paths, the same way M5 rewrites `FILE` paths of items.

- **Plugin data folder:** a per-user setting (default `<media folder>/plugin-data`), independent of sessions. Received files go to `<plugin data folder>/<sha256>/<file name>` (content-addressed, so the same sample is stored once across sessions). No agreement on shared folders between users is needed, and it works across operating systems.
- **Registering files:** a small dialog per FX ("Plugin files…") where the user adds the file(s) the plugin uses. It is pre-filled with candidates found by a plain text search for existing file paths in the plugin state (see below). Registrations are stored with the track (`P_EXT:reacollab_fxfiles`, keyed by FX GUID → list of `{path as stored in the state, sha256, file name}`), so they sync with the track chunk and need no new object type.
- **Send:** the file is hashed and uploaded through the media pipeline of M5 (its hash goes into `media_refs`). In the outgoing state every occurrence of a registered path is replaced by the reference `media/<sha256>/<file name>`.
- **Apply:** each reference is replaced by the local path of that file on the receiving machine (its own copy if it has the same content, otherwise the downloaded file in the plugin data folder), written in that machine's native form (drive letters, separators). Until the download has finished the track is applied again when it arrives, as for media.
- **Where the path lives in the state:**
  - Text states (JSFX, many plugins that store XML): replace the text.
  - VST/VST3/CLAP states are base64 in the chunk: decode, replace, encode. Only when the replacement is safe: the path is found as plain UTF-8 or UTF-16LE (common on Windows) text and the format either has no length fields around it, or a known format adapter fixes them (first adapter: JUCE's binary XML, `copyXmlToBinary` with magic header and size field, used by many plugins).
  - Compressed or encrypted states, and binary formats without an adapter, are not rewritten; the dialog says so and points to remote rendering (§12.5).
- **Check after apply:** read the FX state back; if the rewritten path is not in it (the plugin rejected or re-serialized it), show a warning on the track instead of failing silently. If a registered path no longer occurs in the sender's state (another sample was loaded), the dialog marks the entry as stale.
- **Safety:** files only ever go into the plugin data folder; nothing outside it is written, nothing is overwritten (content-addressed names); size limit as for media.
- Verify in REAPER: how the base64 FX state is laid out per format in the track chunk (VST2 header vs. VST3/CLAP), and that `SetTrackStateChunk` with a rewritten state loads the new path for common samplers (ReaSamplOmatic5000 first).

*(M7)* Implementation notes (`core/plugins`, `core/plugin_sync`, `core/fxfiles`, `net/plugin_files`, `net/zip`, `plugin/plugin_host`, `plugin/fx_access`, `ui/plugins_window`):
- **Manifest (§12.1)** comes from `EnumInstalledFX` instead of parsing the cache `.ini` files: REAPER already knows what it scanned on every platform. Format and instrument flag come from the name prefix (`VST3i: …`). The plugin's files are found on a worker thread by indexing REAPER's plugin paths (`get_config_var_string`: `vstpath64`, `vstpath`, `clap_path`, …), the usual system and user folders and the install folders; versions are read from bundles (`moduleinfo.json` of VST3, `Info.plist` on macOS), otherwise empty. The manifest is built on the first connect and after a rescan, and sent on every connect.
- **Matching** a used FX to a manifest entry: same format, then the name, the file key (lower-case file name without plugin extensions, so `Foo.vst3` on macOS and `C:\…\Foo.vst3` match) or, for CLAP and JS, the identifier.
- **Missing plugins (§12.2)** are computed from the track states the engine reads (every scan) plus the manifests; `fx_refs` in ops is not used. Each missing plugin lists who has it, whether they are online and why their copy cannot be used here (platform/arch; JSFX run anywhere). Different versions of the same plugin are listed as warnings (§12.6).
- **Transfer (§12.3):** the handshake is `plugin.request` → `plugin.offer` → `plugin.received` (or `plugin.decline` from either side), relayed by the server only between the two users of a request. Packages go to a separate server store (`/packages/{hash}`, `<data>/packages`), not to the session's blobs: they are deleted when the requester has installed them, on decline, or after `REACOLLAB_PLUGIN_TTL`. The package is a ZIP (deflate via WDL's zlib, no ZIP64) with `reacollab-package.json`, `plugin/…` and `extra/…`; Unix modes and symlinks (macOS bundles) are kept.
- **Install:** into the install folder per format (settings in the plugins window; defaults: Windows `%LOCALAPPDATA%\Programs\Common\VST3` / `…\CLAP`, `<resource>\UserPlugins\FX` for VST2; macOS `~/Library/Audio/Plug-Ins/{VST3,CLAP,VST,Components,LV2}`; Linux `~/.vst3`, `~/.clap`, `~/.vst`, `~/.lv2`), JSFX into `<resource>/Effects/<their path>`, extras into `<plugin data folder>/Extras/<plugin>/`. Unpacked first into a temporary folder next to the target, then moved; nothing existing is replaced (an identical JSFX file is skipped), unsafe entry names and links pointing outside are refused. After installing, REAPER's "scan for new plug-ins" action is looked up by name (`kbd_enumerateActions`) and run, JSFX are re-read (`EnumInstalledFX(-1)`), and the manifest is built again; without that action the user gets a notice how to rescan.
- **Disclaimer** once (stored in ExtState) before the first request, send or install. Size limit 2 GiB by default (packing stops, installing refuses larger packages).
- **Plugin data files, deviation from the plan above:** the plugin state is synced unchanged, not with references in it. The registrations (`P_EXT:reacollab_fxfiles`) travel as one line `RCFXFILES v1;{fx}|hash|name|path;…` at the end of the normalized track state (the normalizer drops the P_EXT line from `<EXT`, denormalize drops `RCFXFILES`); their hashes go into `media_refs`, so the files use the M5 pipeline. The receiver downloads them to `<plugin data folder>/<sha256>/<name>` (default `<media folder>/plugin-data`), applies the track and then replaces the sender's path by its own **through the FX API**: `vst_chunk` / `clap_chunk` (base64) with `fxfiles::RewritePath` (UTF-8, UTF-16LE, JSON/XML-escaped text, JUCE `VC2!` binary XML), or `FILEx` + `DONE` for ReaSamplOmatic5000. It reads the state back and reports a notice on the track when the path did not stick, then stores its local paths in its own P_EXT. The engine's local base absorbs the per-machine difference (no echo). Until a file is downloaded the sender's path stays; the track is applied again when the file arrives.
- **"Plugin files…"** is part of the plugins window: the FX of the selected track, their registered files, **Find files** (existing file paths found in the FX state) and **Add a file…**; a registered path that is no longer in the state is marked. FX whose state cannot be changed (JSFX, AU, DX, LV2) say so. A registration is written once the file is hashed; the hash is refreshed on every scan, so a changed file is sent again.
- Not handled: FX inside containers (only the chain and input FX are addressed for rewriting), JSFX file paths, compressed or encrypted plugin states.
- Verified in REAPER 7.39 (Windows):
  - `EnumInstalledFX` idents: VST2 the full path of the `.dll`, VST3 the full path of the binary inside the bundle (`…\Foo.vst3\Contents\x86_64-win\Foo.vst3`), JS the path below `Effects` without the default extension (`analysis/gfxanalyzer`).
  - `P_EXT:reacollab_fxfiles` appears in the `<EXT` block, an empty value removes it, and the FXID survives `SetTrackStateChunk`.
  - ReaSamplOmatic5000 `FILE0` / `DONE` on Windows: the receiver's sampler points at its own copy in the plugin data folder.
  - A request, offer and install of a JSFX through the plugins window. Two findings, fixed: REAPER before 7.42 cannot re-read its JSFX list (`EnumInstalledFX(-1)`), so the manifest also lists JSFX found in the `Effects` folder (`net::FindJsEffects`); and an FX that was missing when its track was loaded stays offline until the track is set again, so after an install the tracks using the plug-in are set again with their own chunk (no change is sent; the FX keeps its state). Until REAPER restarts it names such a JSFX by its path.
  - REAPER 7.39 has no "scan for new plug-ins" action in the main section; for VST/VST3/CLAP the user gets the notice to rescan in the preferences.
- Still to verify: the layout of `vst_chunk` (VST3) and `clap_chunk` and path rewriting for third-party plug-ins; installing a VST3/CLAP and whether a rescan brings offline FX back; macOS and Linux; the plugins window with many FX on the selected track.

### 12.5 Remote rendering (one-sided freeze)
For plugins a participant does not have (licensed, other OS) and whose data cannot be rewritten. Replaces the earlier "ask owner to freeze": only the side without the plugin gets audio, the others keep working with the real plugin, and the side without it can still edit the track.

- **The real track stays shared.** A participant without the plugin keeps the full track: items, MIDI, envelopes and the plugin state. REAPER shows the plugin as offline but keeps its state, so editing MIDI notes or items and syncing them back does not lose the plugin's settings.
- **Renderer:** any participant who can load all FX of the track (from the manifests, §12.1); preferably the last editor of the track. It renders the track's output in the background (not during playback or recording, changes coalesced with a delay) and uploads the audio as a blob. A new object type `render` (ID: track GUID) holds `{input hash, blob hash, length, sample rate, renderer}`; it is not locked and is written only by the renderer.
- **Input hash:** everything that changes the result: the track state, the tempo object and the states of tracks that send into it. A changed input hash means the render is stale; the renderer renders again.
- **Playback on the side without the plugin (local only, never synced):** a local proxy track with the rendered audio; the original track's output is muted locally (local-only field, kept like `SEL` in §5.2). While a newer render is pending the old one keeps playing and the track shows "re-rendering"; with no renderer online it shows "rendered audio is out of date".
- **Remote edit loop:** Bob edits MIDI on the real track → normal sync → Alice's client sees the stale render, renders, uploads → Bob's proxy updates (seconds to tens of seconds).
- Verify in REAPER: how to render one track without blocking the renderer's UI noticeably (freeze vs. "apply FX to new take" vs. a render to file of the track), what freeze/render does with receives, and that a missing plugin's state survives `GetTrackStateChunk`/`SetTrackStateChunk` unchanged.

*(M8)* Implementation notes (`core/render`, `core/render_sync`, `plugin/render_host`, `plugin/proxy_tracks`, plugins window):
- **`render` object:** its state looks like a chunk, so the media pipeline of M5 carries the audio unchanged (`chunk::MediaRefs` finds the `FILE` line, the hash goes into `media_refs`, the receiver downloads it):
  ```
  <RENDER
  INPUT <sha256>
  LENGTH 12.5
  RATE 48000
  BY <user id>
  <SOURCE WAVE
  FILE "media/<sha256>/<name>.wav"
  >
  >
  ```
  Render objects are kept in memory by the client (not in the `.rpp`); a joining client gets them from the snapshot. Like the other global objects they use implicit locks with a TTL. A change that is only render objects is sent as a transaction of its own with the label "Rendered audio"; when a scan finds user edits and render objects together, the user edits go first. The history neither lists nor undoes these transactions, and they do not clear the redo stack; restore-to-point skips render objects.
- **Planning** (every second, the same on every machine, from the server states): *needers* are online users with a manifest who miss an FX of the track (`plugins::Find`, as in §12.2). The *renderer* is the track's last author if they can load every FX and are online, else the capable online user with the smallest id. Tracks nobody online needs get no render. A render of a deleted track is deleted by the online user with the smallest id.
- **Input hash** = sha256 over the track state **without `VOLPAN` and `MUTESOLO`**, the tempo object's hash and the server hashes of the tracks sending into it (AUXRECV GUIDs, one level deep). The render is a **pre-fader stem**, so fader, pan and mute changes need no new render: the proxy follows the real track's fader, pan and solo.
- **Rendering** (`RenderSync`): only when not playing or recording, once the input has not changed for 3 s, and only when the track, the tempo map and the senders are *clean* in the engine (what is local is what was last applied or acknowledged; nothing unread, unsent or pending for them). One render at a time; after a failure 30 s pause for that track. The result is hashed by the media library, then written as the render object; it is not rendered again while that render is on its way to the server.
- **REAPER render:** the project's render settings are saved, set to stems of the selected track, pre-fader (`RENDER_SETTINGS = 3 | 8192 | 16<<16`, `RENDER_DELAY` 1 s for FX that load samples), custom bounds from 0 to the project length + 2 s, 48 kHz stereo, `RENDER_FORMAT "evaw"` (REAPER's default WAV), no secondary format, not added to the project, into `<media folder>/renders/<guid>-<time>-<job>`; the file name comes from `RENDER_TARGETS`. The action 42230 (render with the most recent settings, auto-close) runs synchronously, then every setting and the track selection are put back.
- **Proxy track** (local only): added at the end of the project, marked with `P_EXT:reacollab_proxy` (real track's GUID) and `P_EXT:reacollab_proxy_audio` (hash of the audio it plays), named "<track> [rendered]", one locked item with the rendered file. The engine, the track list, the track table and the lock-by-selection skip proxy tracks; chunk indices (sends) still count them. While a track has a proxy it is muted here; its **shared mute is the proxy's mute** (`ReaperProject::ReadAll` reports the proxy's mute in the track state, `Apply` puts the received mute on the proxy and keeps the real track muted). Unmuting the real track unmutes the proxy. The shared mute is also kept in memory (`ReaperProject::SharedMutes`), so a proxy deleted by hand does not send the local mute; the proxy is created again. A newer render that is still downloading keeps the old audio playing. Leaving the session removes the proxies and gives the real tracks their mute back.
- **UI:** "Rendered audio" in the plugins window: per track "plays as audio rendered by X", "plays the last rendered audio; X renders the changes", "waiting for X to render it", "silent here: nobody online has its plug-ins", and on the renderer "you render it for Y". `ReaCollab_GetStatus` has `renders`.
- **Deviation from the plan:** no `render.status` message: every client derives the status from the plan, the server states and the render objects.
- Limitations: the proxy goes straight to the master, so FX on a parent folder and the track's own sends are not heard for the rendered track here; senders are followed one level deep; the whole project length is rendered for every change; REAPER's UI is blocked while a track renders (render progress window); old render files stay in `<media folder>/renders`.
- Verified in REAPER 7.39 (Windows, two instances): the renderer writes a 48 kHz stereo WAV of the project length + 2 s with the track's audio (checked in the file); action 42230 runs without a dialog; every render setting is the same afterwards; the missing JSFX's state is unchanged on the side without it, also after that side edits MIDI on the track; a MIDI edit there is rendered again and arrives after about 7 s (55 s for a 30 s project with a deliberately slow JSFX); the proxy follows the shared mute, the real track's local mute is not shared, leaving removes the proxies and unmutes; a project saved with a proxy and opened again keeps it as a proxy (`P_EXT` survives), joining again keeps exactly one proxy and the others see no extra track; once the plug-in is installed the proxy goes away. Rendering blocked the renderer's main thread for at most 5.4 s in that test (the keepalive covers longer blocks, §7).
- Still to verify: solo on the real track, playback of the proxy on a real audio device, very long projects, macOS and Linux.

### 12.6 Version mismatch
If both have the plugin but versions differ, show a warning on the affected tracks.

---

## 13. Protocol

### Transport
- WebSocket at `/ws` (JSON text frames, one message per frame).
- HTTP for blobs: `PUT /blobs/{sha256}`, `GET /blobs/{sha256}`, `HEAD /blobs/{sha256}`. Server verifies the hash on upload. Plugin packages use the same endpoints under `/packages/{sha256}` (separate, short-lived store; M7).
- Every message has `type`, `id` (for request/response correlation), and `v` (protocol version, start at `1`).

### Messages (v1)
| Direction | Type | Purpose |
|---|---|---|
| C→S | `hello` | auth (session, password/token, user name, client version); `create: true` creates the session (host) |
| S→C | `welcome` | user id, token, current seq, users, locks, plugin manifests |
| C→S / S→C | `ping` / `pong` | heartbeat |
| C→S | `lock.request` / `lock.release` | object refs, optional `ttl_ms`, `atomic` |
| S→C | `lock.result` | granted and denied (with holder) in one response *(M1: replaces `lock.granted` / `lock.denied`)* |
| S→all | `lock.changed` | lock table delta |
| C→S | `op.submit` | transaction (list of ops without seq) |
| S→C | `op.ack` / `op.reject` | assigned seqs, or reason (`lock`, `stale_before_hash`, `missing_state`, `missing_media`, `invalid`) |
| S→all | `op.broadcast` | transaction with seqs |
| C→S | `sync.since` | last seq → `sync.ops` or `sync.snapshot` |
| C→S | `history.request` | older transactions with labels → `history.result` (M6) |
| C→S | `state.request` | every object's hash after a seq → `state.result` (restore, M6) |
| C↔S | `presence` | play state, cursor, selection |
| S→all | `user.joined` / `user.left` | connection state of a user |
| S→C | `error` | generic error with code |
| C→S | `plugin.manifest` | own manifest |
| C→S→C | `plugin.request` / `plugin.offer` / `plugin.decline` / `plugin.received` | transfer handshake (M7: `plugin.received` lets the server delete the package) |
| — | ~~`render.status`~~ | not used (M8): every client derives the render status itself; renders are objects of type `render` (§12.5) |

Validation on the server for `op.submit`: author holds the lock for every object, and `before_hash` equals the server's current hash. Otherwise reject; the client resyncs that object from the server.

Full message schemas: [docs/protocol.md](docs/protocol.md). Media referenced by an op must be uploaded **before** the op is submitted (otherwise `missing_media`); the server does not hold back broadcasts.

---

## 14. Repository layout

```
reacollab/
├─ ARCHITECTURE.md            (this file)
├─ README.md                  (user-facing: what, install, quick start)
├─ LICENSE
├─ docs/
│  ├─ protocol.md             (detailed message schemas)
│  ├─ sync-coverage.md        (what is synchronized and what is not)
│  ├─ hosting-tailscale.md
│  ├─ hosting-reverse-proxy.md
│  └─ setup-shortcuts.md      (binding ReaCollab Undo/Redo)
├─ extension/
│  ├─ CMakeLists.txt
│  ├─ CMakePresets.json
│  ├─ vendor/                 (submodules: reaper-sdk, WDL, IXWebSocket, json, miniz)
│  ├─ src/
│  │  ├─ main.cpp             (entry point, registration)
│  │  ├─ csurf.cpp/.h
│  │  ├─ sync/                (ChangeDetector, ChunkNormalizer, Applier, PlaybackQueue, OpBuilder)
│  │  ├─ state/               (LockTable, HistoryMirror, CollabUndo, Session)
│  │  ├─ net/                 (WsClient, BlobClient, protocol types, thread-safe queues)
│  │  ├─ media/               (MediaSync, hashing)
│  │  ├─ plugins/             (Manifest, Transfer, Installer)
│  │  └─ ui/                  (SessionWindow, HistoryWindow, PluginsWindow, Settings)
│  └─ tests/                  (unit tests + chunk fixtures)
├─ server/
│  ├─ go.mod
│  ├─ cmd/reacollab-server/main.go
│  ├─ internal/{auth,session,lock,oplog,state,blob,ws,plugin}/
│  ├─ Dockerfile
│  └─ docker-compose.yml
├─ reapack/index.xml
└─ .github/workflows/{extension.yml,server.yml,release.yml}
```

*(M2/M3)* Actual layout of `extension/src/`: REAPER-independent logic that is unit-tested lives in `core/` (protocol types, `SessionClient`, `SyncEngine`, chunk normalizer, state formats, SHA-256); `net/` holds the IXWebSocket transport and the HTTP blob client; `plugin/` is the REAPER glue (`App`, control surface, `ReaperProject` implementing the engine's `Project` interface, script API); `ui/` the ReaImGui window. *(M7)* Plugins follow the same split: matching, transfer state machine and data-file registrations in `core/` (`plugins`, `plugin_sync`, `fxfiles`), ZIP, packing, installing and a worker thread in `net/` (`zip`, `plugin_files`), the REAPER side in `plugin/` (`plugin_host`, `fx_access`) and the window in `ui/plugins_window.cpp`. ZIP uses WDL's zlib (no miniz); the server keeps packages in `blob.Store` under `<data>/packages` (no `internal/plugin` package). *(M8)* Remote rendering: planning and the render loop in `core/` (`render`, `render_sync`), the REAPER renderer and proxy tracks in `plugin/` (`render_host`, `proxy_tracks`), the status in `ui/plugins_window.cpp`.

### Threading model (extension)
- **Net thread:** owns WebSocket/HTTP; never calls REAPER API.
- **Main thread (`timer` callback):** drains the inbound queue, calls REAPER API, runs change detection, pushes to the outbound queue.
- Communication only via thread-safe queues.
- **Keepalive thread** (in `net/ws_transport`): sends the heartbeat while the main thread is blocked (§7); it only reads two timestamps and calls IXWebSocket's thread-safe `sendText`.

---

## 15. Milestones

Each milestone ends with passing tests and a short note in `CHANGELOG.md`.

**M0 – Scaffold & CI**
Repo layout, CMake building an empty extension that loads in REAPER on all 3 platforms, Go server skeleton with `/healthz`, GitHub Actions for both.
*Done when:* CI is green; REAPER shows the extension's action "ReaCollab: Show window".

**M1 – Server core**
Sessions, password auth, WebSocket, presence, heartbeat, LockManager, OpLog (SQLite), materialized state, blob store, op validation.
*Done when:* Go tests cover lock races (two clients requesting the same lock concurrently), op rejection on stale hash, reconnect via `sync.since`.

**M2 – Client connect, presence, locks**
WsClient on net thread, session window (connect/disconnect, user list), lock-on-selection, lock display.
*Done when:* two REAPER instances (use two portable installs on one machine for testing) see each other and can't lock the same track.

**M3 – Object sync**
ChunkNormalizer (with fixtures and tests), change detection, OpBuilder, Applier; sync of `track`, `master`, `tracklist`, `tempo`, `markers`; AUXRECV index↔GUID mapping; revert on unauthorized change.
*Done when:* editing items, FX parameters, volume/pan, envelopes, adding/removing/reordering tracks and sends syncs correctly between two instances.

**M4 – Playback deferral**
PlaybackQueue, coalescing, defer modes, pending counter in UI.
*Done when:* incoming changes during playback/recording are applied only after stop, in correct order.

**M5 – Sessions & media**
Host "Start session" upload, join flow building the local project, media upload/download with path rewriting, recording uploads.
*Done when:* a fresh second machine can join a session with audio and get an identical-sounding project.

**M6 – History & collab undo/redo**
HistoryMirror, History window, Collab Undo/Redo actions, transaction grouping, restore-to-point.
*Done when:* each user undoes only their own changes; undo is refused with a clear message if the object was changed by someone else since.

**M7 – Plugins**
Manifest parsing, missing-plugin view, transfer handshake, packaging/installation, compatibility check, disclaimer, version warning; plugin data files (§12.4): plugin data folder, "Plugin files…" dialog, path rewriting in text and base64 states, JUCE adapter, check after apply.
*Done when:* a free VST3 and a JSFX can be transferred and loaded on the other machine after rescan; a ReaSamplOmatic5000 track with a registered sample plays the same sample on a machine with a different OS and folder layout.

**M8 – Remote rendering**
`render` objects, renderer choice from manifests, background rendering with input hash, local proxy track and local mute, status in UI (§12.5).
*Done when:* a participant without an instrument plugin edits MIDI notes on its track and hears the updated audio rendered by a participant who has the plugin, while the plugin's state stays intact.

**M9 – Release**
ReaPack index, release workflow, Docker image, docs (`hosting-tailscale.md`, `hosting-reverse-proxy.md`, `setup-shortcuts.md`), README with screenshots.

---

## 16. Hosting

### Tailscale (primary)
- Run the server via Docker on the home server, listening on `0.0.0.0:8740` (port configurable).
- Clients connect to `ws://<homeserver-magicdns-name>:8740/ws`. Traffic is already encrypted by WireGuard; TLS is optional.
- Other participants need access to the node: either join the same tailnet or use Tailscale's **node sharing** to share just the server with their account. Document both.
- Optional later: embed `tsnet` so the server appears as its own tailnet node without exposing the host.

### Reverse proxy (secondary)
- Caddy/nginx/Traefik terminates TLS → `wss://collab.example.com/ws`. Provide an example Caddyfile. Raise upload size limits for `/blobs`.

### Server config (env vars / flags)
`REACOLLAB_LISTEN`, `REACOLLAB_DATA_DIR`, `REACOLLAB_MAX_BLOB_SIZE`, `REACOLLAB_PLUGIN_TTL`, `REACOLLAB_LOG_LEVEL`, `REACOLLAB_CREATE_PASSWORD` (optional; if set, required to create sessions — recommended when the server is reachable via a public reverse proxy).

---

## 17. Risks & open questions

| Risk | Mitigation |
|---|---|
| `SetTrackStateChunk` on tracks with heavy FX can cause audio glitches or be slow | Only apply on stop (default defer mode); measure; consider finer-grained updates later (e.g. per-item via item chunks) |
| Plugins mutating their state without user action → noise ops | Only scan locked objects; debounce; ignore list |
| Tempo changes move items on other tracks (time-based timebase) | Treat tempo edits as global tx; document; test with different timebases |
| Sample rate / project settings differ between users | Sync `project` object; warn on audio device sample-rate mismatch. *Open:* neither is implemented; project settings are listed as not synced in [docs/sync-coverage.md](docs/sync-coverage.md) |
| REAPER version differences in chunk format | Send REAPER version in `hello`; warn on major mismatch. *Open:* the version is sent and logged by the server, there is no warning yet |
| Large projects → slow initial join | Parallel downloads, progress UI, resumable transfers |
| GUID duplicates (e.g. imported track templates) | Detect duplicate GUIDs on session start; regenerate locally before upload. *Open:* not implemented |
| Rewriting paths in binary plugin states corrupts them | Only rewrite text, or known formats via adapters; read back and warn after apply; fall back to remote rendering (§12.4) |
| Rendering blocks the renderer's UI or is slow for long projects | Render only when idle and after a delay; measure; later render only the changed time range (§12.5). Measured: at most 5.4 s for a 30 s project with a slow JSFX; the keepalive thread keeps the session meanwhile (§7) |
| REAPER behavior that looks like a sync problem | Found in the REAPER test, no change needed: REAPER sets media offline while it is not the active application (preference), so the source length reads 0 then; after recording REAPER asks whether to keep the files and only then are they hashed and sent; a project with a missing plug-in shows REAPER's "Project Load Warning" |

**Open decisions:** final project name; license confirmation; whether the server should also offer a minimal web dashboard (session list, history) later.

---

## 18. Instructions for the implementing agent

1. Work strictly milestone by milestone; do not start M(n+1) before M(n) is done and tested.
2. Verify every REAPER and ReaImGui API call against the actual headers/docs; if something in this plan turns out to be impossible, write down the finding and propose an alternative here before working around it.
3. Never call REAPER API off the main thread.
4. Keep the protocol documented in `docs/protocol.md` and in sync with the code.
5. Prefer small, reviewable commits with clear messages.
6. Add tests alongside features (Go: `go test ./...`; extension: unit tests for normalizer, op builder, queue, undo logic).
