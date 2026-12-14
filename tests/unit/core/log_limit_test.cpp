/**
 * @file        core/log_limit_test.cpp
 * @brief       Tests for CollapseRepeats and MakeRunLogSink (floods don't bury the log)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>

#include <rex/logging.h>

namespace {

size_t CountLines(const std::string& text, const std::string& part) {
  size_t n = 0;
  std::istringstream in(text);
  for (std::string line; std::getline(in, line);)
    n += line.find(part) != std::string::npos;
  return n;
}

}  // namespace

TEST_CASE("a repeated warning passes keep times, then as summaries", "[log_limit]") {
  std::ostringstream out;
  auto target = std::make_shared<spdlog::sinks::ostream_sink_mt>(out);
  target->set_pattern("%v");
  spdlog::logger logger("limit", rex::CollapseRepeats(target, 3, std::chrono::hours(1)));
  logger.set_level(spdlog::level::trace);
  for (int i = 0; i < 1000; ++i)
    logger.warn("access violation at 0x8");
  logger.warn("another problem");
  for (int i = 0; i < 5; ++i)
    logger.info("info line");
  logger.flush();
  REQUIRE(CountLines(out.str(), "access violation") == 3);
  REQUIRE(CountLines(out.str(), "another problem") == 1);
  REQUIRE(CountLines(out.str(), "info line") == 5);
}

TEST_CASE("suppressed repeats show as one counted line per interval", "[log_limit]") {
  std::ostringstream out;
  auto target = std::make_shared<spdlog::sinks::ostream_sink_mt>(out);
  target->set_pattern("%v");
  spdlog::logger logger("limit2", rex::CollapseRepeats(target, 1, std::chrono::milliseconds(0)));
  for (int i = 0; i < 3; ++i)
    logger.error("same");
  logger.flush();
  REQUIRE(out.str() == "same\n(repeated 1 more times) same\n(repeated 1 more times) same\n");
}

TEST_CASE("the run log keeps its first part after rotation deletes it", "[log_limit]") {
  const auto dir = std::filesystem::temp_directory_path() / "rex_log_limit_test";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string path = (dir / "game.log").string();
  {
    auto sink = rex::MakeRunLogSink(path, 4096, 2);
    sink->set_pattern("%v");
    spdlog::logger logger("limit3", sink);
    logger.info("first line of the run");
    for (int i = 0; i < 5000; ++i)
      logger.info("flood line {:05d} padding padding padding padding", i);
    logger.flush();
  }
  REQUIRE_FALSE(std::filesystem::exists(dir / "game.3.log"));  // the oldest parts are gone
  std::ifstream start(dir / "game-start.log");
  std::string first;
  std::getline(start, first);
  REQUIRE(first == "first line of the run");
  std::filesystem::remove_all(dir);
}
