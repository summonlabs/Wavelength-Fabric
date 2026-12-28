// What the README promises about leases, sweeps, authority and the history of
// both, also when the state file cannot be written or a caller's clock is off.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "contract_place.hpp"

namespace {

using namespace wavelength_fabric;
using namespace wf_contract;

WF_TEST(an_expiry_that_cannot_be_saved_changes_nothing) {
  Place place("expiry");
  World world(place.config(true));
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision owned = runtime.allocate(world.request(1));
  WF_REQUIRE(owned.allocated());

  place.refuseSaves();
  const ReclaimReport failed = runtime.expireLeases(kStart + kLease);
  WF_CHECK_EQ(codeOf(failed.status), std::string("io-error"));
  WF_CHECK_EQ(failed.expired, std::size_t{0});
  WF_CHECK(world.stateOf(owned.reservation) == ReservationState::Reserved);
  const std::optional<SpectrumUsage> usage =
      runtime.usage(SpectrumDomainId(1), kStart + kLease);
  WF_REQUIRE(usage.has_value());
  WF_CHECK_EQ(usage->lapsedReservations, std::uint32_t{1});
  WF_CHECK_EQ(world.audits(AuditKind::ReservationExpired), std::size_t{0});
  WF_CHECK_EQ(runtime.stats().expirationSweeps, std::uint64_t{0});

  place.acceptSaves();
  WF_CHECK_EQ(runtime.expireLeases(kStart + kLease).expired, std::size_t{1});
}

WF_TEST(a_reclamation_that_cannot_be_saved_changes_nothing) {
  Place place("reclamation");
  World world(place.config(true));
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision lapsing = runtime.allocate(world.request(1));
  const AllocationDecision expired = runtime.allocate(world.request(2));
  WF_REQUIRE(lapsing.allocated() && expired.allocated());
  WF_REQUIRE(runtime
                 .renew(lapsing.reservation, lapsing.generation, kLease,
                        world.fixture.reservation(), kStart, 0)
                 .ok());
  WF_REQUIRE(runtime.expireLeases(kStart + kLease).expired == 1);

  place.refuseSaves();
  const Instant later = kStart + kLease + kLease;
  WF_CHECK_EQ(codeOf(runtime.reclaimExpired(later).status), std::string("io-error"));
  WF_CHECK(world.stateOf(lapsing.reservation) == ReservationState::Reserved);
  WF_CHECK(world.stateOf(expired.reservation) == ReservationState::Expired);
  WF_CHECK_EQ(runtime.stats().reclamations, std::uint64_t{0});
  WF_CHECK_EQ(world.audits(AuditKind::ReservationReclaimed), std::size_t{0});

  place.acceptSaves();
  WF_CHECK_EQ(runtime.reclaimExpired(later).reclaimed.size(), std::size_t{2});
  WF_CHECK_EQ(runtime.stats().reclamations, std::uint64_t{2});
}

WF_TEST(a_transition_that_cannot_be_saved_is_not_in_the_history) {
  Place place("transition");
  World world(place.config(true));
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision reserved = runtime.allocate(world.request(1));
  const AllocationDecision active = runtime.allocate(world.request(2));
  WF_REQUIRE(reserved.allocated() && active.allocated());
  WF_REQUIRE(
      runtime.activate(active.reservation, active.generation, world.fixture.activation(), kStart)
          .ok());

  place.refuseSaves();
  const ReservationGeneration generation(1);
  WF_CHECK_EQ(codeOf(runtime.renew(reserved.reservation, generation, kLease,
                                   world.fixture.reservation(), kStart, 0)),
              std::string("io-error"));
  WF_CHECK_EQ(codeOf(runtime.activate(reserved.reservation, generation,
                                      world.fixture.activation(), kStart)),
              std::string("io-error"));
  WF_CHECK_EQ(codeOf(runtime.deactivate(active.reservation, generation,
                                        world.fixture.activation(), kStart)),
              std::string("io-error"));
  WF_CHECK_EQ(codeOf(runtime.release(reserved.reservation, generation, world.fixture.release(),
                                     kStart)),
              std::string("io-error"));
  WF_CHECK(world.stateOf(reserved.reservation) == ReservationState::Reserved);
  WF_CHECK(world.stateOf(active.reservation) == ReservationState::Active);
  WF_CHECK_EQ(world.audits(AuditKind::ReservationRenewed), std::size_t{0});
  WF_CHECK_EQ(world.audits(AuditKind::ReservationActivated), std::size_t{1});
  WF_CHECK_EQ(world.audits(AuditKind::ReservationDeactivated), std::size_t{0});
  WF_CHECK_EQ(world.audits(AuditKind::ReservationReleased), std::size_t{0});
  WF_CHECK_EQ(runtime.stats().persistenceFailures, std::uint64_t{4});
}

WF_TEST(a_renewal_never_lifts_the_cap_of_the_lease) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  SpectrumRequest request = world.request(1);
  request.maxRenewals = 2;
  const AllocationDecision owned = runtime.allocate(request);
  WF_REQUIRE(owned.allocated());
  const auto renew = [&](std::uint64_t generation, std::uint32_t cap) {
    return codeOf(runtime.renew(owned.reservation, ReservationGeneration(generation), kLease,
                                world.fixture.reservation(), kStart, cap));
  };
  WF_CHECK_EQ(renew(1, 100), std::string("ok"));
  WF_CHECK_EQ(renew(2, 100), std::string("ok"));
  WF_CHECK_EQ(renew(3, 100), std::string("limit-exceeded"));
  const std::optional<SpectrumReservation> stored = runtime.reservation(owned.reservation);
  WF_REQUIRE(stored.has_value());
  WF_CHECK_EQ(stored->lease.maxRenewals, std::uint32_t{2});
  WF_CHECK_EQ(stored->lease.renewalCount, std::uint32_t{2});
}

