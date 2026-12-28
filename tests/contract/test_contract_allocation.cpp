// What the README promises about commits: refused ones change nothing, failed
// ones are taken back exactly, and exclusions and evidence hold at every moment.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "contract_place.hpp"
#include "impl.hpp"

namespace {

using namespace wavelength_fabric;
using namespace wf_contract;

[[nodiscard]] ExclusionDomain exclusionOf(std::uint64_t id, std::uint64_t generation,
                                          const std::vector<SpectrumDomainId>& members) {
  ExclusionDomain exclusion;
  exclusion.id = ExclusionDomainId(id);
  exclusion.generation = ExclusionDomainGeneration(generation);
  exclusion.members = members;
  return exclusion;
}

WF_TEST(a_refused_replacement_keeps_the_exclusion_enforced) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  const SpectrumDomainId one(1);
  const SpectrumDomainId two(2);
  const SpectrumDomainId three(3);
  WF_REQUIRE(runtime.registerExclusionDomain(exclusionOf(100, 1, {one, two})).ok());
  for (std::uint64_t id = 1; id <= 8; ++id) {
    WF_REQUIRE(runtime.registerExclusionDomain(exclusionOf(id, 1, {three})).ok());
  }
  const Status refused = runtime.registerExclusionDomain(exclusionOf(100, 2, {one, two, three}));
  WF_CHECK_EQ(codeOf(refused), std::string("limit-exceeded"));

  const AllocationDecision first = runtime.allocate(world.request(1, kStart, 1));
  const AllocationDecision second = runtime.allocate(world.request(2, kStart, 2));
  WF_REQUIRE(first.allocated());
  WF_REQUIRE(second.allocated());
  WF_CHECK_EQ(first.explanation.selected.slots.first, std::uint32_t{0});
  WF_CHECK_EQ(second.explanation.selected.slots.first, std::uint32_t{1});
}

WF_TEST(a_replaced_exclusion_binds_exactly_its_new_members) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  const SpectrumDomainId one(1);
  const SpectrumDomainId two(2);
  const SpectrumDomainId three(3);
  WF_REQUIRE(runtime.registerExclusionDomain(exclusionOf(100, 1, {one, two})).ok());
  WF_REQUIRE(runtime.registerExclusionDomain(exclusionOf(100, 2, {one, three})).ok());
  WF_REQUIRE(runtime.allocate(world.request(1, kStart, 1)).allocated());
  WF_CHECK_EQ(runtime.allocate(world.request(2, kStart, 2)).explanation.selected.slots.first,
              std::uint32_t{0});
  WF_CHECK_EQ(runtime.allocate(world.request(3, kStart, 3)).explanation.selected.slots.first,
              std::uint32_t{1});
}

WF_TEST(a_lease_end_that_does_not_exist_is_refused_without_a_trace) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision first = runtime.allocate(world.request(1));
  WF_REQUIRE(first.allocated());

  SpectrumRequest newer = world.request(1, kStart, 1, 2);
  newer.notBefore = Instant::max();
  const AllocationDecision refused = runtime.allocate(newer);
  WF_CHECK(!refused.allocated());
  WF_CHECK(refused.outcome == AllocationOutcome::RefusedInvalidRequest);
  WF_CHECK(world.stateOf(first.reservation) == ReservationState::Reserved);
  WF_CHECK_EQ(world.audits(AuditKind::ReservationSuperseded), std::size_t{0});
  WF_CHECK_EQ(world.audits(AuditKind::AllocationRefused), std::size_t{1});
  WF_CHECK_EQ(runtime.stats().allocationsRefused, std::uint64_t{1});
}

