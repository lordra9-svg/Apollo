/**
 * @file tests/unit/test_cover_files.cpp
 * @brief Cover file replacement preserves the existing target on failure.
 */
#include "../tests_common.h"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <src/httpcommon.h>
#include <string>
#include <vector>

#ifndef _WIN32
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #if defined(__linux__)
    #include <sys/xattr.h>
  #elif defined(__APPLE__)
    #include <membership.h>
    #include <sys/acl.h>
    #include <uuid/uuid.h>
  #endif
#else
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <aclapi.h>
  #include <sddl.h>
  #include <windows.h>
#endif

namespace {
  std::string read_contents(const std::string &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  }

  void ensure_parent_directory(const std::string &path) {
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(parent, ec);
    }
  }

  struct current_path_restore_t {
    explicit current_path_restore_t(const std::filesystem::path &previous):
        previous {previous} {
    }

    void restore() {
      if (!restored) {
        std::error_code ec;
        std::filesystem::current_path(previous, ec);
        restored = true;
      }
    }

    ~current_path_restore_t() {
      restore();
    }

    std::filesystem::path previous;
    bool restored {};
  };

#if defined(_WIN32)
  std::wstring read_dacl_sddl(const std::wstring &path) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    PACL dacl = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) {
      return {};
    }

    LPWSTR sddl = nullptr;
    const BOOL converted = ConvertSecurityDescriptorToStringSecurityDescriptorW(
      sd,
      SDDL_REVISION_1,
      DACL_SECURITY_INFORMATION,
      &sddl,
      nullptr
    );
    std::wstring result;
    if (converted && sddl) {
      result = sddl;
      LocalFree(sddl);
    }
    LocalFree(sd);
    return result;
  }

  bool apply_protected_dacl(const std::wstring &path, const wchar_t *sddl_text) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl_text,
          SDDL_REVISION_1,
          &sd,
          nullptr
        )) {
      return false;
    }
    PACL dacl = nullptr;
    BOOL dacl_present = FALSE;
    BOOL dacl_defaulted = FALSE;
    if (!GetSecurityDescriptorDacl(sd, &dacl_present, &dacl, &dacl_defaulted) || !dacl_present) {
      LocalFree(sd);
      return false;
    }
    std::wstring mutable_path = path;
    const DWORD result = SetNamedSecurityInfoW(
      mutable_path.data(),
      SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
      nullptr,
      nullptr,
      dacl,
      nullptr
    );
    LocalFree(sd);
    return result == ERROR_SUCCESS;
  }
#endif

#if defined(__APPLE__)
  bool install_inherited_acl(const std::string &dir) {
    acl_t acl = ::acl_init(1);
    if (!acl) {
      return false;
    }
    bool ok = false;
    acl_entry_t entry {};
    if (::acl_create_entry(&acl, &entry) == 0 && ::acl_set_tag_type(entry, ACL_EXTENDED_ALLOW) == 0) {
      uid_t uid = 65534;
      uuid_t uid_uuid {};
      if (::mbr_uid_to_uuid(uid, uid_uuid) != 0) {
        uid = ::getuid();
        if (::mbr_uid_to_uuid(uid, uid_uuid) != 0) {
          ::acl_free(acl);
          return false;
        }
      }
      acl_permset_t permset {};
      acl_flagset_t flags {};
      if (::acl_set_qualifier(entry, uid_uuid) == 0 && ::acl_get_permset(entry, &permset) == 0 && ::acl_add_perm(permset, ACL_READ_DATA) == 0 && ::acl_set_permset(entry, permset) == 0 && ::acl_get_flagset_np(entry, &flags) == 0 && ::acl_add_flag_np(flags, ACL_ENTRY_FILE_INHERIT) == 0 && ::acl_add_flag_np(flags, ACL_ENTRY_DIRECTORY_INHERIT) == 0) {
        ok = ::acl_set_file(dir.c_str(), ACL_TYPE_EXTENDED, acl) == 0;
      }
    }
    ::acl_free(acl);
    return ok;
  }
#endif
}  // namespace

TEST(CoverFileReplaceTest, ReplacesTargetAndPreservesOldOnFailure) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  ASSERT_TRUE(http::replace_file(temp, target));
  EXPECT_EQ(read_contents(target), "new");

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old-again";
  }
  EXPECT_FALSE(http::replace_file((dir / "missing.png.tmp").string(), target));
  EXPECT_EQ(read_contents(target), "old-again");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(CoverFileReplaceTest, TempPathUsesShortNameInSameParent) {
  const auto dir = std::filesystem::temp_directory_path() / "sunshine_cover_path_test";
  const auto temp = std::filesystem::path(http::make_temp_file_path((dir / "cover.png").string()));
#if defined(__APPLE__)
  EXPECT_EQ(temp.parent_path().parent_path(), dir);
#else
  EXPECT_EQ(temp.parent_path(), dir);
#endif
  EXPECT_LT(temp.filename().string().size(), 64u);

  const auto long_target = (dir / std::string(224, 'x')).string();
  const auto long_temp = std::filesystem::path(http::make_temp_file_path(long_target));
#if defined(__APPLE__)
  EXPECT_EQ(long_temp.parent_path().parent_path(), dir);
#else
  EXPECT_EQ(long_temp.parent_path(), dir);
#endif
  EXPECT_EQ(long_temp.filename().string().size(), temp.filename().string().size());

  const auto relative_temp = std::filesystem::path(http::make_temp_file_path("cover.png"));
#if defined(__APPLE__)
  EXPECT_EQ(relative_temp.parent_path().parent_path(), std::filesystem::path {});
#else
  EXPECT_TRUE(relative_temp.parent_path().empty());
#endif
  EXPECT_LT(relative_temp.filename().string().size(), 64u);
}

TEST(CoverFileReplaceTest, RejectsNonWritableExistingTarget) {
#ifndef _WIN32
  if (::geteuid() == 0) {
    GTEST_SKIP() << "Root can open read-only targets for writing";
  }

  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }
  ASSERT_EQ(::chmod(target.c_str(), 0444), 0);

  EXPECT_FALSE(http::replace_file(temp, target));
  EXPECT_EQ(read_contents(target), "old");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only permission check";
