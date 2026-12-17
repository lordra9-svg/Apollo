// SPDX-License-Identifier: GPL-3.0-or-later
// Jumbo video packet sizing: the host offer and the client request clamp.

#include "src/video_packet.h"

#include <gtest/gtest.h>

TEST(VideoPacket, ConfiguredRoundsDownAndCaps) {
  using namespace video_packet;
  EXPECT_EQ(configured(0), 0);
  EXPECT_EQ(configured(1400), 0);
  EXPECT_EQ(configured(1408), 1408);
  EXPECT_EQ(configured(8192), 8192);
  EXPECT_EQ(configured(9000), MAX);
  EXPECT_EQ(configured(1401), 0);
  EXPECT_EQ(configured(1416), 1408);
}

TEST(VideoPacket, MtuThresholds) {
  using namespace video_packet;
  EXPECT_EQ(for_mtu(0), 0);
  EXPECT_EQ(for_mtu(1500), 0);
  EXPECT_EQ(for_mtu(9000), MAX);
  EXPECT_EQ(for_mtu(2000), 1904);
}

TEST(VideoPacket, OfferIsMinOfConfiguredAndRoute) {
  using namespace video_packet;
  EXPECT_EQ(offer(0, 9000), 0);
  EXPECT_EQ(offer(8192, 1500), 0);
  EXPECT_EQ(offer(8192, 9000), MAX);
  EXPECT_EQ(offer(1500, 9000), 1488);
}

TEST(VideoPacket, ClientSizeBounds) {
  using namespace video_packet;
  EXPECT_EQ(max_client_size(0), STOCK_MAX);
  EXPECT_EQ(max_client_size(1408), 1408);
  EXPECT_EQ(max_client_size(8192), MAX);

  EXPECT_FALSE(valid_client_size(-16, 0));
  EXPECT_FALSE(valid_client_size(0, 0));
  EXPECT_FALSE(valid_client_size(MIN - 1, 0));
  EXPECT_TRUE(valid_client_size(MIN, 0));
  EXPECT_TRUE(valid_client_size(992, 0));
  EXPECT_TRUE(valid_client_size(STOCK_PACKET, 0));
  EXPECT_TRUE(valid_client_size(STOCK_MAX, 0));
  EXPECT_FALSE(valid_client_size(STOCK_MAX + 1, 0));
  EXPECT_FALSE(valid_client_size(STOCK_MAX + 1, 1400));
  EXPECT_TRUE(valid_client_size(STOCK_MAX + 1, 1408));
  EXPECT_FALSE(valid_client_size(1409, 1408));
  EXPECT_TRUE(valid_client_size(8192, 8192));
  EXPECT_FALSE(valid_client_size(8193, 8192));
}
