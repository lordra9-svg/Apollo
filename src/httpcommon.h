/**
 * @file src/httpcommon.h
 * @brief Declarations for common HTTP.
 */
#pragma once

// standard includes
#include <cstdint>
#include <cstdio>
#include <functional>

// lib includes
#include <curl/curl.h>

// local includes
#include "network.h"
#include "thread_safe.h"
#include "uuid.h"

namespace http {

  int init();
  int create_creds(const std::string &pkey, const std::string &cert);
  int save_user_creds(
    const std::string &file,
    const std::string &username,
    const std::string &password,
    bool run_our_mouth = false
  );

  int reload_user_creds(const std::string &file);
  bool download_file(const std::string &url, const std::string &file, long ssl_version = CURL_SSLVERSION_TLSv1_2);
  std::string make_temp_file_path(const std::string &file);
  std::FILE *open_staging_file(const std::string &path);
  void cleanup_staging_file(const std::string &path);

  struct staging_file_identity_t {
    std::uint64_t device {};
    std::uint64_t inode {};
    bool valid {};
  };

  struct cover_target_snapshot_t {
    std::string resolved_path;
    staging_file_identity_t identity;
    bool existed {};
    bool is_symlink {};
  };

  staging_file_identity_t get_staging_file_identity(std::FILE *file);
  bool capture_cover_target_snapshot(const std::string &file, cover_target_snapshot_t &snapshot);
  void cleanup_staging_file(const std::string &path, const staging_file_identity_t &identity);
  bool replace_file(const std::string &temp_file, const std::string &file, bool *retained_temp_path = nullptr, const staging_file_identity_t *expected_staging_identity = nullptr, const cover_target_snapshot_t *expected_target_snapshot = nullptr);
  void set_replace_file_test_hook(std::function<void()> hook);
  void set_replace_file_before_exchange_test_hook(std::function<void()> hook);
  std::string url_escape(const std::string &url);
  std::string url_get_host(const std::string &url);

  extern std::string unique_id;
  extern uuid_util::uuid_t uuid;
  extern net::net_e origin_web_ui_allowed;

}  // namespace http
