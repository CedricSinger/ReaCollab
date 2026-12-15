# Changelog

## Unreleased

### M0 – Scaffold & CI
- Repository layout per ARCHITECTURE.md §14.
- Extension: CMake build (C++20) for Windows x64, macOS universal and Linux x64; REAPER SDK and WDL as git submodules; registers the action "ReaCollab: Show window" (placeholder dialog for now); `reacollab_core` library with a minimal unit-test runner; a host test that loads the built library through a fake REAPER host (entry point, action registration, dispatch, unload). Verified in REAPER 7.39 (Windows): the action is registered.
- Server: Go skeleton with `GET /healthz`, configuration via flags and `REACOLLAB_*` env vars, graceful shutdown, a `healthcheck` subcommand, Dockerfile (distroless, nonroot) and `docker-compose.yml`.
- CI: GitHub Actions for the extension (3-platform matrix, build and tests, artifacts) and the server (gofmt, vet, race tests, Docker smoke test).