#endif
}

TEST(CoverFileReplaceTest, PreservesExistingModeAndOwnership) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }
  ASSERT_EQ(::chmod(target.c_str(), 0600), 0);

  struct stat before {};
  ASSERT_EQ(::stat(target.c_str(), &before), 0);

  ASSERT_TRUE(http::replace_file(temp, target));

  struct stat after {};
  ASSERT_EQ(::stat(target.c_str(), &after), 0);
  EXPECT_EQ(after.st_mode & 07777, before.st_mode & 07777);
  EXPECT_EQ(after.st_uid, before.st_uid);
  EXPECT_EQ(after.st_gid, before.st_gid);
  EXPECT_EQ(read_contents(target), "new");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only permission check";
#endif
}

TEST(CoverFileReplaceTest, StagingIsOwnerOnlyAndNewDestinationUsesUmask) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "new-cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  std::FILE *staged = http::open_staging_file(temp);
  ASSERT_NE(staged, nullptr);
  ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
  ASSERT_EQ(std::fclose(staged), 0);

  struct stat staged_stat {};
  ASSERT_EQ(::stat(temp.c_str(), &staged_stat), 0);
  EXPECT_EQ(staged_stat.st_mode & 07777, 0600);

  const std::string reference = (dir / "reference.png").string();
  const int reference_fd = ::open(reference.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
  ASSERT_GE(reference_fd, 0);
  ::close(reference_fd);
  struct stat reference_stat {};
  ASSERT_EQ(::stat(reference.c_str(), &reference_stat), 0);

  ASSERT_TRUE(http::replace_file(temp, target));

  struct stat target_stat {};
  ASSERT_EQ(::stat(target.c_str(), &target_stat), 0);
  EXPECT_EQ(target_stat.st_mode & 07777, reference_stat.st_mode & 07777);
  EXPECT_EQ(read_contents(target), "new");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only staging permission check";
#endif
}

TEST(CoverFileReplaceTest, PreservesPosixAcl) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  std::vector<char> acl(4 + 5 * 8);
  const std::uint32_t version = 2;
  std::memcpy(acl.data(), &version, sizeof(version));
  auto put_entry = [&](std::size_t index, std::uint16_t tag, std::uint16_t perm, std::uint32_t id) {
    const std::size_t offset = 4 + index * 8;
    std::memcpy(acl.data() + offset, &tag, sizeof(tag));
    std::memcpy(acl.data() + offset + 2, &perm, sizeof(perm));
    std::memcpy(acl.data() + offset + 4, &id, sizeof(id));
  };
  constexpr std::uint32_t ACL_UNDEFINED_ID = 0xFFFFFFFFu;
  put_entry(0, 0x01, 7, ACL_UNDEFINED_ID);  // ACL_USER_OBJ
  put_entry(1, 0x02, 4, 65534u);  // ACL_USER
  put_entry(2, 0x04, 7, ACL_UNDEFINED_ID);  // ACL_GROUP_OBJ
  put_entry(3, 0x10, 7, ACL_UNDEFINED_ID);  // ACL_MASK
  put_entry(4, 0x20, 0, ACL_UNDEFINED_ID);  // ACL_OTHER

  if (::setxattr(target.c_str(), "system.posix_acl_access", acl.data(), acl.size(), 0) != 0) {
    const int err = errno;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Filesystem does not support POSIX ACL xattrs: " << std::strerror(err);
  }

  const ssize_t before_size = ::getxattr(target.c_str(), "system.posix_acl_access", nullptr, 0);
  ASSERT_GT(before_size, 0);
  std::vector<char> before_acl(static_cast<std::size_t>(before_size));
  ASSERT_EQ(::getxattr(target.c_str(), "system.posix_acl_access", before_acl.data(), before_acl.size()), before_size);

  ASSERT_TRUE(http::replace_file(temp, target));
  EXPECT_EQ(read_contents(target), "new");

  const ssize_t after_size = ::getxattr(target.c_str(), "system.posix_acl_access", nullptr, 0);
  ASSERT_EQ(after_size, before_size);
  std::vector<char> after_acl(static_cast<std::size_t>(after_size));
  ASSERT_EQ(::getxattr(target.c_str(), "system.posix_acl_access", after_acl.data(), after_acl.size()), after_size);
  EXPECT_EQ(after_acl, before_acl);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only POSIX ACL check";
#endif
}

TEST(CoverFileReplaceTest, StagingClearsInheritedAcl) {
#if defined(__APPLE__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  if (!install_inherited_acl(dir.string())) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Filesystem or ACL APIs cannot install an inherited ACL";
  }

  const std::string reference = (dir / "reference.png").string();
  const int reference_fd = ::open(reference.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  ASSERT_GE(reference_fd, 0);
  ::close(reference_fd);
  acl_t inherited_acl = ::acl_get_file(reference.c_str(), ACL_TYPE_EXTENDED);
  if (!inherited_acl) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Filesystem did not inherit the directory ACL";
  }
  ::acl_free(inherited_acl);

  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  std::FILE *staged = http::open_staging_file(temp);
  ASSERT_NE(staged, nullptr);
  ASSERT_EQ(std::fclose(staged), 0);

  errno = 0;
  acl_t staged_acl = ::acl_get_file(temp.c_str(), ACL_TYPE_EXTENDED);
  if (staged_acl) {
    ::acl_free(staged_acl);
  }
  EXPECT_EQ(staged_acl, nullptr);
  EXPECT_EQ(errno, ENOENT);

  ASSERT_TRUE(http::replace_file(temp, target));
  acl_t target_acl = ::acl_get_file(target.c_str(), ACL_TYPE_EXTENDED);
  EXPECT_NE(target_acl, nullptr);
  if (target_acl) {
    ::acl_free(target_acl);
  }
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(temp).parent_path()));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "macOS-only inherited ACL staging check";
#endif
}

