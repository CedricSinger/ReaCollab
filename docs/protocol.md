# ReaCollab protocol (v1)

This document is the reference for client ↔ server communication. It must stay in sync with
`server/internal/protocol` (Go types) and the extension's `net/` code.

## Transport

| Channel | Use |
|---|---|
| `GET /ws` | WebSocket, JSON text frames, one message per frame |
| `PUT /blobs/{sha256}` | upload a blob (state, media, plugin package) |
| `GET /blobs/{sha256}`, `HEAD /blobs/{sha256}` | download / check a blob; supports `Range` for resuming |
| `PUT`/`GET`/`HEAD /packages/{sha256}` | plugin packages (M7): same rules as `/blobs`, separate store, short-lived |
| `GET /healthz` | liveness: `{"status":"ok","version":"…","protocol":1}` |

Blob requests need `Authorization: Bearer <token>` (from `welcome`). Blobs are partitioned per
session: a token only sees its own session's blobs. Hashes are lowercase hex SHA-256 of the exact
bytes; the server verifies them on upload (`422` on mismatch, `413` if larger than
`REACOLLAB_MAX_BLOB_SIZE`). Uploading an existing blob returns `200` instead of `201`.

### Resumable uploads (M5)

Large blobs (media) can be uploaded in pieces. Each piece is a `PUT /blobs/{sha256}` with
`Content-Range: bytes <first>-<last>/<total>` and exactly that many bytes. Pieces must be sent in
order: `<first>` has to equal what the server has stored so far.

| Response | Meaning |
|---|---|
| `202` + `Upload-Offset: n` | piece stored, `n` bytes so far; send the next one from `n` |
| `201` / `200` | last piece: verified and stored (`200`: the blob existed already) |
| `409` + `Upload-Offset: n` | wrong `<first>`: continue from `n` |
| `422` | the complete content does not match the hash; the stored part is discarded |
| `413` | `<total>` exceeds `REACOLLAB_MAX_BLOB_SIZE` |
| `400` | malformed `Content-Range`, or `Content-Length` does not match it |

If the connection drops in the middle of a piece, the bytes that arrived are kept. `HEAD` (or
`GET`) of a blob that does not exist yet answers `404` with `Upload-Offset: n` when `n > 0` bytes of
it are stored, so a client continues from there. Unfinished uploads are deleted after 24 hours
without progress.

Downloads resume with `Range: bytes=<n>-` (`206`).

## Envelope

Every WebSocket message carries:

```json
{ "type": "lock.request", "id": "42", "v": 1, "...": "type-specific fields" }
```

- `type`: message type (below).
- `id`: chosen by the client for requests; the server echoes it in the direct response. Server-initiated messages have no `id`.
- `v`: protocol version, always `1`. Other values get `error` / `unsupported_version`.

Errors that are not covered by a specific response type:

```json
{ "type": "error", "id": "42", "v": 1, "code": "bad_request", "message": "…" }
```

Codes: `bad_request`, `unsupported_version`, `auth_failed`, `session_not_found`, `forbidden`,
`not_implemented`, `internal`. Errors during the handshake close the connection; later ones do not.

## Objects

| `type` | `id` | |
|---|---|---|
| `track` | track GUID, e.g. `{0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0}` | |
| `master`, `tracklist`, `tempo`, `markers`, `project` | same as the type | global, cannot be deleted; `project` is accepted but not sent by clients yet |
| `render` | track GUID | rendered audio of that track (M8); may be deleted |

An object reference is `{"type": "track", "id": "{…}"}`.

## Handshake

The first message must be `hello` (within 10 s):

```json
{ "type": "hello", "id": "1", "v": 1,
  "session": "band-demo", "password": "…", "user_name": "Alice", "color": "#e6194b",
  "client_version": "0.2.0", "reaper_version": "7.39/x64",
  "create": false, "create_password": "" }
```

- `session`: `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`.
- `user_name`: 1–64 characters, case-insensitive identity within the session. The same name
  always maps to the same `user_id`, so locks and history survive reconnects.
- Instead of `password` + `user_name`, a client may send `token` (from a previous `welcome`) to
  resume as the same user. Tokens expire 1 h after their last use and do not survive a server restart.
- `create: true` creates the session if it does not exist (the host). If it exists, this is a
  normal join. If the server sets `REACOLLAB_CREATE_PASSWORD`, `create_password` must match.
