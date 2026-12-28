// Contract of the queries and of the model behind them: usage reports what the
// allocator sees, a publication that is accepted can be read back, time
// saturates, and every token names exactly one value.
#include "test_common.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <wavelength_fabric/serialization.hpp>

using namespace wavelength_fabric;
using namespace wf_test;

namespace {

const Instant kNow = Instant::fromSeconds(1'800'000'000);
const Duration kLease = Duration::hours(1);
constexpr std::int64_t kAnchor = 191'300'000;
constexpr std::int64_t kWidth = 50'000;

struct Place : Fixture {
  Place() {
    WF_CHECK(runtime
                 .registerGrid(flexGrid(ChannelGridId(1), GridGeneration(1), kAnchor, kWidth, 96))
                 .ok());
    WF_CHECK(runtime.registerGrid(flexGrid(ChannelGridId(2))).ok());
  }

  [[nodiscard]] Status publish(std::uint64_t capabilityGeneration, std::uint32_t first,
                               std::uint32_t count,
                               std::uint64_t domainGeneration = 1, std::uint64_t grid = 1) {
    return runtime.publishCapability(makeCapability(
        SpectrumDomainId(1), ChannelGridId(grid), SpectrumDomainGeneration(domainGeneration),
        GridGeneration(1), SpectrumSupport::Supported, first, count, runtime.fence(),
        ControllerId(1), CapabilityGeneration(capabilityGeneration)));
  }

  [[nodiscard]] SpectrumRequest ask(std::uint64_t id, std::uint32_t slots,
                                    std::uint64_t domainGeneration = 1,
                                    std::uint64_t grid = 1) const {
    return makeRequest(AllocationRequestId(id), OwnerId(1), {SpectrumDomainId(1)},
                       {SpectrumDomainGeneration(domainGeneration)}, ChannelGridId(grid),
                       GridGeneration(1), slots, kNow, kLease, eligibility(), reservation(),
                       ContiguityRequirement::Required);
  }
};

[[nodiscard]] std::uint32_t slotsOf(const std::vector<SlotRange>& runs) {
  std::uint32_t total = 0;
  for (const SlotRange& run : runs) total += run.count;
  return total;
}

// Every enumerator has a token of its own and the token leads back to it.
template <class Enum, class Parse>
void expectRoundTrip(std::uint8_t last, Parse parse) {
  std::set<std::string> seen;
  for (unsigned raw = 0; raw <= last; ++raw) {
    const Enum value = static_cast<Enum>(static_cast<std::uint8_t>(raw));
    const std::string token(toToken(value));
    WF_CHECK(!token.empty());
    WF_CHECK(seen.insert(token).second);
    WF_CHECK(parse(std::string_view(token)) == value);
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Usage
// ---------------------------------------------------------------------------

WF_TEST(free_slots_are_the_slots_of_the_free_runs) {
  Place place;
  WF_REQUIRE(place.runtime.registerDomain(makeDomain(SpectrumDomainId(1), ChannelGridId(1))).ok());
  WF_REQUIRE(place.publish(1, 20, 10).ok());
  WF_REQUIRE(place.runtime.allocate(place.ask(1, 10)).allocated());
  // The window moves away from the spectrum that is already owned.
  WF_REQUIRE(place.publish(2, 0, 10).ok());
  const std::optional<SpectrumUsage> usage = place.runtime.usage(SpectrumDomainId(1), kNow);
  WF_REQUIRE(usage.has_value());
  WF_CHECK_EQ(usage->liveSlots, 10u);
  WF_CHECK_EQ(slotsOf(usage->freeRuns), 10u);
  WF_CHECK_EQ(usage->freeSlots, 10u);
  WF_CHECK(place.runtime.allocate(place.ask(2, 10)).allocated());
}

WF_TEST(usage_counts_owned_spectrum_on_the_grid_the_domain_has_now) {
  Place place;
  WF_REQUIRE(place.runtime.registerDomain(makeDomain(SpectrumDomainId(1), ChannelGridId(1))).ok());
  WF_REQUIRE(place.publish(1, 0, 96).ok());
  WF_REQUIRE(place.runtime.allocate(place.ask(1, 4)).allocated());
  // Four slots of 50 GHz are sixteen slots of 12.5 GHz.
  WF_REQUIRE(place.runtime
                 .registerDomain(makeDomain(SpectrumDomainId(1), ChannelGridId(2),
                                            SpectrumDomainGeneration(2)))
                 .ok());
  WF_REQUIRE(place.publish(2, 0, 384, 2, 2).ok());
  const std::optional<SpectrumUsage> usage = place.runtime.usage(SpectrumDomainId(1), kNow);
  WF_REQUIRE(usage.has_value());
  WF_CHECK_EQ(usage->liveSlots, 16u);
  WF_CHECK_EQ(usage->freeSlots, 368u);
  const AllocationDecision next = place.runtime.allocate(place.ask(2, 1, 2, 2));
  WF_REQUIRE(next.allocated());
  WF_REQUIRE(!usage->freeRuns.empty());
  WF_CHECK_EQ(usage->freeRuns.front().first, next.explanation.selected.slots.first);
}

// ---------------------------------------------------------------------------
// Accepted means readable
// ---------------------------------------------------------------------------

WF_TEST(an_evidence_source_the_reader_refuses_is_not_published) {
  Place place;
  WF_REQUIRE(place.runtime.registerDomain(makeDomain(SpectrumDomainId(1), ChannelGridId(1))).ok());
  SpectrumCapability capability = makeCapability(
      SpectrumDomainId(1), ChannelGridId(1), SpectrumDomainGeneration(1), GridGeneration(1),
      SpectrumSupport::Supported, 0, 96, place.runtime.fence());
  capability.presenceEvidence.source = std::string(257, 's');
  WF_CHECK(place.runtime.publishCapability(capability).code == StatusCode::InvalidArgument);
  capability.presenceEvidence.source = "short";
  capability.conversionEvidence.source = std::string(257, 's');
  WF_CHECK(place.runtime.publishCapability(capability).code == StatusCode::InvalidArgument);
  capability.presenceEvidence.source = std::string(256, 's');
  capability.conversionEvidence.source = std::string(256, 's');
  WF_REQUIRE(place.runtime.publishCapability(capability).ok());
  Encoder out;
  encode(out, *place.runtime.capability(SpectrumDomainId(1)));
  const std::vector<std::uint8_t> bytes = out.take();
  Decoder in(bytes);
  SpectrumCapability copy;
  WF_CHECK(decode(in, copy));
  WF_CHECK_EQ(copy.presenceEvidence.source.size(), std::size_t{256});
}

WF_TEST(values_outside_an_enumeration_are_refused) {
  Place place;
  SpectrumDomain domain = makeDomain(SpectrumDomainId(1), ChannelGridId(1));
  domain.klass = static_cast<ResourceClass>(std::uint8_t{9});
  WF_CHECK(place.runtime.registerDomain(domain).code == StatusCode::InvalidArgument);
  domain.klass = ResourceClass::FiberSpan;
  WF_REQUIRE(domain.generation == SpectrumDomainGeneration(1));
  domain.generation = SpectrumDomainGeneration(2);
  WF_REQUIRE(place.runtime.registerDomain(domain).ok());
  SpectrumCapability capability = makeCapability(
      SpectrumDomainId(1), ChannelGridId(1), SpectrumDomainGeneration(2), GridGeneration(1),
      static_cast<SpectrumSupport>(std::uint8_t{7}), 0, 0, place.runtime.fence());
  WF_CHECK(place.runtime.publishCapability(capability).code == StatusCode::InvalidArgument);
  WF_REQUIRE(place.publish(3, 0, 96, 2).ok());
  SpectrumRequest request = place.ask(1, 2, 2);
  request.contiguity = static_cast<ContiguityRequirement>(std::uint8_t{5});
  WF_CHECK(place.runtime.allocate(request).outcome == AllocationOutcome::RefusedInvalidRequest);
  request = place.ask(1, 2, 2);
  request.continuity = static_cast<ContinuityRequirement>(std::uint8_t{5});
  WF_CHECK(place.runtime.allocate(request).outcome == AllocationOutcome::RefusedInvalidRequest);
}

// ---------------------------------------------------------------------------
// Time and slot ranges
// ---------------------------------------------------------------------------

WF_TEST(subtraction_of_instants_and_durations_saturates) {
  const std::int64_t lowest = std::numeric_limits<std::int64_t>::min();
  const std::int64_t highest = std::numeric_limits<std::int64_t>::max();
  WF_CHECK_EQ((Instant::fromNanos(5) - Instant::fromNanos(lowest)).nanos(), highest);
  WF_CHECK_EQ((Instant::fromNanos(5) - Duration::nanos(lowest)).nanos(), highest);
  WF_CHECK_EQ((Instant::fromNanos(-5) - Instant::fromNanos(highest)).nanos(), lowest);
  WF_CHECK_EQ((Instant::fromNanos(-1) - Instant::fromNanos(lowest)).nanos(), highest);
  WF_CHECK_EQ((Instant::fromNanos(7) - Duration::nanos(9)).nanos(), std::int64_t{-2});
}

WF_TEST(slot_ranges_up_to_the_last_index_compare_without_wrapping) {
  const SlotRange tail{10, 0xFFFF'FFFFu - 9};
  const SlotRange inside{4000, 8};
  WF_CHECK(tail.overlaps(inside));
  WF_CHECK(inside.overlaps(tail));
  WF_CHECK(tail.contains(inside));
  WF_CHECK(tail.touches(inside));
  WF_CHECK(!inside.contains(tail));
  WF_CHECK((!tail.overlaps(SlotRange{0, 10})));
}

// ---------------------------------------------------------------------------
// Tokens
// ---------------------------------------------------------------------------

WF_TEST(every_token_names_one_value_and_leads_back_to_it) {
  expectRoundTrip<StatusCode>(20, statusCodeFromToken);
  expectRoundTrip<AllocationOutcome>(22, allocationOutcomeFromToken);
  expectRoundTrip<CandidateEligibility>(14, candidateEligibilityFromToken);
  expectRoundTrip<SpectrumSupport>(2, supportFromToken);
  expectRoundTrip<ResourceClass>(5, resourceClassFromToken);
  expectRoundTrip<ReservationState>(17, reservationStateFromToken);
  expectRoundTrip<AuditKind>(24, auditKindFromToken);
  expectRoundTrip<GridKind>(2, gridKindFromToken);
}

WF_TEST_MAIN()