TEST(CoverFileReplaceTest, ReplaceFilePreservesRestrictiveWindowsDacl) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  const std::wstring target_wide = std::filesystem::path(target).wstring();
  const std::wstring temp_wide = std::filesystem::path(temp).wstring();

  const wchar_t *restrictive_sddl = L"D:P(A;;FA;;;OW)(A;;FA;;;SY)";
  PSECURITY_DESCRIPTOR restrictive_sd = nullptr;
  ASSERT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(
    restrictive_sddl,
    SDDL_REVISION_1,
    &restrictive_sd,
    nullptr
  ));
  PACL restrictive_dacl = nullptr;
  BOOL dacl_present = FALSE;
  BOOL dacl_defaulted = FALSE;
  ASSERT_TRUE(GetSecurityDescriptorDacl(restrictive_sd, &dacl_present, &restrictive_dacl, &dacl_defaulted));
  ASSERT_TRUE(dacl_present);

  std::wstring mutable_target = target_wide;
  const DWORD set_result = SetNamedSecurityInfoW(
    mutable_target.data(),
    SE_FILE_OBJECT,
    DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
    nullptr,
    nullptr,
    restrictive_dacl,
    nullptr
  );
  LocalFree(restrictive_sd);
  ASSERT_EQ(set_result, ERROR_SUCCESS);

  const std::wstring target_dacl_before = read_dacl_sddl(target_wide);
  const std::wstring temp_dacl_before = read_dacl_sddl(temp_wide);
  ASSERT_FALSE(target_dacl_before.empty());
  ASSERT_FALSE(temp_dacl_before.empty());
  EXPECT_NE(target_dacl_before, temp_dacl_before);

  ASSERT_TRUE(http::replace_file(temp, target));
  EXPECT_EQ(read_contents(target), "new");
  EXPECT_EQ(read_dacl_sddl(target_wide), target_dacl_before);

  std::size_t directory_entries = 0;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    (void) entry;
    ++directory_entries;
  }
  EXPECT_EQ(directory_entries, 1u);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Windows-only DACL preservation check";
#endif
}

TEST(CoverFileReplaceTest, ReplaceFileRejectsExistingTargetWithoutWriteAccess) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  const std::wstring target_wide = std::filesystem::path(target).wstring();
  // Owner may read (and delete via the directory) but has no write-data access.
  ASSERT_TRUE(apply_protected_dacl(target_wide, L"D:P(A;;FR;;;OW)(A;;FA;;;SY)"));
  const std::wstring target_dacl_before = read_dacl_sddl(target_wide);
  ASSERT_FALSE(target_dacl_before.empty());

  EXPECT_FALSE(http::replace_file(temp, target));
  EXPECT_EQ(read_contents(target), "old");
  EXPECT_EQ(read_dacl_sddl(target_wide), target_dacl_before);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Windows-only write-access check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkReplacesReferentAndPreservesLink) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto referent_dir = dir / "referents";
  std::filesystem::create_directories(referent_dir);
  const std::string target = (referent_dir / "cover.png").string();
  const std::string link = (dir / "cover-link.png").string();
  const std::string temp = http::make_temp_file_path(link);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  std::error_code ec;
  std::filesystem::create_symlink(target, link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create symlink: " << ec.message();
  }
  ASSERT_TRUE(std::filesystem::is_symlink(link));

  ASSERT_TRUE(http::replace_file(temp, link));
  EXPECT_TRUE(std::filesystem::is_symlink(link));
  EXPECT_EQ(read_contents(target), "new");
  EXPECT_EQ(read_contents(link), "new");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkRetargetRejectedWhenTargetSnapshotPinned) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto referent_dir = dir / "referents";
  std::filesystem::create_directories(referent_dir);
  const std::string target_a = (referent_dir / "a.png").string();
  const std::string target_b = (referent_dir / "b.png").string();
  const std::string link = (dir / "cover-link.png").string();
  const std::string temp = http::make_temp_file_path(link);
  {
    std::ofstream out(target_a, std::ios::binary | std::ios::trunc);
    out << "old-a";
  }
  {
    std::ofstream out(target_b, std::ios::binary | std::ios::trunc);
    out << "old-b";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  std::error_code ec;
  std::filesystem::create_symlink(target_a, link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create symlink: " << ec.message();
  }

  http::cover_target_snapshot_t snapshot {};
  ASSERT_TRUE(http::capture_cover_target_snapshot(link, snapshot));
  ASSERT_TRUE(snapshot.identity.valid);
  EXPECT_TRUE(snapshot.existed);
  EXPECT_TRUE(snapshot.is_symlink);

  ASSERT_TRUE(std::filesystem::remove(link, ec));
  std::filesystem::create_symlink(target_b, link, ec);
  ASSERT_FALSE(ec);

  EXPECT_FALSE(http::replace_file(temp, link, nullptr, nullptr, &snapshot));
  EXPECT_EQ(read_contents(target_a), "old-a");
  EXPECT_EQ(read_contents(target_b), "old-b");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink target snapshot check";
#endif
}

