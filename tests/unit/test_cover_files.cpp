/**
 * @file tests/unit/test_cover_files.cpp
 * @brief Cover file replacement preserves the existing target on failure.
 */
#include "../tests_common.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <src/httpcommon.h>
#include <string>

#ifndef _WIN32
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace {
  std::string read_contents(const std::string &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  }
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
  EXPECT_EQ(temp.parent_path(), dir);
  EXPECT_LT(temp.filename().string().size(), 64u);

  const auto long_target = (dir / std::string(224, 'x')).string();
  const auto long_temp = std::filesystem::path(http::make_temp_file_path(long_target));
  EXPECT_EQ(long_temp.parent_path(), dir);
  EXPECT_EQ(long_temp.filename().string().size(), temp.filename().string().size());

  const auto relative_temp = std::filesystem::path(http::make_temp_file_path("cover.png"));
  EXPECT_TRUE(relative_temp.parent_path().empty());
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
