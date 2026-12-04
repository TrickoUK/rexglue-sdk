/**
 * @file        tests/unit/gpu/packet_resync_test.cpp
 * @brief       Type 3 packets resume at the declared packet end
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <thread>
#include <utility>
#include <vector>

#include <rex/xenos/packet.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"

namespace {

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr rex::u32 kWritePointerRegister = 0x01C5;

rex::u32 GetBig(rex::kernel::GuestAddressSpace& memory, rex::u32 physical) {
  return memory.TranslatePhysical<const be_u32*>(physical)->Load(std::memory_order_acquire);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "a type 3 handler that reads short does not desync the ring",
                     "[gpu]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const rex::u32 block = memory.SystemHeapAlloc(0x2000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const rex::u32 ring = memory.GetPhysicalAddress(block);
  const rex::u32 writeback = ring + 0x1000;
  const rex::u32 target = ring + 0x1040;

  // SET_BIN_MASK_LO reads 1 dword. The packet declares 2, and the extra dword looks like a NOP
  // header that would swallow the MEM_WRITE header after it.
  const std::vector<rex::u32> packets = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_SET_BIN_MASK_LO, 2),
      0xFFFFFFFF,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_NOP, 1),
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      target,
      0xCAFEF00D,
  };
  for (rex::u32 i = 0; i < packets.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(ring + i * 4) = packets[i];
  }
  driver.InitializeRingBuffer(ring, 9);
  driver.EnableReadPointerWriteBack(writeback, 6);
  driver.WriteRegister(kWritePointerRegister, static_cast<rex::u32>(packets.size()));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (GetBig(memory, writeback) != packets.size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(GetBig(memory, writeback) == packets.size());
  // Endian mode kNone stores the value in host order.
  CHECK(*memory.TranslatePhysical<const rex::u32*>(target) == 0xCAFEF00D);

  driver.DetachTitle();
  driver.Shutdown();
}