TEST(CoverFileReplaceTest, PosixPlainCoverTargetSnapshotAllowsReplacement) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  http::cover_target_snapshot_t snapshot {};
  ASSERT_TRUE(http::capture_cover_target_snapshot(target, snapshot));
  EXPECT_FALSE(snapshot.is_symlink);
  EXPECT_TRUE(snapshot.existed);
  EXPECT_TRUE(snapshot.identity.valid);
  EXPECT_EQ(snapshot.resolved_path, target);

  ASSERT_TRUE(http::replace_file(temp, target, nullptr, nullptr, &snapshot));
  EXPECT_EQ(read_contents(target), "new");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only target snapshot check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkCreatesMissingReferent) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto referent_dir = dir / "referents";
  std::filesystem::create_directories(referent_dir);
  const std::string target = (referent_dir / "missing-cover.png").string();
  const std::string link = (dir / "cover-link.png").string();
  const std::string temp = http::make_temp_file_path(link);

  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  std::error_code ec;
  std::filesystem::create_symlink(target, link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create symlink: " << ec.message();
  }
  ASSERT_TRUE(std::filesystem::is_symlink(link));
  ASSERT_FALSE(std::filesystem::exists(target));

  ASSERT_TRUE(http::replace_file(temp, link));
  EXPECT_TRUE(std::filesystem::is_symlink(link));
  EXPECT_EQ(read_contents(target), "new");
  EXPECT_EQ(read_contents(link), "new");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkResolvesDotDotInFilesystemOrder) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto child_dir = dir / "real" / "child";
  std::filesystem::create_directories(child_dir);
  const std::string target = (dir / "real" / "cover.png").string();
  const std::string alias = (dir / "alias").string();
  const std::string link = (dir / "cover-link.png").string();
  const std::string temp = http::make_temp_file_path(link);

  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  std::error_code ec;
  std::filesystem::create_symlink("real/child", alias, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create directory symlink: " << ec.message();
  }
  std::filesystem::create_symlink("alias/../cover.png", link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create cover symlink: " << ec.message();
  }

  ASSERT_TRUE(http::replace_file(temp, link));
  EXPECT_TRUE(std::filesystem::is_symlink(link));
  EXPECT_EQ(read_contents(target), "new");
  EXPECT_EQ(read_contents(link), "new");
  EXPECT_FALSE(std::filesystem::exists(dir / "cover.png"));

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkFollowLimitMatchesPlatform) {
#ifndef _WIN32
  const auto dir = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);

  const auto make_chain = [&](const std::string &target_name, int link_count, const std::string &prefix) {
    const std::string target = (dir / target_name).string();
    {
      std::ofstream out(target, std::ios::binary | std::ios::trunc);
      out << "old";
    }
    for (int i = 0; i < link_count; ++i) {
      const std::string link = (dir / (prefix + std::to_string(i) + ".png")).string();
      const std::string destination = i + 1 == link_count ? target_name : (prefix + std::to_string(i + 1) + ".png");
      std::error_code ec;
      std::filesystem::create_symlink(destination, link, ec);
      if (ec) {
        return std::string {};
      }
    }
    return (dir / (prefix + "0.png")).string();
  };

  #if defined(__APPLE__)
  constexpr int max_symlink_hops = 32;
  #else
  constexpr int max_symlink_hops = 40;
  #endif
  const std::string accepted_link = make_chain("accepted.png", max_symlink_hops, "a");
  ASSERT_FALSE(accepted_link.empty());
  const std::string accepted_temp = http::make_temp_file_path(accepted_link);
  ensure_parent_directory(accepted_temp);
  {
    std::ofstream out(accepted_temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }
  ASSERT_TRUE(http::replace_file(accepted_temp, accepted_link));
  EXPECT_EQ(read_contents((dir / "accepted.png").string()), "new");

  const std::string rejected_link = make_chain("rejected.png", 41, "b");
  ASSERT_FALSE(rejected_link.empty());
  const std::string rejected_temp = http::make_temp_file_path(rejected_link);
  ensure_parent_directory(rejected_temp);
  {
    std::ofstream out(rejected_temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }
  EXPECT_FALSE(http::replace_file(rejected_temp, rejected_link));
  EXPECT_EQ(read_contents((dir / "rejected.png").string()), "old");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, PosixRelativeSymlinkTargetResolvesFromCwd) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto subdir = dir / "subdir";
  std::filesystem::create_directories(subdir);
  const auto target = dir / "cover.png";
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }

  std::error_code ec;
  std::filesystem::create_symlink("../cover.png", subdir / "cover-link.png", ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create symlink: " << ec.message();
  }

  const auto previous_cwd = std::filesystem::current_path(ec);
  ASSERT_FALSE(ec);
  current_path_restore_t restore_cwd {previous_cwd};
  std::filesystem::current_path(subdir, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not change working directory: " << ec.message();
  }

  const std::string link_name = "cover-link.png";
  const std::string temp = http::make_temp_file_path(link_name);
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  ASSERT_TRUE(http::replace_file(temp, link_name));
  restore_cwd.restore();
  EXPECT_TRUE(std::filesystem::is_symlink(subdir / link_name));
  EXPECT_EQ(read_contents(target.string()), "new");
  EXPECT_EQ(read_contents((subdir / link_name).string()), "new");
  EXPECT_FALSE(std::filesystem::exists(subdir / "cover.png"));

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkRejectsDotDotThroughRegularFile) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const auto regular = dir / "regular";
  const auto other = dir / "other.png";
  const auto link = dir / "cover-link.png";
  {
    std::ofstream out(regular, std::ios::binary | std::ios::trunc);
    out << "not-a-directory";
  }
  {
    std::ofstream out(other, std::ios::binary | std::ios::trunc);
    out << "old";
  }

  std::error_code ec;
  std::filesystem::create_symlink("regular/../other.png", link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create symlink: " << ec.message();
  }

  const std::string temp = http::make_temp_file_path(link.string());
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  EXPECT_FALSE(http::replace_file(temp, link.string()));
  EXPECT_EQ(read_contents(other.string()), "old");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkRejectsTerminalComponentThroughRegularFile) {
#ifndef _WIN32
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto subdir = dir / "subdir";
  std::filesystem::create_directories(subdir);
  const std::string regular = (dir / "other.png").string();
  {
    std::ofstream out(regular, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  const std::string valid_target = (subdir / "cover.png").string();
  {
    std::ofstream out(valid_target, std::ios::binary | std::ios::trunc);
    out << "old-valid";
  }

  std::error_code ec;
  const std::string dot_link = (dir / "dot-link.png").string();
  const std::string slash_link = (dir / "slash-link.png").string();
  const std::string valid_link = (dir / "valid-link.png").string();
  std::filesystem::create_symlink("other.png/.", dot_link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create dot symlink: " << ec.message();
  }
  std::filesystem::create_symlink("other.png/", slash_link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create trailing-slash symlink: " << ec.message();
  }
  std::filesystem::create_symlink("subdir/./cover.png", valid_link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create valid dot-path symlink: " << ec.message();
  }

  const auto make_temp = [&](const std::string &link_path) {
    const std::string temp = http::make_temp_file_path(link_path);
    ensure_parent_directory(temp);
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
    return temp;
  };

  EXPECT_FALSE(http::replace_file(make_temp(dot_link), dot_link));
  EXPECT_FALSE(http::replace_file(make_temp(slash_link), slash_link));
  EXPECT_EQ(read_contents(regular), "old");

  const std::string valid_temp = make_temp(valid_link);
  ASSERT_TRUE(http::replace_file(valid_temp, valid_link));
  EXPECT_EQ(read_contents(valid_target), "new");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, PosixSymlinkRequiresDirectorySearchPermission) {
#ifndef _WIN32
  if (::geteuid() == 0) {
    GTEST_SKIP() << "Root bypasses directory search permission";
  }
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto blocked_dir = dir / "blocked";
  std::filesystem::create_directories(blocked_dir);
  const std::string target = (blocked_dir / "cover.png").string();
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  const std::string link = (dir / "cover-link.png").string();
  std::error_code ec;
  std::filesystem::create_symlink("blocked/cover.png", link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create symlink: " << ec.message();
  }

  const std::string temp = http::make_temp_file_path(link);
  ensure_parent_directory(temp);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }

  ASSERT_EQ(::chmod(blocked_dir.c_str(), 0), 0);
  EXPECT_FALSE(http::replace_file(temp, link));
  ASSERT_EQ(::chmod(blocked_dir.c_str(), 0700), 0);
  EXPECT_EQ(read_contents(target), "old");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX-only symlink cover check";
#endif
}

TEST(CoverFileReplaceTest, StagingRemainsWritableWithRestrictiveDefaultAcl) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  std::vector<char> acl(4 + 3 * 8);
  const std::uint32_t version = 2;
  std::memcpy(acl.data(), &version, sizeof(version));
  auto put_entry = [&](std::size_t index, std::uint16_t tag, std::uint16_t perm, std::uint32_t id) {
    const std::size_t offset = 4 + index * 8;
    std::memcpy(acl.data() + offset, &tag, sizeof(tag));
    std::memcpy(acl.data() + offset + 2, &perm, sizeof(perm));
    std::memcpy(acl.data() + offset + 4, &id, sizeof(id));
  };
  constexpr std::uint32_t ACL_UNDEFINED_ID = 0xFFFFFFFFu;
  put_entry(0, 0x01, 4, ACL_UNDEFINED_ID);  // ACL_USER_OBJ: r--
  put_entry(1, 0x04, 0, ACL_UNDEFINED_ID);  // ACL_GROUP_OBJ: ---
  put_entry(2, 0x20, 0, ACL_UNDEFINED_ID);  // ACL_OTHER: ---

  if (::setxattr(dir.c_str(), "system.posix_acl_default", acl.data(), acl.size(), 0) != 0) {
    const int err = errno;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Filesystem does not support POSIX default ACL xattrs: " << std::strerror(err);
  }

  std::FILE *staged = http::open_staging_file(temp);
  ASSERT_NE(staged, nullptr);
  ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
  ASSERT_EQ(std::fclose(staged), 0);

  struct stat staged_stat {};
  ASSERT_EQ(::stat(temp.c_str(), &staged_stat), 0);
  EXPECT_NE(staged_stat.st_mode & S_IWUSR, 0);
  EXPECT_EQ(read_contents(temp), "new");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only default ACL staging check";
#endif
}

