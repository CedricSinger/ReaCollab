# Chunk fixtures

Real track state chunks from REAPER 7.39 (`GetTrackStateChunk`, `isundo=false`), recorded before
and after pure UI actions. `test_chunk.cpp` checks that each UI action normalizes to the same state.

| File | Recorded after |
|---|---|
| `track_base.chunk` | a track with a MIDI item, ReaEQ, an FX parameter envelope and a send |
| `track_item_selected.chunk` | selecting the item |
| `track_fx_floating.chunk` | opening the ReaEQ window (ReaEQ also changes its own state here) |
| `track_fx_closed.chunk` | closing it again |
| `track_fxchain_open.chunk` | opening the FX chain window |
| `track_height.chunk` | closing it, then changing the track height |
| `track_armed.chunk` | arming the track for recording, with a different input |
| `track_envpoint_selected.chunk` | selecting an envelope point |
| `folder_base.chunk` / `folder_collapsed.chunk` | a folder track, then collapsing it |
| `send_receiver.chunk` / `send_receiver_reordered.chunk` | the send's receiver before and after moving the source track from index 1 to 3 |
| `master.chunk` | the master track |

`track_audio.chunk` is **synthetic** (written by hand after REAPER's RPP format, not recorded):
audio items with a plain source, a section source and a file name that needs `'` quoting.
Replace it with a recorded chunk when REAPER is at hand.
