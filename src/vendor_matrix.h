/**
 * @file src/vendor_matrix.h
 * @brief Vendor-aware encoder/capture candidate order.
 *
 * The matrix never removes a backend; it only puts the active GPU vendor's
 * native backend first so probing is faster and the log explains the choice.
 */
#pragma once

#include "platform/common.h"

#include <string>
#include <vector>

struct vendor_matrix_t {
  platf::gpu_info_t gpu;
  std::vector<std::string> encoders;
  std::vector<std::string> capture_backends;
};

inline std::vector<std::string> encoder_candidates(platf::gpu_vendor_e vendor) {
#if defined(_WIN32)
  // Hybrid systems: keep every hardware encoder ahead of software.
  switch (vendor) {
    case platf::gpu_vendor_e::nvidia: return {"nvenc", "amdvce", "quicksync", "software"};
    case platf::gpu_vendor_e::amd: return {"amdvce", "nvenc", "quicksync", "software"};
    case platf::gpu_vendor_e::intel: return {"quicksync", "nvenc", "amdvce", "software"};
    default: return {"nvenc", "amdvce", "quicksync", "software"};
  }
#elif defined(__linux__)
  switch (vendor) {
    case platf::gpu_vendor_e::nvidia: return {"nvenc", "vaapi", "software"};
    case platf::gpu_vendor_e::amd:
    case platf::gpu_vendor_e::intel: return {"vaapi", "nvenc", "software"};
    default: return {"nvenc", "vaapi", "software"};
  }
#elif defined(__APPLE__)
  (void) vendor;
  return {"videotoolbox", "software"};
#else
  (void) vendor;
  return {"software"};
#endif
}

inline std::vector<std::string> capture_candidates(platf::gpu_vendor_e vendor) {
#if defined(_WIN32)
  (void) vendor;
  return {"ddx", "wgc"};
#elif defined(__linux__)
  switch (vendor) {
    case platf::gpu_vendor_e::nvidia: return {"nvfbc", "kms", "wlr", "x11"};
    case platf::gpu_vendor_e::amd:
    case platf::gpu_vendor_e::intel: return {"kms", "wlr", "x11"};
    default: return {"nvfbc", "kms", "wlr", "x11"};
  }
#elif defined(__APPLE__)
  (void) vendor;
  return {"avfoundation"};
#else
  (void) vendor;
  return {};
#endif
}

/// Detect the active GPU and derive the candidate order.
vendor_matrix_t vendor_matrix();

/// Multi-line log text: GPU identity plus encoder/capture candidate order.
std::string format_vendor_matrix(const vendor_matrix_t &matrix);
