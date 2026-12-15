#include "core/version.h"
#include "test.h"

TEST_CASE("version string is semver-like") {
  const auto v = reacollab::Version();
  CHECK(!v.empty());
  CHECK(v.find('.') != std::string_view::npos);
}

TEST_CASE("protocol version starts at 1") { CHECK(reacollab::kProtocolVersion == 1); }