WF_TEST(a_record_is_kept_until_a_commit_needs_its_room) {
  RuntimeConfig config;
  config.maxReservations = 2;
  World world(config);
  SpectrumRuntime& runtime = world.runtime();
  const SpectrumRequest original = world.request(1);
  const AllocationDecision first = runtime.allocate(original);
  WF_REQUIRE(first.allocated());
  WF_REQUIRE(runtime.release(first.reservation, first.generation, world.fixture.release(), kStart)
                 .ok());
  WF_REQUIRE(runtime.allocate(world.request(2)).allocated());

  WF_CHECK(world.stateOf(first.reservation) == ReservationState::Released);
  const AllocationDecision replay = runtime.allocate(original);
  WF_CHECK(replay.reservation == first.reservation);
  WF_CHECK_EQ(runtime.stats().allocationsCommitted, std::uint64_t{2});
}

WF_TEST(an_expired_record_makes_room_for_a_commit) {
  RuntimeConfig config;
  config.maxReservations = 1;
  World world(config);
  SpectrumRuntime& runtime = world.runtime();
  WF_REQUIRE(runtime.allocate(world.request(1)).allocated());
  const AllocationDecision full = runtime.allocate(world.request(2));
  WF_CHECK(full.outcome == AllocationOutcome::RefusedLimitExceeded);
  WF_CHECK_EQ(full.explanation.selected.slots.count, std::uint32_t{0});

  const ReclaimReport swept = runtime.expireLeases(kStart + kLease);
  WF_CHECK_EQ(swept.expired, std::size_t{1});
  WF_CHECK(runtime.allocate(world.request(3, kStart + kLease)).allocated());
  WF_CHECK_EQ(runtime.reservations().size(), std::size_t{1});
}

WF_TEST(a_commit_that_cannot_be_saved_restores_the_pruned_record) {
  Place place("pruned");
  RuntimeConfig config = place.config(true);
  config.maxReservations = 1;
  World world(config);
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision first = runtime.allocate(world.request(1));
  WF_REQUIRE(first.allocated());
  WF_REQUIRE(runtime.release(first.reservation, first.generation, world.fixture.release(), kStart)
                 .ok());

  place.refuseSaves();
  const AllocationDecision failed = runtime.allocate(world.request(2));
  WF_CHECK_EQ(codeOf(failed.status), std::string("io-error"));
  WF_CHECK(world.stateOf(first.reservation) == ReservationState::Released);
  WF_CHECK_EQ(runtime.reservations().size(), std::size_t{1});

  place.acceptSaves();
  WF_CHECK(runtime.allocate(world.request(1)).reservation == first.reservation);
}

WF_TEST(a_commit_that_cannot_be_saved_is_not_in_the_history) {
  Place place("history");
  World world(place.config(true));
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision first = runtime.allocate(world.request(1));
  WF_REQUIRE(first.allocated());

  place.refuseSaves();
  const AllocationDecision failed = runtime.allocate(world.request(1, kStart, 1, 2));
  WF_CHECK(!failed.allocated());
  WF_CHECK(world.stateOf(first.reservation) == ReservationState::Reserved);
  WF_CHECK_EQ(world.audits(AuditKind::AllocationCommitted), std::size_t{1});
  WF_CHECK_EQ(world.audits(AuditKind::ReservationSuperseded), std::size_t{0});
  WF_CHECK(world.audits(AuditKind::PersistenceFailed) >= 1);
  WF_CHECK_EQ(runtime.stats().allocationsCommitted, std::uint64_t{1});
  WF_CHECK_EQ(runtime.stats().persistenceFailures, std::uint64_t{1});
}

WF_TEST(a_malformed_request_leaves_a_readable_state) {
  Place place("malformed");
  {
    World world(place.config(false));
    WF_REQUIRE(world.runtime().allocate(world.request(1)).allocated());
    const AllocationDecision refused =
        world.runtime().allocate(world.request(2, Instant::fromNanos(-5)));
    WF_CHECK(refused.outcome == AllocationOutcome::RefusedInvalidRequest);
    WF_REQUIRE(world.runtime().save().ok());
  }
  SpectrumRuntime reader(place.config(false));
  const RecoveryReport report = reader.recover();
  WF_CHECK_EQ(codeOf(report.status), std::string("ok"));
  WF_CHECK_EQ(reader.reservations().size(), std::size_t{1});
}

