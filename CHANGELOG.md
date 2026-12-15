# Changelog

## Unreleased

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
