# ReaCollab

Real-time collaboration for [REAPER](https://www.reaper.fm/): several people work remotely on the same REAPER project, and changes sync live.

> **Status:** early development. The server core (M1) is done; the extension does not connect to it yet (M2). Nothing usable for end users yet. See [ARCHITECTURE.md](ARCHITECTURE.md) for the design and roadmap.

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
