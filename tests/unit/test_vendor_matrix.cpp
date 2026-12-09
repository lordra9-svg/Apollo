// SPDX-License-Identifier: GPL-3.0-or-later
// Vendor matrix: the native encoder/capture backend is first, and nothing is removed.

#include "src/vendor_matrix.h"

#include <gtest/gtest.h>

#include <algorithm>

TEST(VendorMatrix, NativeEncoderIsFirst) {
  EXPECT_EQ(encoder_candidates(platf::gpu_vendor_e::nvidia).front(), "nvenc");
#if defined(_WIN32)
  EXPECT_EQ(encoder_candidates(platf::gpu_vendor_e::amd).front(), "amdvce");
  EXPECT_EQ(encoder_candidates(platf::gpu_vendor_e::intel).front(), "quicksync");
#elif defined(__linux__)
  EXPECT_EQ(encoder_candidates(platf::gpu_vendor_e::amd).front(), "vaapi");
  EXPECT_EQ(encoder_candidates(platf::gpu_vendor_e::intel).front(), "vaapi");
#endif
}

TEST(VendorMatrix, SoftwareRemainsAsFallback) {
  for (auto vendor : {platf::gpu_vendor_e::nvidia, platf::gpu_vendor_e::amd, platf::gpu_vendor_e::intel, platf::gpu_vendor_e::unknown}) {
    const auto candidates = encoder_candidates(vendor);
    EXPECT_NE(std::find(candidates.begin(), candidates.end(), "software"), candidates.end());
  }
}

TEST(VendorMatrix, NativeCaptureIsFirst) {
#if defined(__linux__)
  EXPECT_EQ(capture_candidates(platf::gpu_vendor_e::nvidia).front(), "nvfbc");
  EXPECT_EQ(capture_candidates(platf::gpu_vendor_e::amd).front(), "kms");
  EXPECT_EQ(capture_candidates(platf::gpu_vendor_e::intel).front(), "kms");
#elif defined(_WIN32)
  EXPECT_EQ(capture_candidates(platf::gpu_vendor_e::unknown).front(), "ddx");
#endif
}

TEST(VendorMatrix, UnknownKeepsEveryCandidate) {
  const auto candidates = encoder_candidates(platf::gpu_vendor_e::unknown);
#if defined(_WIN32)
  EXPECT_GE(candidates.size(), 4u);
#elif defined(__linux__)
  EXPECT_GE(candidates.size(), 3u);
#endif
}