TEST(CoverFileReplaceTest, AbsentTargetReplacesStaleInheritedAclWithProbeAcl) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);

  auto build_acl = [](std::vector<char> &acl, std::size_t entries) {
    acl.assign(4 + entries * 8, 0);
    const std::uint32_t version = 2;
    std::memcpy(acl.data(), &version, sizeof(version));
  };
  auto put_entry = [](std::vector<char> &acl, std::size_t index, std::uint16_t tag, std::uint16_t perm, std::uint32_t id) {
    const std::size_t offset = 4 + index * 8;
    std::memcpy(acl.data() + offset, &tag, sizeof(tag));
    std::memcpy(acl.data() + offset + 2, &perm, sizeof(perm));
    std::memcpy(acl.data() + offset + 4, &id, sizeof(id));
  };
  constexpr std::uint32_t ACL_UNDEFINED_ID = 0xFFFFFFFFu;
  constexpr std::uint32_t NAMED_UID = 65534u;

  std::vector<char> old_default_acl;
  build_acl(old_default_acl, 5);
  put_entry(old_default_acl, 0, 0x01, 6, ACL_UNDEFINED_ID);  // ACL_USER_OBJ: rw-
  put_entry(old_default_acl, 1, 0x02, 6, NAMED_UID);  // ACL_USER: rw-
  put_entry(old_default_acl, 2, 0x04, 4, ACL_UNDEFINED_ID);  // ACL_GROUP_OBJ: r--
  put_entry(old_default_acl, 3, 0x10, 6, ACL_UNDEFINED_ID);  // ACL_MASK: rw-
  put_entry(old_default_acl, 4, 0x20, 0, ACL_UNDEFINED_ID);  // ACL_OTHER: ---
  if (::setxattr(dir.c_str(), "system.posix_acl_default", old_default_acl.data(), old_default_acl.size(), 0) != 0) {
    const int err = errno;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Filesystem does not support POSIX default ACL xattrs: " << std::strerror(err);
  }

  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  // Change the directory default ACL after staging was created. The probe in
  // replace_file observes this new policy; staging must not publish with the old
  // named-user grant. Actual access checks as another uid require privilege, so
  // verify the published ACL no longer contains the old named-user entry.
  std::vector<char> new_default_acl;
  build_acl(new_default_acl, 3);
  put_entry(new_default_acl, 0, 0x01, 4, ACL_UNDEFINED_ID);  // ACL_USER_OBJ: r--
  put_entry(new_default_acl, 1, 0x04, 0, ACL_UNDEFINED_ID);  // ACL_GROUP_OBJ: ---
  put_entry(new_default_acl, 2, 0x20, 0, ACL_UNDEFINED_ID);  // ACL_OTHER: ---
  ASSERT_EQ(::setxattr(dir.c_str(), "system.posix_acl_default", new_default_acl.data(), new_default_acl.size(), 0), 0);

  ASSERT_TRUE(http::replace_file(temp, target));
  EXPECT_EQ(read_contents(target), "new");

  const ssize_t after_size = ::getxattr(target.c_str(), "system.posix_acl_access", nullptr, 0);
  if (after_size > 0) {
    std::vector<char> after_acl(static_cast<std::size_t>(after_size));
    ASSERT_EQ(::getxattr(target.c_str(), "system.posix_acl_access", after_acl.data(), after_acl.size()), after_size);
    ASSERT_GE(after_acl.size(), 4u);
    const auto count = (after_acl.size() - 4) / 8;
    for (std::size_t i = 0; i < count; ++i) {
      std::uint16_t tag = 0;
      std::memcpy(&tag, after_acl.data() + 4 + i * 8, sizeof(tag));
      EXPECT_NE(tag, 0x02) << "stale named-user ACL entry survived on published cover";
    }
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only inherited ACL replacement check";
#endif
}

