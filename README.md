# ReaCollab

Real-time collaboration for [REAPER](https://www.reaper.fm/): several people work remotely on the same REAPER project, and changes sync live.

> **Status:** early development. The extension connects to the server, shows who is online and locks the tracks you select (M2). Project changes are not synced yet (M3+), so it is not usable for real work yet. See [ARCHITECTURE.md](ARCHITECTURE.md) for the design and roadmap.

## Components

- **`extension/`**: the REAPER extension (C++20, CMake), `reaper_reacollab.{dll,dylib,so}`.
- **`server/`**: the self-hosted server (Go), one binary or a Docker image.

## Building

### Extension

Requirements: CMake 3.21+, and a C++20 compiler (Visual Studio 2022 on Windows, Xcode command-line tools on macOS, GCC/Clang on Linux).

```sh
git submodule update --init
cd extension
cmake --preset windows-x64      # or macos-universal / linux-x64
cmake --build --preset windows-x64
ctest --preset windows-x64
```

Copy the built `reaper_reacollab.*` into REAPER's `UserPlugins` folder (*Options → Show REAPER resource path*), then restart REAPER. The action list now contains **ReaCollab: Show window**.

The window needs [ReaImGui](https://github.com/cfillion/reaimgui) (install it via ReaPack: *Extensions → ReaPack → Browse packages → ReaImGui*). The build downloads ReaImGui's C++ header once at configure time; to build offline, pass `-DREACOLLAB_REAIMGUI_HEADER=/path/to/reaper_imgui_functions.h`.

The network test (`reacollab_net_test`) is skipped unless a server is running and `REACOLLAB_TEST_SERVER` points to it, e.g. `REACOLLAB_TEST_SERVER=127.0.0.1:8740 ctest --preset windows-x64`.

## Using it

1. Start a server (see below) somewhere everyone can reach.
2. In REAPER, run **ReaCollab: Show window**. Enter the server address (`host`, `host:port` or a `ws://` / `wss://` URL; the default port is 8740), a session name, your name and the session password. The first person ticks **Create session (I am the host)**.
3. Selecting a track locks it for you; the others see it as "being edited by" you in their window. Deselected tracks are released after 2 seconds. A track someone else is editing cannot be locked; you get a notice, and the lock is yours automatically once it is free while the track is still selected.

Server, session and name are remembered; the password is not.

### Script API

The extension registers ReaScript functions (Lua, EEL, Python):

| Function | Returns |
|---|---|
| `ReaCollab_Connect(server, session, userName, password, create)` | `""` on success, otherwise an error message |
| `ReaCollab_Disconnect()` | nothing |
| `ReaCollab_GetStatus()` | `connected` (bool), status JSON (state, session, users, locks, notices) |

### Server

Requirements: Go 1.26+.

```sh
cd server
go test ./...
go run ./cmd/reacollab-server            # listens on :8740
curl http://localhost:8740/healthz
```

Or with Docker:

```sh
cd server
docker compose up -d
```

Configuration (flags override environment variables):

| Env var | Flag | Default |
|---|---|---|
| `REACOLLAB_LISTEN` | `-listen` | `:8740` |
| `REACOLLAB_DATA_DIR` | `-data-dir` | `./data` |
| `REACOLLAB_MAX_BLOB_SIZE` | `-max-blob-size` | `2GiB` |
| `REACOLLAB_PLUGIN_TTL` | `-plugin-ttl` | `24h` |
| `REACOLLAB_LOG_LEVEL` | `-log-level` | `info` |
| `REACOLLAB_CREATE_PASSWORD` | (env only) | unset: anyone who reaches the server may create sessions |

The server stores everything in the data directory: `reacollab.db` (SQLite: sessions, users, operation log, current state) and `blobs/` (track states, media). The WebSocket protocol is documented in [docs/protocol.md](docs/protocol.md).

## License

MIT, see [LICENSE](LICENSE).