- `color` is optional; the server picks one from the user name otherwise.

A second connection of the same user replaces the first (the old one is closed).

Response:

```json
{ "type": "welcome", "id": "1", "v": 1,
  "session": "band-demo", "user_id": "uuid", "token": "…", "token_expires": "2026-12-15T19:00:00Z",
  "seq": 1042, "server_version": "0.2.0",
  "users": [ { "id": "uuid", "name": "Alice", "color": "#e6194b", "online": true,
               "presence": { "play_state": "stopped", "cursor": 12.5, "selected_tracks": ["{…}"] } } ],
  "locks": [ { "object": { "type": "track", "id": "{…}" }, "holder": "uuid" } ],
  "manifests": [ { "user_id": "uuid", "platform": "windows", "arch": "x86_64", "plugins": [ … ] } ] }
```

`manifests`: the plugin lists of the users who sent one since the server started (see Plugins).

`seq` is the session's current sequence number. A client that already has local state sends
`sync.since` next; a fresh client requests `sync.since` with `last_seq: -1` (→ snapshot).

## Heartbeat & presence

- Clients send `ping` every 5 s; the server answers `pong`. **Any** message counts as a heartbeat.
- After 15 s without a message the server closes the connection and releases all locks of that
  user. A connection that drops is not released immediately: reconnecting within 15 s keeps the locks.
- `user.joined` / `user.left` (`{"user": {…}}`) are broadcast when a user's connection state changes.
- `presence` (client → server): `{ "play_state": "playing", "cursor": 12.5, "selected_tracks": [...] }`.
  The server stores it and broadcasts it with `user_id` to the others. UI only.

## Locks

```json
{ "type": "lock.request", "id": "7", "v": 1,
  "objects": [ { "type": "track", "id": "{…}" } ], "ttl_ms": 0, "atomic": false }
```

- First come, first served. Objects already held by the requester are granted again.
- `ttl_ms > 0`: the lock expires unless renewed; a committed op on the object renews it. Used for
  implicit locks on global objects (§7 of ARCHITECTURE.md: 2000 ms).
- `atomic: true`: all objects or none (e.g. moving an item between two tracks).
- At most 1000 objects per request.

Response (always exactly one):

```json
{ "type": "lock.result", "id": "7", "v": 1,
  "granted": [ { "type": "track", "id": "{…}" } ],
  "denied":  [ { "object": { "type": "track", "id": "{…}" }, "holder": "uuid" } ] }
```

`lock.release` (`objects`) frees locks held by the sender; no response.

Every change is broadcast to the other clients:

```json
{ "type": "lock.changed", "v": 1, "changes": [ { "object": {…}, "holder": "uuid" } ] }
```

`holder: ""` means released (explicitly, by TTL expiry or by heartbeat timeout).

## Operations

A transaction is submitted with `op.submit`:

```json
{ "type": "op.submit", "id": "9", "v": 1, "tx_id": "uuid", "label": "Track volume change",
  "ops": [ {
    "op_id": "uuid", "kind": "edit",
    "object_type": "track", "object_id": "{…}",
    "before_hash": "sha256", "after_hash": "sha256",
    "after_state": "<normalized chunk text, optional>",
    "reverts_op_id": null,
    "media_refs": ["sha256"],
    "fx_refs": [ { "format": "VST3", "id": "…", "name": "ReaEQ" } ]
  } ] }
```

- `after_hash` is the SHA-256 of the normalized state **and** its blob key.
- The state is either sent inline as `after_state` (the server verifies and stores it) or uploaded
  beforehand with `PUT /blobs/{after_hash}`. Inline is simpler and faster for typical track chunks;
  use the upload for very large states (the WebSocket message limit is 32 MiB).
- Kinds: `create` (`before_hash: null`), `edit`, `delete` (`after_hash: null`, tracks only),
  `undo` / `redo` (`reverts_op_id` required), `restore`. `undo`, `redo` and `restore` may also
  create (`before_hash: null`) or delete (`after_hash: null`, tracks only) an object.
- `reverts_op_id` must name an op of the **same author** on the **same object**: an undo names an
  op of the step it reverts, a redo names the undo op it reverts (ARCHITECTURE.md §9).
- `label` (optional, transaction level, at most 256 bytes): a description for the history, e.g.
  REAPER's undo description. It is stored and included in broadcasts, `sync.ops` and history.
