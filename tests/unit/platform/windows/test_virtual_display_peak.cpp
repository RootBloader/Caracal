/**
 * @file tests/unit/platform/windows/test_virtual_display_peak.cpp
 * @brief The HDR peak a virtual display is created with.
 */
#include "src/platform/windows/virtual_display_peak.h"

#include <gtest/gtest.h>

TEST(VirtualDisplayPeak, KeepsAPeakTheDriverAccepts) {
  EXPECT_EQ(VDISPLAY::hdr_peak_nits_for_client(729), 729u);
  EXPECT_EQ(VDISPLAY::hdr_peak_nits_for_client(400), 400u);
  EXPECT_EQ(VDISPLAY::hdr_peak_nits_for_client(2000), 2000u);
}

// A laptop panel at full brightness has room for about 250 nits, and a bright
// monitor turned down can have more than 2000.
TEST(VirtualDisplayPeak, ClampsTheRestSoTheDisplayIsStillCreated) {
  EXPECT_EQ(VDISPLAY::hdr_peak_nits_for_client(254), 400u);
  EXPECT_EQ(VDISPLAY::hdr_peak_nits_for_client(2017), 2000u);
}

TEST(VirtualDisplayPeak, UsesTheDefaultWhenTheClientSentNone) {
  EXPECT_EQ(VDISPLAY::hdr_peak_nits_for_client(0), 1000u);
}
