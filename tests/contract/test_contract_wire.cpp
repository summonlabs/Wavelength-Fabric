// The reference transport as a caller sees it: what a server answers, what a
// client reports, and how serving begins and ends. Everything runs in this
// process over loopback TCP on ports the system picks.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <wavelength_fabric/net.hpp>
#include <wavelength_fabric/process.hpp>
#include <wavelength_fabric/protocol.hpp>

#include "test_common.hpp"

namespace {

// The largest block this program asked for, to see what a count on the wire
// makes a reader reserve.
std::atomic<std::size_t> largestBlock{0};

void* allocateBlock(std::size_t size) {
  std::size_t seen = largestBlock.load();
  while (size > seen && !largestBlock.compare_exchange_weak(seen, size)) {
  }
  if (void* block = std::malloc(size == 0 ? 1 : size)) return block;
  throw std::bad_alloc();
}

}  // namespace

void* operator new(std::size_t size) { return allocateBlock(size); }
void* operator new[](std::size_t size) { return allocateBlock(size); }
void operator delete(void* block) noexcept { std::free(block); }
void operator delete[](void* block) noexcept { std::free(block); }
void operator delete(void* block, std::size_t) noexcept { std::free(block); }
void operator delete[](void* block, std::size_t) noexcept { std::free(block); }

namespace {

using namespace wf_test;

struct Served {
  SpectrumServer server;
  bool started{false};
  std::thread thread;

  explicit Served(SpectrumRuntime& runtime, const ServerConfig& config = ServerConfig{})
      : server(runtime, config) {
    started = server.start().ok();
    if (started) thread = std::thread([this]() { server.serve(); });
  }
  ~Served() {
    server.stop();
    if (thread.joinable()) thread.join();
  }
  Served(const Served&) = delete;
  Served& operator=(const Served&) = delete;

  [[nodiscard]] bool reach(SpectrumClient& client) const {
    return started && client.connect("127.0.0.1", server.port()).ok();
  }
};

[[nodiscard]] SpectrumRequest requestFor(const Fixture& fixture, std::uint64_t id) {
  return makeRequest(AllocationRequestId(id), OwnerId(1), {SpectrumDomainId(1)},
                     {SpectrumDomainGeneration(1)}, ChannelGridId(1), GridGeneration(1), 1,
                     Instant::fromSeconds(1800000000), Duration::seconds(600),
                     fixture.eligibility(), fixture.reservation());
}

[[nodiscard]] bool oneDomain(Fixture& fixture) {
  if (!fixture.runtime.registerGrid(fixedGrid()).ok()) return false;
  (void)fixture.addDomain(SpectrumDomainId(1), ChannelGridId(1));
  return fixture.runtime.capability(SpectrumDomainId(1)).has_value();
}

// Leaves `count` terminal reservations in the table.
[[nodiscard]] bool fillTable(Fixture& fixture, std::uint64_t count) {
  for (std::uint64_t id = 1; id <= count; ++id) {
    const AllocationDecision decision = fixture.runtime.allocate(requestFor(fixture, id));
    if (!decision.allocated()) return false;
    if (!fixture.runtime
             .release(decision.reservation, decision.generation, fixture.release(),
                      Instant::fromSeconds(1800000001))
             .ok()) {
      return false;
    }
  }
  return true;
}

// Runs serve() on a thread and says whether it came back by itself.
[[nodiscard]] bool servingEnds(SpectrumServer& server) {
  std::promise<void> promise;
  std::future<void> done = promise.get_future();
  std::thread serving([&server, &promise]() {
    server.serve();
    promise.set_value();
  });
  const bool ended = done.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  server.stop();
  serving.join();
  return ended;
}

struct Folder {
  std::filesystem::path path;