TEST(CoverFileReplaceTest, ExchangeRollsBackPreviousCoverOnPostExchangeSubstitution) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string staged_side = target + ".captured-staged";
  const std::string temp = http::make_temp_file_path(target);
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  http::set_replace_file_test_hook([&]() {
    std::error_code ec;
    std::filesystem::rename(target, staged_side, ec);
    std::ofstream substitute(target, std::ios::binary | std::ios::trunc);
    substitute << "substitute";
  });

  EXPECT_FALSE(http::replace_file(temp, target));
  http::set_replace_file_test_hook(nullptr);
  EXPECT_EQ(read_contents(target), "substitute");

  bool found_previous = false;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().filename().string().rfind(".rescued-", 0) == 0 && read_contents(entry.path().string()) == "old") {
      found_previous = true;
    }
  }
  EXPECT_TRUE(found_previous);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only post-exchange rollback check";
#endif
}

TEST(CoverFileReplaceTest, ExchangeRollsBackPreviousCoverOnStagingSubstitutionBeforeExchange) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  const std::string staged_side = temp + ".staged-side";
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  http::set_replace_file_before_exchange_test_hook([&]() {
    std::error_code ec;
    std::filesystem::rename(temp, staged_side, ec);
    std::ofstream substitute(temp, std::ios::binary | std::ios::trunc);
    substitute << "substitute";
  });

  EXPECT_FALSE(http::replace_file(temp, target));
  http::set_replace_file_before_exchange_test_hook(nullptr);
  EXPECT_EQ(read_contents(target), "substitute");

  bool found_previous = false;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().filename().string().rfind(".rescued-", 0) == 0 && read_contents(entry.path().string()) == "old") {
      found_previous = true;
    }
  }
  EXPECT_TRUE(found_previous);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only pre-exchange rollback check";
#endif
}

TEST(CoverFileReplaceTest, ExchangeRollsBackPreviousCoverOnMetadataChange) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  ASSERT_EQ(::chmod(target.c_str(), 0644), 0);
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  http::set_replace_file_before_exchange_test_hook([&]() {
    const int chmod_result = ::chmod(target.c_str(), 0600);
    (void) chmod_result;
  });

  EXPECT_FALSE(http::replace_file(temp, target));
  http::set_replace_file_before_exchange_test_hook(nullptr);
  EXPECT_EQ(read_contents(target), "old");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only metadata rollback check";
#endif
}

TEST(CoverFileReplaceTest, ReplaceFileRejectsSuppliedInvalidStagingIdentity) {
#if defined(__linux__) || defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  http::staging_file_identity_t invalid_identity {};
  EXPECT_FALSE(http::replace_file(temp, target, nullptr, &invalid_identity));
  EXPECT_EQ(read_contents(target), "old");
  EXPECT_EQ(read_contents(temp), "new");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "POSIX/Windows staging identity check";
#endif
}

TEST(CoverFileReplaceTest, AbsentTargetCopiesProbeGroup) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }
  struct stat staged_stat {};
  ASSERT_EQ(::stat(temp.c_str(), &staged_stat), 0);

  std::vector<gid_t> candidate_gids;
  const int group_count = ::getgroups(0, nullptr);
  if (group_count > 0) {
    candidate_gids.resize(static_cast<std::size_t>(group_count));
    if (::getgroups(group_count, candidate_gids.data()) != group_count) {
      candidate_gids.clear();
    }
  }
  if (::geteuid() == 0) {
    candidate_gids.push_back(65534);
  }
  gid_t probe_gid = staged_stat.st_gid;
  bool probe_group_readable = false;
  for (const auto gid : candidate_gids) {
    if (gid == staged_stat.st_gid) {
      continue;
    }
    if (::chown(dir.c_str(), static_cast<uid_t>(-1), gid) != 0) {
      continue;
    }
    struct stat dir_stat {};
    if (::stat(dir.c_str(), &dir_stat) != 0 || ::chmod(dir.c_str(), (dir_stat.st_mode & 07777) | S_ISGID) != 0) {
      continue;
    }
    const std::string reference = (dir / "reference").string();
    const int reference_fd = ::open(reference.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (reference_fd < 0) {
      continue;
    }
    ::close(reference_fd);
    struct stat reference_stat {};
    const bool inherits_group = ::stat(reference.c_str(), &reference_stat) == 0 && reference_stat.st_gid == gid;
    const bool grants_group_read = inherits_group && (reference_stat.st_mode & S_IRGRP) != 0;
    ::unlink(reference.c_str());
    if (inherits_group) {
      probe_gid = gid;
      probe_group_readable = grants_group_read;
      break;
    }
  }
  if (probe_gid == staged_stat.st_gid) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create a setgid directory with an alternate group";
  }
  if (!probe_group_readable) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Probe mode does not grant group read under current umask";
  }

  ASSERT_TRUE(http::replace_file(temp, target));
  struct stat published_stat {};
  ASSERT_EQ(::stat(target.c_str(), &published_stat), 0);
  EXPECT_EQ(published_stat.st_gid, probe_gid);
  EXPECT_NE(published_stat.st_gid, staged_stat.st_gid);
  EXPECT_NE(published_stat.st_mode & S_IRGRP, 0);

  const ssize_t acl_size = ::getxattr(target.c_str(), "system.posix_acl_access", nullptr, 0);
  if (acl_size > 0) {
    std::vector<char> acl(static_cast<std::size_t>(acl_size));
    ASSERT_EQ(::getxattr(target.c_str(), "system.posix_acl_access", acl.data(), acl.size()), acl_size);
    ASSERT_GE(acl.size(), 4u);
    const auto entries = (acl.size() - 4) / 8;
    for (std::size_t i = 0; i < entries; ++i) {
      std::uint16_t tag = 0;
      std::uint32_t id = 0;
      std::memcpy(&tag, acl.data() + 4 + i * 8, sizeof(tag));
      std::memcpy(&id, acl.data() + 4 + i * 8 + 4, sizeof(id));
      if (tag == 0x08) {
        EXPECT_NE(id, static_cast<std::uint32_t>(staged_stat.st_gid)) << "stale ACL grant to old group";
      }
    }
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only probe group check";
#endif
}

