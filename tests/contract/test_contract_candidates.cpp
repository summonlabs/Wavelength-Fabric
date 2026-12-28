// Contract of candidate enumeration and allocation: a placement satisfies every
// spanned domain, every stated constraint and every exclusion domain, the bound
// of the candidate list never changes the answer, and a refusal names its cause.
#include "test_common.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <wavelength_fabric/serialization.hpp>

using namespace wavelength_fabric;
using namespace wf_test;

namespace {

const Instant kNow = Instant::fromSeconds(1'800'000'000);
const Duration kLease = Duration::hours(1);
constexpr std::int64_t kAnchor = 191'300'000;
constexpr std::int64_t kWidth = 50'000;

[[nodiscard]] std::string outcomeOf(AllocationOutcome outcome) {
  return std::string(toToken(outcome));
}

[[nodiscard]] FrequencyRange slotsAt(std::uint32_t first, std::uint32_t count) {
  const std::int64_t low = kAnchor + kWidth * static_cast<std::int64_t>(first);
  return FrequencyRange{low, low + kWidth * static_cast<std::int64_t>(count)};
}

[[nodiscard]] bool mentions(const std::vector<std::string>& reasons, const std::string& text) {
  return std::any_of(reasons.begin(), reasons.end(), [&text](const std::string& reason) {
    return reason.find(text) != std::string::npos;
  });
}

// Grid 1 has 96 slots of 50 GHz, grid 2 covers the same span in 384 slots of
// 12.5 GHz. A channel takes 1 to 32 slots on both.
struct Place : Fixture {
  explicit Place(RuntimeConfig cfg = RuntimeConfig{}) : Fixture(std::move(cfg)) {
    WF_CHECK(runtime
                 .registerGrid(flexGrid(ChannelGridId(1), GridGeneration(1), kAnchor, kWidth, 96))
                 .ok());
    WF_CHECK(runtime.registerGrid(flexGrid(ChannelGridId(2))).ok());
  }

  void domain(std::uint64_t id, std::uint32_t first, std::uint32_t count, std::uint64_t grid = 1,
              bool converts = false) {
    WF_CHECK(runtime.registerDomain(makeDomain(SpectrumDomainId(id), ChannelGridId(grid))).ok());
    SpectrumCapability capability = makeCapability(
        SpectrumDomainId(id), ChannelGridId(grid), SpectrumDomainGeneration(1), GridGeneration(1),
        SpectrumSupport::Supported, first, count, runtime.fence());
    if (converts) {
      capability.conversionSupported = true;
      capability.conversionEvidence = CapabilityEvidence{true, 77, "converter"};
    }
    WF_CHECK(runtime.publishCapability(capability).ok());
  }

  [[nodiscard]] SpectrumRequest ask(
      std::uint64_t id, const std::vector<std::uint64_t>& domains, std::uint32_t slots = 1,
      ContinuityRequirement continuity = ContinuityRequirement::Required) const {
    std::vector<SpectrumDomainId> ids;
    for (const std::uint64_t domain : domains) ids.push_back(SpectrumDomainId(domain));
    return makeRequest(
        AllocationRequestId(id), OwnerId(1), ids,
        std::vector<SpectrumDomainGeneration>(ids.size(), SpectrumDomainGeneration(1)),
        ChannelGridId(1), GridGeneration(1), slots, kNow, kLease, eligibility(), reservation(),
        ContiguityRequirement::Required, continuity);
  }

  // Holds slots [first, first + count) of grid 1 on one domain.
  ReservationId hold(std::uint64_t id, std::uint64_t domain, std::uint32_t first,
                     std::uint32_t count = 1) {
    SpectrumRequest request = ask(id, {domain}, count);
    request.frequencyWindows = {slotsAt(first, count)};
    const AllocationDecision decision = runtime.allocate(request);
    WF_CHECK(decision.allocated());
    return decision.reservation;
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// Every spanned domain
// ---------------------------------------------------------------------------

WF_TEST(a_placement_lies_inside_the_window_of_every_spanned_domain) {
  Place place;
  place.domain(1, 0, 20);
  place.domain(2, 10, 20);
  const CandidateSet set = place.runtime.enumerateCandidates(place.ask(1, {1, 2}, 2));
  for (const SpectrumCandidate& candidate : set.candidates) {
    if (!isEligible(candidate.eligibility)) continue;
    WF_CHECK((SlotRange{10, 10}.contains(candidate.slots)));
  }
  WF_CHECK_EQ(set.eligibleCount, std::size_t{9});
  const AllocationDecision decision = place.runtime.allocate(place.ask(1, {1, 2}, 2));
  WF_REQUIRE(decision.allocated());
  WF_CHECK_EQ(decision.explanation.selected.slots.first, 10u);
}

WF_TEST(a_placement_lies_inside_the_window_of_a_converted_domain) {
  Place place;
  place.domain(1, 0, 96, 1, true);
  place.domain(2, 80, 40, 2, true);  // slots 20 to 29 of grid 1
  const AllocationDecision decision = place.runtime.allocate(place.ask(1, {1, 2}));
  WF_REQUIRE(decision.allocated());
  WF_CHECK_EQ(decision.explanation.selected.slots.first, 20u);
  WF_REQUIRE(decision.explanation.selected.perDomainSlots.size() == 2);
  WF_CHECK((decision.explanation.selected.perDomainSlots[1] == SlotRange{80, 4}));
}

WF_TEST(windows_without_a_common_range_are_refused_for_continuity) {
  Place place;
  place.domain(1, 0, 10);
  place.domain(2, 50, 10);
  const AllocationDecision decision = place.runtime.allocate(place.ask(1, {1, 2}));
  WF_CHECK_EQ(outcomeOf(decision.outcome), std::string("refused-continuity"));
  WF_CHECK(place.runtime.reservations().empty());
  // Without the continuity requirement the same windows are a lack of capacity.
  const AllocationDecision loose =
      place.runtime.allocate(place.ask(2, {1, 2}, 1, ContinuityRequirement::NotRequired));
  WF_CHECK_EQ(outcomeOf(loose.outcome), std::string("refused-no-capacity"));
}

WF_TEST(a_domain_on_another_grid_is_allocated_through_its_conversion_evidence) {
  Place place;
  place.domain(1, 40, 80, 2, true);  // slots 10 to 29 of grid 1
  const AllocationDecision decision = place.runtime.allocate(place.ask(1, {1}));
  WF_REQUIRE(decision.allocated());
  WF_CHECK_EQ(decision.explanation.selected.slots.first, 10u);
  WF_CHECK((decision.explanation.selected.perDomainSlots.front() == SlotRange{40, 4}));
}

WF_TEST(the_anchor_domain_is_the_one_whose_grid_expresses_the_slots) {
  Place place;
  place.domain(1, 0, 384, 2, true);
  place.domain(2, 0, 96, 1, true);
  const AllocationDecision decision = place.runtime.allocate(place.ask(1, {1, 2}));
  WF_REQUIRE(decision.allocated());
  const std::optional<SpectrumReservation> stored = place.runtime.reservation(decision.reservation);
  WF_REQUIRE(stored.has_value());
  WF_CHECK_EQ(stored->anchorDomain.raw(), std::uint64_t{2});
}

WF_TEST(one_request_never_spans_two_members_of_an_exclusion_domain) {
  Place place;
  for (std::uint64_t id = 1; id <= 3; ++id) place.domain(id, 0, 96);
  ExclusionDomain exclusion;
  exclusion.id = ExclusionDomainId(1);
  exclusion.generation = ExclusionDomainGeneration(1);
  exclusion.members = {SpectrumDomainId(1), SpectrumDomainId(2)};
  WF_REQUIRE(place.runtime.registerExclusionDomain(exclusion).ok());
  const AllocationDecision decision = place.runtime.allocate(place.ask(1, {1, 2}));
  WF_CHECK_EQ(outcomeOf(decision.outcome), std::string("refused-exclusion"));
  WF_CHECK(decision.status.code == StatusCode::Excluded);
  WF_CHECK(place.runtime.reservations().empty());
  WF_CHECK(place.runtime.allocate(place.ask(2, {1, 3})).allocated());
}

// ---------------------------------------------------------------------------
// Stated constraints
// ---------------------------------------------------------------------------

WF_TEST(a_reservation_named_by_the_request_blocks_the_last_free_slot) {
  Place place;
  place.domain(1, 0, 1);
  place.domain(2, 0, 96);
  const ReservationId other = place.hold(1, 2, 0);
  SpectrumRequest request = place.ask(2, {1});
  request.constraints.mustNotConflictWith = {other};
  const AllocationDecision decision = place.runtime.allocate(request);
  WF_CHECK_EQ(outcomeOf(decision.outcome), std::string("refused-conflict"));
  WF_CHECK(decision.explanation.conflicts == std::vector<ReservationId>{other});
  WF_CHECK_EQ(place.runtime.reservations().size(), std::size_t{1});
}

WF_TEST(an_excluded_range_up_to_the_last_slot_index_is_honoured) {
  Place place;
  place.domain(1, 0, 96);
  SpectrumRequest request = place.ask(1, {1});
  request.constraints.excludedSlots = {SlotRange{1, 0xFFFF'FFFFu}};
  WF_REQUIRE(validateRequestShape(request).ok());
  const CandidateSet set = place.runtime.enumerateCandidates(request);
  WF_CHECK_EQ(set.eligibleCount, std::size_t{1});
  // One slot more leaves the index space and is refused instead of ignored.
  request.constraints.excludedSlots = {SlotRange{2, 0xFFFF'FFFFu}};
  WF_CHECK(validateRequestShape(request).code == StatusCode::InvalidArgument);
}

WF_TEST(the_list_bound_never_refuses_a_request_that_fits) {
  RuntimeConfig config;
  config.maxCandidatesPerRequest = 4;
  Place place(config);
  place.domain(1, 0, 96);
  SpectrumRequest request = place.ask(1, {1}, 2);
  request.constraints.excludedSlots = {SlotRange{0, 10}, SlotRange{12, 3}};
  request.constraints.excludedFrequencies = {slotsAt(10, 1)};
  const CandidateSet set = place.runtime.enumerateCandidates(request);
  WF_CHECK_EQ(set.candidates.size(), std::size_t{4});
  WF_CHECK(!set.complete);
  const DecisionExplanation explained = place.runtime.explain(request);
  WF_CHECK(explained.outcome == AllocationOutcome::Allocated);
  const AllocationDecision decision = place.runtime.allocate(request);
  WF_REQUIRE(decision.allocated());
  WF_CHECK_EQ(decision.explanation.selected.slots.first, 15u);
  WF_CHECK_EQ(decision.explanation.candidatesOmitted, set.omitted);
}

WF_TEST(the_list_bound_also_holds_for_blocked_candidates) {
  RuntimeConfig config;
  config.maxCandidatesPerRequest = 1;
  Place place(config);
  place.domain(1, 0, 5);
  // Two blocked windows with a free slot between them that is too narrow.
  (void)place.hold(1, 1, 0, 2);
  (void)place.hold(2, 1, 3, 2);
  const CandidateSet set = place.runtime.enumerateCandidates(place.ask(9, {1}, 2));
  WF_CHECK_EQ(set.eligibleCount, std::size_t{0});
  WF_CHECK_EQ(set.candidates.size(), std::size_t{1});
}

WF_TEST(a_lease_that_cannot_be_represented_is_refused_by_explain_as_well) {
  Place place;
  place.domain(1, 0, 96);
  SpectrumRequest request = place.ask(1, {1});
  request.notBefore = Instant::max();
  WF_CHECK(place.runtime.explain(request).outcome == AllocationOutcome::RefusedInvalidRequest);
  WF_CHECK(place.runtime.allocate(request).outcome == AllocationOutcome::RefusedInvalidRequest);
  WF_CHECK_EQ(place.runtime.stats().allocationsRefused, std::uint64_t{1});
}

// ---------------------------------------------------------------------------
// Explanation
// ---------------------------------------------------------------------------

WF_TEST(a_conflict_names_the_blockers_of_every_spanned_domain) {
  Place place;
  place.domain(1, 0, 1);
  place.domain(2, 0, 1);
  const ReservationId first = place.hold(1, 1, 0);
  const ReservationId second = place.hold(2, 2, 0);
  const AllocationDecision decision = place.runtime.allocate(place.ask(3, {1, 2}));
  WF_CHECK_EQ(outcomeOf(decision.outcome), std::string("refused-conflict"));
  WF_CHECK((decision.explanation.conflicts == std::vector<ReservationId>{first, second}));
}

WF_TEST(a_range_the_request_excludes_is_not_blamed_on_an_exclusion_domain) {
  Place place;
  place.domain(1, 0, 4);
  SpectrumRequest request = place.ask(1, {1});
  request.constraints.excludedSlots = {SlotRange{0, 4}};
  const AllocationDecision decision = place.runtime.allocate(request);
  WF_CHECK_EQ(outcomeOf(decision.outcome), std::string("refused-constraint"));
  WF_CHECK(!mentions(decision.explanation.reasons, "exclusion domain"));
  WF_CHECK(decision.status.message.find("exclusion domain") == std::string::npos);
}

WF_TEST(a_refusal_with_many_rejected_candidates_can_be_read_back) {
  Place place;
  place.domain(1, 0, 384, 2);
  SpectrumRequest request = place.ask(1, {1});
  request.grid = ChannelGridId(2);
  request.constraints.excludedSlots = {SlotRange{0, 384}};
  const AllocationDecision decision = place.runtime.allocate(request);
  WF_CHECK_EQ(outcomeOf(decision.outcome), std::string("refused-constraint"));
  WF_CHECK_EQ(decision.explanation.candidatesRejected, std::size_t{384});
  Encoder out;
  encode(out, decision);
  const std::vector<std::uint8_t> bytes = out.take();
  Decoder in(bytes);
  AllocationDecision copy;
  WF_CHECK(decode(in, copy));
  WF_CHECK(copy.explanation.reasons == decision.explanation.reasons);
}

// ---------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------

WF_TEST(a_replay_that_forbids_the_committed_placement_is_a_duplicate) {
  Place place;
  place.domain(1, 0, 96);
  const SpectrumRequest original = place.ask(1, {1});
  const AllocationDecision first = place.runtime.allocate(original);
  WF_REQUIRE(first.allocated());
  SpectrumRequest elsewhere = original;
  elsewhere.frequencyWindows = {slotsAt(40, 4)};
  WF_CHECK_EQ(outcomeOf(place.runtime.allocate(elsewhere).outcome), std::string("refused-duplicate"));
  SpectrumRequest slots = original;
  slots.constraints.excludedSlots = {SlotRange{0, 1}};
  WF_CHECK_EQ(outcomeOf(place.runtime.allocate(slots).outcome), std::string("refused-duplicate"));
  SpectrumRequest frequencies = original;
  frequencies.constraints.excludedFrequencies = {slotsAt(0, 1)};
  WF_CHECK_EQ(outcomeOf(place.runtime.allocate(frequencies).outcome),
              std::string("refused-duplicate"));
  const AllocationDecision replay = place.runtime.allocate(original);
  WF_CHECK(replay.allocated() && replay.reservation == first.reservation);
}

WF_TEST(a_replay_after_a_renewal_with_a_cap_returns_the_reservation) {
  Place place;
  place.domain(1, 0, 96);
  const SpectrumRequest original = place.ask(1, {1});
  const AllocationDecision first = place.runtime.allocate(original);
  WF_REQUIRE(first.allocated());
  WF_REQUIRE(place.runtime
                 .renew(first.reservation, first.generation, Duration::minutes(5),
                        place.reservation(), kNow, 2)
                 .ok());
  const AllocationDecision replay = place.runtime.allocate(original);
  WF_CHECK(replay.allocated() && replay.reservation == first.reservation);
  // A cap below the one in force was never part of the committed request.
  SpectrumRequest lower = original;
  lower.maxRenewals = 1;
  WF_CHECK_EQ(outcomeOf(place.runtime.allocate(lower).outcome), std::string("refused-duplicate"));
}

WF_TEST_MAIN()
