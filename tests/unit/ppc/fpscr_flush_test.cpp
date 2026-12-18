/**
 * @file        tests/unit/ppc/fpscr_flush_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/ppc/context.h>

namespace {

struct RestoreCSR {
  u32 saved = rex::ppc::FPSCRRegister::Platform::GetCSR();
  ~RestoreCSR() { rex::ppc::FPSCRRegister::Platform::SetCSR(saved); }
};

}  // namespace

REX_TEST_CASE("SetFlushMode turns the host flush mode on and off", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR();
  fpscr.SetFlushMode(false);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kFlushMask) == 0);
  fpscr.SetFlushMode(true);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kFlushMask) ==
        rex::ppc::FPSCRRegister::kFlushMask);
  fpscr.SetFlushMode(false);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kFlushMask) == 0);
}

REX_TEST_CASE("SetFlushMode leaves the other host control bits alone", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.StoreToHost(rex::ppc::kRoundUp);
  const u32 rounding = fpscr.GetCSR() & rex::ppc::FPSCRRegister::kRoundMaskVal;
  fpscr.SetFlushMode(true);
  fpscr.SetFlushMode(false);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kRoundMaskVal) == rounding);
}

REX_TEST_CASE("SetFlushMode does not write the host word when the mode matches", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR() & ~static_cast<u32>(rex::ppc::FPSCRRegister::kFlushMask);
  fpscr.SetCSR(fpscr.csr);
  const u32 stale = fpscr.csr ^ rex::ppc::FPSCRRegister::Platform::kExceptionMask;
  fpscr.csr = stale;
  fpscr.SetFlushMode(false);
  CHECK(fpscr.csr == stale);
}

REX_TEST_CASE("SetFlushMode does not write the host word when the mode is already on",
              "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR();
  fpscr.SetFlushMode(true);
  fpscr.csr = fpscr.GetCSR();
  const u32 stale = fpscr.csr ^ rex::ppc::FPSCRRegister::Platform::kExceptionMask;
  fpscr.csr = stale;
  fpscr.SetFlushMode(true);
  CHECK(fpscr.csr == stale);
}

namespace {

using FPSCR = rex::ppc::FPSCRRegister;

/** The guest RN the raw host register holds. */
u32 HostRound() {
  return FPSCR::Platform::kHostToGuest[(FPSCR::Platform::GetCSR() & FPSCR::kRoundMaskVal) >>
                                       FPSCR::kRoundShift];
}

}  // namespace

REX_TEST_CASE("EnterVmxMode rounds the host to nearest and EnterFpuMode brings the guest RN back",
              "[ppc][fpscr]") {
  const RestoreCSR restore;
  FPSCR fpscr{};
  fpscr.InitHost();
  fpscr.StoreToHost(rex::ppc::kRoundUp);
  CHECK(HostRound() == rex::ppc::kRoundUp);
  fpscr.EnterVmxMode(true);
  CHECK(HostRound() == rex::ppc::kRoundNearest);
  CHECK((FPSCR::Platform::GetCSR() & FPSCR::kFlushMask) == FPSCR::kFlushMask);
  CHECK((FPSCR::Platform::GetCSR() & FPSCR::kVmxRoundingBit) == 0);
  CHECK(fpscr.LoadFromHost() == rex::ppc::kRoundUp);
  fpscr.EnterFpuMode();
  CHECK(HostRound() == rex::ppc::kRoundUp);
  CHECK((FPSCR::Platform::GetCSR() & FPSCR::kFlushMask) == 0);
  fpscr.EnterVmxMode(false);
  CHECK(HostRound() == rex::ppc::kRoundNearest);
  CHECK((FPSCR::Platform::GetCSR() & FPSCR::kFlushMask) == 0);
  fpscr.EnterFpuModeUnconditional();
  CHECK(HostRound() == rex::ppc::kRoundUp);
}

REX_TEST_CASE("an RN write while the host is in VMX rounding reaches the FPU only",
              "[ppc][fpscr]") {
  const RestoreCSR restore;
  FPSCR fpscr{};
  fpscr.InitHost();
  fpscr.EnterVmxMode(true);
  fpscr.StoreToHost(rex::ppc::kRoundDown);
  CHECK(HostRound() == rex::ppc::kRoundNearest);
  CHECK(fpscr.LoadFromHost() == rex::ppc::kRoundDown);
  fpscr.EnterFpuMode();
  CHECK(HostRound() == rex::ppc::kRoundDown);
}

REX_TEST_CASE("a control word saved in VMX rounding restores the guest RN", "[ppc][fpscr]") {
  // The kernel saves GetCSR and restores it with SetCSR (KeSaveFloatingPointState, interrupts)
  const RestoreCSR restore;
  FPSCR fpscr{};
  fpscr.InitHost();
  fpscr.StoreToHost(rex::ppc::kRoundTowardZero);
  fpscr.EnterVmxMode(true);
  const u32 saved = fpscr.GetCSR();
  fpscr.EnterFpuMode();
  fpscr.StoreToHost(rex::ppc::kRoundNearest);
  fpscr.csr = saved;
  fpscr.SetCSR(saved);
  CHECK(HostRound() == rex::ppc::kRoundNearest);  // still VMX rounding
  CHECK(fpscr.LoadFromHost() == rex::ppc::kRoundTowardZero);
  fpscr.EnterFpuMode();
  CHECK(HostRound() == rex::ppc::kRoundTowardZero);
}

