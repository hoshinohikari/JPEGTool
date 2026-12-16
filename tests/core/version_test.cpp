#include <gtest/gtest.h>

#include "jpegtool/version.hpp"

TEST(JPEGToolVersion, MatchesTheConfiguredProjectVersion) {
  EXPECT_EQ(jpegtool::version(), "1.1.0");
}
