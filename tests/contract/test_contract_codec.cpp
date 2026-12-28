// What the encoder cannot represent it refuses; it never writes something else.

#include "test_common.hpp"

#include <wavelength_fabric/serialization.hpp>

using namespace wavelength_fabric;

WF_TEST(codec_a_list_beyond_its_bound_is_refused_instead_of_written_empty) {
  ReclaimReport report;
  report.reclaimed.assign((std::size_t{1} << 20) + 1, ReservationId(7));
  Encoder out;
  encode(out, report);
  WF_CHECK(out.overflowed());
}

WF_TEST(codec_a_list_the_reader_refuses_is_not_written) {
  DecisionExplanation explanation;
  explanation.reasons.assign(300, "blocked");
  Encoder out;
  encode(out, explanation);
  WF_CHECK(out.overflowed());

  // At the bound both sides agree.
  explanation.reasons.resize(256);
  Encoder bounded;
  encode(bounded, explanation);
  WF_REQUIRE(!bounded.overflowed());
  Decoder in(bounded.buffer());
  DecisionExplanation read;
  WF_REQUIRE(decode(in, read));
  WF_CHECK_EQ(read.reasons.size(), std::size_t{256});
}

WF_TEST_MAIN()
