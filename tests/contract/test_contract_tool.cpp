// The command line tool as a user runs it: unusable command lines end with 2,
// refusals with 1, and only a changing command writes the state file.

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "contract_place.hpp"

namespace {

using namespace wavelength_fabric;
using namespace wf_contract;

struct Outcome {
  int code{-1};
  std::string text;
};

[[nodiscard]] Outcome runTool(const std::vector<std::string>& args) {
  Outcome outcome;
  ChildProcess child;
  if (!child.start(WF_CLI_EXE, args).ok()) return outcome;
  if (!child.wait(outcome.code).ok()) outcome.code = -1;
  outcome.text = child.stdoutText();
  return outcome;
}

[[nodiscard]] std::string bytesOf(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream text;
  text << stream.rdbuf();
  return text.str();
}

// A state file with one grid, one domain and one active reservation.
[[nodiscard]] bool prepare(const Place& place) {
  const std::vector<std::vector<std::string>> steps = {
      {"register-grid", "fixed:1:1:191300000:50000:8"},
      {"register-domain", "1:1:1:1"},
      {"publish-capability", "1:1:1:1:supported:0:8:191300000:191700000", "@1800000000000000000"},
      {"allocate", "1:1:1:1:unspecified:unspecified:600", "@1800000000000000000"},
      {"activate", "1:1", "@1800000000000000000"},
  };
  for (const std::vector<std::string>& step : steps) {
    std::vector<std::string> args = {"local", "--state", place.path()};
    args.insert(args.end(), step.begin(), step.end());
    if (runTool(args).code != 0) return false;
  }
  return true;
}

WF_TEST(a_sweep_with_unusable_arguments_is_a_usage_error) {
  WF_CHECK_EQ(runTool({"local", "expire", "soon", "@5"}).code, 2);
  WF_CHECK_EQ(runTool({"local", "reclaim", "--state", "somewhere", "@5"}).code, 2);
  WF_CHECK_EQ(runTool({"local", "expire", "5", "@6"}).code, 0);
  WF_CHECK_EQ(runTool({"local", "expire", "5"}).code, 0);
}

WF_TEST(an_empty_state_path_is_a_usage_error) {
  WF_CHECK_EQ(runTool({"local", "--state", "", "register-grid", "fixed:1:1:191300000:50000:8"}).code,
              2);
}

WF_TEST(a_repeated_option_is_a_usage_error) {
  Place place("repeated");
  const std::string other = place.path() + ".other";
  WF_CHECK_EQ(runTool({"local", "--state", place.path(), "--state", other, "register-grid",
                       "fixed:1:1:191300000:50000:8"})
                  .code,
              2);
  WF_CHECK(!std::filesystem::exists(other));
}

WF_TEST(only_a_changing_command_writes_the_state_file) {
  Place place("inspection");
  WF_REQUIRE(prepare(place));
  const std::string before = bytesOf(place.path());
  WF_REQUIRE(!before.empty());
  for (const char* const subject : {"reservations", "usage", "audit", "stats", "fence"}) {
    WF_CHECK_EQ(runTool({"local", "--state", place.path(), "show", subject}).code, 0);
  }
  WF_CHECK_EQ(runTool({"local", "--state", place.path(), "init"}).code, 0);
  WF_CHECK_EQ(runTool({"local", "--state", place.path(), "no-such-command"}).code, 2);
  WF_CHECK_EQ(runTool({"local", "--state", place.path(), "release", "7:1"}).code, 1);
  WF_CHECK(bytesOf(place.path()) == before);
}

WF_TEST(a_damaged_state_file_is_reported_and_kept) {
  Place place("damaged");
  const std::string damaged = "this is no state file, and nobody may replace it";
  {
    std::ofstream stream(place.path(), std::ios::binary);
    stream << damaged;
  }
  WF_CHECK_EQ(
      runTool({"local", "--state", place.path(), "register-grid", "fixed:1:1:191300000:50000:8"})
          .code,
      1);
  WF_CHECK(bytesOf(place.path()) == damaged);
}

}  // namespace

WF_TEST_MAIN()