TEST(CoverFileReplaceTest, RejectsChangedStagingIdentityBeforePublication) {
#if defined(__linux__)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }

  http::staging_file_identity_t staging_identity {};
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    staging_identity = http::get_staging_file_identity(staged);
    ASSERT_TRUE(staging_identity.valid);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  const std::string moved = temp + ".moved";
  std::error_code ec;
  std::filesystem::rename(temp, moved, ec);
  ASSERT_FALSE(ec);
  {
    std::ofstream replacement(temp, std::ios::binary | std::ios::trunc);
    replacement << "other";
  }

  EXPECT_FALSE(http::replace_file(temp, target, nullptr, &staging_identity));
  EXPECT_EQ(read_contents(target), "old");

  ASSERT_TRUE(std::filesystem::remove(temp, ec));
  http::staging_file_identity_t fresh_identity {};
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    fresh_identity = http::get_staging_file_identity(staged);
    ASSERT_TRUE(fresh_identity.valid);
    ASSERT_EQ(std::fwrite("final", 1, 5, staged), 5u);
    ASSERT_EQ(std::fclose(staged), 0);
  }
  ASSERT_TRUE(http::replace_file(temp, target, nullptr, &fresh_identity));
  EXPECT_EQ(read_contents(target), "final");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Linux-only staging identity check";
#endif
}

TEST(CoverFileReplaceTest, WindowsRejectsChangedStagingIdentityBeforePublication) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  const std::string moved = temp + ".moved";
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }

  http::staging_file_identity_t staging_identity {};
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    staging_identity = http::get_staging_file_identity(staged);
    ASSERT_TRUE(staging_identity.valid);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  std::error_code ec;
  std::filesystem::rename(temp, moved, ec);
  ASSERT_FALSE(ec);
  {
    std::ofstream replacement(temp, std::ios::binary | std::ios::trunc);
    replacement << "other";
  }

  EXPECT_FALSE(http::replace_file(temp, target, nullptr, &staging_identity));
  EXPECT_EQ(read_contents(target), "old");

  ASSERT_TRUE(std::filesystem::remove(temp, ec));
  http::staging_file_identity_t fresh_identity {};
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    fresh_identity = http::get_staging_file_identity(staged);
    ASSERT_TRUE(fresh_identity.valid);
    ASSERT_EQ(std::fwrite("final", 1, 5, staged), 5u);
    ASSERT_EQ(std::fclose(staged), 0);
  }
  ASSERT_TRUE(http::replace_file(temp, target, nullptr, &fresh_identity));
  EXPECT_EQ(read_contents(target), "final");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Windows-only staging identity check";
#endif
}

TEST(CoverFileReplaceTest, WindowsStagingUsesRestrictiveDacl) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  const std::wstring dir_wide = dir.wstring();

  if (!apply_protected_dacl(dir_wide, L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)(A;OICI;FR;;;WD)")) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not install permissive directory DACL";
  }

  std::FILE *staged = http::open_staging_file(temp);
  ASSERT_NE(staged, nullptr);
  ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
  ASSERT_EQ(std::fclose(staged), 0);

  const std::wstring staging_sddl = read_dacl_sddl(std::filesystem::path(temp).wstring());
  ASSERT_FALSE(staging_sddl.empty());
  EXPECT_EQ(staging_sddl.rfind(L"D:P", 0), 0u);
  EXPECT_EQ(staging_sddl.find(L";;;WD)"), std::wstring::npos);

  ASSERT_TRUE(http::replace_file(temp, target));
  const std::wstring target_sddl = read_dacl_sddl(std::filesystem::path(target).wstring());
  ASSERT_FALSE(target_sddl.empty());
  EXPECT_NE(target_sddl.find(L";;;WD)"), std::wstring::npos);
  EXPECT_EQ(target_sddl.rfind(L"D:P", 0), std::wstring::npos);

  // Removing the parent's inheritable read grant must propagate to the published
  // cover now that its DACL is unprotected. SetNamedSecurityInfoW on a directory
  // propagates inheritable ACE changes to existing unprotected children.
  ASSERT_TRUE(apply_protected_dacl(dir_wide, L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)"));
  const std::wstring target_sddl_after = read_dacl_sddl(std::filesystem::path(target).wstring());
  ASSERT_FALSE(target_sddl_after.empty());
  EXPECT_EQ(target_sddl_after.find(L";;;WD)"), std::wstring::npos);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Windows-only staging DACL check";
#endif
}

