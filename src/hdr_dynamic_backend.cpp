#include "hdr_dynamic_backend.h"

#include <algorithm>
#include <cctype>

namespace hdr_dynamic_backend {
  kind_e kind_from_string(std::string_view value) {
    std::string lower(value);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    if (lower == "static" || lower == "static_hdr10") {
      return kind_e::static_hdr10;
    }
    if (lower == "hdr10plus" || lower == "hdr10+") {
      return kind_e::hdr10plus;
    }
    if (lower == "nvidia_rtx" || lower == "rtx") {
      return kind_e::nvidia_rtx;
    }
    return kind_e::automatic;
  }

  const char *to_string(kind_e kind) {
    switch (kind) {
      case kind_e::automatic: return "auto";
      case kind_e::static_hdr10: return "static_hdr10";
      case kind_e::hdr10plus: return "hdr10plus";
      case kind_e::nvidia_rtx: return "nvidia_rtx";
    }
    return "auto";
  }

  bool nvidia_rtx_available() {
    // #559 is the RTX HDR peak path. It needs Windows, NVAPI, an NVIDIA RTX HDR
    // driver, and an HDR display. Until that backend is implemented it reports
    // unavailable, so explicit nvidia_rtx falls back to static HDR10.
    return false;
  }

  selection_t select(kind_e requested, bool dynamic_setting) {
    if (requested == kind_e::nvidia_rtx) {
      if (nvidia_rtx_available()) {
        return {kind_e::nvidia_rtx, false, true, "nvidia_rtx"};
      }
      return {kind_e::static_hdr10, false, false, "static_hdr10 (nvidia_rtx unavailable)"};
    }
    if (requested == kind_e::hdr10plus) {
      return {kind_e::hdr10plus, true, false, "hdr10plus"};
    }
    if (requested == kind_e::static_hdr10) {
      return {kind_e::static_hdr10, false, false, "static_hdr10"};
    }
    if (dynamic_setting) {
      return {kind_e::hdr10plus, true, false, "hdr10plus (auto)"};
    }
    return {kind_e::static_hdr10, false, false, "static_hdr10 (auto)"};
  }

  std::optional<video::hdr_dynamic::writer_t> make_writer(int video_format, const SS_HDR_METADATA &metadata) {
    const auto codec = video::hdr_dynamic::codec_for(video_format);
    if (!codec) {
      return std::nullopt;
    }
    return video::hdr_dynamic::writer_t(
      *codec,
      {metadata.maxContentLightLevel, metadata.maxDisplayLuminance, metadata.maxFrameAverageLightLevel}
    );
  }
}  // namespace hdr_dynamic_backend
