#include "jpegtool/version.hpp"

#ifndef JPEGTOOL_VERSION
#define JPEGTOOL_VERSION "0.0.0"
#endif

namespace jpegtool {

std::string_view version() noexcept {
  return JPEGTOOL_VERSION;
}

}  // namespace jpegtool