  explicit Folder(const std::string& name)
      : path(std::filesystem::temp_directory_path() /
             ("wf_wire_" + std::to_string(currentProcessId()) + "_" + name)) {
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
};

}  // namespace

WF_TEST(a_refused_enumeration_carries_its_status_and_summary) {
  Fixture fixture;
  WF_REQUIRE(oneDomain(fixture));
  SpectrumRequest request = requestFor(fixture, 1);
  request.domains = {SpectrumDomainId(7)};
  const CandidateSet expected = fixture.runtime.enumerateCandidates(request);
  WF_REQUIRE(!expected.status.ok());

  const Served served(fixture.runtime);
  SpectrumClient client;
  WF_REQUIRE(served.reach(client));
  CandidateSet received;
  const Status status = client.enumerate(request, received);
  WF_CHECK(status.code == expected.status.code);
  WF_CHECK(received.status.code == expected.status.code);
  WF_CHECK_EQ(received.summary, expected.summary);
}

WF_TEST(an_allocation_without_a_connection_is_an_io_error) {
  Fixture fixture;
  WF_REQUIRE(oneDomain(fixture));
  const Served served(fixture.runtime);
  SpectrumClient client;
  WF_REQUIRE(served.reach(client));
  AllocationDecision decision;
  WF_REQUIRE(client.allocate(requestFor(fixture, 1), decision).ok());
  WF_REQUIRE(decision.allocated());

  client.close();
  const Status status = client.allocate(requestFor(fixture, 2), decision);
  WF_CHECK_EQ(std::string(toToken(status.code)), std::string("io-error"));
  // The decision of the first request must not answer the second one.
  WF_CHECK(!decision.allocated());
}

WF_TEST(an_unreadable_request_is_refused_by_name_and_the_connection_stays) {
  Fixture fixture;
  WF_REQUIRE(oneDomain(fixture));
  const Served served(fixture.runtime);
  SpectrumClient client;
  WF_REQUIRE(served.reach(client));
  SpectrumRequest request = requestFor(fixture, 1);
  request.domainGenerations.clear();
  AllocationDecision decision;
  const Status status = client.allocate(request, decision);
  WF_CHECK(!status.ok());
  WF_CHECK(status.message.find("allocate payload") != std::string::npos);
  WF_CHECK(!decision.allocated());
  WF_CHECK(client.ping().ok());
}

WF_TEST(a_sweep_whose_save_failed_is_not_a_success) {
  const Folder folder("sweep");
  const std::filesystem::path place = folder.path / "state";
  std::filesystem::create_directories(place);
  RuntimeConfig config;
  config.statePath = (place / "state.wvf").string();
  config.durableCommits = true;
  Fixture fixture(config);
  WF_REQUIRE(oneDomain(fixture));
  WF_REQUIRE(fixture.runtime.allocate(requestFor(fixture, 1)).allocated());

  const Served served(fixture.runtime);
  SpectrumClient client;
  WF_REQUIRE(served.reach(client));
  std::filesystem::remove_all(place);

  SweepArgs late;
  late.now = Instant::fromSeconds(1800009999);
  ReclaimReport report;
  WF_CHECK(!client.expireLeases(late, report).ok());
  WF_CHECK(!report.status.ok());
  WF_CHECK(!client.reclaimExpired(late, report).ok());
  WF_CHECK(!report.status.ok());

  // With the folder back the same sweep succeeds and reports its reservation.
  std::filesystem::create_directories(place);
  WF_CHECK(client.reclaimExpired(late, report).ok());
  WF_CHECK_EQ(report.reclaimed.size(), std::size_t{1});
}

WF_TEST(a_table_of_more_than_4096_reservations_can_be_read) {
  constexpr std::uint64_t kCount = 4200;
  Fixture fixture;
  WF_REQUIRE(oneDomain(fixture));
  WF_REQUIRE(fillTable(fixture, kCount));
  const Served served(fixture.runtime);
  SpectrumClient client;
  WF_REQUIRE(served.reach(client));
  std::vector<SpectrumReservation> all;
  const Status status = client.queryReservations(all);
  WF_CHECK_EQ(status.message, std::string());
  WF_CHECK_EQ(all.size(), static_cast<std::size_t>(kCount));
  WF_CHECK(client.ping().ok());
}

WF_TEST(an_answer_above_the_frame_bound_is_refused_by_name) {
  Fixture fixture;
  WF_REQUIRE(oneDomain(fixture));
  WF_REQUIRE(fillTable(fixture, 20));
  ServerConfig config;
  config.maxPayloadBytes = 1024;
  const Served served(fixture.runtime, config);
  SpectrumClient client;
  WF_REQUIRE(served.reach(client));
  std::vector<SpectrumReservation> all;
  const Status status = client.queryReservations(all);
  WF_CHECK_EQ(std::string(toToken(status.code)), std::string("limit-exceeded"));
  WF_CHECK(client.ping().ok());
  ServerDescription description;
  WF_CHECK(client.describe(description).ok());
  WF_CHECK_EQ(description.reservations, std::size_t{20});
}

WF_TEST(a_count_without_its_entries_reserves_no_memory) {
  WF_REQUIRE(initSockets().ok());
  Socket listener;
  std::uint16_t port = 0;
  WF_REQUIRE(listenTcp(ListenOptions{}, listener, port).ok());
  // A peer that answers an audit query with a count of a million and nothing behind it.
  std::thread peer([&listener]() {
    Socket connection;
    std::string name;
    Status accepted = fail(StatusCode::Unavailable, "");
    while (accepted.code == StatusCode::Unavailable) {
      accepted = acceptTcp(listener, 50, connection, name);
    }
    Frame frame;
    if (!accepted.ok() || !readFrame(connection, frame, kMaxFramePayloadBytes).ok()) return;
    Encoder answer;
    encode(answer, okStatus());
    answer.u32(1u << 20);
    frame.payload = answer.take();
    (void)writeFrame(connection, frame, kMaxFramePayloadBytes);
  });
  SpectrumClient client;
  const bool connected = client.connect("127.0.0.1", port).ok();
  std::vector<AuditRecord> records;
  largestBlock.store(0);
  const Status status = client.queryAudit(AuditArgs{}, records);
  const std::size_t largest = largestBlock.load();
  peer.join();
  WF_CHECK(connected);
  WF_CHECK_EQ(std::string(toToken(status.code)), std::string("corruption"));
  WF_CHECK(records.empty());
  WF_CHECK(largest < std::size_t{8} * 1024 * 1024);
}

WF_TEST(a_renewal_by_nothing_is_an_invalid_argument) {
  Fixture fixture;
  WF_REQUIRE(oneDomain(fixture));
  const AllocationDecision decision = fixture.runtime.allocate(requestFor(fixture, 1));
  WF_REQUIRE(decision.allocated());
  const Served served(fixture.runtime);
  SpectrumClient client;
  WF_REQUIRE(served.reach(client));
  RenewArgs args;
  args.id = decision.reservation;
  args.generation = decision.generation;
  args.authority = fixture.reservation();
  args.now = Instant::fromSeconds(1800000001);
  SpectrumReservation renewed;
  const Status status = client.renew(args, renewed);
  WF_CHECK_EQ(std::string(toToken(status.code)), std::string("invalid-argument"));
  args.extension = Duration::seconds(60);
  args.maxRenewals = 3;
  WF_CHECK(client.renew(args, renewed).ok());
  WF_CHECK_EQ(renewed.lease.maxRenewals, 3u);
}

WF_TEST(a_stop_that_comes_before_the_start_is_not_lost) {
  SpectrumRuntime runtime;
  SpectrumServer server(runtime);
  server.stop();
  WF_REQUIRE(server.start().ok());
  WF_CHECK(servingEnds(server));
  WF_CHECK(server.stopped());
}

WF_TEST(serving_without_a_listener_returns) {
  SpectrumRuntime runtime;
  ServerConfig config;
  config.address = "not an address";
  SpectrumServer server(runtime, config);
  WF_REQUIRE(!server.start().ok());
  WF_CHECK(servingEnds(server));
}

// Control: the promise of the README, frame by frame.
WF_TEST(a_rejected_frame_closes_the_connection_and_executes_nothing) {
  SpectrumRuntime runtime;
  Served served(runtime);
  WF_REQUIRE(served.started);
  Encoder grid;
  encode(grid, fixedGrid());
  const std::vector<std::uint8_t> payload = grid.take();
  std::uint64_t rejected = 0;
  for (int fault = 0; fault < 5; ++fault) {
    Encoder frame;
    frame.u32(fault == 0 ? kFrameMagic + 1 : kFrameMagic);
    frame.u16(static_cast<std::uint16_t>(fault == 1 ? kProtocolVersion + 1 : kProtocolVersion));
    frame.u16(fault == 2 ? std::uint16_t{999} : static_cast<std::uint16_t>(OpCode::RegisterGrid));
    frame.u64(1);
    frame.u32(fault == 3 ? kMaxFramePayloadBytes + 1 : static_cast<std::uint32_t>(payload.size()));
    frame.u32(fault == 4 ? crc32(payload) ^ 1u : crc32(payload));
    Socket socket;
    WF_REQUIRE(connectTcp("127.0.0.1", served.server.port(), socket).ok());
    WF_REQUIRE(sendAll(socket, frame.buffer()).ok());
    // The server may have closed already; the answer below decides.
    (void)sendAll(socket, payload);
    std::uint8_t answer = 0;
    WF_CHECK(!recvAll(socket, std::span<std::uint8_t>(&answer, 1)).ok());
    ++rejected;
    WF_CHECK_EQ(served.server.rejectedFrames(), rejected);
  }
  WF_CHECK(runtime.grids().empty());
  WF_CHECK_EQ(served.server.servedRequests(), std::uint64_t{0});
}

// Control: a peer that asks and never reads keeps its worker in a send.
WF_TEST(a_stop_ends_a_send_to_a_peer_that_never_reads) {
  Fixture fixture;
  WF_REQUIRE(oneDomain(fixture));
  WF_REQUIRE(fillTable(fixture, 2000));
  SpectrumServer server(fixture.runtime);
  WF_REQUIRE(server.start().ok());
  std::promise<void> promise;
  std::future<void> done = promise.get_future();
  std::thread serving([&server, &promise]() {
    server.serve();
    promise.set_value();
  });
  Socket silent;
  const bool connected = connectTcp("127.0.0.1", server.port(), silent).ok();
  Frame question;
  question.op = OpCode::QueryReservations;
  bool asked = connected;
  for (int index = 0; asked && index < 100; ++index) {
    question.requestId = static_cast<std::uint64_t>(index) + 1;
    asked = writeFrame(silent, question, kMaxFramePayloadBytes).ok();
  }
  // The buffers between the two are full once no further answer is finished.
  std::uint64_t before = 0;
  std::uint64_t now = server.servedRequests();
  while (asked && (now == 0 || now != before)) {
    before = now;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    now = server.servedRequests();
  }
  server.stop();
  const bool ended = done.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  silent.close();
  serving.join();
  WF_CHECK(asked);
  WF_CHECK(now < 100);
  WF_CHECK(ended);
}

WF_TEST_MAIN()
