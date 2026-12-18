# ReaCollab

Real-time collaboration for [REAPER](https://www.reaper.fm/): several people work remotely on the same REAPER project, and changes sync live.

> **Status:** early development. Project changes sync live between participants (M3): tracks, items, FX, envelopes, sends, the track list, tempo map and markers. Changes from others wait while you play or record (M4). Audio files are transferred (M5). Shared history with per-person undo (M6), plug-in exchange and plug-in data files (M7), and rendered audio for plug-ins someone does not have (M8). What is not synchronized: [docs/sync-coverage.md](docs/sync-coverage.md). Tested with two REAPER 7.39 instances on one Windows machine; not yet between two machines over the internet, and not yet on macOS or Linux. Good for testing, not for real sessions yet. See [ARCHITECTURE.md](ARCHITECTURE.md) for the design and roadmap.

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
2. **Host:** open the project to share, run **ReaCollab: Show window**, enter the server address (`host`, `host:port` or a `ws://` URL; the default port is 8740; encrypted `wss://` is not supported yet, see [Testing with someone](#testing-with-someone)), a session name, your name and a password, tick **Create session (I am the host)** and connect. If the server sets `REACOLLAB_CREATE_PASSWORD`, enter it under **Server create password** (only needed to create a session, not to join one). Your project becomes the session's content; its audio files are uploaded first (the window shows the progress).
3. **Everyone else:** open a **new, empty project tab**, then connect with the same session name and password (without ticking "Create session"). Joining replaces the tracks, tempo map and markers of the open project with the session's. Audio files are downloaded into the **Media folder** (default: `ReaCollab` in REAPER's resource folder); until a file is there its items show as offline. Save the project wherever you like.
4. Selecting a track locks it for you; the others see it as "being edited by" you. Deselected tracks are released after 2 seconds. Editing a track nobody holds (e.g. a fader in the mixer) locks it briefly as well. If you change a track someone else is editing, your change is undone and you get a notice.
5. While you play or record, other people's changes wait and are applied when you stop (the window shows how many are waiting). Your own changes are sent right away. You can change this under **Hold others' changes**.
6. Recorded and newly imported audio is uploaded automatically after recording stops; the others get it the same way.
7. **Undo:** in a session, use **ReaCollab: Undo** and **ReaCollab: Redo** instead of REAPER's undo. Bind them to Ctrl+Z / Ctrl+Shift+Z (Cmd on macOS) in the Actions list. They undo only your own changes, for everyone; if someone changed the same track since, the undo is refused with a notice that says who. Outside of a session they are REAPER's normal undo/redo. REAPER's own undo still works, but in a session its result is treated as a new change.
8. **History:** **ReaCollab: Show history** (or **History** in the session window) lists every change of the session: when, who, what and which tracks. **Restore** puts the whole project back to the state right after an entry; every changed track must be free for that, and the restore can itself be undone.
9. **Plugins:** **ReaCollab: Show plugins** (or **Plugins** in the session window) lists the plug-ins the project uses that are not installed on your machine, and who has them. **Ask** sends that person a request; they see the plug-in's files, can add presets or data files, and choose **Send** or **Decline**. You then get **Install** / **Discard**. Installed plug-ins go to the per-user plug-in folders (changeable under **Folders and limits**, JSFX into REAPER's `Effects` folder); nothing that exists is replaced, and ReaCollab starts REAPER's scan for new plug-ins. Only plug-ins for your operating system and processor can be requested. Only pass on plug-ins whose license allows it (free and open-source ones): ReaCollab does not check licenses, and a plug-in is a program that runs with your rights. You are asked to confirm this once.
10. **Plugin files:** samplers and convolution reverbs load files by path. In the plugins window, under **Plugin files**, select the track, open the FX and **Share** the file (**Find files** lists the paths in the plug-in's state; **Add a file…** picks any file). The file is sent with the track; the others get it in their **plugin data folder** (default `plugin-data` in the media folder) and their plug-in is pointed there, also on another operating system. This works for ReaSamplOmatic5000 and for VST, VST3 and CLAP plug-ins that store the path as text (or as JUCE XML); if a plug-in does not accept the new path, a notice says so.
11. **Rendered audio:** for a track whose plug-ins you do not have (for example a licensed instrument), someone who has them renders the track in the background and you hear that audio on a local track "<name> [rendered]" at the end of your project; the real track is muted for you. You keep editing the real track as usual (MIDI notes, items, fader, mute): the plug-in's settings stay intact, and a few seconds after a change the renderer's machine renders it again and you get the new audio. The plugins window shows the state under **Rendered audio**. Rendering waits until the renderer stops playback and briefly shows REAPER's render window on their machine.

Server, session, name and media folder are remembered; the password is not.

### Testing with someone

What each of you needs:

- **REAPER 7 on Windows.** The extension is built and tested on Windows only for now. Use the same REAPER version if you can.
- **ReaImGui** (via ReaPack, see [Building](#building)).
- **`reaper_reacollab.dll`**: build it (see [Building](#building)), or download it from GitHub: *Actions → extension → the latest green run on `main` → Artifacts → `reaper_reacollab-windows-x64`*. Put it into REAPER's `UserPlugins` folder and restart REAPER.

One of you runs the **server**: build it (see [Server](#server)) or download it from *Actions → server → Artifacts → `reacollab-server`* (`reacollab-server-windows-x64.exe`, `-linux-x64`, `-macos-arm64`), then start it, e.g. `reacollab-server-windows-x64.exe -data-dir C:\ReaCollab-data`. It listens on port 8740.

The other person must be able to reach that port. ReaCollab has no encryption of its own yet (passwords, project and audio travel unencrypted), so do not open the port to the internet. Use **[Tailscale](https://tailscale.com)** (free for this): both install it and sign in; the server's owner either invites the other person to their tailnet or shares just the server's machine with them (*Share* in the Tailscale admin console). The server address is then the machine's Tailscale name or IP, e.g. `my-pc:8740` or `100.101.102.103:8740`. On Windows, allow `reacollab-server` through the firewall when Windows asks (if the check below fails, look there first). Check from the other machine: `http://<address>:8740/healthz` in a browser should show `"status":"ok"`.

Then:

1. Agree on project settings first (sample rate, pan law; see [What is not synchronized](#what-is-not-synchronized)), and ideally on the plug-ins you use.
2. The host opens the project, **ReaCollab: Show window**, server address, a session name, their name, a password, ticks **Create session**, enters the server's create password if it has one (`REACOLLAB_CREATE_PASSWORD`; guests do not need it) and connects. Wait until the window says "In sync" (audio files are uploaded first).
3. The other person opens a **new, empty project tab** and connects with the same session name and password. Their project is replaced by the session's.
4. Bind **ReaCollab: Undo/Redo** to Ctrl+Z / Ctrl+Shift+Z (see 7 above).

Good to know:

- After recording, REAPER asks whether to keep the new files (if that prompt is on); the recording is sent once you answered.
- While REAPER is not the active window it takes media offline (a REAPER preference); that is normal and not a sync problem.
- If the other person lacks a plug-in, REAPER warns when opening the project; the track plays as rendered audio (see 11) or they can ask for the plug-in (see 9). A JSFX received while REAPER runs works right away but shows its file name until REAPER is restarted.
- If something goes wrong: the session window shows the state and notices; `ReaCollab_GetStatus()` (Script API below) returns everything as JSON; the server prints a log line for every join, leave and heartbeat timeout.

### What is not synchronized

ReaCollab shares tracks (with items, MIDI, envelopes, FX and plug-in states, sends), the master track, track order and folders, the tempo map and markers. The most important things it does **not** share:

- **Project settings** (Project Settings dialog and other project-wide options): sample rate, default pan law, default pitch shift mode, item mix behavior, timebase, base time signature, track group names, project notes, render settings, project-level script data. Agree on them before you start; settings such as pan law and pitch shift mode can change the sound.
- **Your own view and machine:** selection, zoom, time selection, track heights, folder collapse, FX windows, record arm and inputs, monitoring, hardware outputs, audio and MIDI devices, REAPER's preferences.
- **Plug-ins and licenses:** plug-ins are only sent when you ask for them and the owner agrees; licenses never. Files a plug-in loads (samples, impulse responses) only when registered (see 10); installed sample libraries not at all. Tracks with plug-ins you do not have play as rendered audio while someone who has them is online (see 11); FX on their parent folder and their sends are not heard then.
- **Some media:** files that do not exist on the sender's machine, and the media used inside subprojects.

Some things that look personal are shared because REAPER keeps them in the track, e.g. hiding a track in the Track Manager or setting a track's automation mode. The full list, part by part: [docs/sync-coverage.md](docs/sync-coverage.md).

### Script API

The extension registers ReaScript functions (Lua, EEL, Python):

| Function | Returns |
|---|---|
| `ReaCollab_Connect(server, session, userName, password, create)` | `""` on success, otherwise an error message |
| `ReaCollab_Disconnect()` | nothing |
| `ReaCollab_GetStatus()` | `connected` (bool), status JSON (state, session, seq, users, locks, notices, `sync`: phase, status, pending changes, whether changes are held back, defer mode; `media`: folder, transfers, progress; `history`: loaded entries, what Undo/Redo would revert, a running undo/redo/restore; `plugins`: number of installed plug-ins, missing plug-ins with their owners, transfers; `renders`: per track that needs rendered audio its status, renderer, who needs it and the plug-ins missing here) |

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

The server stores everything in the data directory: `reacollab.db` (SQLite: sessions, users, operation log, current state), `blobs/` (track states, media) and `packages/` (plugin packages on their way from one user to another; deleted once installed, or after `REACOLLAB_PLUGIN_TTL`). The WebSocket protocol is documented in [docs/protocol.md](docs/protocol.md).

## License

MIT, see [LICENSE](LICENSE).