- One object at most once per transaction; up to 10 000 ops.

Server checks, in order (the first failure rejects the whole transaction; nothing is applied):

| Check | Reject `reason` | Extra fields |
|---|---|---|
| structure | `invalid` | `message` |
| sender holds the lock of every object | `lock` | `conflicts[].holder` |
| inline `after_state` matches `after_hash`; uploaded states exist | `invalid` / `missing_state` | `missing` (hashes) |
| every `media_refs` blob exists | `missing_media` | `missing` |
| `before_hash` equals the server's current hash | `stale_before_hash` | `conflicts[].current_hash` |
| `reverts_op_id` exists and is the sender's op on the same object, `op_id`s unused | `invalid` | `message` |

```json
{ "type": "op.reject", "id": "9", "v": 1, "tx_id": "uuid", "reason": "stale_before_hash",
  "message": "…", "conflicts": [ { "object": {…}, "current_hash": "sha256" } ], "missing": [] }
```

After `missing_*`: upload the listed blobs and resubmit. After `stale_before_hash`: fetch the
current state (`GET /blobs/{current_hash}`), apply it locally, and drop or redo the local change.

On success the sender gets

```json
{ "type": "op.ack", "id": "9", "v": 1, "tx_id": "uuid", "ts": "…", "seqs": [1043] }
```

(`seqs` in op order) and every other client gets

```json
{ "type": "op.broadcast", "v": 1, "tx_id": "uuid", "author": "uuid", "ts": "…", "label": "…",
  "ops": [ { "seq": 1043, "…": "as submitted" } ] }
```

`after_state` is included in broadcasts only if it was sent inline and is at most 256 KiB;
otherwise receivers fetch `GET /blobs/{after_hash}`.

**Idempotency:** resubmitting a `tx_id` that was already committed (e.g. the ack was lost in a
reconnect) returns the original `op.ack` again and does not broadcast twice.

All acks, broadcasts and lock changes of a session are produced in one order; every client sees
them in increasing `seq`.

## Sync

```json
{ "type": "sync.since", "id": "3", "v": 1, "last_seq": 1040 }
```

If the client is at most 1000 ops behind:

```json
{ "type": "sync.ops", "id": "3", "v": 1, "seq": 1043, "transactions": [ { "tx_id": "…", "author": "…", "ts": "…", "ops": [ … ] } ] }
```

Otherwise (or if `last_seq` is negative or ahead of the server):

```json
{ "type": "sync.snapshot", "id": "3", "v": 1, "seq": 1043,
  "objects": [ { "object": {…}, "hash": "sha256", "seq": 1001 } ] }
```

The client fetches each state with `GET /blobs/{hash}`; objects not listed do not exist.
Transactions in `sync.ops` never carry inline states.

## History (M6)

```json
{ "type": "history.request", "id": "5", "v": 1, "before_seq": 0, "limit": 200 }
```

Returns up to `limit` (1–500) whole transactions whose seqs are below `before_seq` (`0`: the
newest), in increasing seq, without inline states:

```json
{ "type": "history.result", "id": "5", "v": 1, "more": true,
  "transactions": [ { "tx_id": "…", "author": "…", "ts": "…", "label": "…", "ops": [ … ] } ] }
```

`more` tells whether older transactions exist; ask again with `before_seq` = the first seq of the
oldest transaction received. A bad `limit` gets `error` / `bad_request`.

```json
{ "type": "state.request", "id": "6", "v": 1, "seq": 1001 }
```

Returns every object that existed right after `seq` (0 … current seq) with its hash then; fetch
the states with `GET /blobs/{hash}` (used to restore the project to a point in history):

```json
{ "type": "state.result", "id": "6", "v": 1, "seq": 1001,
  "objects": [ { "object": {…}, "hash": "sha256", "seq": 998 } ] }
```

## Plugins (M7)

### Manifests

A client sends the plugins installed on its machine after every connect, and again after a
rescan. The server keeps the latest manifest per user in memory (it does not survive a restart),
broadcasts it to everyone else and includes all manifests in `welcome`.

```json
{ "type": "plugin.manifest", "id": "7", "v": 1,
  "platform": "macos", "arch": "arm64",
  "plugins": [ { "format": "VST3", "name": "Surge XT (Surge Synth Team)", "ident": "Surge XT.vst3",
                 "file": "Surge XT.vst3", "version": "1.3.4", "instrument": true } ] }
```

