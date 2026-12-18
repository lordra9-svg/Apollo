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
