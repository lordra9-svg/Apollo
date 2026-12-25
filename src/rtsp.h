/**
 * @file src/rtsp.h
 * @brief Declarations for RTSP streaming.
 */
#pragma once

// standard includes
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <list>
#include <optional>
#include <string_view>

// local includes
#include "crypto.h"
#include "thread_safe.h"

#ifdef _WIN32
  #include <windows.h>
#endif

// Resolve circular dependencies
namespace stream {
  struct session_t;
}

namespace rtsp_stream {
  constexpr auto RTSP_SETUP_PORT = 21;

  /**
   * @brief Strictly parse a non-negative decimal integer, rejecting trailing data.
   * @param value Input text containing only decimal digits.
   * @param out Parsed value, set only on success.
   * @return True if the full input is a non-negative int.
   */
  inline bool parse_decimal_int(std::string_view value, int &out) {
    if (value.empty()) {
      return false;
    }

    int parsed = 0;
    for (char ch : value) {
      if (ch < '0' || ch > '9') {
        return false;
      }
      const int digit = ch - '0';
      if (parsed > (std::numeric_limits<int>::max() - digit) / 10) {
        return false;
      }
      parsed = parsed * 10 + digit;
    }
    out = parsed;
    return true;
  }

  struct launch_session_t {
    uint32_t id;

    crypto::aes_t gcm_key;
    crypto::aes_t iv;

    std::string av_ping_payload;
    uint32_t control_connect_data;

    std::string device_name;
    std::string unique_id;
    crypto::PERM perm;

    bool input_only;
    bool host_audio;
    int width;
    int height;
    int fps;
    int gcmap;
    int surround_info;
    std::string surround_params;
    int max_video_packet_offer = 0;  ///< Jumbo video packet size offered during DESCRIBE (x-rl-max-packet-size), 0 for none.
    bool enable_hdr;
    bool enable_sops;
    bool virtual_display;
    uint32_t scale_factor;

    std::optional<crypto::cipher::gcm_t> rtsp_cipher;
    std::string rtsp_url_scheme;
    uint32_t rtsp_iv_counter;

    std::list<crypto::command_entry_t> client_do_cmds;
    std::list<crypto::command_entry_t> client_undo_cmds;

  #ifdef _WIN32
    GUID display_guid{};
  #endif
  };

  /**
   * @brief Reserve pending-session admission before launch/resume setup.
   * @return Reservation token, or nullopt when a session is already pending or being prepared.
   */
  std::optional<uint64_t> launch_session_reserve();

  /**
   * @brief Release a pending-session reservation after setup failure.
   * @param reservation Reservation token returned by launch_session_reserve().
   */
  void launch_session_release(uint64_t reservation);

  /**
   * @brief Publish a prepared streaming session using a prior reservation.
   * @param reservation Reservation token returned by launch_session_reserve().
   * @param launch_session Streaming session information.
   * @return True if the session was published for the RTSP handshake.
   */
  bool launch_session_raise(uint64_t reservation, std::shared_ptr<launch_session_t> launch_session);

  /**
   * @brief Reserve and publish a streaming session in one step.
   * @deprecated Prefer reserving before setup with launch_session_reserve().
   */
  bool launch_session_raise(std::shared_ptr<launch_session_t> launch_session);

  /**
   * @brief Clear state for the specified launch session.
   * @param launch_session_id The ID of the session to clear.
   */
  void launch_session_clear(uint32_t launch_session_id);

  /**
   * @brief Get the number of active sessions.
   * @return Count of active sessions.
   */
  int session_count();

  std::shared_ptr<stream::session_t>
  find_session(const std::string_view& uuid);

  std::list<std::string>
  get_all_session_uuids();

  /**
   * @brief Terminates all running streaming sessions.
   */
  void terminate_sessions();

  /**
   * @brief Runs the RTSP server loop.
   */
  void start();
}  // namespace rtsp_stream