The broadcast carries `user_id` (ignored when a client sends it). `format`: `VST`, `VST3`, `CLAP`,
`AU`, `JS`, `LV2`, `DX`; `name` without REAPER's prefix (`VST3i: `); `ident` as REAPER reports it
(`EnumInstalledFX`); `version` when known. Limits: 20 000 plugins, 1 KiB per string field;
`platform` and `arch` are required (`windows`/`macos`/`linux`, `x86_64`/`arm64`/…).

### Transfer

Nothing is sent without the owner's consent. A transfer is one request id (chosen by the
requester, 1–64 characters, unique among open requests of the session):

1. Requester → server: `plugin.request` with `to` (an online user) and the `plugin` entry from
   that user's manifest. The server forwards it to `to`, adding `from`.
2. Owner: packs the plugin, uploads the package with `PUT /packages/{sha256}`, then sends
   `plugin.offer` with the package description. Only the user a request was sent to may offer, and
   only after the upload is complete. The server forwards it to the requester, adding `from`.
3. Requester: downloads `GET /packages/{sha256}` (after the user agreed), installs, and sends
   `plugin.received`. The server deletes the package and tells the owner (`from`: the requester).

Either side ends a request with `plugin.decline` (owner: refuses; requester: discards the request
or the offer); the server forwards it, adding `from`, and deletes an uploaded package.

```json
{ "type": "plugin.request", "id": "8", "v": 1, "request_id": "r-1a2b", "to": "uuid",
  "plugin": { "format": "VST3", "name": "Surge XT (Surge Synth Team)", "file": "Surge XT.vst3" } }
{ "type": "plugin.offer", "id": "9", "v": 1, "request_id": "r-1a2b",
  "package": { "hash": "sha256", "size": 48213992, "format": "VST3", "name": "Surge XT (Surge Synth Team)",
               "version": "1.3.4", "platform": "macos", "arch": "arm64" } }
{ "type": "plugin.decline", "id": "10", "v": 1, "request_id": "r-1a2b", "reason": "not available" }
{ "type": "plugin.received", "id": "11", "v": 1, "request_id": "r-1a2b" }
```

Errors (`error` with the message's `id`): `bad_request` (invalid fields, own user as `to`,
request id in use, more than 100 open requests, offer before the upload), `not_found` (no such
request, or the other side is not online). Open requests and packages that were not picked up
are deleted after `REACOLLAB_PLUGIN_TTL` (default 24 h); requests are kept in memory only.

### Packages

A package is a ZIP file (deflate, no ZIP64, so below 4 GiB):

| Entry | |
|---|---|
| `reacollab-package.json` | `{"format", "name", "version", "items": [...], "extras": [...]}` |
| `plugin/<item>` | the plugin: a file or a bundle folder (`Foo.vst3/…`); JSFX by their path below `Effects/` |
| `extra/<name>` | files or folders the owner added (presets, data) |

Unix modes are kept (executables, symlinks inside macOS bundles). Receivers refuse entries with
absolute paths, `..`, backslashes or drive letters, symlinks that point outside the package, and
anything that would replace an existing file.

## Plugin data files (M7)

Files a plugin loads by path (samples, impulse responses) can be registered per FX. A track's
registrations travel in its normalized state as one line before the closing `>`:

```
RCFXFILES v1;{FX GUID}|<sha256>|<file name>|<path on the sender's machine>;...
```

Fields are percent-encoded (`%`, `|`, `;`, blanks, quotes, control characters). The files are
media: their hashes are listed in `media_refs` and they are uploaded to `/blobs` before the
transaction. Receivers download them into their plugin data folder and replace the sender's path
in the plugin's state by their own.

## Rendered audio (M8)

A `render` object holds the audio of a track rendered by a participant who has all of its
plug-ins, for participants who do not. Its state:

```
<RENDER
INPUT <sha256 of what was rendered>
LENGTH <seconds>
RATE <sample rate>
BY <user id of the renderer>
<SOURCE WAVE
FILE "media/<sha256>/<name>.wav"
>
>
```

The audio file is media: its hash is in `media_refs` and it is uploaded to `/blobs` before the
transaction. Render objects are locked like the other global objects (implicitly, with a TTL).
Clients send them in transactions of their own, labeled `Rendered audio`. The server treats
them like any other object. There is no `render.status` message: each client derives the state
of a render from the server states.
