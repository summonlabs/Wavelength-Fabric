// The programs wavelengthd and wf_mp_client, and the child processes that carry
// them: what they do with their options, their files and their handles.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <wavelength_fabric/net.hpp>
#include <wavelength_fabric/process.hpp>
#include <wavelength_fabric/protocol.hpp>

#include "test_common.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

using namespace wf_test;

struct Folder {
  std::filesystem::path path;

  explicit Folder(const std::string& name)
      : path(std::filesystem::temp_directory_path() /
             ("wf_daemon_" + std::to_string(currentProcessId()) + "_" + name)) {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
    std::filesystem::create_directories(path, ignored);
  }
  ~Folder() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  Folder(const Folder&) = delete;
  Folder& operator=(const Folder&) = delete;

  // Program arguments are UTF-8; `name` may hold more than ASCII.
  [[nodiscard]] std::string file(const std::string& name) const {
    const std::u8string text = path.u8string();
    return joinPath(std::string(text.begin(), text.end()), name);
  }
};

struct Daemon {
  ChildProcess process;
  std::uint16_t port{0};

  // True once the program has said READY, false once it has ended.
  [[nodiscard]] bool start(const std::vector<std::string>& options) {
    std::vector<std::string> arguments{"--port", "0"};
    arguments.insert(arguments.end(), options.begin(), options.end());
    if (!process.start(WF_DAEMON_EXE, arguments).ok()) return false;
    for (;;) {
      const bool alive = process.running();
      const std::string text = process.stdoutText();
      const std::size_t ready = text.find("READY ");
      if (ready != std::string::npos && text.find('\n', ready) != std::string::npos) {
        std::istringstream line(text.substr(ready + 6));
        return static_cast<bool>(line >> port);
      }
      if (!alive) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  void kill() {
    int ignored = 0;
    (void)process.kill();
    (void)process.wait(ignored);
  }
};

struct Reached {
  SpectrumClient client;
  ControllerFence fence;

  [[nodiscard]] bool to(const Daemon& daemon) {
    ServerDescription description;
    if (!client.connect("127.0.0.1", daemon.port).ok() || !client.describe(description).ok()) {
      return false;
    }
    fence = description.fence;
    return true;
  }

  [[nodiscard]] bool registerOneDomain() {
    return client.registerGrid(fixedGrid()).ok() &&
           client.registerDomain(makeDomain(SpectrumDomainId(1), ChannelGridId(1))).ok() &&
           client
               .publishCapability(makeCapability(
                   SpectrumDomainId(1), ChannelGridId(1), SpectrumDomainGeneration(1),
                   GridGeneration(1), SpectrumSupport::Supported, 0, 96, fence))
               .ok();
  }

  [[nodiscard]] std::size_t reservations() {
    std::vector<SpectrumReservation> all;
    return client.queryReservations(all).ok() ? all.size() : std::size_t{999};
  }
};

// The exit code of one run of wf_mp_client against the daemon.
[[nodiscard]] int runClient(const Daemon& daemon, const std::string& out,
                            const std::vector<std::string>& options) {
  std::vector<std::string> arguments{"--port",         std::to_string(daemon.port),
                                     "--out",          out,
                                     "--domains",      "1",
                                     "--requested-at", "1800000000000000000"};
  arguments.insert(arguments.end(), options.begin(), options.end());
  ChildProcess process;
  if (!process.start(WF_CLIENT_EXE, arguments).ok()) return -1;
  int code = -1;
  (void)process.wait(code);
  return code;
}

[[nodiscard]] std::string contentOf(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

}  // namespace

WF_TEST(state_whose_name_is_not_ascii_is_found_after_a_restart) {
  const Folder folder("name");
  const std::vector<std::string> options{"--durable", "--state",
                                         folder.file("zust\xC3\xA4nde.wvf")};
  Daemon first;
  WF_REQUIRE(first.start(options));
  {
    Reached local;
    WF_REQUIRE(local.to(first));
    WF_REQUIRE(local.registerOneDomain());
    WF_CHECK_EQ(runClient(first, folder.file("out.txt"), {}), 0);
    WF_REQUIRE(local.reservations() == 1);
  }
  first.kill();

  Daemon second;
  WF_REQUIRE(second.start(options));
  Reached local;
  WF_REQUIRE(local.to(second));
  WF_CHECK_EQ(local.fence.epoch.raw(), std::uint64_t{2});
  WF_CHECK_EQ(local.reservations(), std::size_t{1});
}

WF_TEST(durable_without_a_state_file_is_refused) {
  Daemon daemon;
  const bool serving = daemon.start({"--durable"});
  WF_CHECK(!serving);
  if (serving) return;
  int code = 0;
  WF_CHECK(daemon.process.wait(code).ok());
  WF_CHECK_EQ(code, 2);
}

WF_TEST(a_child_does_not_hold_the_port_of_its_parent) {
  SpectrumRuntime runtime;
  std::uint16_t port = 0;
  Daemon child;
  {
    SpectrumServer server(runtime);
    WF_REQUIRE(server.start().ok());
    port = server.port();
    WF_REQUIRE(child.start({}));
  }
  // The server is gone and its child lives: the port must be free again.
  Socket listener;
  std::uint16_t bound = 0;
  ListenOptions options;
  options.port = port;
  const Status status = listenTcp(options, listener, bound);
  WF_CHECK_EQ(status.message, std::string());
  WF_CHECK(child.process.running());
}

#if defined(_WIN32)

// Another part of this process owns a pipe whose write end can be inherited, as
// a second ChildProcess::start on another thread does for a moment.
WF_TEST(a_child_inherits_nothing_but_its_own_streams) {
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = static_cast<DWORD>(sizeof(attributes));
  attributes.bInheritHandle = TRUE;
  HANDLE readEnd = nullptr;
  HANDLE writeEnd = nullptr;
  WF_REQUIRE(::CreatePipe(&readEnd, &writeEnd, &attributes, 0) != FALSE);
  Daemon child;
  const bool started = child.start({});
  ::CloseHandle(writeEnd);
  std::promise<void> promise;
  std::future<void> ended = promise.get_future();
  std::thread reader([readEnd, &promise]() {
    char byteRead = 0;
    DWORD count = 0;
    (void)::ReadFile(readEnd, &byteRead, 1, &count, nullptr);
    promise.set_value();
  });
  const bool sawTheEnd = ended.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  const bool alive = child.process.running();
  child.kill();
  reader.join();
  ::CloseHandle(readEnd);
  WF_CHECK(started);
  WF_CHECK(alive);
  WF_CHECK(sawTheEnd);
}

WF_TEST(an_argument_that_is_not_utf8_is_refused) {
  ChildProcess process;
  const Status status = process.start(WF_CLIENT_EXE, {"\xFF\xFE"});
  WF_CHECK_EQ(std::string(toToken(status.code)), std::string("invalid-argument"));
}

#endif

WF_TEST(a_child_that_has_exited_is_not_running) {
  ChildProcess process;
#if defined(_WIN32)
  WF_REQUIRE(process.start("cmd.exe", {"/d", "/c", "exit", "259"}).ok());
  const int expected = 259;
#else
  WF_REQUIRE(process.start(WF_CLIENT_EXE, {}).ok());
  const int expected = 2;
#endif
  const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool running = true;
  while (running && std::chrono::steady_clock::now() < giveUp) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    running = process.running();
  }
  WF_CHECK(!running);
  WF_CHECK(process.kill().ok());
  int code = 0;
  WF_CHECK(process.wait(code).ok());
  WF_CHECK_EQ(code, expected);
}

WF_TEST(a_result_that_cannot_be_written_is_a_failure) {
  const Folder folder("result");
  Daemon daemon;
  WF_REQUIRE(daemon.start({}));
  WF_CHECK_EQ(runClient(daemon, folder.file("result.txt"), {}), 0);
  WF_CHECK(runClient(daemon, folder.file("no-such-folder/result.txt"), {}) > 0);
}

WF_TEST(a_slot_count_that_does_not_fit_is_refused) {
  const Folder folder("slots");
  Daemon daemon;
  WF_REQUIRE(daemon.start({}));
  Reached local;
  WF_REQUIRE(local.to(daemon));
  WF_REQUIRE(local.registerOneDomain());
  WF_CHECK_EQ(runClient(daemon, folder.file("out.txt"), {"--slots", "4294967297"}), 2);
  WF_CHECK_EQ(local.reservations(), std::size_t{0});
}

WF_TEST(a_window_without_room_is_refused_and_not_dropped) {
  const Folder folder("window");
  Daemon daemon;
  WF_REQUIRE(daemon.start({}));
  Reached local;
  WF_REQUIRE(local.to(daemon));
  WF_REQUIRE(local.registerOneDomain());
  const std::string out = folder.file("out.txt");
  WF_CHECK_EQ(
      runClient(daemon, out, {"--window-low", "191400000", "--window-high", "191400000"}), 2);
  WF_CHECK_EQ(runClient(daemon, out, {"--window-low", "191400000"}), 2);
  WF_CHECK_EQ(local.reservations(), std::size_t{0});
  WF_CHECK_EQ(
      runClient(daemon, out, {"--window-low", "191400000", "--window-high", "191450000"}), 0);
  WF_CHECK(contentOf(out).find("slots_first=2\n") != std::string::npos);
}

WF_TEST(a_fence_of_zero_is_sent_as_zero) {
  const Folder folder("fence");
  Daemon daemon;
  WF_REQUIRE(daemon.start({}));
  Reached local;
  WF_REQUIRE(local.to(daemon));
  WF_REQUIRE(local.registerOneDomain());
  const std::string out = folder.file("out.txt");
  WF_CHECK_EQ(runClient(daemon, out, {"--fence-epoch", "0"}), 0);
  WF_CHECK(contentOf(out).find("outcome=refused-") != std::string::npos);
  WF_CHECK_EQ(local.reservations(), std::size_t{0});
}

WF_TEST_MAIN()
