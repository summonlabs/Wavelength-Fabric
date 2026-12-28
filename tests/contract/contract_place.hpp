#pragma once

// A state file of its own for one contract case, whose next save can be made to
// fail: the runtime writes "<path>.tmp" first, and a directory in that place
// cannot be written.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#include <wavelength_fabric/process.hpp>

#include "test_common.hpp"

namespace wf_contract {

using namespace wavelength_fabric;

inline const Instant kStart = Instant::fromSeconds(1'800'000'000);
inline const Duration kLease = Duration::minutes(10);

class Place {
 public:
  explicit Place(const std::string& name)
      : directory_(std::filesystem::temp_directory_path() /
                   ("wf-contract-" + std::to_string(currentProcessId()) + "-" + name)) {
    std::error_code ignored;
    std::filesystem::remove_all(directory_, ignored);
    std::filesystem::create_directories(directory_, ignored);
  }
  ~Place() {
    std::error_code ignored;
    std::filesystem::remove_all(directory_, ignored);
  }
  Place(const Place&) = delete;
  Place& operator=(const Place&) = delete;

  [[nodiscard]] std::string path() const { return (directory_ / "state.wvl").string(); }

  void refuseSaves() const {
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(path() + ".tmp") / "held", ignored);
  }
  void acceptSaves() const {
    std::error_code ignored;
    std::filesystem::remove_all(path() + ".tmp", ignored);
  }

  [[nodiscard]] RuntimeConfig config(bool durable) const {
    RuntimeConfig config;
    config.statePath = path();
    config.fsyncState = false;
    config.durableCommits = durable;
    return config;
  }

 private:
  std::filesystem::path directory_;
};

// One grid with domains 1 to 3 on it, all published as SUPPORTED.
struct World {
  explicit World(RuntimeConfig config = RuntimeConfig{}, std::uint32_t allocatable = 96)
      : fixture(std::move(config)) {
    (void)fixture.runtime.registerGrid(wf_test::fixedGrid());
    for (std::uint64_t id = 1; id <= 3; ++id) {
      (void)fixture.addDomain(SpectrumDomainId(id), ChannelGridId(1), 96,
                              SpectrumDomainGeneration(1), GridGeneration(1), allocatable);
    }
  }

  [[nodiscard]] SpectrumRuntime& runtime() { return fixture.runtime; }

  [[nodiscard]] SpectrumRequest request(std::uint64_t id, Instant at = kStart,
                                        std::uint64_t domain = 1,
                                        std::uint64_t generation = 1) const {
    SpectrumRequest value = wf_test::makeRequest(
        AllocationRequestId(id), OwnerId(7), {SpectrumDomainId(domain)},
        {SpectrumDomainGeneration(1)}, ChannelGridId(1), GridGeneration(1), 1, at, kLease,
        fixture.eligibility(), fixture.reservation());
    value.requestGeneration = AllocationRequestGeneration(generation);
    return value;
  }

  [[nodiscard]] std::size_t audits(AuditKind kind) const {
    std::size_t count = 0;
    for (const AuditRecord& record : fixture.runtime.audit(AuditSequence(0), 0)) {
      if (record.kind == kind) ++count;
    }
    return count;
  }

  [[nodiscard]] ReservationState stateOf(ReservationId id) const {
    const std::optional<SpectrumReservation> found = fixture.runtime.reservation(id);
    return found.has_value() ? found->state : ReservationState::None;
  }

  wf_test::Fixture fixture;
};

[[nodiscard]] inline std::string codeOf(const Status& status) {
  return std::string(toToken(status.code));
}

}  // namespace wf_contract
