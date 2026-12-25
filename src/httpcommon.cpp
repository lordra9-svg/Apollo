/**
 * @file src/httpcommon.cpp
 * @brief Definitions for common HTTP.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <curl/curl.h>
#include <Simple-Web-Server/server_http.hpp>
#include <Simple-Web-Server/server_https.hpp>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <aclapi.h>
  #include <fcntl.h>
  #include <io.h>
  #include <sddl.h>
  #include <windows.h>
#endif

#ifndef _WIN32
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #if defined(__linux__)
    #include <sys/syscall.h>
    #include <sys/xattr.h>
  #elif defined(__APPLE__)
    #include <sys/acl.h>
    #include <sys/param.h>
  #endif
#endif

// local includes
#include "config.h"
#include "crypto.h"
#include "file_handler.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "process.h"
#include "rtsp.h"
#include "utility.h"

namespace {
  constexpr long DOWNLOAD_CONNECT_TIMEOUT_SECONDS = 10;
  constexpr long DOWNLOAD_TIMEOUT_SECONDS = 30;
  constexpr long DOWNLOAD_MAX_FILE_SIZE = 10L * 1024L * 1024L;
  constexpr long DOWNLOAD_LOW_SPEED_LIMIT = 1024;
  constexpr long DOWNLOAD_LOW_SPEED_TIME_SECONDS = 10;
  std::function<void()> replace_file_test_hook;
  std::function<void()> replace_file_before_exchange_test_hook;
#if defined(__APPLE__)
  constexpr const char *MACOS_STAGING_DIR_PREFIX = ".stage-";
#endif

  struct download_write_ctx_t {
    FILE *file;
    std::size_t written;
    bool size_exceeded;
    bool write_failed;
  };

  std::size_t download_write_callback(char *ptr, std::size_t size, std::size_t nmemb, void *userdata) {
    auto *ctx = static_cast<download_write_ctx_t *>(userdata);
    if (!ctx || !ctx->file) {
      return 0;
    }

    const auto max_size = static_cast<std::size_t>(DOWNLOAD_MAX_FILE_SIZE);
    if (size != 0 && nmemb > max_size / size) {
      ctx->size_exceeded = true;
      return 0;
    }
    const auto bytes = size * nmemb;
    if (bytes > max_size - ctx->written) {
      ctx->size_exceeded = true;
      return 0;
    }

    const auto written = fwrite(ptr, 1, bytes, ctx->file);
    if (written != bytes) {
      ctx->write_failed = true;
      return 0;
    }

    ctx->written += written;
    return written;
  }

#ifdef _WIN32
  bool normalize_windows_full_path(const std::filesystem::path &input, std::filesystem::path &normalized) {
    std::wstring text = input.native();
    if (text.rfind(L"\\??\\UNC\\", 0) == 0) {
      text = L"\\\\" + text.substr(8);
    } else if (text.rfind(L"\\??\\", 0) == 0) {
      text = text.substr(4);
    }
    const DWORD needed = GetFullPathNameW(text.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
      return false;
    }
    std::wstring buffer(needed, L'\0');
    const DWORD written = GetFullPathNameW(text.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (written == 0 || written >= buffer.size()) {
      return false;
    }
    buffer.resize(written);
    normalized = std::filesystem::path(buffer);
    return true;
  }

  bool resolve_windows_symlink_path(const std::string &link, std::string &resolved) {
    constexpr int max_symlink_hops = 63;
    std::filesystem::path candidate;
    if (!normalize_windows_full_path(std::filesystem::path {link}, candidate)) {
      errno = EIO;
      return false;
    }
    for (int followed = 0; followed <= max_symlink_hops; ++followed) {
      std::error_code ec;
      const auto status = std::filesystem::symlink_status(candidate, ec);
      if (ec == std::errc::no_such_file_or_directory || status.type() == std::filesystem::file_type::not_found) {
        resolved = candidate.string();
        return true;
      }
      if (ec) {
        errno = EIO;
        return false;
      }
      if (!std::filesystem::is_symlink(status)) {
        resolved = candidate.string();
        return true;
      }
      if (followed == max_symlink_hops) {
        errno = ELOOP;
        return false;
      }
      const auto target = std::filesystem::read_symlink(candidate, ec);
      if (ec) {
        errno = EIO;
        return false;
      }
      const std::filesystem::path next = target.is_absolute() ? target : candidate.parent_path() / target;
      if (!normalize_windows_full_path(next, candidate)) {
        errno = EIO;
        return false;
      }
    }
    errno = ELOOP;
    return false;
  }
#endif

#ifndef _WIN32
  #if defined(__linux__)
  bool read_linux_acl(int target_fd, const std::string &file, std::vector<char> &acl, bool &present) {
    present = false;
    acl.clear();
    constexpr const char *acl_xattr = "system.posix_acl_access";
    auto acl_supported = [](int err) {
      return err == EOPNOTSUPP || err == ENOTSUP;
    };

    const ssize_t acl_size = ::fgetxattr(target_fd, acl_xattr, nullptr, 0);
    if (acl_size < 0) {
      const int err = errno;
      if (err == ENODATA || acl_supported(err)) {
        return true;
      }
      BOOST_LOG(error) << "Couldn't read ACL for [" << file << "]: " << std::strerror(err);
      return false;
    }
    if (acl_size == 0) {
      return true;
    }

    acl.resize(static_cast<std::size_t>(acl_size));
    const ssize_t read_size = ::fgetxattr(target_fd, acl_xattr, acl.data(), acl.size());
    if (read_size < 0) {
      const int err = errno;
      if (acl_supported(err)) {
        acl.clear();
        return true;
      }
      BOOST_LOG(error) << "Couldn't read ACL for [" << file << "]: " << std::strerror(err);
      return false;
    }
    if (static_cast<std::size_t>(read_size) != acl.size()) {
      BOOST_LOG(error) << "Couldn't preserve ACL for [" << file << "]: ACL changed while reading";
      return false;
    }
    present = true;
    return true;
  }

  bool write_linux_acl(const std::vector<char> &acl, bool present, int temp_fd, const std::string &file) {
    constexpr const char *acl_xattr = "system.posix_acl_access";
    auto acl_supported = [](int err) {
      return err == EOPNOTSUPP || err == ENOTSUP;
    };

    if (!present) {
      if (::fremovexattr(temp_fd, acl_xattr) != 0) {
        const int err = errno;
        if (err != ENODATA && !acl_supported(err)) {
          BOOST_LOG(error) << "Couldn't clear inherited ACL for [" << file << "]: " << std::strerror(err);
          return false;
        }
      }
      return true;
    }
    if (::fsetxattr(temp_fd, acl_xattr, acl.data(), acl.size(), 0) != 0) {
      const int err = errno;
      if (acl_supported(err)) {
        return true;
      }
      BOOST_LOG(error) << "Couldn't preserve ACL for [" << file << "]: " << std::strerror(err);
      return false;
    }
    return true;
  }

  bool copy_posix_acl(int target_fd, int temp_fd, const std::string &file, const std::string &temp_file) {
    (void) temp_file;
    std::vector<char> acl;
    bool present = false;
    if (!read_linux_acl(target_fd, file, acl, present)) {
      return false;
    }
    return write_linux_acl(acl, present, temp_fd, file);
  }

  bool read_posix_acl_signature(int target_fd, const std::string &file, std::string &signature) {
    signature.clear();
    std::vector<char> acl;
    bool present = false;
    if (!read_linux_acl(target_fd, file, acl, present)) {
      return false;
    }
    if (present) {
      signature.assign(acl.data(), acl.size());
    }
    return true;
  }
  #elif defined(__APPLE__)
  bool copy_posix_acl(int target_fd, int temp_fd, const std::string &file, const std::string &temp_file) {
    auto acl_supported = [](int err) {
      return err == EOPNOTSUPP || err == ENOTSUP;
    };

    acl_t target_acl = target_fd >= 0 ? ::acl_get_fd_np(target_fd, ACL_TYPE_EXTENDED) : ::acl_get_file(file.c_str(), ACL_TYPE_EXTENDED);
    if (!target_acl) {
      const int err = errno;
      if (acl_supported(err)) {
        return true;
      }
      if (err != ENOENT) {
        BOOST_LOG(error) << "Couldn't read ACL for [" << file << "]: " << std::strerror(err);
        return false;
      }
    }

    acl_t acl_to_set = target_acl;
    if (!acl_to_set) {
      // macOS reports ENOENT when an existing file has no extended ACL.
      // Install an empty ACL on the sibling so inherited directory default
      // entries cannot widen access.
      acl_to_set = ::acl_init(0);
      if (!acl_to_set) {
        BOOST_LOG(error) << "Couldn't create empty ACL for [" << file << "]: " << std::strerror(errno);
        return false;
      }
    }

    const int result = temp_fd >= 0 ? ::acl_set_fd_np(temp_fd, acl_to_set, ACL_TYPE_EXTENDED) : ::acl_set_file(temp_file.c_str(), ACL_TYPE_EXTENDED, acl_to_set);
    const int err = result == 0 ? 0 : errno;
    ::acl_free(acl_to_set);
    if (result != 0) {
      if (acl_supported(err)) {
        return true;
      }
      BOOST_LOG(error) << "Couldn't preserve ACL for [" << file << "]: " << std::strerror(err);
      return false;
    }
    return true;
  }

  bool read_posix_acl_signature(int target_fd, const std::string &file, std::string &signature) {
    signature.clear();
    auto acl_supported = [](int err) {
      return err == EOPNOTSUPP || err == ENOTSUP;
    };

    acl_t acl = target_fd >= 0 ? ::acl_get_fd_np(target_fd, ACL_TYPE_EXTENDED) : ::acl_get_file(file.c_str(), ACL_TYPE_EXTENDED);
    if (!acl) {
      const int err = errno;
      if (err == ENOENT || acl_supported(err)) {
        return true;
      }
      BOOST_LOG(error) << "Couldn't read ACL for [" << file << "]: " << std::strerror(err);
      return false;
    }

    ssize_t text_len = 0;
    char *text = ::acl_to_text(acl, &text_len);
    const int err = text ? 0 : errno;
    ::acl_free(acl);
    if (!text) {
      if (acl_supported(err)) {
        return true;
      }
      BOOST_LOG(error) << "Couldn't serialize ACL for [" << file << "]: " << std::strerror(err);
      return false;
    }
    if (text_len > 0) {
      signature.assign(text, static_cast<std::size_t>(text_len));
    }
    ::acl_free(text);
    return true;
  }
  #else
  bool copy_posix_acl(int, int, const std::string &file, const std::string &temp_file) {
    (void) temp_file;
    BOOST_LOG(error) << "Couldn't preserve POSIX ACL for [" << file << "]: unsupported on this platform";
    return false;
  }

  bool read_posix_acl_signature(int, const std::string &, std::string &signature) {
    signature.clear();
    return true;
  }
  #endif

  bool rename_flag_unsupported(int err) {
    return err == ENOSYS || err == EINVAL || err == ENOTSUP || err == EOPNOTSUPP;
  }

  // Returns 1 on success, 0 when atomic exchange is unsupported, -1 on error.
  int exchange_paths(const std::string &a, const std::string &b, int &error_out) {
    error_out = 0;
  #if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned int RENAME_EXCHANGE_FLAG = 0x2;
    if (::syscall(SYS_renameat2, AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(), RENAME_EXCHANGE_FLAG) == 0) {
      return 1;
    }
    error_out = errno;
    return rename_flag_unsupported(error_out) ? 0 : -1;
  #elif defined(__APPLE__)
    constexpr unsigned int RENAME_SWAP_FLAG = 0x2;
    if (::renamex_np(a.c_str(), b.c_str(), RENAME_SWAP_FLAG) == 0) {
      return 1;
    }
    error_out = errno;
    return rename_flag_unsupported(error_out) ? 0 : -1;
  #else
    (void) a;
    (void) b;
    return 0;
  #endif
  }

  // Returns 1 on success, 0 when exclusive rename is unsupported, -1 on error.
  int rename_exclusive_path(const std::string &from, const std::string &to, int &error_out) {
    error_out = 0;
  #if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned int RENAME_NOREPLACE_FLAG = 0x1;
    if (::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE_FLAG) == 0) {
      return 1;
    }
    error_out = errno;
    return rename_flag_unsupported(error_out) ? 0 : -1;
  #elif defined(__APPLE__)
    constexpr unsigned int RENAME_EXCL_FLAG = 0x4;
    if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL_FLAG) == 0) {
      return 1;
    }
    error_out = errno;
    return rename_flag_unsupported(error_out) ? 0 : -1;
  #else
    (void) from;
    (void) to;
    return 0;
  #endif
  }

  bool path_matches_stat(const std::string &path, const struct stat &expected) {
    struct stat path_stat {};
    if (::lstat(path.c_str(), &path_stat) != 0) {
      return false;
    }
    return path_stat.st_dev == expected.st_dev && path_stat.st_ino == expected.st_ino;
  }

  bool path_matches_fd(const std::string &path, int fd) {
    struct stat fd_stat {};
    if (::fstat(fd, &fd_stat) != 0) {
      return false;
    }
    return path_matches_stat(path, fd_stat);
  }

  void cleanup_staging_inode(const std::string &path, const struct stat &expected) {
    if (path_matches_stat(path, expected)) {
      ::unlink(path.c_str());
    }
  #if defined(__APPLE__)
    const std::filesystem::path staging_dir = std::filesystem::path(path).parent_path();
    if (!staging_dir.empty() && staging_dir.filename().string().rfind(MACOS_STAGING_DIR_PREFIX, 0) == 0) {
      std::error_code ec;
      std::filesystem::remove(staging_dir, ec);
    }
  #endif
  }

  bool rescue_displaced_staging_path(const std::string &path, const struct stat &staged_stat) {
    if (path_matches_stat(path, staged_stat)) {
      return true;
    }
    struct stat current {};
    if (::lstat(path.c_str(), &current) != 0) {
      return true;
    }
    const auto parent = std::filesystem::path(path).parent_path();
    const std::string rescue_name = ".rescued-" + uuid_util::uuid_t::generate().string();
    const auto rescue_path = (parent.empty() ? std::filesystem::path(rescue_name) : (parent / rescue_name)).string();
    std::error_code ec;
    std::filesystem::rename(path, rescue_path, ec);
    if (ec) {
      BOOST_LOG(error) << "Couldn't retain displaced cover file [" << path << "]: " << ec.message();
      return false;
    }
    BOOST_LOG(warning) << "Retained displaced cover file [" << rescue_path << "]";
    return true;
  }

  bool validate_directory_traversal(const std::string &path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
      return false;
    }
    if (!S_ISDIR(st.st_mode)) {
      errno = ENOTDIR;
      return false;
    }
  #if defined(AT_EACCESS)
    const int access_result = ::faccessat(AT_FDCWD, path.c_str(), X_OK, AT_EACCESS);
  #else
    const int access_result = ::access(path.c_str(), X_OK);
  #endif
    if (access_result != 0) {
      if (errno != EACCES) {
        errno = EACCES;
      }
      return false;
    }
    return true;
  }

  bool resolve_symlink_path(const std::string &link, std::string &resolved) {
    const std::filesystem::path input {link};
    std::filesystem::path current;
    std::deque<std::filesystem::path> pending;
    if (input.is_absolute()) {
      current = input.root_path();
    } else {
      std::size_t buffer_size = 4096;
      std::vector<char> cwd_buffer(buffer_size);
      while (::getcwd(cwd_buffer.data(), cwd_buffer.size()) == nullptr) {
        if (errno != ERANGE || buffer_size >= (1u << 20)) {
          return false;
        }
        buffer_size *= 2;
        cwd_buffer.resize(buffer_size);
      }
      current = cwd_buffer.data();
    }
    for (const auto &part : input) {
      if (input.is_absolute() && part == input.root_path()) {
        continue;
      }
      pending.push_back(part);
    }

    int followed_symlinks = 0;
    while (!pending.empty()) {
      const auto part = pending.front();
      pending.pop_front();
      if (!current.empty() && !validate_directory_traversal(current.string())) {
        return false;
      }
      if (part.empty() || part == ".") {
        continue;
      }
      if (part == "..") {
        if (!current.empty() && current != current.root_path()) {
          current = current.parent_path();
        }
        continue;
      }

      const std::filesystem::path candidate = current.empty() ? part : current / part;
      struct stat st {};
      if (::lstat(candidate.c_str(), &st) != 0) {
        if (errno != ENOENT) {
          return false;
        }
        if (!pending.empty()) {
          return false;
        }
        std::filesystem::path parent = candidate.parent_path();
        if (parent.empty()) {
          parent = ".";
        }
        std::error_code ec;
        const auto canonical_parent = std::filesystem::weakly_canonical(parent, ec);
        if (ec) {
          return false;
        }
        resolved = (canonical_parent / candidate.filename()).string();
        return true;
      }

      if (S_ISLNK(st.st_mode)) {
  #if defined(__APPLE__)
    #if defined(MAXSYMLINKS)
        constexpr int max_symlink_hops = MAXSYMLINKS;
    #else
        constexpr int max_symlink_hops = 32;
    #endif
  #else
        constexpr int max_symlink_hops = 40;
  #endif
        if (++followed_symlinks > max_symlink_hops) {
          errno = ELOOP;
          return false;
        }
        std::error_code ec;
        const auto target = std::filesystem::read_symlink(candidate, ec);
        if (ec) {
          return false;
        }
        if (target.is_absolute()) {
          current = target.root_path();
        }
        std::vector<std::filesystem::path> target_parts;
        for (const auto &target_part : target) {
          if (target.is_absolute() && target_part == target.root_path()) {
            continue;
          }
          target_parts.push_back(target_part);
        }
        for (auto it = target_parts.rbegin(); it != target_parts.rend(); ++it) {
          pending.push_front(*it);
        }
        continue;
      }

      current = candidate;
    }

    if (current.empty()) {
      errno = ENOENT;
      return false;
    }
    resolved = current.string();
    return true;
  }

  bool copy_staging_to_file(int src_fd, std::FILE *dst_file, const std::string &src_path, const std::string &dst_path) {
    char buffer[65536];
    bool ok = true;
    for (;;) {
      const ssize_t read_size = ::read(src_fd, buffer, sizeof(buffer));
      if (read_size < 0) {
        if (errno == EINTR) {
          continue;
        }
        const int err = errno;
        BOOST_LOG(error) << "Couldn't read staging [" << src_path << "]: " << std::strerror(err);
        ok = false;
        break;
      }
      if (read_size == 0) {
        break;
      }
      if (std::fwrite(buffer, 1, static_cast<std::size_t>(read_size), dst_file) != static_cast<std::size_t>(read_size)) {
        BOOST_LOG(error) << "Couldn't write staging [" << dst_path << "]";
        ok = false;
        break;
      }
    }
    if (ok && std::fflush(dst_file) != 0) {
      BOOST_LOG(error) << "Couldn't flush staging [" << dst_path << "]";
      ok = false;
    }
    if (std::fclose(dst_file) != 0) {
      BOOST_LOG(error) << "Couldn't close staging [" << dst_path << "]";
      ok = false;
    }
    return ok;
  }
#endif
}  // namespace

namespace http {
  using namespace std::literals;
  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  int reload_user_creds(const std::string &file);
  bool user_creds_exist(const std::string &file);

  std::string unique_id;
  uuid_util::uuid_t uuid;
  net::net_e origin_web_ui_allowed;

  int init() {
    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];
    origin_web_ui_allowed = net::from_enum_string(config::nvhttp.origin_web_ui_allowed);

    if (clean_slate) {
      uuid = uuid_util::uuid_t::generate();
      unique_id = uuid.string();
      auto dir = std::filesystem::temp_directory_path() / "Sunshine"sv;
      config::nvhttp.cert = (dir / ("cert-"s + unique_id)).string();
      config::nvhttp.pkey = (dir / ("pkey-"s + unique_id)).string();
    }

    if ((!fs::exists(config::nvhttp.pkey) || !fs::exists(config::nvhttp.cert)) && create_creds(config::nvhttp.pkey, config::nvhttp.cert)) {
      return -1;
    }
    if (!user_creds_exist(config::sunshine.credentials_file)) {
      BOOST_LOG(info) << "Open the Web UI to set your new username and password and getting started";
    } else if (reload_user_creds(config::sunshine.credentials_file)) {
      return -1;
    }
    return 0;
  }

  int save_user_creds(const std::string &file, const std::string &username, const std::string &password, bool run_our_mouth) {
    nlohmann::json outputTree;

    if (fs::exists(file)) {
      try {
        std::ifstream in(file);
        in >> outputTree;
      } catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't read user credentials: "sv << e.what();
        return -1;
      }
    }

    auto salt = crypto::rand_alphabet(16);
    outputTree["username"] = username;
    outputTree["salt"] = salt;
    outputTree["password"] = util::hex(crypto::hash(password + salt)).to_string();
    try {
      std::ofstream out(file);
      out << outputTree.dump(4);  // Pretty-print with an indent of 4 spaces.
    } catch (std::exception &e) {
      BOOST_LOG(error) << "error writing to the credentials file, perhaps try this again as an administrator? Details: "sv << e.what();
      return -1;
    }

    BOOST_LOG(info) << "New credentials have been created"sv;
    return 0;
  }

  bool user_creds_exist(const std::string &file) {
    if (!fs::exists(file)) {
      return false;
    }

    pt::ptree inputTree;
    try {
      pt::read_json(file, inputTree);
      return inputTree.find("username") != inputTree.not_found() &&
             inputTree.find("password") != inputTree.not_found() &&
             inputTree.find("salt") != inputTree.not_found();
    } catch (std::exception &e) {
      BOOST_LOG(error) << "validating user credentials: "sv << e.what();
    }

    return false;
  }

  int reload_user_creds(const std::string &file) {
    pt::ptree inputTree;
    try {
      pt::read_json(file, inputTree);
      config::sunshine.username = inputTree.get<std::string>("username");
      config::sunshine.password = inputTree.get<std::string>("password");
      config::sunshine.salt = inputTree.get<std::string>("salt");
    } catch (std::exception &e) {
      BOOST_LOG(error) << "loading user credentials: "sv << e.what();
      return -1;
    }
    return 0;
  }

  int create_creds(const std::string &pkey, const std::string &cert) {
    fs::path pkey_path = pkey;
    fs::path cert_path = cert;

    auto creds = crypto::gen_creds("Sunshine Gamestream Host"sv, 2048);

    auto pkey_dir = pkey_path;
    auto cert_dir = cert_path;
    pkey_dir.remove_filename();
    cert_dir.remove_filename();

    std::error_code err_code {};
    fs::create_directories(pkey_dir, err_code);
    if (err_code) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << pkey_dir << "] :"sv << err_code.message();
      return -1;
    }

    fs::create_directories(cert_dir, err_code);
    if (err_code) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << cert_dir << "] :"sv << err_code.message();
      return -1;
    }

    if (file_handler::write_file(pkey.c_str(), creds.pkey)) {
      BOOST_LOG(error) << "Couldn't open ["sv << config::nvhttp.pkey << ']';
      return -1;
    }

    if (file_handler::write_file(cert.c_str(), creds.x509)) {
      BOOST_LOG(error) << "Couldn't open ["sv << config::nvhttp.cert << ']';
      return -1;
    }

    fs::permissions(pkey_path, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, err_code);

    if (err_code) {
      BOOST_LOG(error) << "Couldn't change permissions of ["sv << config::nvhttp.pkey << "] :"sv << err_code.message();
      return -1;
    }

    fs::permissions(cert_path, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read | fs::perms::owner_write, fs::perm_options::replace, err_code);

    if (err_code) {
      BOOST_LOG(error) << "Couldn't change permissions of ["sv << config::nvhttp.cert << "] :"sv << err_code.message();
      return -1;
    }

    return 0;
  }

  std::string make_temp_file_path(const std::string &file) {
    std::filesystem::path target {file};
#ifdef _WIN32
    {
      // Windows publication APIs require staging and target on the same volume.
      // Stage beside the final symlink referent while keeping the link untouched.
      std::error_code link_ec;
      const auto link_status = std::filesystem::symlink_status(target, link_ec);
      if (!link_ec && std::filesystem::is_symlink(link_status)) {
        std::string resolved;
        if (resolve_windows_symlink_path(file, resolved)) {
          target = std::filesystem::path {resolved};
        }
      }
    }
#endif
    const std::filesystem::path parent = target.parent_path();
    const std::string temp_name = ".tmp-" + uuid_util::uuid_t::generate().string();
#if defined(__APPLE__)
    const std::string stage_name = MACOS_STAGING_DIR_PREFIX + uuid_util::uuid_t::generate().string();
    const std::filesystem::path stage_dir = parent.empty() ? std::filesystem::path(stage_name) : (parent / stage_name);
    return (stage_dir / temp_name).string();
#else
    return parent.empty() ? temp_name : (parent / temp_name).string();
#endif
  }

  std::FILE *open_staging_file(const std::string &path) {
#ifdef _WIN32
    PSECURITY_DESCRIPTOR staging_sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)(A;;FA;;;SY)",
          SDDL_REVISION_1,
          &staging_sd,
          nullptr
        )) {
      return nullptr;
    }
    SECURITY_ATTRIBUTES sa {};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = staging_sd;
    sa.bInheritHandle = FALSE;
    const std::filesystem::path wide_path {path};
    HANDLE handle = CreateFileW(
      wide_path.c_str(),
      GENERIC_WRITE,
      0,
      &sa,
      CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL,
      nullptr
    );
    LocalFree(staging_sd);
    if (handle == INVALID_HANDLE_VALUE) {
      return nullptr;
    }
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_WRONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) {
      CloseHandle(handle);
      DeleteFileW(wide_path.c_str());
      return nullptr;
    }
    std::FILE *file = _fdopen(fd, "wb");
    if (!file) {
      _close(fd);
      DeleteFileW(wide_path.c_str());
      return nullptr;
    }
    return file;
#else
  #if defined(__APPLE__)
    // Create the private staging directory and clear its inherited ACL before
    // any staging file exists, closing the open-to-ACL-clear race for readers.
    const std::filesystem::path staging_dir = std::filesystem::path(path).parent_path();
    if (!staging_dir.empty()) {
      if (::mkdir(staging_dir.c_str(), 0700) != 0) {
        const int err = errno;
        BOOST_LOG(error) << "Couldn't create staging directory ["sv << staging_dir.string() << "]: "sv << std::strerror(err);
        return nullptr;
      }
      if (::chmod(staging_dir.c_str(), 0700) != 0) {
        const int err = errno;
        ::rmdir(staging_dir.c_str());
        BOOST_LOG(error) << "Couldn't set permissions for staging directory ["sv << staging_dir.string() << "]: "sv << std::strerror(err);
        return nullptr;
      }
      const int dir_fd = ::open(staging_dir.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
      if (dir_fd < 0) {
        const int err = errno;
        ::rmdir(staging_dir.c_str());
        BOOST_LOG(error) << "Couldn't open staging directory ["sv << staging_dir.string() << "]: "sv << std::strerror(err);
        return nullptr;
      }
      acl_t empty_dir_acl = ::acl_init(0);
      if (!empty_dir_acl) {
        const int err = errno;
        ::close(dir_fd);
        ::rmdir(staging_dir.c_str());
        errno = err;
        BOOST_LOG(error) << "Couldn't create empty ACL for ["sv << staging_dir.string() << "]: "sv << std::strerror(err);
        return nullptr;
      }
      const int dir_acl_result = ::acl_set_fd_np(dir_fd, empty_dir_acl, ACL_TYPE_EXTENDED);
      const int dir_acl_err = dir_acl_result == 0 ? 0 : errno;
      ::acl_free(empty_dir_acl);
      if (dir_acl_result != 0 && dir_acl_err != EOPNOTSUPP && dir_acl_err != ENOTSUP) {
        ::close(dir_fd);
        ::rmdir(staging_dir.c_str());
        errno = dir_acl_err;
        BOOST_LOG(error) << "Couldn't clear inherited ACL for ["sv << staging_dir.string() << "]: "sv << std::strerror(dir_acl_err);
        return nullptr;
      }
      if (::fchmod(dir_fd, 0700) != 0) {
        const int err = errno;
        ::close(dir_fd);
        ::rmdir(staging_dir.c_str());
        errno = err;
        BOOST_LOG(error) << "Couldn't set permissions for ["sv << staging_dir.string() << "]: "sv << std::strerror(err);
        return nullptr;
      }
      ::close(dir_fd);
    }
  #endif
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
  #if defined(__APPLE__)
      if (!staging_dir.empty()) {
        ::rmdir(staging_dir.c_str());
      }
  #endif
      return nullptr;
    }
  #if defined(__APPLE__)
    // Re-check the staging file itself before returning it for writing content;
    // EOPNOTSUPP/ENOTSUP means the filesystem has no ACL metadata to clear.
    acl_t empty_acl = ::acl_init(0);
    if (!empty_acl) {
      const int err = errno;
      ::close(fd);
      ::unlink(path.c_str());
      if (!staging_dir.empty()) {
        ::rmdir(staging_dir.c_str());
      }
      errno = err;
      BOOST_LOG(error) << "Couldn't create empty ACL for ["sv << path << "]: "sv << std::strerror(err);
      return nullptr;
    }
    const int acl_result = ::acl_set_fd_np(fd, empty_acl, ACL_TYPE_EXTENDED);
    const int acl_err = acl_result == 0 ? 0 : errno;
    ::acl_free(empty_acl);
    if (acl_result != 0 && acl_err != EOPNOTSUPP && acl_err != ENOTSUP) {
      ::close(fd);
      ::unlink(path.c_str());
      if (!staging_dir.empty()) {
        ::rmdir(staging_dir.c_str());
      }
      errno = acl_err;
      BOOST_LOG(error) << "Couldn't clear inherited ACL for ["sv << path << "]: "sv << std::strerror(acl_err);
      return nullptr;
    }
  #endif
    if (::fchmod(fd, 0600) != 0) {
      const int err = errno;
      ::close(fd);
      ::unlink(path.c_str());
  #if defined(__APPLE__)
      if (!staging_dir.empty()) {
        ::rmdir(staging_dir.c_str());
      }
  #endif
      errno = err;
      BOOST_LOG(error) << "Couldn't set permissions for staging ["sv << path << "]: "sv << std::strerror(err);
      return nullptr;
    }
    std::FILE *file = ::fdopen(fd, "wb");
    if (!file) {
      const int err = errno;
      ::close(fd);
      ::unlink(path.c_str());
  #if defined(__APPLE__)
      if (!staging_dir.empty()) {
        ::rmdir(staging_dir.c_str());
      }
  #endif
      errno = err;
      return nullptr;
    }
    return file;
#endif
  }

  void cleanup_staging_file(const std::string &path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
#if defined(__APPLE__)
    const std::filesystem::path staging_dir = std::filesystem::path(path).parent_path();
    if (!staging_dir.empty() && staging_dir.filename().string().rfind(MACOS_STAGING_DIR_PREFIX, 0) == 0) {
      std::filesystem::remove(staging_dir, ec);
    }
#endif
  }

  staging_file_identity_t get_staging_file_identity(std::FILE *file) {
    staging_file_identity_t identity {};
#ifndef _WIN32
    struct stat st {};
    if (file && ::fstat(::fileno(file), &st) == 0) {
      identity.device = static_cast<std::uint64_t>(st.st_dev);
      identity.inode = static_cast<std::uint64_t>(st.st_ino);
      identity.valid = true;
    }
#else
    if (file) {
      const intptr_t os_handle = _get_osfhandle(_fileno(file));
      if (os_handle != -1) {
        BY_HANDLE_FILE_INFORMATION info {};
        if (GetFileInformationByHandle(reinterpret_cast<HANDLE>(os_handle), &info)) {
          identity.device = info.dwVolumeSerialNumber;
          identity.inode = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
          identity.valid = true;
        }
      }
    }
#endif
    return identity;
  }

  bool capture_cover_target_snapshot(const std::string &file, cover_target_snapshot_t &snapshot) {
    snapshot = {};
    std::string resolved = file;
    bool is_symlink = false;
#ifdef _WIN32
    std::error_code link_ec;
    const auto link_status = std::filesystem::symlink_status(std::filesystem::path {file}, link_ec);
    if (!link_ec) {
      if (std::filesystem::is_symlink(link_status)) {
        if (!resolve_windows_symlink_path(file, resolved)) {
          return false;
        }
        is_symlink = true;
      }
    } else if (link_ec != std::errc::no_such_file_or_directory && link_ec != std::errc::not_a_directory) {
      return false;
    }
    snapshot.is_symlink = is_symlink;
    snapshot.resolved_path = resolved;
    const std::filesystem::path target_path {resolved};
    HANDLE handle = CreateFileW(
      target_path.c_str(),
      FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL,
      nullptr
    );
    if (handle == INVALID_HANDLE_VALUE) {
      const DWORD err = GetLastError();
      if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
        return true;
      }
      return false;
    }
    BY_HANDLE_FILE_INFORMATION info {};
    const bool ok = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (!ok) {
      return false;
    }
    snapshot.identity.device = info.dwVolumeSerialNumber;
    snapshot.identity.inode = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    snapshot.identity.valid = true;
    snapshot.existed = true;
    return true;
#else
    struct stat link_stat {};
    if (::lstat(file.c_str(), &link_stat) == 0) {
      if (S_ISLNK(link_stat.st_mode)) {
        if (!resolve_symlink_path(file, resolved)) {
          return false;
        }
        is_symlink = true;
      }
    } else if (errno != ENOENT) {
      return false;
    }
    snapshot.is_symlink = is_symlink;
    snapshot.resolved_path = resolved;
    struct stat target_stat {};
    if (::lstat(resolved.c_str(), &target_stat) == 0) {
      snapshot.identity.device = static_cast<std::uint64_t>(target_stat.st_dev);
      snapshot.identity.inode = static_cast<std::uint64_t>(target_stat.st_ino);
      snapshot.identity.valid = true;
      snapshot.existed = true;
    } else if (errno != ENOENT) {
      return false;
    }
    return true;
#endif
  }

  void cleanup_staging_file(const std::string &path, const staging_file_identity_t &identity) {
#ifndef _WIN32
    if (identity.valid) {
      struct stat expected {};
      expected.st_dev = static_cast<dev_t>(identity.device);
      expected.st_ino = static_cast<ino_t>(identity.inode);
      if (!path_matches_stat(path, expected)) {
        return;
      }
      const std::filesystem::path target_path {path};
      const auto parent = target_path.parent_path();
      const std::string cleanup_name = ".cleanup-" + uuid_util::uuid_t::generate().string();
      const auto cleanup_path = (parent.empty() ? std::filesystem::path(cleanup_name) : (parent / cleanup_name)).string();
      std::error_code ec;
      std::filesystem::rename(target_path, cleanup_path, ec);
      if (ec) {
        BOOST_LOG(warning) << "Couldn't isolate staging file [" << path << "] for cleanup: " << ec.message();
        return;
      }
      struct stat moved {};
      if (::lstat(cleanup_path.c_str(), &moved) == 0 && moved.st_dev == expected.st_dev && moved.st_ino == expected.st_ino) {
        if (::unlink(cleanup_path.c_str()) != 0) {
          BOOST_LOG(warning) << "Couldn't remove isolated staging file [" << cleanup_path << "]: " << std::strerror(errno);
        }
  #if defined(__APPLE__)
        const auto staging_dir = target_path.parent_path();
        if (!staging_dir.empty() && staging_dir.filename().string().rfind(MACOS_STAGING_DIR_PREFIX, 0) == 0) {
          std::filesystem::remove(staging_dir, ec);
        }
  #endif
      } else {
        BOOST_LOG(warning) << "Retaining unexpected staging replacement [" << cleanup_path << "]"sv;
      }
      return;
    }
#else
    if (identity.valid) {
      const std::filesystem::path wide_path {path};
      HANDLE handle = CreateFileW(
        wide_path.c_str(),
        DELETE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
      );
      if (handle != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info {};
        const bool matches = GetFileInformationByHandle(handle, &info) &&
                             info.dwVolumeSerialNumber == static_cast<DWORD>(identity.device) &&
                             ((static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow) == identity.inode;
        if (matches) {
          FILE_DISPOSITION_INFO disposition {};
          disposition.DeleteFile = TRUE;
          if (!SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition))) {
            BOOST_LOG(warning) << "Couldn't delete staging file ["sv << path << "]: "sv << GetLastError();
          }
        }
        CloseHandle(handle);
      }
      return;
    }
#endif
    BOOST_LOG(warning) << "Retaining staging file [" << path << "] because its identity was unavailable for safe cleanup";
  }

  void set_replace_file_test_hook(std::function<void()> hook) {
    replace_file_test_hook = std::move(hook);
  }

  void set_replace_file_before_exchange_test_hook(std::function<void()> hook) {
    replace_file_before_exchange_test_hook = std::move(hook);
  }

  bool replace_file(const std::string &temp_file, const std::string &file, bool *retained_temp_path, const staging_file_identity_t *expected_staging_identity, const cover_target_snapshot_t *expected_target_snapshot) {
    if (retained_temp_path) {
      *retained_temp_path = false;
    }
    if (expected_staging_identity && !expected_staging_identity->valid) {
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging identity was unavailable"sv;
      return false;
    }
    // Cover publication requires atomic filesystem support on the configured
    // cover filesystem: first-cover saves need exclusive rename/hard-link
    // publication, and existing-cover replacement requires atomic exchange.
#ifdef _WIN32
    std::string publish_file = file;
    bool current_is_symlink = false;
    {
      std::error_code link_ec;
      const auto link_status = std::filesystem::symlink_status(std::filesystem::path {file}, link_ec);
      if (!link_ec && std::filesystem::is_symlink(link_status)) {
        if (!resolve_windows_symlink_path(file, publish_file)) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't resolve cover symlink ["sv << file << "]: "sv << std::strerror(err);
          return false;
        }
        current_is_symlink = true;
      }
    }
    const std::filesystem::path temp_path {temp_file};
    const std::filesystem::path target_path {publish_file};
    auto make_sibling_temp_path = [](const std::filesystem::path &target) {
      const auto parent = target.parent_path();
      const std::string temp_name = ".tmp-" + uuid_util::uuid_t::generate().string();
      return parent.empty() ? std::filesystem::path(temp_name) : (parent / temp_name);
    };
    auto query_file_info = [](const std::filesystem::path &path, BY_HANDLE_FILE_INFORMATION &info) {
      HANDLE handle = CreateFileW(
        path.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
      );
      if (handle == INVALID_HANDLE_VALUE) {
        return false;
      }
      const bool ok = GetFileInformationByHandle(handle, &info);
      CloseHandle(handle);
      return ok;
    };
    if (expected_target_snapshot) {
      if (expected_target_snapshot->is_symlink != current_is_symlink ||
          expected_target_snapshot->resolved_path != publish_file) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover symlink target changed before publication"sv;
        return false;
      }
      BY_HANDLE_FILE_INFORMATION target_snapshot_info {};
      const bool target_present = GetFileAttributesW(target_path.c_str()) != INVALID_FILE_ATTRIBUTES;
      if (target_present != expected_target_snapshot->existed) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent presence changed before publication"sv;
        return false;
      }
      if (target_present) {
        const bool queried = query_file_info(target_path, target_snapshot_info);
        const auto current_inode =
          (static_cast<std::uint64_t>(target_snapshot_info.nFileIndexHigh) << 32) | target_snapshot_info.nFileIndexLow;
        if (!queried ||
            !expected_target_snapshot->identity.valid ||
            target_snapshot_info.dwVolumeSerialNumber != static_cast<DWORD>(expected_target_snapshot->identity.device) ||
            current_inode != expected_target_snapshot->identity.inode) {
          BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent identity changed before publication"sv;
          return false;
        }
      }
    }
    auto staging_identity_matches = [&](const std::filesystem::path &path) {
      if (!expected_staging_identity) {
        return true;
      }
      if (!expected_staging_identity->valid) {
        return false;
      }
      BY_HANDLE_FILE_INFORMATION info {};
      return query_file_info(path, info) &&
             info.dwVolumeSerialNumber == static_cast<DWORD>(expected_staging_identity->device) &&
             ((static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow) == expected_staging_identity->inode;
    };
    if (!staging_identity_matches(temp_path)) {
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
      return false;
    }
    if (GetFileAttributesW(target_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      const HANDLE write_check = CreateFileW(
        target_path.c_str(),
        GENERIC_WRITE | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
      );
      if (write_check == INVALID_HANDLE_VALUE) {
        const DWORD open_error = GetLastError();
        BOOST_LOG(error) << "Couldn't open ["sv << file << "] for writing: "sv << open_error;
        return false;
      }
      BY_HANDLE_FILE_INFORMATION target_info {};
      if (!GetFileInformationByHandle(write_check, &target_info)) {
        const DWORD info_error = GetLastError();
        CloseHandle(write_check);
        BOOST_LOG(error) << "Couldn't identify ["sv << file << "]: "sv << info_error;
        return false;
      }
      PSID target_owner = nullptr;
      PSECURITY_DESCRIPTOR target_owner_sd = nullptr;
      const DWORD target_owner_result = GetSecurityInfo(
        write_check,
        SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION,
        &target_owner,
        nullptr,
        nullptr,
        nullptr,
        &target_owner_sd
      );
      CloseHandle(write_check);
      if (target_owner_result != ERROR_SUCCESS || !target_owner) {
        if (target_owner_sd) {
          LocalFree(target_owner_sd);
        }
        BOOST_LOG(error) << "Couldn't query owner of ["sv << file << "]: "sv << target_owner_result;
        return false;
      }
      if (expected_target_snapshot &&
          (!expected_target_snapshot->existed ||
           !expected_target_snapshot->identity.valid ||
           target_info.dwVolumeSerialNumber != static_cast<DWORD>(expected_target_snapshot->identity.device) ||
           ((static_cast<std::uint64_t>(target_info.nFileIndexHigh) << 32) | target_info.nFileIndexLow) != expected_target_snapshot->identity.inode)) {
        LocalFree(target_owner_sd);
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent identity changed before open"sv;
        return false;
      }

      auto is_unchanged_target = [&](const std::filesystem::path &path) {
        BY_HANDLE_FILE_INFORMATION info {};
        return query_file_info(path, info) &&
               info.dwVolumeSerialNumber == target_info.dwVolumeSerialNumber &&
               info.nFileIndexHigh == target_info.nFileIndexHigh &&
               info.nFileIndexLow == target_info.nFileIndexLow &&
               info.nFileSizeHigh == target_info.nFileSizeHigh &&
               info.nFileSizeLow == target_info.nFileSizeLow &&
               CompareFileTime(&info.ftLastWriteTime, &target_info.ftLastWriteTime) == 0;
      };

      if (!staging_identity_matches(temp_path)) {
        LocalFree(target_owner_sd);
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
        return false;
      }
      {
        const HANDLE staging_owner_handle = CreateFileW(
          temp_path.c_str(),
          READ_CONTROL | FILE_READ_ATTRIBUTES,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
          nullptr,
          OPEN_EXISTING,
          FILE_ATTRIBUTE_NORMAL,
          nullptr
        );
        if (staging_owner_handle == INVALID_HANDLE_VALUE) {
          const DWORD owner_error = GetLastError();
          LocalFree(target_owner_sd);
          BOOST_LOG(error) << "Couldn't open staging ["sv << temp_path.string() << "] to verify owner: "sv << owner_error;
          return false;
        }
        BY_HANDLE_FILE_INFORMATION staging_owner_info {};
        const bool staging_identity_ok =
          GetFileInformationByHandle(staging_owner_handle, &staging_owner_info) &&
          (!expected_staging_identity ||
           (expected_staging_identity->valid &&
            staging_owner_info.dwVolumeSerialNumber == static_cast<DWORD>(expected_staging_identity->device) &&
            ((static_cast<std::uint64_t>(staging_owner_info.nFileIndexHigh) << 32) | staging_owner_info.nFileIndexLow) == expected_staging_identity->inode));
        PSID staging_owner = nullptr;
        PSECURITY_DESCRIPTOR staging_owner_sd = nullptr;
        const DWORD staging_owner_result = staging_identity_ok ?
          GetSecurityInfo(
            staging_owner_handle,
            SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION,
            &staging_owner,
            nullptr,
            nullptr,
            nullptr,
            &staging_owner_sd
          ) :
          ERROR_INVALID_DATA;
        CloseHandle(staging_owner_handle);
        if (!staging_identity_ok || staging_owner_result != ERROR_SUCCESS || !staging_owner) {
          if (staging_owner_sd) {
            LocalFree(staging_owner_sd);
          }
          LocalFree(target_owner_sd);
          BOOST_LOG(error) << "Couldn't verify staging owner for ["sv << file << "]: "sv << staging_owner_result;
          return false;
        }
        const bool same_owner = EqualSid(target_owner, staging_owner) != FALSE;
        LocalFree(staging_owner_sd);
        LocalFree(target_owner_sd);
        if (!same_owner) {
          BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: existing cover owner differs from staging owner"sv;
          return false;
        }
      }
      // ReplaceFileW operates by pathname, so verify the expected staging object
      // immediately before the call. It documents that the replacement file assumes
      // the target name and target attributes are partially preserved, but object
      // identity behavior can vary by filesystem; verify source identity before the
      // call rather than asserting a specific post-call file index.
      const std::filesystem::path backup_path {make_sibling_temp_path(target_path)};
      enum class backup_cleanup_e {
        deleted,
        delete_failed,
        unverified,
        identity_mismatch,
        open_failed,
      };
      auto cleanup_backup_handle = [&]() -> backup_cleanup_e {
        HANDLE handle = CreateFileW(
          backup_path.c_str(),
          DELETE | FILE_READ_ATTRIBUTES,
          FILE_SHARE_READ,
          nullptr,
          OPEN_EXISTING,
          FILE_ATTRIBUTE_NORMAL,
          nullptr
        );
        if (handle == INVALID_HANDLE_VALUE) {
          return backup_cleanup_e::open_failed;
        }
        BY_HANDLE_FILE_INFORMATION info {};
        if (!GetFileInformationByHandle(handle, &info)) {
          CloseHandle(handle);
          return backup_cleanup_e::unverified;
        }
        const bool same_identity =
          info.dwVolumeSerialNumber == target_info.dwVolumeSerialNumber &&
          info.nFileIndexHigh == target_info.nFileIndexHigh &&
          info.nFileIndexLow == target_info.nFileIndexLow;
        if (!same_identity) {
          CloseHandle(handle);
          return backup_cleanup_e::identity_mismatch;
        }
        const bool unchanged =
          info.nFileSizeHigh == target_info.nFileSizeHigh &&
          info.nFileSizeLow == target_info.nFileSizeLow &&
          CompareFileTime(&info.ftLastWriteTime, &target_info.ftLastWriteTime) == 0;
        if (!unchanged) {
          CloseHandle(handle);
          return backup_cleanup_e::unverified;
        }
        FILE_DISPOSITION_INFO disposition {};
        disposition.DeleteFile = TRUE;
        const BOOL deleted = SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
        const DWORD delete_error = deleted ? ERROR_SUCCESS : GetLastError();
        CloseHandle(handle);
        if (!deleted) {
          BOOST_LOG(warning) << "Couldn't delete verified replacement backup ["sv << backup_path.string() << "]: "sv << delete_error;
          return backup_cleanup_e::delete_failed;
        }
        return backup_cleanup_e::deleted;
      };
      if (ReplaceFileW(target_path.c_str(), temp_path.c_str(), backup_path.c_str(), REPLACEFILE_WRITE_THROUGH, nullptr, nullptr)) {
        const auto cleanup_result = cleanup_backup_handle();
        if (cleanup_result == backup_cleanup_e::deleted) {
          return true;
        }
        if (cleanup_result == backup_cleanup_e::open_failed) {
          BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string() << "] after ReplaceFileW; cleanup handle unavailable"sv;
          return true;
        }
        if (cleanup_result == backup_cleanup_e::delete_failed) {
          BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string() << "] after ReplaceFileW; deletion failed"sv;
          return true;
        }
        if (cleanup_result == backup_cleanup_e::identity_mismatch) {
          BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: replacement backup ["sv << backup_path.string()
                           << "] was not the expected target; retaining backup for recovery without unsafe overwrite"sv;
          return false;
        }
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: replacement backup ["sv << backup_path.string()
                         << "] changed or could not be verified; retaining backup"sv;
        return false;
      }

      const DWORD replace_error = GetLastError();
      const bool original_present = GetFileAttributesW(target_path.c_str()) != INVALID_FILE_ATTRIBUTES;
      const bool backup_present = GetFileAttributesW(backup_path.c_str()) != INVALID_FILE_ATTRIBUTES;
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: "sv << replace_error;
      if (!original_present && backup_present) {
        HANDLE backup_handle = CreateFileW(
          backup_path.c_str(),
          DELETE | FILE_READ_ATTRIBUTES,
          FILE_SHARE_READ,
          nullptr,
          OPEN_EXISTING,
          FILE_ATTRIBUTE_NORMAL,
          nullptr
        );
        if (backup_handle == INVALID_HANDLE_VALUE) {
          BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string()
                             << "] because it could not be opened for restore: "sv << GetLastError();
        } else {
          BY_HANDLE_FILE_INFORMATION backup_info {};
          const bool backup_matches = GetFileInformationByHandle(backup_handle, &backup_info) &&
                                      backup_info.dwVolumeSerialNumber == target_info.dwVolumeSerialNumber &&
                                      backup_info.nFileIndexHigh == target_info.nFileIndexHigh &&
                                      backup_info.nFileIndexLow == target_info.nFileIndexLow;
          if (!backup_matches) {
            CloseHandle(backup_handle);
            BOOST_LOG(warning) << "Retaining unexpected replacement backup ["sv << backup_path.string() << "]"sv;
          } else {
            std::filesystem::path restore_target_path;
            if (!normalize_windows_full_path(target_path, restore_target_path)) {
              CloseHandle(backup_handle);
              BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string()
                                 << "] because the restore target path could not be normalized"sv;
            } else {
              const std::wstring target_name = restore_target_path.wstring();
              const std::size_t target_name_bytes = target_name.size() * sizeof(WCHAR);
              if (target_name_bytes > static_cast<std::size_t>(MAXDWORD) - sizeof(FILE_RENAME_INFO)) {
                CloseHandle(backup_handle);
                BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string()
                                   << "] because the restore target path is too long"sv;
              } else {
                std::vector<std::uint8_t> rename_storage(sizeof(FILE_RENAME_INFO) + target_name_bytes);
                std::memset(rename_storage.data(), 0, rename_storage.size());
                auto *rename_info = reinterpret_cast<FILE_RENAME_INFO *>(rename_storage.data());
                rename_info->ReplaceIfExists = FALSE;
                rename_info->RootDirectory = nullptr;
                rename_info->FileNameLength = static_cast<DWORD>(target_name_bytes);
                std::memcpy(rename_info->FileName, target_name.data(), target_name_bytes);
                const BOOL renamed = SetFileInformationByHandle(
                  backup_handle,
                  FileRenameInfo,
                  rename_info,
                  static_cast<DWORD>(rename_storage.size())
                );
                const DWORD rename_error = renamed ? ERROR_SUCCESS : GetLastError();
                CloseHandle(backup_handle);
                if (!renamed) {
                  BOOST_LOG(error) << "Couldn't restore ["sv << file << "] from backup ["sv << backup_path.string() << "]: "sv << rename_error;
                }
              }
            }
          }
        }
      } else if (original_present && backup_present) {
        if (is_unchanged_target(target_path)) {
          const auto cleanup_result = cleanup_backup_handle();
          if (cleanup_result == backup_cleanup_e::deleted) {
            // Verified and removed via the locked handle.
          } else if (cleanup_result == backup_cleanup_e::delete_failed) {
            BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string() << "] after verified deletion failure"sv;
          } else {
            BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string() << "] because backup could not be verified"sv;
          }
        } else {
          BOOST_LOG(warning) << "Retaining replacement backup ["sv << backup_path.string() << "] because target or backup changed"sv;
        }
      }
      return false;
    }
    if (expected_target_snapshot && expected_target_snapshot->existed) {
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent disappeared before publication"sv;
      return false;
    }
    const std::filesystem::path probe_path = make_sibling_temp_path(target_path);
    HANDLE probe = CreateFileW(
      probe_path.c_str(),
      GENERIC_READ | GENERIC_WRITE | DELETE,
      0,
      nullptr,
      CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL,
      nullptr
    );
    if (probe == INVALID_HANDLE_VALUE) {
      const DWORD probe_error = GetLastError();
      BOOST_LOG(error) << "Couldn't create ["sv << probe_path.string() << "]: "sv << probe_error;
      return false;
    }
    auto delete_probe = [&]() {
      FILE_DISPOSITION_INFO disposition {};
      disposition.DeleteFile = TRUE;
      if (!SetFileInformationByHandle(probe, FileDispositionInfo, &disposition, sizeof(disposition))) {
        BOOST_LOG(warning) << "Couldn't remove probe ["sv << probe_path.string() << "]: "sv << GetLastError();
      }
      CloseHandle(probe);
    };

    PSECURITY_DESCRIPTOR probe_sd = nullptr;
    PACL probe_dacl = nullptr;
    const DWORD get_acl_result = GetSecurityInfo(
      probe,
      SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION,
      nullptr,
      nullptr,
      &probe_dacl,
      nullptr,
      &probe_sd
    );
    delete_probe();
    if (get_acl_result != ERROR_SUCCESS || !probe_dacl) {
      BOOST_LOG(error) << "Couldn't read inherited policy for ["sv << file << "]: "sv << get_acl_result;
      if (probe_sd) {
        LocalFree(probe_sd);
      }
      return false;
    }
    const HANDLE staging_handle = CreateFileW(
      temp_path.c_str(),
      WRITE_DAC | READ_CONTROL | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL,
      nullptr
    );
    if (staging_handle == INVALID_HANDLE_VALUE) {
      const DWORD open_error = GetLastError();
      if (probe_sd) {
        LocalFree(probe_sd);
      }
      BOOST_LOG(error) << "Couldn't open staging for metadata application ["sv << file << "]: "sv << open_error;
      return false;
    }
    if (expected_staging_identity && expected_staging_identity->valid) {
      BY_HANDLE_FILE_INFORMATION info {};
      const bool matches = GetFileInformationByHandle(staging_handle, &info) &&
                           info.dwVolumeSerialNumber == static_cast<DWORD>(expected_staging_identity->device) &&
                           ((static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow) == expected_staging_identity->inode;
      if (!matches) {
        CloseHandle(staging_handle);
        if (probe_sd) {
          LocalFree(probe_sd);
        }
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before metadata application"sv;
        return false;
      }
    }
    // Apply probe metadata through the verified staging handle so a pathname
    // substitution cannot redirect the DACL update to an unrelated object.
    const DWORD set_acl_result = SetSecurityInfo(
      staging_handle,
      SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION,
      nullptr,
      nullptr,
      probe_dacl,
      nullptr
    );
    CloseHandle(staging_handle);
    LocalFree(probe_sd);
    if (set_acl_result != ERROR_SUCCESS) {
      BOOST_LOG(error) << "Couldn't apply inherited policy to ["sv << file << "]: "sv << set_acl_result;
      return false;
    }

    if (!staging_identity_matches(temp_path)) {
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
      return false;
    }
    if (!MoveFileExW(temp_path.c_str(), target_path.c_str(), MOVEFILE_WRITE_THROUGH)) {
      const DWORD move_error = GetLastError();
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: "sv << move_error;
      return false;
    }
    if (!staging_identity_matches(target_path)) {
      const DWORD verify_error = GetLastError();
      // Mistmatch could mean another writer replaced the destination after the
      // move; deleting by pathname could remove that successor. Leave it intact
      // and fail closed, accepting the changed live-name residual.
      BOOST_LOG(error) << "Couldn't verify published cover ["sv << file << "]: live file identity does not match staging; leaving destination untouched: "sv << verify_error;
      return false;
    }
    return true;
#else
    auto identity_matches_stat = [&](const struct stat &st) {
      if (!expected_staging_identity) {
        return true;
      }
      if (!expected_staging_identity->valid) {
        return false;
      }
      return static_cast<std::uint64_t>(st.st_dev) == expected_staging_identity->device &&
             static_cast<std::uint64_t>(st.st_ino) == expected_staging_identity->inode;
    };
    auto staging_path_matches_expected = [&](const std::string &path) {
      if (!expected_staging_identity) {
        return true;
      }
      if (!expected_staging_identity->valid) {
        return false;
      }
      struct stat st {};
      return ::lstat(path.c_str(), &st) == 0 && identity_matches_stat(st);
    };
    if (!staging_path_matches_expected(temp_file)) {
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
      return false;
    }

    std::string publish_path = file;
    bool target_is_symlink = false;
    struct stat link_stat {};
    if (::lstat(file.c_str(), &link_stat) == 0) {
      if (S_ISLNK(link_stat.st_mode)) {
        if (!resolve_symlink_path(file, publish_path)) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't resolve cover symlink ["sv << file << "]: "sv << std::strerror(err);
          return false;
        }
        target_is_symlink = true;
      }
    } else if (errno != ENOENT) {
      const int err = errno;
      BOOST_LOG(error) << "Couldn't inspect ["sv << file << "]: "sv << std::strerror(err);
      return false;
    }

    if (expected_target_snapshot) {
      if (expected_target_snapshot->is_symlink != target_is_symlink ||
          expected_target_snapshot->resolved_path != publish_path) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover symlink target changed before publication"sv;
        return false;
      }
      struct stat current_target_stat {};
      const bool target_present = ::lstat(publish_path.c_str(), &current_target_stat) == 0;
      if (!target_present && errno != ENOENT) {
        const int err = errno;
        BOOST_LOG(error) << "Couldn't inspect cover referent ["sv << publish_path << "]: "sv << std::strerror(err);
        return false;
      }
      if (target_present != expected_target_snapshot->existed) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent presence changed before publication"sv;
        return false;
      }
      if (target_present &&
          (!expected_target_snapshot->identity.valid ||
           static_cast<std::uint64_t>(current_target_stat.st_dev) != expected_target_snapshot->identity.device ||
           static_cast<std::uint64_t>(current_target_stat.st_ino) != expected_target_snapshot->identity.inode)) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent identity changed before publication"sv;
        return false;
      }
    }

    std::string work_temp_file = temp_file;
    struct stat original_temp_stat {};
    bool have_original_temp_stat = false;
    struct stat work_temp_stat {};
    bool have_work_temp_stat = false;
    auto cleanup_work_temp = util::fail_guard([&]() {
      if (have_work_temp_stat) {
        cleanup_staging_inode(work_temp_file, work_temp_stat);
      }
      if (have_original_temp_stat) {
        cleanup_staging_inode(temp_file, original_temp_stat);
      }
    });
    auto work_temp_matches_expected = [&](const struct stat &st, const std::string &path, int fd) {
      if (!path_matches_fd(path, fd)) {
        return false;
      }
      if (work_temp_file == temp_file) {
        if (have_original_temp_stat &&
            (st.st_dev != original_temp_stat.st_dev || st.st_ino != original_temp_stat.st_ino)) {
          return false;
        }
        return identity_matches_stat(st);
      }
      return have_work_temp_stat &&
             st.st_dev == work_temp_stat.st_dev &&
             st.st_ino == work_temp_stat.st_ino;
    };

    if (target_is_symlink) {
      const int src_fd = ::open(temp_file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
      if (src_fd < 0) {
        const int err = errno;
        BOOST_LOG(error) << "Couldn't open staging ["sv << temp_file << "]: "sv << std::strerror(err);
        return false;
      }
      if (::fstat(src_fd, &original_temp_stat) != 0) {
        const int err = errno;
        ::close(src_fd);
        BOOST_LOG(error) << "Couldn't stat staging ["sv << temp_file << "]: "sv << std::strerror(err);
        return false;
      }
      if (!identity_matches_stat(original_temp_stat)) {
        ::close(src_fd);
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
        return false;
      }
      have_original_temp_stat = true;
      const auto publish_parent = std::filesystem::path(publish_path).parent_path();
      const std::string publish_dir = publish_parent.empty() ? "." : publish_parent.string();
      struct stat publish_dir_stat {};
      const bool already_on_referent_fs =
        ::stat(publish_dir.c_str(), &publish_dir_stat) == 0 &&
        publish_dir_stat.st_dev == original_temp_stat.st_dev;
      if (already_on_referent_fs) {
        ::close(src_fd);
      } else {
        work_temp_file = make_temp_file_path(publish_path);
        std::FILE *dst_file = open_staging_file(work_temp_file);
        if (!dst_file) {
          const int err = errno;
          ::close(src_fd);
          BOOST_LOG(error) << "Couldn't create sibling staging beside symlink referent ["sv << work_temp_file
                           << "]: "sv << std::strerror(err)
                           << "; atomic cover publication requires write permission in the referent directory"sv;
          return false;
        }
        const auto dst_identity = get_staging_file_identity(dst_file);
        if (::fstat(::fileno(dst_file), &work_temp_stat) != 0) {
          const int err = errno;
          ::close(src_fd);
          std::fclose(dst_file);
          if (dst_identity.valid) {
            cleanup_staging_file(work_temp_file, dst_identity);
          } else {
            BOOST_LOG(warning) << "Retaining staging file ["sv << work_temp_file
                               << "] because its identity was unavailable for safe cleanup"sv;
          }
          BOOST_LOG(error) << "Couldn't stat staging ["sv << work_temp_file << "]: "sv << std::strerror(err);
          return false;
        }
        have_work_temp_stat = true;
        const bool copied = copy_staging_to_file(src_fd, dst_file, temp_file, work_temp_file);
        ::close(src_fd);
        if (!copied) {
          return false;
        }
      }
    }

    const int target_fd = ::open(publish_path.c_str(), O_WRONLY | O_CLOEXEC);
    if (target_fd >= 0) {
      struct stat target_stat {};
      if (::fstat(target_fd, &target_stat) != 0) {
        const int err = errno;
        ::close(target_fd);
        BOOST_LOG(error) << "Couldn't stat ["sv << file << "]: "sv << std::strerror(err);
        return false;
      }
      if (expected_target_snapshot &&
          (!expected_target_snapshot->existed ||
           !expected_target_snapshot->identity.valid ||
           static_cast<std::uint64_t>(target_stat.st_dev) != expected_target_snapshot->identity.device ||
           static_cast<std::uint64_t>(target_stat.st_ino) != expected_target_snapshot->identity.inode)) {
        ::close(target_fd);
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent identity changed before open"sv;
        return false;
      }

      const int temp_fd = ::open(work_temp_file.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
      if (temp_fd < 0) {
        const int err = errno;
        ::close(target_fd);
        BOOST_LOG(error) << "Couldn't open ["sv << work_temp_file << "]: "sv << std::strerror(err);
        return false;
      }
      struct stat opened_temp_stat {};
      if (::fstat(temp_fd, &opened_temp_stat) != 0 || !work_temp_matches_expected(opened_temp_stat, work_temp_file, temp_fd)) {
        ::close(temp_fd);
        ::close(target_fd);
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
        return false;
      }

      // Restore ownership, then the destination ACL, and finally the mode/mask.
      // Setting the final mode before copying the ACL could briefly expose staged
      // bytes under broader inherited ACL entries until the ACL replacement lands.
      // Re-sample the pinned target and retry if its policy changed mid-apply.
      constexpr int MAX_POLICY_SYNC_ATTEMPTS = 4;
      bool synced = false;
      for (int attempt = 0; attempt < MAX_POLICY_SYNC_ATTEMPTS; ++attempt) {
        struct stat current_stat {};
        if (::fstat(target_fd, &current_stat) != 0) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't re-stat ["sv << file << "]: "sv << std::strerror(err);
          break;
        }
        std::string acl_before;
        if (!read_posix_acl_signature(target_fd, file, acl_before)) {
          break;
        }

        if (::fchown(temp_fd, current_stat.st_uid, current_stat.st_gid) != 0) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't preserve ownership for ["sv << file << "]: "sv << std::strerror(err);
          break;
        }
        if (!copy_posix_acl(target_fd, temp_fd, file, work_temp_file)) {
          break;
        }
        if (::fchmod(temp_fd, current_stat.st_mode & 07777) != 0) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't preserve permissions for ["sv << file << "]: "sv << std::strerror(err);
          break;
        }

        struct stat after_stat {};
        if (::fstat(target_fd, &after_stat) != 0) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't re-stat ["sv << file << "]: "sv << std::strerror(err);
          break;
        }
        std::string acl_after;
        if (!read_posix_acl_signature(target_fd, file, acl_after)) {
          break;
        }
        const bool unchanged =
          after_stat.st_uid == current_stat.st_uid &&
          after_stat.st_gid == current_stat.st_gid &&
          (after_stat.st_mode & 07777) == (current_stat.st_mode & 07777) &&
          acl_after == acl_before;
        if (unchanged) {
          synced = true;
          break;
        }
      }
      struct stat staged_stat {};
      std::string staged_acl;
      bool staged_ok = false;
      if (synced) {
        if (::fstat(temp_fd, &staged_stat) != 0) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't stat staging ["sv << work_temp_file << "]: "sv << std::strerror(err);
        } else if (!read_posix_acl_signature(temp_fd, work_temp_file, staged_acl)) {
          BOOST_LOG(error) << "Couldn't read staged ACL ["sv << work_temp_file << ']';
        } else {
          staged_ok = true;
          work_temp_stat = staged_stat;
          have_work_temp_stat = true;
        }
      } else {
        BOOST_LOG(error) << "Couldn't synchronize metadata for ["sv << file << "]: destination policy changed during replacement"sv;
      }
      ::close(temp_fd);
      if (!staged_ok) {
        ::close(target_fd);
        return false;
      }

      if (!path_matches_stat(work_temp_file, staged_stat)) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
        ::close(target_fd);
        return false;
      }

      auto rollback_published_exchange = [&](const char *reason) {
        bool restored = false;
        if (path_matches_stat(publish_path, staged_stat)) {
          struct stat displaced_stat {};
          const bool displaced_valid =
            ::lstat(work_temp_file.c_str(), &displaced_stat) == 0 &&
            !path_matches_stat(work_temp_file, staged_stat);
          if (displaced_valid) {
            int restore_error = 0;
            if (exchange_paths(work_temp_file, publish_path, restore_error) == 1) {
              if (path_matches_stat(work_temp_file, staged_stat) && path_matches_stat(publish_path, displaced_stat)) {
                restored = true;
                BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: "sv << reason << "; rolled back publication"sv;
              } else {
                BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: "sv << reason << "; swap-back verification failed; live path may contain unexpected content"sv;
              }
            } else {
              BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: "sv << reason << "; swap-back failed: "sv << std::strerror(restore_error) << "; live path may still contain staged content and displaced file is retained"sv;
            }
          } else {
            BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: "sv << reason << "; swap-back skipped because displaced staging identity changed"sv;
          }
        } else {
          BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: "sv << reason << "; rollback skipped"sv;
        }
        if (!restored) {
          const bool rescued = rescue_displaced_staging_path(work_temp_file, staged_stat);
          if (!rescued && work_temp_file == temp_file && retained_temp_path) {
            *retained_temp_path = true;
          }
        }
        ::close(target_fd);
        return false;
      };

      if (replace_file_before_exchange_test_hook) {
        auto hook = replace_file_before_exchange_test_hook;
        hook();
      }

      int publish_error = 0;
      // Verification uses pathname observations rather than descriptor-anchored
      // directory operations, so a narrow post-verification swap window remains.
      const int published = exchange_paths(work_temp_file, publish_path, publish_error);
      if (published == 1) {
        if (replace_file_test_hook) {
          auto hook = replace_file_test_hook;
          hook();
        }
        if (!path_matches_stat(publish_path, staged_stat)) {
          return rollback_published_exchange("published path identity changed after exchange");
        }
        if (!path_matches_fd(work_temp_file, target_fd)) {
          return rollback_published_exchange("destination changed before publication");
        }
        struct stat displaced_stat {};
        std::string displaced_acl;
        const bool displaced_matches_staged =
          ::fstat(target_fd, &displaced_stat) == 0 &&
          read_posix_acl_signature(target_fd, file, displaced_acl) &&
          displaced_stat.st_uid == staged_stat.st_uid &&
          displaced_stat.st_gid == staged_stat.st_gid &&
          (displaced_stat.st_mode & 07777) == (staged_stat.st_mode & 07777) &&
          displaced_acl == staged_acl;
        if (!displaced_matches_staged) {
          // Exchange cannot be made conditional on metadata, so this check cannot
          // prevent the staged cover from being briefly published under stale
          // permissions before rollback; if rollback fails, that exposure persists.
          return rollback_published_exchange("destination metadata changed after final synchronization");
        }
        cleanup_staging_inode(work_temp_file, target_stat);
        if (have_original_temp_stat) {
          cleanup_staging_inode(temp_file, original_temp_stat);
        }
        cleanup_work_temp.disable();
        ::close(target_fd);
        return true;
      }
      if (published < 0) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: atomic exchange failed: "sv << std::strerror(publish_error);
        ::close(target_fd);
        return false;
      }

      // Existing-destination replacement requires atomic exchange so a concurrent
      // successor cannot be overwritten by a check-to-rename race. Fail closed when
      // the filesystem cannot perform an atomic exchange.
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: atomic exchange is unsupported on this filesystem"sv;
      ::close(target_fd);
      return false;
    } else if (errno != ENOENT) {
      const int err = errno;
      BOOST_LOG(error) << "Couldn't open ["sv << file << "]: "sv << std::strerror(err);
      return false;
    } else {
      if (expected_target_snapshot && expected_target_snapshot->existed) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: cover referent disappeared before publication"sv;
        return false;
      }
      // Learn normal new-file permissions and inherited ACL from a unique
      // sibling probe instead of touching the shared destination path.
      const std::filesystem::path target_path {publish_path};
      const std::filesystem::path parent = target_path.parent_path();
      const std::string probe_name = ".probe-" + uuid_util::uuid_t::generate().string();
      const std::string probe_path = (parent.empty() ? std::filesystem::path(probe_name) : (parent / probe_name)).string();

      const int probe_fd = ::open(probe_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0666);
      if (probe_fd < 0) {
        const int err = errno;
        BOOST_LOG(error) << "Couldn't create probe ["sv << probe_path << "]: "sv << std::strerror(err);
        return false;
      }
      struct stat probe_stat {};
      if (::fstat(probe_fd, &probe_stat) != 0) {
        const int err = errno;
        ::close(probe_fd);
        BOOST_LOG(error) << "Couldn't stat probe ["sv << probe_path << "]: "sv << std::strerror(err);
        BOOST_LOG(warning) << "Retaining probe ["sv << probe_path << "] because its identity was unavailable for safe cleanup"sv;
        return false;
      }

      struct stat staged_stat {};
      bool new_ok = true;
      const int temp_fd = ::open(work_temp_file.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
      if (temp_fd < 0) {
        const int err = errno;
        BOOST_LOG(error) << "Couldn't open ["sv << work_temp_file << "]: "sv << std::strerror(err);
        new_ok = false;
      } else {
        if (::fstat(temp_fd, &staged_stat) != 0) {
          const int err = errno;
          BOOST_LOG(error) << "Couldn't stat staging ["sv << work_temp_file << "]: "sv << std::strerror(err);
          new_ok = false;
        } else if (!work_temp_matches_expected(staged_stat, work_temp_file, temp_fd)) {
          BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
          new_ok = false;
        } else {
          work_temp_stat = staged_stat;
          have_work_temp_stat = true;
          // Staging may have inherited a different group/ACL than the probe if the
          // destination directory policy changed. Synchronize group and copy the
          // probe ACL before restoring the probe mode/mask.
          if (::fchown(temp_fd, static_cast<uid_t>(-1), probe_stat.st_gid) != 0) {
            const int err = errno;
            BOOST_LOG(error) << "Couldn't set group for ["sv << file << "]: "sv << std::strerror(err);
            new_ok = false;
          } else if (!copy_posix_acl(probe_fd, temp_fd, probe_path, work_temp_file)) {
            new_ok = false;
          } else if (::fchmod(temp_fd, probe_stat.st_mode & 07777) != 0) {
            const int err = errno;
            BOOST_LOG(error) << "Couldn't set permissions for ["sv << file << "]: "sv << std::strerror(err);
            new_ok = false;
          }
        }
        ::close(temp_fd);
      }
      ::close(probe_fd);
      {
        if (!path_matches_stat(probe_path, probe_stat)) {
          BOOST_LOG(warning) << "Retaining unexpected probe replacement ["sv << probe_path << "]"sv;
        } else {
          const std::filesystem::path probe_target_path {probe_path};
          const auto probe_parent = probe_target_path.parent_path();
          const std::string cleanup_name = ".cleanup-" + uuid_util::uuid_t::generate().string();
          const std::string cleanup_path = (probe_parent.empty() ? std::filesystem::path(cleanup_name) : (probe_parent / cleanup_name)).string();
          std::error_code ec;
          std::filesystem::rename(probe_target_path, cleanup_path, ec);
          if (ec) {
            BOOST_LOG(error) << "Couldn't isolate probe ["sv << probe_path << "] for cleanup: "sv << ec.message();
            new_ok = false;
          } else {
            struct stat moved_probe_stat {};
            if (::lstat(cleanup_path.c_str(), &moved_probe_stat) == 0 &&
                moved_probe_stat.st_dev == probe_stat.st_dev &&
                moved_probe_stat.st_ino == probe_stat.st_ino) {
              if (::unlink(cleanup_path.c_str()) != 0) {
                const int err = errno;
                BOOST_LOG(error) << "Couldn't remove probe ["sv << probe_path << "]: "sv << std::strerror(err);
                new_ok = false;
              }
            } else {
              BOOST_LOG(warning) << "Retaining unexpected probe replacement ["sv << cleanup_path << "]"sv;
            }
          }
        }
      }
      if (!new_ok) {
        return false;
      }
      if (!path_matches_stat(work_temp_file, staged_stat)) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: staging file changed before publication"sv;
        return false;
      }

      int publish_error = 0;
      const int renamed = rename_exclusive_path(work_temp_file, publish_path, publish_error);
      if (renamed == 1) {
        if (!path_matches_stat(publish_path, staged_stat)) {
          // Cannot distinguish a substitute from a legitimate concurrent successor
          // without risking deletion of another writer's file; leave it untouched.
          BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: published path identity changed after rename; leaving live entry untouched"sv;
          return false;
        }
        cleanup_staging_inode(work_temp_file, staged_stat);
        if (have_original_temp_stat) {
          cleanup_staging_inode(temp_file, original_temp_stat);
        }
        cleanup_work_temp.disable();
        return true;
      }
      if (renamed < 0) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: exclusive rename failed: "sv << std::strerror(publish_error);
        return false;
      }

      // Fallback for platforms/filesystems without exclusive rename. Publish by
      // hard link first so an existing destination fails atomically with EEXIST.
      if (::link(work_temp_file.c_str(), publish_path.c_str()) == 0) {
        if (!path_matches_stat(publish_path, staged_stat)) {
          // Cannot distinguish a substitute from a legitimate concurrent successor
          // without risking deletion of another writer's file; leave it untouched.
          BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: published path identity changed after hard link; leaving live entry untouched"sv;
          return false;
        }
        cleanup_staging_inode(work_temp_file, staged_stat);
        if (have_original_temp_stat) {
          cleanup_staging_inode(temp_file, original_temp_stat);
        }
        cleanup_work_temp.disable();
        return true;
      }
      const int link_error = errno;
      if (link_error != EPERM && link_error != EOPNOTSUPP && link_error != ENOTSUP && link_error != ENOSYS) {
        BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: hard-link publication failed: "sv << std::strerror(link_error);
        return false;
      }

      // Fail closed for absent destinations when neither exclusive rename nor hard
      // link publication is available: an ordinary rename could overwrite a
      // concurrent creator after an absence check.
      BOOST_LOG(error) << "Couldn't replace ["sv << file << "]: exclusive publication is unsupported (exclusive rename and hard link unavailable)"sv;
      return false;
    }
#endif
  }

  bool download_file(const std::string &url, const std::string &file, long ssl_version) {
    // sonar complains about weak ssl and tls versions; however sonar cannot detect the fix
    CURL *curl = curl_easy_init();  // NOSONAR
    if (!curl) {
      BOOST_LOG(error) << "Couldn't create CURL instance";
      return false;
    }

    if (std::string file_dir = file_handler::get_parent_directory(file); !file_handler::make_directory(file_dir)) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << file_dir << ']';
      curl_easy_cleanup(curl);
      return false;
    }

    cover_target_snapshot_t target_snapshot {};
    if (!capture_cover_target_snapshot(file, target_snapshot)) {
      BOOST_LOG(error) << "Couldn't inspect cover target ["sv << file << ']';
      curl_easy_cleanup(curl);
      return false;
    }
    const std::string temp_file = make_temp_file_path(target_snapshot.resolved_path);
    std::FILE *fp = open_staging_file(temp_file);
    if (!fp) {
      BOOST_LOG(error) << "Couldn't open ["sv << temp_file << ']';
      curl_easy_cleanup(curl);
      return false;
    }
    const auto staging_identity = get_staging_file_identity(fp);

    download_write_ctx_t write_ctx {fp, 0, false, false};

    curl_easy_setopt(curl, CURLOPT_SSLVERSION, ssl_version);  // NOSONAR
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, download_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &write_ctx);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, DOWNLOAD_CONNECT_TIMEOUT_SECONDS);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, DOWNLOAD_TIMEOUT_SECONDS);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, DOWNLOAD_MAX_FILE_SIZE);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, DOWNLOAD_LOW_SPEED_LIMIT);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, DOWNLOAD_LOW_SPEED_TIME_SECONDS);
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
#ifdef _WIN32
    curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
#endif
    CURLcode result = curl_easy_perform(curl);
    if (result != CURLE_OK) {
      if (write_ctx.size_exceeded) {
        BOOST_LOG(error) << "Couldn't download ["sv << url << "]: response exceeds maximum size"sv;
      } else if (write_ctx.write_failed) {
        BOOST_LOG(error) << "Couldn't write ["sv << file << "]: file write failed"sv;
      } else {
        BOOST_LOG(error) << "Couldn't download ["sv << url << ", code:" << result << ']';
      }
    }
    curl_easy_cleanup(curl);

    bool success = result == CURLE_OK && !write_ctx.size_exceeded && !write_ctx.write_failed;
    if (success && fflush(fp) != 0) {
      BOOST_LOG(error) << "Couldn't flush ["sv << file << ']';
      success = false;
    }
    if (fclose(fp) != 0) {
      BOOST_LOG(error) << "Couldn't close ["sv << file << ']';
      success = false;
    }

    if (!success) {
      cleanup_staging_file(temp_file, staging_identity);
      return false;
    }
    bool retained_temp_path = false;
    if (!replace_file(temp_file, file, &retained_temp_path, &staging_identity, &target_snapshot)) {
      if (!retained_temp_path) {
        cleanup_staging_file(temp_file, staging_identity);
      }
      return false;
    }
    return true;
  }

  std::string url_escape(const std::string &url) {
    char *string = curl_easy_escape(nullptr, url.c_str(), static_cast<int>(url.length()));
    std::string result(string);
    curl_free(string);
    return result;
  }

  std::string url_get_host(const std::string &url) {
    CURLU *curlu = curl_url();
    curl_url_set(curlu, CURLUPART_URL, url.c_str(), static_cast<unsigned int>(url.length()));
    char *host;
    if (curl_url_get(curlu, CURLUPART_HOST, &host, 0) != CURLUE_OK) {
      curl_url_cleanup(curlu);
      return "";
    }
    std::string result(host);
    curl_free(host);
    curl_url_cleanup(curlu);
    return result;
  }
}  // namespace http
