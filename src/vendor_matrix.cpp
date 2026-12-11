/**
 * @file src/vendor_matrix.cpp
 * @brief Build and format the vendor-aware backend matrix.
 */
#include "vendor_matrix.h"

#include <sstream>

vendor_matrix_t vendor_matrix() {
  vendor_matrix_t matrix;
  matrix.gpu = platf::gpu_info();
  matrix.encoders = encoder_candidates(matrix.gpu.vendor);
  matrix.capture_backends = capture_candidates(matrix.gpu.vendor);
  return matrix;
}

std::string format_vendor_matrix(const vendor_matrix_t &matrix) {
  std::ostringstream out;
  out << "GPU: " << (matrix.gpu.name.empty() ? "unknown" : matrix.gpu.name)
      << " (" << platf::to_string(matrix.gpu.vendor);
  if (!matrix.gpu.driver.empty()) {
    out << ", driver " << matrix.gpu.driver;
  }
  out << ")\n  encoder candidates: ";
  for (std::size_t i = 0; i < matrix.encoders.size(); ++i) {
    if (i) {
      out << ", ";
    }
    out << matrix.encoders[i];
  }
  out << "\n  capture candidates: ";
  for (std::size_t i = 0; i < matrix.capture_backends.size(); ++i) {
    if (i) {
      out << ", ";
    }
    out << matrix.capture_backends[i];
  }
  return out.str();
}