WF_TEST(a_long_publication_leaves_a_readable_state) {
  Place place("publication");
  {
    World world(place.config(false));
    SpectrumCapability capability = wf_test::makeCapability(
        SpectrumDomainId(1), ChannelGridId(1), SpectrumDomainGeneration(1), GridGeneration(1),
        SpectrumSupport::Unsupported, 0, 0, world.runtime().fence(), ControllerId(1),
        CapabilityGeneration(2));
    capability.minTunableMhz = 191'300'000;
    capability.maxTunableMhz = 0;
    capability.detail = std::string(4096, 'd');
    WF_REQUIRE(world.runtime().publishCapability(capability).ok());
    WF_REQUIRE(world.runtime().save().ok());
  }
  SpectrumRuntime reader(place.config(false));
  WF_CHECK_EQ(codeOf(reader.recover().status), std::string("ok"));
}

WF_TEST(a_late_event_leaves_a_readable_state) {
  Place place("late");
  {
    World world(place.config(false), 1);
    SpectrumRuntime& runtime = world.runtime();
    WF_REQUIRE(runtime.allocate(world.request(1)).allocated());
    const AllocationDecision second = runtime.allocate(world.request(2, kStart + kLease));
    WF_REQUIRE(second.allocated());
    WF_CHECK_EQ(second.explanation.selected.slots.first, std::uint32_t{0});
    // The holder's clock is behind the one that made the commit.
    WF_REQUIRE(runtime
                   .activate(second.reservation, second.generation, world.fixture.activation(),
                             kStart + Duration::minutes(5))
                   .ok());
    WF_REQUIRE(runtime.save().ok());
  }
  SpectrumRuntime reader(place.config(false));
  WF_CHECK_EQ(codeOf(reader.recover().status), std::string("ok"));
}

WF_TEST(a_refused_request_does_not_blind_the_ownership_check_of_a_load) {
  Place place("blind");
  {
    World world(place.config(false), 1);
    SpectrumRuntime& runtime = world.runtime();
    const AllocationDecision first = runtime.allocate(world.request(1));
    WF_REQUIRE(first.allocated());
    WF_REQUIRE(runtime.allocate(world.request(2, kStart + kLease)).allocated());
    WF_REQUIRE(runtime
                   .renew(first.reservation, first.generation, kLease, world.fixture.reservation(),
                          kStart + Duration::minutes(5), 0)
                   .ok());
    // Refused, and dated long after both leases.
    SpectrumRequest unknown = world.request(3, kStart + Duration::days(3000));
    unknown.domains = {SpectrumDomainId(99)};
    WF_CHECK(!runtime.allocate(unknown).allocated());
    WF_REQUIRE(runtime.save().ok());
  }
  SpectrumRuntime reader(place.config(false));
  WF_CHECK_EQ(codeOf(reader.recover().status), std::string("corruption"));
}

WF_TEST(the_larger_guard_band_separates_two_owners_in_both_orders) {
  SpectrumReservation low;
  low.id = ReservationId(1);
  low.domains = {SpectrumDomainId(1)};
  low.frequency = FrequencyRange{1000, 1100};
  low.guardBandMhz = 100;
  SpectrumReservation high;
  high.id = ReservationId(2);
  high.domains = {SpectrumDomainId(1)};
  high.frequency = FrequencyRange{1150, 1250};
  high.guardBandMhz = 0;
  WF_CHECK(detail::reservationsConflict(low, high));
  WF_CHECK(detail::reservationsConflict(high, low));
  high.frequency = FrequencyRange{1200, 1300};
  WF_CHECK(!detail::reservationsConflict(low, high));
  WF_CHECK(!detail::reservationsConflict(high, low));
}

