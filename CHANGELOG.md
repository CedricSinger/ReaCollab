# Changelog

## Unreleased

### REAPER test of M4–M8
- M4–M8 tested with two REAPER 7.39 instances on Windows: media transfer, holding back changes while playing, undo/redo/restore, recording, plug-in exchange (JSFX), plug-in data files (ReaSamplOmatic5000), remote rendering with proxy tracks, saving and reopening a project with a proxy. Results and what is still open: ARCHITECTURE.md §9, §12.4, §12.5.
- Fixed: a session was dropped while REAPER showed a modal dialog (e.g. "New Version Notification") or rendered for long, because REAPER runs no extension timers then and the heartbeat stopped; the client kept showing "In sync". The WebSocket transport now has a keepalive thread that sends the heartbeat while the main thread is blocked (up to 180 s; a REAPER that really hangs is still dropped).
- Fixed: after installing a JSFX it was still listed as missing and its FX stayed offline (REAPER before 7.42 cannot re-read its JSFX list). The manifest now also lists JSFX found in the `Effects` folder, and the tracks that use a newly installed plug-in are set again so REAPER loads it.
- Fixed: a JSFX install told the user to rescan VST/CLAP plug-ins.
- Fixed: package sizes below 1 MB were shown as "1 MB".
- Fixed: **Ask** could be clicked again while a request was under way; it now shows "(asked)".
- Fixed: when packing a plug-in stopped at the size limit, the partial `.zip.part` file stayed behind on Windows.
- Fixed: a session could not be created on a server with `REACOLLAB_CREATE_PASSWORD`, because the session window had no field for it. It now shows **Server create password** while "Create session" is ticked (not saved, like the session password).
- `wss://` and `https://` server addresses are refused with a clear message: this build has no TLS yet (use `ws://` over Tailscale).
- CI: the server workflow uploads ready-to-run server binaries (Windows, Linux, macOS arm64) as the `reacollab-server` artifact.
- Tests: busy client keeps its session (network test), JSFX found in the Effects folder, sizes, reload after install.