TEST(CoverFileReplaceTest, WindowsRejectsOwnerMismatchBeforeReplace) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out << "old";
  }
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "new";
  }
  const std::wstring target_wide = std::filesystem::path(target).wstring();
  std::wstring mutable_target = target_wide;
  PSID original_owner = nullptr;
  PSECURITY_DESCRIPTOR original_sd = nullptr;
  auto cleanup = [&]() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  };
  if (GetNamedSecurityInfoW(
        target_wide.c_str(),
        SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION,
        &original_owner,
        nullptr,
        nullptr,
        nullptr,
        &original_sd
      ) != ERROR_SUCCESS ||
      !original_owner) {
    if (original_sd) {
      LocalFree(original_sd);
    }
    cleanup();
    GTEST_SKIP() << "Could not query existing owner";
  }

  PSID foreign_owner = nullptr;
  if (!ConvertStringSidToSidW(L"S-1-5-32-544", &foreign_owner)) {
    LocalFree(original_sd);
    cleanup();
    GTEST_SKIP() << "Could not create foreign owner SID";
  }
  const bool same_owner = EqualSid(original_owner, foreign_owner) != FALSE;
  const DWORD owner_result = same_owner ? ERROR_SUCCESS :
    SetNamedSecurityInfoW(
      mutable_target.data(),
      SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION,
      foreign_owner,
      nullptr,
      nullptr,
      nullptr
    );
  LocalFree(foreign_owner);
  if (same_owner || owner_result != ERROR_SUCCESS) {
    LocalFree(original_sd);
    cleanup();
    GTEST_SKIP() << "Could not set foreign owner";
  }

  EXPECT_FALSE(http::replace_file(temp, target));
  EXPECT_EQ(read_contents(target), "old");
  EXPECT_EQ(read_contents(temp), "new");

  SetNamedSecurityInfoW(
    mutable_target.data(),
    SE_FILE_OBJECT,
    OWNER_SECURITY_INFORMATION,
    original_owner,
    nullptr,
    nullptr,
    nullptr
  );
  LocalFree(original_sd);
  cleanup();
#else
  GTEST_SKIP() << "Windows-only owner mismatch check";
#endif
}

TEST(CoverFileReplaceTest, WindowsSymlinkStagingUsesReferentDirectory) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto referent_dir = dir / "referent-dir";
  std::filesystem::create_directories(referent_dir);
  const auto referent_path = referent_dir / "referent.png";
  const auto relative_link = dir / "relative-link.png";
  const auto absolute_link = dir / "absolute-link.png";

  std::error_code ec;
  std::filesystem::create_symlink(std::filesystem::path("referent-dir") / "referent.png", relative_link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create Windows relative symlink: " << ec.message();
  }
  std::filesystem::create_symlink(referent_path, absolute_link, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create Windows absolute symlink: " << ec.message();
  }

  const auto relative_temp = std::filesystem::path(http::make_temp_file_path(relative_link.string()));
  EXPECT_EQ(relative_temp.parent_path(), referent_dir);
  const auto absolute_temp = std::filesystem::path(http::make_temp_file_path(absolute_link.string()));
  EXPECT_EQ(absolute_temp.parent_path(), referent_dir);

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Windows-only symlink staging directory check";
#endif
}

TEST(CoverFileReplaceTest, WindowsSymlinkCreatesMissingReferentAndPreservesLink) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const auto link_path = dir / "cover-link.png";
  const auto referent_path = dir / "referent.png";

  std::error_code ec;
  std::filesystem::create_symlink(std::filesystem::path("referent.png"), link_path, ec);
  if (ec) {
    std::filesystem::remove_all(dir, ec);
    GTEST_SKIP() << "Could not create Windows symlink: " << ec.message();
  }

  const std::string target = link_path.string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  ASSERT_TRUE(http::replace_file(temp, target));
  EXPECT_TRUE(std::filesystem::is_symlink(std::filesystem::symlink_status(link_path, ec)));
  ASSERT_FALSE(ec);
  EXPECT_EQ(std::filesystem::read_symlink(link_path, ec), std::filesystem::path("referent.png"));
  ASSERT_FALSE(ec);
  EXPECT_TRUE(std::filesystem::exists(referent_path));
  EXPECT_EQ(read_contents(referent_path.string()), "new");

  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Windows-only cover symlink check";
#endif
}

TEST(CoverFileReplaceTest, WindowsFailedNewReplacementLeavesNoPlaceholder) {
#if defined(_WIN32)
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sunshine_cover_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const std::string target = (dir / "cover.png").string();
  const std::string temp = http::make_temp_file_path(target);
  {
    std::FILE *staged = http::open_staging_file(temp);
    ASSERT_NE(staged, nullptr);
    ASSERT_EQ(std::fwrite("new", 1, 3, staged), 3u);
    ASSERT_EQ(std::fclose(staged), 0);
  }

  const std::wstring temp_wide = std::filesystem::path(temp).wstring();
  HANDLE locked = CreateFileW(
    temp_wide.c_str(),
    GENERIC_READ,
    0,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr
  );
  ASSERT_NE(locked, INVALID_HANDLE_VALUE);

  EXPECT_FALSE(http::replace_file(temp, target));
  EXPECT_FALSE(std::filesystem::exists(target));

  const std::wstring target_wide = std::filesystem::path(target).wstring();
  HANDLE writer = CreateFileW(
    target_wide.c_str(),
    GENERIC_WRITE,
    0,
    nullptr,
    CREATE_NEW,
    FILE_ATTRIBUTE_NORMAL,
    nullptr
  );
  ASSERT_NE(writer, INVALID_HANDLE_VALUE);
  const char writer_data[] = "writer";
  DWORD written = 0;
  ASSERT_TRUE(WriteFile(writer, writer_data, sizeof(writer_data) - 1, &written, nullptr));
  ASSERT_EQ(written, sizeof(writer_data) - 1);
  CloseHandle(writer);

  EXPECT_EQ(read_contents(target), "writer");

  CloseHandle(locked);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
#else
  GTEST_SKIP() << "Windows-only placeholder failure check";
#endif
}