WF_TEST(a_reshaped_grid_needs_a_new_publication) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  WF_REQUIRE(
      runtime.registerGrid(wf_test::fixedGrid(ChannelGridId(1), GridGeneration(2), 193'700'000,
                                              25'000, 96))
          .ok());
  SpectrumRequest request = world.request(1);
  request.gridGeneration = GridGeneration(2);
  const AllocationDecision decision = runtime.allocate(request);
  WF_CHECK(!decision.allocated());
  WF_CHECK(decision.outcome == AllocationOutcome::RefusedUnknownCapability);
}

WF_TEST(references_from_before_a_reset_are_fenced) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision old = runtime.allocate(world.request(1));
  WF_REQUIRE(old.allocated());
  const ReleaseAuthority oldToken = world.fixture.release();
  WF_REQUIRE(runtime.reset().ok());

  WF_REQUIRE(runtime.registerGrid(wf_test::fixedGrid()).ok());
  (void)world.fixture.addDomain(SpectrumDomainId(1), ChannelGridId(1));
  const AllocationDecision fresh = runtime.allocate(world.request(50));
  WF_REQUIRE(fresh.allocated());
  WF_CHECK_EQ(codeOf(runtime.release(old.reservation, old.generation, oldToken, kStart)),
              std::string("stale-incarnation"));
  WF_CHECK(world.stateOf(fresh.reservation) == ReservationState::Reserved);
}

WF_TEST(a_withdrawn_capability_stays_withdrawn_after_a_restart) {
  Place place("withdrawn");
  {
    World world(place.config(true));
    WF_REQUIRE(world.runtime().allocate(world.request(1)).allocated());
    const SpectrumCapability withdrawn = wf_test::makeCapability(
        SpectrumDomainId(1), ChannelGridId(1), SpectrumDomainGeneration(1), GridGeneration(1),
        SpectrumSupport::Unsupported, 0, 0, world.runtime().fence(), ControllerId(1),
        CapabilityGeneration(2));
    WF_REQUIRE(world.runtime().publishCapability(withdrawn).ok());
  }
  SpectrumRuntime restarted(place.config(true));
  WF_REQUIRE(restarted.recover().status.ok());
  const std::optional<SpectrumCapability> capability = restarted.capability(SpectrumDomainId(1));
  WF_REQUIRE(capability.has_value());
  WF_CHECK_EQ(capability->generation.raw(), std::uint64_t{2});
  WF_CHECK(capability->support == SpectrumSupport::Unsupported);
}

WF_TEST(a_registration_that_cannot_be_saved_changes_nothing) {
  Place place("registration");
  World world(place.config(true));
  SpectrumRuntime& runtime = world.runtime();
  WF_REQUIRE(runtime.registerExclusionDomain(
                        exclusionOf(1, 1, {SpectrumDomainId(1), SpectrumDomainId(2)}))
                 .ok());
  WF_REQUIRE(runtime.allocate(world.request(1)).allocated());

  place.refuseSaves();
  WF_CHECK(!runtime.registerGrid(wf_test::fixedGrid(ChannelGridId(1), GridGeneration(2),
                                                    193'700'000, 25'000, 96))
                .ok());
  WF_CHECK(!runtime.registerGrid(wf_test::flexGrid()).ok());
  WF_CHECK(!runtime.registerExclusionDomain(exclusionOf(1, 2, {SpectrumDomainId(3)})).ok());
  WF_CHECK_EQ(runtime.grids().size(), std::size_t{1});
  WF_CHECK_EQ(world.audits(AuditKind::GridRegistered), std::size_t{1});

  place.acceptSaves();
  const AllocationDecision second = runtime.allocate(world.request(2, kStart, 2));
  WF_REQUIRE(second.allocated());
  WF_CHECK_EQ(second.explanation.selected.slots.first, std::uint32_t{1});
}

}  // namespace

WF_TEST_MAIN()
