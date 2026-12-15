#include "plugin/control_surface.h"

#include "plugin/app.h"

namespace reacollab::plugin {

void ControlSurface::SetTrackListChange() { app_.MarkProjectDirty(); }
void ControlSurface::SetSurfaceSelected(MediaTrack*, bool) { app_.MarkProjectDirty(); }
void ControlSurface::OnTrackSelection(MediaTrack*) { app_.MarkProjectDirty(); }
void ControlSurface::SetPlayState(bool, bool, bool) { app_.MarkProjectDirty(); }

}  // namespace reacollab::plugin
