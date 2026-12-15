#include "core/version.h"

#include "build_info.h"

namespace reacollab {

std::string_view Version() { return REACOLLAB_VERSION_STRING; }

}  // namespace reacollab
