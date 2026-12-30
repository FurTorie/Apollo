/**
 * @file tests/unit/test_client_screens_policy.cpp
 * @brief Tests for additional screens of a paired client.
 */
#include "../tests_common.h"

#include <src/client_screens_policy.h>

TEST(ClientScreensPolicy, AcceptsOnlyValidScreens) {
  const auto screen = client_screens::parse("2", "1", "left", "end");
  ASSERT_TRUE(screen);
  EXPECT_EQ(screen->index, 2);
  EXPECT_EQ(screen->anchor, 1);
  for (const auto index : {"", "0", "8", "-1", "1x", "99999999999"}) {
    EXPECT_FALSE(client_screens::parse(index, "0", "left", "end")) << index;
  }
  EXPECT_FALSE(client_screens::parse("1", "0", "inside", "end"));
  EXPECT_FALSE(client_screens::parse("1", "0", "left", "middle"));
}

TEST(ClientScreensPolicy, NeverFormsAnAnchorCycle) {
  EXPECT_FALSE(client_screens::parse("1", "1", "left", "start"));
  EXPECT_FALSE(client_screens::parse("1", "2", "left", "start"));
}

TEST(ClientScreensPolicy, KeepsThePrimaryChoice) {
  const auto screen = client_screens::parse("1", "0", "right", "start");
  ASSERT_TRUE(screen);
  const auto placement = client_screens::placement(*screen, "main", {{"primary", true}, {"edge", "left"}});
  EXPECT_EQ(placement["anchor_id"], "main");
  EXPECT_EQ(placement["edge"], "right");
  EXPECT_EQ(placement["primary"], true);
  EXPECT_FALSE(client_screens::placement(*screen, "main", nullptr).contains("primary"));
}