### M8 – Remote rendering
- New object type `render` (ID: track GUID): rendered audio of a track for participants who miss one of its plug-ins. Its state names the input hash, length, rate, renderer and the audio file as a media reference, so the audio travels through the media pipeline. Render objects live in memory, are written only by the renderer, are sent as transactions of their own ("Rendered audio") and are neither listed in the history nor undoable.
- Every client plans the same way from the server states and manifests: who needs a render (online users missing an FX), who renders it (the track's last editor if they have every FX, else the capable online user with the smallest id), whether a render is current (input hash over the track without fader and mute, the tempo map and the tracks sending into it).
- The renderer renders a pre-fader stem of the track with REAPER's renderer when not playing, after the track has been quiet for 3 s and only once its own copy is in sync; render settings and the track selection are restored afterwards.
- Participants without the plug-in hear the render on a local proxy track ("<name> [rendered]", never shared); the real track stays editable and is muted locally; the proxy follows its fader, pan, solo and the shared mute. Leaving the session removes the proxies.
- Plugins window: **Rendered audio** with the state per track; `ReaCollab_GetStatus` reports `renders`. The planned `render.status` message is not needed.
- Server: accepts and deletes `render` objects.
- Tests: render objects, planning, input hash, mute handling, the render loop with a fake host (`reacollab_tests`); engine and history handling of render transactions; the network test lets a client without an instrument edit MIDI and receive the new render from the client that has it, with the plug-in state intact.
- Deleting a `[rendered]` track by hand does not send the real track's local mute; the proxy is created again.
- Docs: [docs/sync-coverage.md](docs/sync-coverage.md) lists what is synchronized and what is not (local by design, not synchronized yet, cannot be synchronized); the README summarizes it. Corrected the docs where the planned `project` object (project settings), the duplicate-GUID check and the REAPER version warning were described as if they existed.
- Not yet verified in REAPER itself (see the list in ARCHITECTURE.md §12.5).

### M7 – Plugins
- Plugin manifests: each client lists the plug-ins REAPER has installed (`EnumInstalledFX`, with versions read from bundles where possible) and sends them on connect and after a rescan (`plugin.manifest`; the server keeps them in memory and includes them in `welcome`).
- **ReaCollab: Show plugins** window: plug-ins the project uses that are missing here, who has them (online, compatible), version differences; requests and offers.
- Transfer on request only: `plugin.request` → the owner sees the files and may add extras → `plugin.offer` with a package uploaded to the server's separate package store (`/packages/{hash}`) → the requester installs → `plugin.received` deletes the package (also deleted on `plugin.decline` or after `REACOLLAB_PLUGIN_TTL`). Platform and architecture must match (JSFX run anywhere). One-time disclaimer, size limit (default 2 GiB).
- Packages are ZIP files (WDL zlib) keeping Unix modes and symlinks; installing refuses unsafe paths and links, never replaces anything (identical JSFX are skipped), goes through a temporary folder, then starts REAPER's scan for new plug-ins and rebuilds the manifest. Install folders per format are settings with per-user defaults.
- Plugin data files: per FX, files the plug-in loads (samples, impulse responses) can be shared (**Find files** searches the plug-in's state for existing paths). They travel with the track (`RCFXFILES` line in the normalized state, `P_EXT:reacollab_fxfiles` in REAPER) and through the media pipeline into the receiver's plugin data folder; the receiver's plug-in is pointed at its copy through `vst_chunk`/`clap_chunk` (UTF-8, UTF-16LE, escaped JSON/XML text, JUCE binary XML) or ReaSamplOmatic5000's `FILEx`, and a notice tells when that did not work.
- `ReaCollab_GetStatus` reports `plugins` (manifest size, missing plug-ins with owners, transfers).
- Tests: plugin parsing, matching and compatibility, base64, data-file registrations and path rewriting (text, UTF-16, JUCE, binary), the transfer state machine with a fake host (`reacollab_tests`); ZIP round trips, packing, installing, unsafe packages, size limit, JSFX imports, worker thread (`reacollab_files_test`, new); server plugin handshake, request expiry, package store; the network test transfers a VST3 bundle and a registered sample between two clients over the real server.
- Not yet verified in REAPER itself (see the list in ARCHITECTURE.md §12.4).

### M6 – History & collab undo/redo
- Shared history: transactions carry a label (REAPER's undo description at the time of the change) that the server stores; `history.request` pages through the log (newest first, 200 per page) and `state.request` returns the state of every object after a given seq. The client keeps a mirror of the loaded history, fed by its own acks, broadcasts and catch-up transactions.
- Undo steps: consecutive changes of one person with the same label and the same objects within 3 s form one step (e.g. a fader drag). Each person has their own undo and redo stack, derived from the history, so they are the same on every machine and after a restart.
- Actions **ReaCollab: Undo** / **ReaCollab: Redo**: revert your own latest step for everyone (as `undo` / `redo` transactions with `reverts_op_id`); refused with a notice naming who changed an object since, or who is editing it. Unsent changes are sent first, so undo right after an edit undoes that edit. A new change clears the redo stack. Outside of a session they run REAPER's undo/redo.
- **ReaCollab: Show history** window: time, person, change, objects; undone steps are marked; undo/redo buttons; **Restore** puts every changed object back to its state after an entry (needs those objects to be free; the restore is undoable); older entries load on demand.
- Server: schema version 2 (label column, migrated automatically); `reverts_op_id` must name an op of the same author on the same object, so nobody can undo someone else's change.
- `ReaCollab_GetStatus` reports `history` (loaded entries, next undo/redo label, running undo/redo/restore).
- Tests: history mirror (grouping, stacks, pages, partial history), engine undo/redo/restore with the fake project (edit right before undo, refusals, rejects, created tracks, restore), server store and WebSocket tests (history paging, state at a seq, revert rules, migration from v1); the network test runs undo, redo, a refused undo, a restore and a fresh client loading the history against the real server; the host test checks the new actions and the fallback to REAPER's undo.
- Not yet verified in REAPER itself; REAPER's undo description as label is best effort (not every change makes an undo point).

### M5 – Sessions & media
- Audio (and other media) files are transferred: paths in tracks are replaced by references to the file's content (SHA-256), files are uploaded before the change that uses them and downloaded by everyone else into the media folder (`<media folder>/<session>/media/<hash>/<name>`). The host keeps using their own files.
- Changes are applied without waiting for their media (items show as offline) and applied again once the file is there.
- Hashing in the background with a cache on disk; nothing is sent until a new file is hashed; recordings are hashed and uploaded after recording stops.
- Transfers are streamed and resumable: the server accepts uploads in pieces (`PUT` with `Content-Range`, `Upload-Offset`) and cleans up unfinished uploads after 24 h; downloads continue `.part` files with `Range`. Verified before use, retried with backoff.
- Session window: media folder setting (default `<REAPER resource path>/ReaCollab`) and transfer progress; `ReaCollab_GetStatus` reports it under `media`.
- Joining replaces the open project's content as before; no `.rpp` is generated (ARCHITECTURE.md §10).
- Tests: range uploads (store and HTTP), media references and path rewriting (with a synthetic audio chunk fixture), incremental SHA-256, engine behavior with fake media (upload before submit, retries, `missing_media`, hashing in progress, download and refresh, refresh deferred during playback); the network test transfers files between two clients over the real server, including an interrupted upload and download.
- Not handled: file paths inside plugin states (e.g. sampler plugins) and the media of subprojects.
- Not yet verified in REAPER itself.

### M4 – Playback deferral
- Incoming changes are held back while playing or recording and applied after stop, in order and in one UI refresh block. Setting per user in the session window ("Hold others' changes": while playing or recording (default), only while recording, never); stored in ExtState.
- Held-back transactions are merged per object (only the newest state is kept), and their states are downloaded during playback.
- Your own edits are still sent during playback. Taking over a track with held-back changes (e.g. selecting it) applies them first; editing an object someone else changed during playback replaces your edit with their version, with a notice.
- The session window shows "N changes wait for playback to stop"; `ReaCollab_GetStatus` reports `pending_changes`, `deferring` and `defer_mode` under `sync`.
- Fixed: a change from someone else that arrived right before the ack of your own change could be skipped (M3). Fixed: a track added locally while a remote track list change was applied was not added to the session's track list.
- Fixed: the extension did not compile on macOS/Linux (`std::min` clashed with SWELL's `min` macro; `NOMINMAX` is now set there too). Built and tested locally on macOS (universal, arm64 and x86_64 via Rosetta); CI still builds Windows only.
- Tests: deferral, merging, modes, takeover, conflicting edits, the ack race and the track list fix with the fake project; the network test holds back a change on one side against the real server.
- Not yet verified in REAPER itself (no REAPER installation on the development Mac).

### M3 – Object sync
- Tracks (items, takes, FX and their parameters, envelopes, sends, volume/pan, …), the master track, the track list (order, folders, adding/removing tracks), the tempo map and markers/regions sync between all participants.
- Change detection on REAPER's main thread: project change count plus a full check every 3 s, 150 ms debounce, one transaction per detection. Track chunks are normalized (UI-only and machine-specific fields removed, send sources stored as GUIDs instead of indices); the field list was measured in REAPER 7.39 and is covered by fixture tests.
- Locks: changing a track nobody holds takes an implicit lock; global objects use 2 s TTL locks. Changes to objects someone else holds are reverted with a notice, together with what is tied to them (moved items, created/deleted tracks and the track list).
- Joining: a session with content replaces the open project; an empty session takes the host's project; other participants wait for the host. Reconnects catch up via `sync.since` (missed transactions or a snapshot); a transaction whose ack was lost is recognized.
- Blob client (HTTP `GET`/`PUT /blobs`) for snapshot states, large states (> 16 MiB) and states that are not valid UTF-8.
- Session window shows the sync state ("In sync", "Syncing…", "Waiting for the host…"); `ReaCollab_GetStatus` reports it under `sync`.
- Tests: SHA-256, chunk normalization with real REAPER chunks, state formats, sync engine scenarios with a fake project (publish, join, remote edits, reverts, item moves, rejects, reconnect); the network test runs two sync engines against the real server (join, edits, revert, add/delete tracks, uploaded big state, reconnect).
- Verified with two REAPER 7.39 instances: join, volume/pan, FX parameter, item move, envelope point, marker, tempo marker, new/deleted track, reorder, rename, new send and FX all end up identical; an edit of a track the other person holds is undone.
- Not yet: media files (audio items must exist at the same path everywhere, M5), deferring changes during playback (M4), the project's base time signature.
- CI: the extension is built and tested on Windows only for now; Linux and macOS are disabled until their builds are fixed.

### M2 – Client connect, presence, locks
- Extension connects to the server over WebSocket (IXWebSocket on its own network thread, no TLS yet; messages are handled on REAPER's main thread). Reconnects with backoff (1–30 s), reuses the session token, and falls back to the password if the token expired.
- Session window (ReaImGui): connect form (server, session, name, password, create session), disconnect, list of people with color and online state, track list with "being edited by", notices. Without ReaImGui the action explains how to install it.
- Lock on selection: selecting a track requests its lock, deselecting releases it after 2 s. Tracks locked by others give a notice and are taken over automatically when they become free. Presence (play state, edit cursor, selected tracks) is sent at most 4 times per second. Disconnecting releases all locks.
- ReaScript API: `ReaCollab_Connect`, `ReaCollab_Disconnect`, `ReaCollab_GetStatus`.
- Settings (server, session, name) persist via ExtState; the password is not stored.
- Dependencies: IXWebSocket 13.0.0 and nlohmann/json 3.12.0 as submodules; ReaImGui's C++ header (v0.10.0.5) downloaded at configure time with a pinned hash.
- Tests: session client unit tests with a fake transport; the host test checks the new registrations (timer, control surface, script API); a network test runs two clients against a real server (both select the same track, denial notice, automatic takeover after release, presence, disconnect releases locks). CI builds the server and runs it.
- Verified with two REAPER 7.39 instances on one machine: both see each other, and a track locked by one cannot be locked by the other.

### M1 – Server core
- WebSocket endpoint `/ws` with `hello` handshake: session creation (optionally protected by `REACOLLAB_CREATE_PASSWORD`), bcrypt session passwords, stable user identity per name, bearer tokens (1 h sliding) for reconnects and blob access; a second connection of the same user replaces the first.
- Presence and `user.joined` / `user.left`; heartbeat: locks are released 15 s after the last message, so quick reconnects keep them.
- Lock manager: first come first served, `lock.result` with granted/denied, TTL locks for global objects, atomic multi-object requests, `lock.changed` broadcasts.
- Operation log in SQLite with materialized state: transactions validated (lock ownership, `before_hash`, states and media present) and committed atomically with consecutive `seq`; idempotent resubmits; `op.ack` / `op.reject` / `op.broadcast` in one consistent order per session.
- Blob store: content-addressed per session, hash verified on upload, size limit, `Range` downloads.
- Reconnect via `sync.since`: missed transactions, or a snapshot when more than 1000 ops behind.
- Protocol documented in `docs/protocol.md`; design changes recorded in ARCHITECTURE.md (`lock.result`, inline `after_state` instead of `after_state_ref`, `REACOLLAB_CREATE_PASSWORD`).
- Tests: unit tests per package plus end-to-end tests with real WebSocket clients (lock races, stale hash rejection, reconnect sync, heartbeat timeout, restart persistence).
- CI: macOS build temporarily disabled to keep CI fast.

### M0 – Scaffold & CI
- Repository layout per ARCHITECTURE.md §14.
- Extension: CMake build (C++20) for Windows x64, macOS universal and Linux x64; REAPER SDK and WDL as git submodules; registers the action "ReaCollab: Show window" (placeholder dialog for now); `reacollab_core` library with a minimal unit-test runner; a host test that loads the built library through a fake REAPER host (entry point, action registration, dispatch, unload). Verified in REAPER 7.39 (Windows): the action is registered.
- Server: Go skeleton with `GET /healthz`, configuration via flags and `REACOLLAB_*` env vars, graceful shutdown, a `healthcheck` subcommand, Dockerfile (distroless, nonroot) and `docker-compose.yml`.
- CI: GitHub Actions for the extension (3-platform matrix, build and tests, artifacts) and the server (gofmt, vet, race tests, Docker smoke test).
