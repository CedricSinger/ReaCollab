#include "test.h"

int main() {
  for (const auto& t : rctest::Registry()) {
    const int before = rctest::Failures();
    t.fn();
    std::cout << (rctest::Failures() == before ? "[ OK ] " : "[FAIL] ") << t.name << "\n";
  }
  std::cout << rctest::Registry().size() << " tests, " << rctest::Failures()
            << " failed checks\n";
  return rctest::Failures() == 0 ? 0 : 1;
}