REX_TEST_CASE("RestoreGuestBits brings back the RN of a word saved in VMX rounding",
              "[ppc][fpscr]") {
  const RestoreCSR restore;
  FPSCR fpscr{};
  fpscr.InitHost();
  fpscr.StoreToHost(rex::ppc::kRoundUp);
  fpscr.EnterVmxMode(true);
  const u32 saved = fpscr.csr;
  fpscr.EnterFpuMode();
  fpscr.StoreToHost(rex::ppc::kRoundDown);
  fpscr.RestoreGuestBits(saved);
  CHECK(fpscr.LoadFromHost() == rex::ppc::kRoundUp);
  fpscr.EnterFpuMode();
  CHECK(HostRound() == rex::ppc::kRoundUp);
}

REX_TEST_CASE("the flush mode calls of opted-out code leave VMX rounding for the guest RN",
              "[ppc][fpscr]") {
  // vmx_round_nearest is per module: code of a module on the default leaves the host in VMX
  // rounding, then code of a module with vmx_round_nearest = false runs with the flush mode calls
  const RestoreCSR restore;
  FPSCR fpscr{};
  fpscr.InitHost();
  fpscr.StoreToHost(rex::ppc::kRoundUp);
  fpscr.EnterVmxMode(true);
  REQUIRE(HostRound() == rex::ppc::kRoundNearest);
  fpscr.DisableFlushMode();  // its first FPU instruction
  CHECK(HostRound() == rex::ppc::kRoundUp);
  CHECK((fpscr.csr & FPSCR::kVmxRoundingBit) == 0);
  CHECK((FPSCR::Platform::GetCSR() & FPSCR::kFlushMask) == 0);

  fpscr.EnterVmxMode(true);
  fpscr.SetFlushMode(true);  // its first VMX instruction: VMX rounds by RN in the opt-out
  CHECK(HostRound() == rex::ppc::kRoundUp);
  CHECK((fpscr.csr & FPSCR::kVmxRoundingBit) == 0);
  CHECK((FPSCR::Platform::GetCSR() & FPSCR::kFlushMask) == FPSCR::kFlushMask);

  fpscr.EnterVmxMode(false);
  fpscr.DisableFlushModeUnconditional();
  CHECK(HostRound() == rex::ppc::kRoundUp);
  CHECK((fpscr.csr & FPSCR::kVmxRoundingBit) == 0);

  fpscr.EnterVmxMode(false);
  fpscr.EnableFlushModeUnconditional();
  CHECK(HostRound() == rex::ppc::kRoundUp);
  CHECK((fpscr.csr & FPSCR::kVmxRoundingBit) == 0);
  CHECK((FPSCR::Platform::GetCSR() & FPSCR::kFlushMask) == FPSCR::kFlushMask);
}

REX_TEST_CASE("HostWord drops the VMX rounding bit and rounds to nearest only with it",
              "[ppc][fpscr]") {
  const u32 up = static_cast<u32>(FPSCR::Platform::kGuestToHost[rex::ppc::kRoundUp]);
  CHECK(FPSCR::HostWord(up) == up);
  CHECK(FPSCR::HostWord(up | FPSCR::kVmxRoundingBit) == 0);
  CHECK(FPSCR::HostWord(FPSCR::kFlushMask | FPSCR::kVmxRoundingBit) == FPSCR::kFlushMask);
}

REX_TEST_CASE("a guest RN change to a mode other than round to nearest is counted",
              "[ppc][fpscr]") {
  const RestoreCSR restore;
  FPSCR fpscr{};
  fpscr.InitHost();
  fpscr.StoreToHost(rex::ppc::kRoundNearest);
  const u64 before = rex::ppc::GetNonNearestRoundingWrites();
  fpscr.StoreToHost(rex::ppc::kRoundNearest);
  CHECK(rex::ppc::GetNonNearestRoundingWrites() == before);
  fpscr.StoreToHost(rex::ppc::kRoundDown);
  CHECK(rex::ppc::GetNonNearestRoundingWrites() == before + 1);
  fpscr.StoreToHost(rex::ppc::kRoundDown);  // no change: not counted again
  CHECK(rex::ppc::GetNonNearestRoundingWrites() == before + 1);
  fpscr.StoreToHost(rex::ppc::kRoundTowardZero | 4);  // NI above RN is not part of the mode
  CHECK(rex::ppc::GetNonNearestRoundingWrites() == before + 2);
  fpscr.StoreToHost(rex::ppc::kRoundNearest | 4);
  CHECK(rex::ppc::GetNonNearestRoundingWrites() == before + 2);
  fpscr.StoreToHost(rex::ppc::kRoundUp);
  CHECK(rex::ppc::GetNonNearestRoundingWrites() == before + 3);
}