WF_TEST(a_named_cap_still_tightens_the_lease) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  SpectrumRequest request = world.request(1);
  request.maxRenewals = 5;
  const AllocationDecision owned = runtime.allocate(request);
  WF_REQUIRE(owned.allocated());
  WF_REQUIRE(runtime
                 .renew(owned.reservation, ReservationGeneration(1), kLease,
                        world.fixture.reservation(), kStart, 1)
                 .ok());
  WF_CHECK_EQ(codeOf(runtime.renew(owned.reservation, ReservationGeneration(2), kLease,
                                   world.fixture.reservation(), kStart, 0)),
              std::string("limit-exceeded"));
}

WF_TEST(an_instant_that_cannot_be_stored_is_refused) {
  Place place("instant");
  {
    World world(place.config(false));
    SpectrumRuntime& runtime = world.runtime();
    const AllocationDecision owned = runtime.allocate(world.request(1));
    WF_REQUIRE(owned.allocated());
    const Instant before = Instant::fromNanos(-1);
    const std::string refused("invalid-argument");
    WF_CHECK_EQ(codeOf(runtime.renew(owned.reservation, ReservationGeneration(1), kLease,
                                     world.fixture.reservation(), before, 0)),
                refused);
    WF_CHECK_EQ(codeOf(runtime.activate(owned.reservation, ReservationGeneration(1),
                                        world.fixture.activation(), before)),
                refused);
    WF_CHECK_EQ(codeOf(runtime.deactivate(owned.reservation, ReservationGeneration(1),
                                          world.fixture.activation(), before)),
                refused);
    WF_CHECK_EQ(codeOf(runtime.expireLeases(before).status), refused);
    WF_CHECK_EQ(codeOf(runtime.reclaimExpired(before).status), refused);
    WF_CHECK_EQ(codeOf(runtime.release(owned.reservation, ReservationGeneration(1),
                                       world.fixture.release(), before)),
                refused);
    WF_REQUIRE(runtime.save().ok());
  }
  SpectrumRuntime reader(place.config(false));
  WF_CHECK_EQ(codeOf(reader.recover().status), std::string("ok"));
}

WF_TEST(a_lapsed_reservation_is_not_activated_over_its_successor) {
  World world(RuntimeConfig{}, 1);
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision first = runtime.allocate(world.request(1));
  WF_REQUIRE(first.allocated());
  const AllocationDecision second = runtime.allocate(world.request(2, kStart + kLease));
  WF_REQUIRE(second.allocated());

  // The clock of the first holder is behind: its lease still looks valid to it.
  const Instant behind = kStart + Duration::minutes(5);
  WF_CHECK_EQ(codeOf(runtime.activate(first.reservation, first.generation,
                                      world.fixture.activation(), behind)),
              std::string("refused"));
  WF_CHECK(world.stateOf(first.reservation) == ReservationState::Reserved);
  WF_CHECK_EQ(codeOf(runtime.activate(second.reservation, second.generation,
                                      world.fixture.activation(), behind)),
              std::string("ok"));
}

WF_TEST(an_authority_advance_survives_a_restart) {
  Place place("advance");
  {
    World world(place.config(true));
    WF_REQUIRE(world.runtime().allocate(world.request(1)).allocated());
    world.fixture.advanceTo(2);
    WF_REQUIRE(world.runtime().authorityState().releaseGeneration.raw() == 2);
  }
  SpectrumRuntime restarted(place.config(true));
  WF_REQUIRE(restarted.recover().status.ok());
  WF_CHECK_EQ(restarted.authorityState().reservationGeneration.raw(), std::uint64_t{2});
  ReleaseAuthority revoked;
  revoked.generation = ReleaseAuthorityGeneration(1);
  revoked.fence = restarted.fence();
  WF_CHECK_EQ(codeOf(restarted.release(ReservationId(1), ReservationGeneration(1), revoked, kStart)),
              std::string("stale-generation"));
}

WF_TEST(an_authority_advance_that_cannot_be_saved_is_not_in_force) {
  Place place("unsaved-advance");
  World world(place.config(true));
  SpectrumRuntime& runtime = world.runtime();
  WF_REQUIRE(runtime.allocate(world.request(1)).allocated());
  place.refuseSaves();
  AuthorityState next = runtime.authorityState();
  next.releaseGeneration = ReleaseAuthorityGeneration(2);
  WF_CHECK_EQ(codeOf(runtime.advanceAuthority(next)), std::string("io-error"));
  WF_CHECK_EQ(runtime.authorityState().releaseGeneration.raw(), std::uint64_t{1});
  WF_CHECK_EQ(world.audits(AuditKind::AuthorityAdvanced), std::size_t{0});
}

WF_TEST(a_stale_reference_is_recorded_at_the_instant_of_the_operation) {
  World world;
  SpectrumRuntime& runtime = world.runtime();
  const AllocationDecision owned = runtime.allocate(world.request(1));
  WF_REQUIRE(owned.allocated());
  const Instant later = kStart + Duration::minutes(3);
  WF_CHECK_EQ(codeOf(runtime.release(owned.reservation, ReservationGeneration(9),
                                     world.fixture.release(), later)),
              std::string("stale-generation"));
  const std::vector<AuditRecord> history = runtime.audit(AuditSequence(0), 0);
  WF_REQUIRE(!history.empty());
  WF_CHECK(history.back().kind == AuditKind::ReplayRejected);
  WF_CHECK(history.back().at == later);
}

}  // namespace

WF_TEST_MAIN()
