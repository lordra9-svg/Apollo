// SPDX-License-Identifier: GPL-3.0-or-later
// HEVC/AV1 insertion points, readout validation and packet ordering.

#include "src/hdr_dynamic_metadata.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstdint>
#include <vector>

namespace {
using namespace video::hdr_dynamic;

// A complete VCL NAL: four-byte start code and both header bytes.
const std::vector<std::uint8_t> hevc_vcl {0, 0, 0, 1, 0x02, 0x01};
}  // namespace

TEST(HdrDynamicMetadata, HevcRequiresBothHeaderBytes) {
  // Truncated after the first header byte: no insertion point.
  const std::vector<std::uint8_t> truncated {0, 0, 1, 0x02};
  EXPECT_FALSE(insert_offset(codec_e::hevc, truncated).has_value());
  EXPECT_EQ(insert_offset(codec_e::hevc, hevc_vcl), 0u);
}

TEST(HdrDynamicMetadata, Av1RejectsUnsizedAndTruncatedFrameObus) {
  // OBU_FRAME with a size field: five payload bytes declared, one supplied.
  const std::vector<std::uint8_t> truncated {0x32, 0x05, 0xAA};
  EXPECT_FALSE(insert_offset(codec_e::av1, truncated).has_value());

  // OBU_FRAME without obu_has_size_field: the size lives in a container.
  const std::vector<std::uint8_t> unsized {0x30, 0xAA};
  EXPECT_FALSE(insert_offset(codec_e::av1, unsized).has_value());

  // A complete sized OBU_FRAME keeps its offset.
  const std::vector<std::uint8_t> complete {0x32, 0x01, 0xAA};
  EXPECT_EQ(insert_offset(codec_e::av1, complete), 0u);
}

TEST(HdrDynamicMetadata, RejectsDistinctExtremaInOneSample) {
  std::vector<std::uint32_t> words(readout_words, 0);
  const float min_pq = 0.0f;
  const float max_pq = 1.0f / 2048.0f;
  words[0] = ~std::bit_cast<std::uint32_t>(min_pq);
  words[1] = std::bit_cast<std::uint32_t>(max_pq);
  words[2] = 1;  // both extrema fall in bin 0

  EXPECT_FALSE(parse_readout(words, 1).stats.has_value());
}

TEST(HdrDynamicMetadata, AcceptsOneSampleWithEqualExtrema) {
  std::vector<std::uint32_t> words(readout_words, 0);
  const float pq = 1.0f / 2048.0f;
  words[0] = ~std::bit_cast<std::uint32_t>(pq);
  words[1] = std::bit_cast<std::uint32_t>(pq);
  words[2] = 1;

  EXPECT_TRUE(parse_readout(words, 1).stats.has_value());
}

TEST(HdrDynamicMetadata, OlderPacketDoesNotTakeNewerUnits) {
  stream_t stream {codec_e::hevc};
  stream.push(11, frame_stats_t::from_static({}));

  stream_t::insertion_t newer;
  ASSERT_EQ(stream.prepare(11, hevc_vcl, newer), stream_t::splice_e::spliced);
  ASSERT_FALSE(newer.units.empty());

  // The units came from frame 11; an out-of-order packet from frame 10 must not take them.
  stream_t::insertion_t older;
  EXPECT_EQ(stream.prepare(10, hevc_vcl, older), stream_t::splice_e::no_insert_point);
  EXPECT_TRUE(older.units.empty());
  EXPECT_EQ(stream.counters().no_insert_point, 1u);
}
