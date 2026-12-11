// SPDX-License-Identifier: GPL-3.0-or-later
// HDR backend selection and the static-derived HDR10+ writer.

#include "src/hdr_dynamic_backend.h"

#include <gtest/gtest.h>

TEST(HdrDynamicBackend, AutoUsesStaticUnlessDynamicEnabled) {
  const auto off = hdr_dynamic_backend::select(hdr_dynamic_backend::kind_e::automatic, false);
  EXPECT_EQ(off.kind, hdr_dynamic_backend::kind_e::static_hdr10);
  EXPECT_FALSE(off.dynamic);

  const auto on = hdr_dynamic_backend::select(hdr_dynamic_backend::kind_e::automatic, true);
  EXPECT_EQ(on.kind, hdr_dynamic_backend::kind_e::hdr10plus);
  EXPECT_TRUE(on.dynamic);
}

TEST(HdrDynamicBackend, ExplicitBackends) {
  EXPECT_EQ(hdr_dynamic_backend::select(hdr_dynamic_backend::kind_e::static_hdr10, true).kind,
            hdr_dynamic_backend::kind_e::static_hdr10);
  EXPECT_EQ(hdr_dynamic_backend::select(hdr_dynamic_backend::kind_e::hdr10plus, false).kind,
            hdr_dynamic_backend::kind_e::hdr10plus);

  // #559 is a backend, not a hard dependency: unavailable here, so it falls back.
  const auto rtx = hdr_dynamic_backend::select(hdr_dynamic_backend::kind_e::nvidia_rtx, false);
  EXPECT_FALSE(rtx.nvidia_rtx);
  EXPECT_EQ(rtx.kind, hdr_dynamic_backend::kind_e::static_hdr10);
}

TEST(HdrDynamicBackend, StaticWriterProducesHevcAndAv1Units) {
  SS_HDR_METADATA metadata {};
  metadata.maxContentLightLevel = 1000;
  metadata.maxDisplayLuminance = 1000;
  metadata.maxFrameAverageLightLevel = 400;

  auto hevc = hdr_dynamic_backend::make_writer(1, metadata);
  ASSERT_TRUE(hevc);
  EXPECT_FALSE(hevc->units().empty());

  auto av1 = hdr_dynamic_backend::make_writer(2, metadata);
  ASSERT_TRUE(av1);
  EXPECT_FALSE(av1->units().empty());

  EXPECT_FALSE(hdr_dynamic_backend::make_writer(0, metadata));  // H.264 carries none.
}
