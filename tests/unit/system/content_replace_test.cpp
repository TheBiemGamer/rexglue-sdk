/**
 * @file        tests/unit/system/content_replace_test.cpp
 * @brief       Unit tests for saved-game replacement: roll back after a crash, rotating backups
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <rex/system/xam/content_manager.h>

namespace fs = std::filesystem;
using namespace rex::system::xam;
using rex::system::XContentType;
using namespace rex;

namespace {

struct TempRoot {
  fs::path path = fs::temp_directory_path() / ("rex_content_test_" + std::to_string(::getpid()));
  TempRoot() { fs::remove_all(path); }
  ~TempRoot() { fs::remove_all(path); }
};

void Put(const fs::path& p, const std::string& text) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << text;
}

std::string Get(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}

}  // namespace

TEST_CASE("Saved game replaced but never closed is restored at the next start",
          "[system][content]") {
  TempRoot root;
  const uint64_t xuid = 0xB13EBABEBABEBABEull;
  XCONTENT_AGGREGATE_DATA data{};
  data.content_type = XContentType::kSavedGame;
  data.title_id = 0x415608DA;
  data.xuid = xuid;
  data.set_file_name("Save_Slot_1");
  const fs::path package = root.path / "B13EBABEBABEBABE/415608DA/00000001/Save_Slot_1";
  const fs::path header = root.path / "B13EBABEBABEBABE/415608DA/Headers/00000001/Save_Slot_1.header";
  Put(package / "Save_Slot_1.xsg", "old save");
  Put(header, "old header");

  {
    ContentManager manager(nullptr, root.path);
    REQUIRE(manager.ReplaceContent("save", xuid, data) == X_ERROR_SUCCESS);
    CHECK_FALSE(fs::exists(package));
    // The game recreates the package and dies before writing or closing it.
    Put(package / "Save_Slot_1.xsg", "");
    Put(header, "new header");
  }

  ContentManager restarted(nullptr, root.path);
  CHECK(Get(package / "Save_Slot_1.xsg") == "old save");
  CHECK(Get(header) == "old header");
  CHECK(fs::is_empty(root.path / "save-backup" / "pending"));
}

TEST_CASE("Replaced saved games rotate through Backups/Saves", "[system][content]") {
  TempRoot root;
  const fs::path backups = root.path / "Backups/Saves/Save_Slot_1";
  const std::time_t t0 = 1'800'000'000;
  for (int i = 0; i < 5; ++i) {
    const fs::path from = root.path / "pending";
    Put(from / "package/Save_Slot_1.xsg", "v" + std::to_string(i));
    CHECK_FALSE(KeepSaveBackup(from, backups, 3, t0 + i * 60).empty());
    CHECK_FALSE(fs::exists(from));
  }
  std::vector<fs::path> kept;
  for (const auto& e : fs::directory_iterator(backups)) kept.push_back(e.path());
  std::sort(kept.begin(), kept.end());
  REQUIRE(kept.size() == 3);
  CHECK(Get(kept[0] / "package/Save_Slot_1.xsg") == "v2");
  CHECK(Get(kept[2] / "package/Save_Slot_1.xsg") == "v4");

  // A second write in the same second keeps the first, older copy.
  Put(root.path / "again/package/Save_Slot_1.xsg", "v5");
  CHECK(KeepSaveBackup(root.path / "again", backups, 3, t0 + 4 * 60).empty());
  CHECK(Get(kept[2] / "package/Save_Slot_1.xsg") == "v4");
}
