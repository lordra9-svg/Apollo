/**
 * @file src/hdr_dynamic_backend.h
 * @brief Select how HDR metadata reaches the stream, without making any vendor feature a hard dependency.
 *
 * Backends:
 *  - static_hdr10  the existing mastering-display/content-light metadata (default).
 *  - hdr10plus     static HDR10 plus HDR10+ (ST 2094-40) units. This first stage derives the
 *                  units from the static levels; a per-frame statistics provider can feed the
 *                  same writer later.
 *  - nvidia_rtx    the RTX HDR peak path (#559). Unavailable unless Windows + NVAPI + an
 *                  NVIDIA RTX HDR-capable driver; falls back to static_hdr10 otherwise.
 */
#pragma once

#include "hdr_dynamic_metadata.h"
#include "platform/common.h"

#include <optional>
#include <string>
#include <string_view>

namespace hdr_dynamic_backend {
  enum class kind_e {
    automatic,
    static_hdr10,
    hdr10plus,
    nvidia_rtx,
  };

  struct selection_t {
    kind_e kind;
    bool dynamic;
    bool nvidia_rtx;
    std::string name;
  };

  kind_e kind_from_string(std::string_view value);
  const char *to_string(kind_e kind);

  /// True only when the RTX HDR peak backend can actually run on this host.
  bool nvidia_rtx_available();

  /// Resolve the configured backend. Never fails: an unavailable backend falls back to static HDR10.
  selection_t select(kind_e requested, bool dynamic_setting);

  /// A writer for static-derived HDR10+ units, or empty when the codec cannot carry them.
  std::optional<video::hdr_dynamic::writer_t> make_writer(int video_format, const SS_HDR_METADATA &metadata);
}  // namespace hdr_dynamic_backend
