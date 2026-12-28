// Durable state: what a running controller saved is loaded again after a
// restart and governs the same way, and an image that contradicts itself is
// refused.

#include "test_common.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>

#include <wavelength_fabric/serialization.hpp>

#include "impl.hpp"

using namespace wavelength_fabric;
using namespace wf_test;

namespace {

const Instant kStart = Instant::fromSeconds(1'800'000'000);
const Duration kLease = Duration::minutes(10);

using Bytes = std::vector<std::uint8_t>;

// A directory of its own for every case, removed again at the end.
class Scratch {
 public:
  Scratch() {
    static std::atomic<unsigned> counter{0};
    directory_ = std::filesystem::temp_directory_path() /
                 ("wf-contract-" + std::to_string(systemNow().nanos()) + "-" +
                  std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(directory_);
  }
  ~Scratch() {
    std::error_code ignored;
    std::filesystem::remove_all(directory_, ignored);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;

  [[nodiscard]] std::string path() const { return (directory_ / "state.bin").string(); }
  [[nodiscard]] Bytes read() const {
    std::ifstream stream(path(), std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
  }
  void write(const Bytes& bytes) const {
    std::ofstream stream(path(), std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }

 private:
  std::filesystem::path directory_;
};

[[nodiscard]] RuntimeConfig configFor(const Scratch& scratch, bool durable = false) {
  RuntimeConfig config;
  config.statePath = scratch.path();
  config.fsyncState = false;
  config.durableCommits = durable;
  return config;
}

// ---------------------------------------------------------------------------
// The documented container, taken apart and framed again with valid checksums.
// ---------------------------------------------------------------------------
constexpr std::uint8_t kMetadata = 1;
constexpr std::uint8_t kGrid = 2;
constexpr std::uint8_t kReservation = 8;

struct Record {
  std::uint8_t kind{0};
  Bytes payload;
};

[[nodiscard]] std::vector<Record> recordsOf(const Bytes& image) {
  std::vector<Record> records;
  Decoder body(std::span<const std::uint8_t>(image).subspan(40, image.size() - 64));
  while (!body.exhausted()) {
    Record record;
    std::uint8_t flags = 0;
    std::uint32_t length = 0;
    std::uint32_t checksum = 0;
    if (!body.u8(record.kind) || !body.u8(flags) || !body.u32(length) || !body.u32(checksum) ||
        !body.bytes(record.payload, image.size())) {
      break;
    }
    records.push_back(std::move(record));
  }
  return records;
}

[[nodiscard]] Bytes imageOf(const std::vector<Record>& records) {
  Encoder body;
  for (const Record& record : records) {
    body.u8(record.kind);
    body.u8(0);
    body.u32(static_cast<std::uint32_t>(record.payload.size()));
    body.u32(crc32(record.payload));
    body.bytes(record.payload);
  }
  Encoder header;
  for (const char value : std::string("WVLFAB01")) header.u8(static_cast<std::uint8_t>(value));
  header.u16(1);
  header.u16(0);
  header.u32(40);
  header.u32(0);
  header.u64(body.size());
  header.u64(records.size());
  const std::uint32_t headerChecksum = crc32(header.buffer());
  header.u32(headerChecksum);
  Encoder trailer;
  trailer.u32(crc32(body.buffer()));
  trailer.u64(header.size() + body.size() + 24);
  trailer.u32(0);
  for (const char value : std::string("WVLFEND1")) trailer.u8(static_cast<std::uint8_t>(value));
  Bytes image = header.take();
  const Bytes middle = body.take();
  const Bytes end = trailer.take();
  image.insert(image.end(), middle.begin(), middle.end());
  image.insert(image.end(), end.begin(), end.end());
  return image;
}

// Changes the first record of a kind through its own type.
template <class T>
[[nodiscard]] Bytes withChanged(const Bytes& image, std::uint8_t kind,
                                const std::function<void(T&)>& change) {
  std::vector<Record> records = recordsOf(image);
  for (Record& record : records) {
    if (record.kind != kind) continue;
    T value;
    Decoder in(record.payload);
    WF_CHECK(decode(in, value));
    change(value);
    Encoder out;
    encode(out, value);
    record.payload = out.take();
    break;
  }
  return imageOf(records);
}

[[nodiscard]] Bytes withMetadata(const Bytes& image, std::size_t offset, std::uint64_t value) {
  std::vector<Record> records = recordsOf(image);
  Encoder field;
  field.u64(value);
  for (Record& record : records) {
    if (record.kind != kMetadata) continue;
    std::copy(field.buffer().begin(), field.buffer().end(),
              record.payload.begin() + static_cast<std::ptrdiff_t>(offset));
  }
  return imageOf(records);
}

void expectCorrupt(const Scratch& scratch, const Bytes& image) {
  scratch.write(image);
  SpectrumRuntime runtime(configFor(scratch));
  const RecoveryReport report = runtime.recover();
  WF_CHECK(!report.recovered);
  WF_CHECK(report.status.code == StatusCode::Corruption);
  WF_CHECK(runtime.grids().empty());
}

// ---------------------------------------------------------------------------
// One controller over three domains on one grid; 1 and 3 exclude each other.
// ---------------------------------------------------------------------------
void populate(Fixture& fixture) {
  fixture.advanceTo(1);
  (void)fixture.runtime.registerGrid(fixedGrid());
  (void)fixture.runtime.registerGrid(flexGrid());
  for (std::uint64_t id = 1; id <= 3; ++id) {
    fixture.addDomain(SpectrumDomainId(id), ChannelGridId(1));
  }
  ExclusionDomain exclusion;
  exclusion.id = ExclusionDomainId(1);
  exclusion.generation = ExclusionDomainGeneration(1);
  exclusion.label = "shared ducts";
  exclusion.members = {SpectrumDomainId(1), SpectrumDomainId(3)};
  (void)fixture.runtime.registerExclusionDomain(exclusion);
}

[[nodiscard]] AllocationDecision allocateOn(Fixture& fixture, std::uint64_t request,
                                            std::uint64_t domain) {
  return fixture.runtime.allocate(makeRequest(
      AllocationRequestId(request), OwnerId(7), {SpectrumDomainId(domain)},
      {SpectrumDomainGeneration(1)}, ChannelGridId(1), GridGeneration(1), 1, kStart, kLease,
      fixture.eligibility(), fixture.reservation()));
}

// Two reservations on domain 1, saved.
[[nodiscard]] Bytes savedImage(const Scratch& scratch) {
  Fixture fixture(configFor(scratch));
  populate(fixture);
  WF_CHECK(allocateOn(fixture, 1, 1).allocated());
  WF_CHECK(allocateOn(fixture, 2, 1).allocated());
  WF_CHECK(fixture.runtime.save().ok());
  return scratch.read();
}

}  // namespace

// ---------------------------------------------------------------------------
// The same rules after a restart
// ---------------------------------------------------------------------------

WF_TEST(persistence_exclusion_domains_still_exclude_after_a_restart) {
  const Scratch scratch;
  FrequencyRange owned;
  {
    Fixture fixture(configFor(scratch));
    populate(fixture);
    const AllocationDecision first = allocateOn(fixture, 1, 1);
    WF_REQUIRE(first.allocated());
    owned = fixture.runtime.reservation(first.reservation)->frequency;
    WF_REQUIRE(fixture.runtime.save().ok());
  }
  Fixture restarted(configFor(scratch));
  WF_REQUIRE(restarted.runtime.recover().recovered);
  const AllocationDecision second = allocateOn(restarted, 2, 3);
  WF_REQUIRE(second.allocated());
  const FrequencyRange claimed = restarted.runtime.reservation(second.reservation)->frequency;
  WF_CHECK(!claimed.overlaps(owned));
}

WF_TEST(persistence_a_superseded_grid_leaves_a_loadable_state) {
  const Scratch scratch;
  ReservationId kept;
  {
    Fixture fixture(configFor(scratch));
    populate(fixture);
    kept = allocateOn(fixture, 1, 1).reservation;
    WF_REQUIRE(kept.valid());
    WF_REQUIRE(fixture.runtime.registerGrid(fixedGrid(ChannelGridId(1), GridGeneration(2))).ok());
    WF_REQUIRE(fixture.runtime.save().ok());
  }
  SpectrumRuntime restarted(configFor(scratch));
  const RecoveryReport report = restarted.recover();
  WF_CHECK_EQ(report.status.message, std::string());
  WF_REQUIRE(report.recovered);
  WF_CHECK(restarted.reservation(kept).has_value());
  WF_CHECK_EQ(restarted.domain(SpectrumDomainId(1))->gridGeneration.raw(), std::uint64_t{1});
}

WF_TEST(persistence_a_superseded_domain_leaves_a_loadable_state) {
  const Scratch scratch;
  ReservationId kept;
  {
    Fixture fixture(configFor(scratch));
    populate(fixture);
    kept = allocateOn(fixture, 1, 1).reservation;
    WF_REQUIRE(kept.valid());
    // The newer generation of the domain also moves to another grid, so its
    // capability names the grid of the older one.
    WF_REQUIRE(fixture.runtime
                   .registerDomain(makeDomain(SpectrumDomainId(1), ChannelGridId(2),
                                              SpectrumDomainGeneration(2)))
                   .ok());
    WF_REQUIRE(fixture.runtime.save().ok());
  }
  SpectrumRuntime restarted(configFor(scratch));
  const RecoveryReport report = restarted.recover();
  WF_CHECK_EQ(report.status.message, std::string());
  WF_REQUIRE(report.recovered);
  WF_CHECK(restarted.reservation(kept).has_value());
}

// ---------------------------------------------------------------------------
// Fences and sequences
// ---------------------------------------------------------------------------

WF_TEST(persistence_two_restarts_never_share_an_epoch_or_a_reservation_generation) {
  const Scratch scratch;
  ReservationId active;
  {
    Fixture fixture(configFor(scratch, true));
    populate(fixture);
    const AllocationDecision decision = allocateOn(fixture, 1, 1);
    WF_REQUIRE(decision.allocated());
    active = decision.reservation;
    WF_REQUIRE(fixture.runtime
                   .activate(active, decision.generation, fixture.activation(),
                             kStart + Duration::minutes(1))
                   .ok());
  }
  ControllerFence firstFence;
  ReservationGeneration firstGeneration;
  {
    // This runtime recovers and dies before it commits anything.
    SpectrumRuntime first(configFor(scratch, true));
    WF_REQUIRE(first.recover().recovered);
    firstFence = first.fence();
    firstGeneration = first.reservation(active)->generation;
  }
  SpectrumRuntime second(configFor(scratch, true));
  WF_REQUIRE(second.recover().recovered);
  WF_CHECK_EQ(second.epoch().raw(), firstFence.epoch.raw() + 1);
  WF_CHECK(second.reservation(active)->state == ReservationState::Reserved);
  WF_CHECK(second.reservation(active)->needsRevalidation);
  WF_CHECK(firstGeneration > ReservationGeneration(1));
}

WF_TEST(persistence_every_recovery_of_one_runtime_advances_the_epoch) {
  const Scratch scratch;
  (void)savedImage(scratch);
  SpectrumRuntime runtime(configFor(scratch));
  WF_REQUIRE(runtime.recover().recovered);
  const ControllerFence first = runtime.fence();
  WF_REQUIRE(runtime.recover().recovered);
  WF_CHECK_EQ(runtime.epoch().raw(), first.epoch.raw() + 1);
}

WF_TEST(persistence_a_recovery_that_cannot_be_saved_is_not_applied) {
  const Scratch scratch;
  (void)savedImage(scratch);
  // Something that is no temporary file of ours stands in the way of every save.
  std::filesystem::create_directories(scratch.path() + ".tmp/occupied");
  SpectrumRuntime runtime(configFor(scratch, true));
  const ControllerFence before = runtime.fence();
  const RecoveryReport report = runtime.recover();
  WF_CHECK(!report.recovered);
  WF_CHECK(!report.status.ok());
  WF_CHECK(runtime.fence() == before);
  WF_CHECK(runtime.reservations().empty());
}

WF_TEST(persistence_an_audit_sequence_is_never_used_twice) {
  const Scratch scratch;
  AuditSequence last;
  {
    Fixture fixture(configFor(scratch));
    populate(fixture);
    WF_REQUIRE(fixture.runtime.save().ok());
    last = fixture.runtime.lastAuditSequence();
  }
  SpectrumRuntime restarted(configFor(scratch));
  WF_REQUIRE(restarted.recover().recovered);
  const std::vector<AuditRecord> fresh = restarted.audit(last, 0);
  WF_REQUIRE(!fresh.empty());
  WF_CHECK(fresh.back().kind == AuditKind::RecoveryPerformed);
  WF_CHECK(fresh.back().sequence > last);
}

// ---------------------------------------------------------------------------
// What is saved can be loaded
// ---------------------------------------------------------------------------

WF_TEST(persistence_a_record_the_loader_refuses_is_not_saved) {
  detail::RuntimeState state;
  ChannelGrid grid = fixedGrid();
  grid.label = std::string(300, 'x');
  state.grids[grid.id] = grid;
  Bytes image;
  WF_CHECK(!detail::encodeState(state, image).ok());

  SpectrumReservation reservation;
  reservation.id = ReservationId(1);
  reservation.updatedAt = Instant::fromNanos(-1);
  detail::RuntimeState other;
  other.reservations[reservation.id] = reservation;
  WF_CHECK(!detail::encodeState(other, image).ok());
}

// ---------------------------------------------------------------------------
// Images that contradict themselves
// ---------------------------------------------------------------------------

WF_TEST(persistence_a_second_metadata_record_is_refused) {
  const Scratch scratch;
  std::vector<Record> records = recordsOf(savedImage(scratch));
  WF_REQUIRE(records.front().kind == kMetadata);
  records.push_back(records.front());
  expectCorrupt(scratch, imageOf(records));
}

WF_TEST(persistence_an_impossible_fence_or_identity_counter_is_refused) {
  const Scratch scratch;
  const Bytes image = savedImage(scratch);
  expectCorrupt(scratch, withMetadata(image, 4, std::numeric_limits<std::uint64_t>::max()));

  std::vector<Record> records = recordsOf(image);
  std::erase_if(records, [](const Record& record) { return record.kind == kReservation; });
  expectCorrupt(scratch, withMetadata(imageOf(records), 36, 0));
}

WF_TEST(persistence_an_unusable_grid_is_refused) {
  const Scratch scratch;
  const Bytes image = savedImage(scratch);
  expectCorrupt(scratch, withChanged<ChannelGrid>(image, kGrid, [](ChannelGrid& grid) {
                  grid.slotWidthMhz = 0;
                }));
}

WF_TEST(persistence_a_reservation_that_does_not_own_what_it_names_is_refused) {
  const Scratch scratch;
  const Bytes image = savedImage(scratch);
  expectCorrupt(scratch, withChanged<SpectrumReservation>(
                             image, kReservation, [](SpectrumReservation& reservation) {
                               reservation.frequency.lowMhz += 50'000 * 40;
                               reservation.frequency.highMhz += 50'000 * 40;
                             }));
  expectCorrupt(scratch, withChanged<SpectrumReservation>(
                             image, kReservation, [](SpectrumReservation& reservation) {
                               reservation.anchorDomain = SpectrumDomainId(2);
                             }));
}

// The two reservations are neighbours. The guard band of the lower one reaches
// into the upper one, although the upper one asks for none.
WF_TEST(persistence_neighbours_inside_a_guard_band_are_refused) {
  const Scratch scratch;
  const Bytes image = savedImage(scratch);
  expectCorrupt(scratch, withChanged<SpectrumReservation>(
                             image, kReservation, [](SpectrumReservation& reservation) {
                               reservation.guardBandMhz = 25'000;
                             }));
}

WF_TEST(persistence_a_rejected_record_is_counted) {
  const Scratch scratch;
  std::vector<Record> records = recordsOf(savedImage(scratch));
  records.back().payload.push_back(0);
  scratch.write(imageOf(records));
  SpectrumRuntime runtime(configFor(scratch));
  const RecoveryReport report = runtime.recover();
  WF_CHECK(!report.recovered);
  WF_CHECK_EQ(report.recordsRejected, std::uint64_t{1});
  WF_CHECK_EQ(report.recordsRead, report.recordsAccepted + report.recordsRejected);
}

WF_TEST_MAIN()
