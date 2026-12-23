/**
 * @file        tests/unit/xam/xam_info_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <string>
#include <vector>
#include <tuple>
#include <utility>

#include <rex/filesystem/file_system.h>
#include <rex/filesystem/mount.h>
#include <rex/kernel/title_paths.h>
#include <rex/logging/logger.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/types/xex.h>
#include <rex/xam/content_manager.h>
#include <rex/types.h>

#include "base/xex_builder.h"
#include "kernel/disc_image.h"
#include "kernel/settings_access.h"
#include "kernel/kernel_fixture.h"
#include "kernel/title_image.h"
#include "kernel/title_state.h"
#include "temp_folder.h"
#include "xam/xam_state.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

/** Creates a notification event and returns its handle and its KEVENT's guest address. */
std::pair<rex::u32, rex::u32> NewReferencedEvent(Caller& c) {
  const rex::u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
  const rex::u32 handle = c.Load32(handle_ptr);
  const rex::u32 object_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0);
  return {handle, c.Load32(object_ptr)};
}

bool IsSet(Caller& c, rex::u32 handle) {
  return c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(0)}) ==
         rex::kernel::X_STATUS_SUCCESS;
}

/** Loads an executable that is disc `disc` of `count` and has the system flags `flags`. */
std::unique_ptr<KernelFixture> NewDiscFixture(
    rex::u8 disc, rex::u8 count, rex::u32 flags = rex::kernel::kXEXSystemMultiDiscSwap) {
  auto fixture = std::make_unique<KernelFixture>([=](const std::filesystem::path& root) {
    rex::test::XEXSpec spec;
    spec.load_address = rex::test::kTitleImageBase;
    spec.entry_point = rex::test::kTitleEntry;
    spec.image = rex::test::BuildTitleImage();
    spec.disc_number = disc;
    spec.disc_count = count;
    spec.system_flags = flags;
    std::filesystem::create_directories(root / "scratch");
    const auto file = rex::test::BuildXEX(spec);
    std::ofstream(root / "scratch" / "default.xex", std::ios::binary)
        .write(reinterpret_cast<const char*>(file.data()),
               static_cast<std::streamsize>(file.size()));
  });
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture->GetRuntime()).GetFileSystem();
  REQUIRE(file_system);
  REQUIRE(file_system->Mount({"\\Device\\Scratch",
                              fs::ProviderType::kHostDirectory,
                              fixture->GetRoot() / "scratch",
                              fs::MountFlags::kNone,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->Link("scratch:", "\\Device\\Scratch"));
  REQUIRE(StateOf(fixture->GetRuntime()).LoadXEXImage("scratch:\\default.xex"));
  return fixture;
}

/** An event for a swap request. The KEVENT reference is held until the destructor. */
struct SwapEvent {
  explicit SwapEvent(Caller& caller) : c(caller) {
    std::tie(handle, kevent) = NewReferencedEvent(c);
  }
  ~SwapEvent() {
    c.Kernel("ObDereferenceObject", {kevent});
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  }
  SwapEvent(const SwapEvent&) = delete;
  SwapEvent& operator=(const SwapEvent&) = delete;

  Caller& c;
  rex::u32 handle = 0;
  rex::u32 kevent = 0;
};

rex::u32 SwapDisc(Caller& c, rex::u32 disc, const SwapEvent& event) {
  return c.XAM("XamSwapDisc", {disc, event.kevent, c.Alloc(4)});
}

rex::u32 SwapCancel(Caller& c) {
  return c.XAM("XamSwapCancel", {});
}

/** Sets title.disc2_root for one test. */
struct Disc2Root {
  explicit Disc2Root(const std::filesystem::path& root) {
    REQUIRE(rex::kernel::GetTitlePaths().disc2_root.Set(root));
  }
  ~Disc2Root() { CHECK(rex::kernel::GetTitlePaths().disc2_root.Reset()); }
};

/** Keeps the text of every log line while it lives. */
struct LogLines final : rex::log::ILogSink {
  void Write(const rex::log::Message& message) override {
    text += std::string(message.text) + "\n";
  }
  void Flush() override {}

  std::string text;
};

std::string GameData(KernelFixture& fixture) {
  auto opened = StateOf(fixture.GetRuntime()).GetFileSystem()->Open("game:\\data.txt", {});
  REQUIRE(opened);
  std::vector<rex::u8> bytes(64);
  auto read = opened->file->Read(bytes, 0);
  REQUIRE(read);
  return {bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(*read)};
}

}  // namespace

REX_TEST_CASE("XamSwapDisc for the running disc sets the event and finishes", "[xam]") {
  auto fixture = NewDiscFixture(1, 2);
  fixture->RunOnGuestThread([](Caller& c) {
    SwapEvent first(c);
    CHECK(SwapDisc(c, 1, first) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(IsSet(c, first.handle));
    SwapEvent second(c);
    CHECK(SwapDisc(c, 1, second) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(IsSet(c, second.handle));
  });
}

REX_TEST_CASE("XamSwapDisc for another disc leaves the event clear and stays in progress",
              "[xam]") {
  auto fixture = NewDiscFixture(1, 2);
  fixture->RunOnGuestThread([](Caller& c) {
    SwapEvent first(c);
    CHECK(SwapDisc(c, 2, first) == rex::kernel::X_ERROR_SUCCESS);
    CHECK_FALSE(IsSet(c, first.handle));
    SwapEvent second(c);
    CHECK(SwapDisc(c, 2, second) == rex::kernel::X_ERROR_FUNCTION_FAILED);
    CHECK_FALSE(IsSet(c, second.handle));
  });
}

REX_TEST_CASE("XamSwapCancel sets the event of the swap and ends it", "[xam]") {
  auto fixture = NewDiscFixture(1, 2);
  fixture->RunOnGuestThread([](Caller& c) {
    SwapEvent first(c);
    CHECK(SwapDisc(c, 2, first) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(SwapCancel(c) == 1);
    CHECK(IsSet(c, first.handle));
    SwapEvent second(c);
    CHECK(SwapDisc(c, 2, second) == rex::kernel::X_ERROR_SUCCESS);
    CHECK_FALSE(IsSet(c, second.handle));
  });
}

REX_TEST_CASE("XamSwapCancel returns 0 with no swap in progress", "[xam]") {
  auto fixture = NewDiscFixture(1, 2);
  fixture->RunOnGuestThread([](Caller& c) {
    CHECK(SwapCancel(c) == 0);
    SwapEvent event(c);
    CHECK(SwapDisc(c, 2, event) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(SwapCancel(c) == 1);
    CHECK(SwapCancel(c) == 0);
  });
}

REX_TEST_CASE("XamSwapDisc rejects a zero disc number and null pointers", "[xam]") {
  auto fixture = NewDiscFixture(1, 2);
  fixture->RunOnGuestThread([](Caller& c) {
    SwapEvent event(c);
    const rex::u32 text = c.Alloc(4);
    CHECK(c.XAM("XamSwapDisc", {0, event.kevent, text}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.XAM("XamSwapDisc", {2, 0, text}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.XAM("XamSwapDisc", {2, event.kevent, 0}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK_FALSE(IsSet(c, event.handle));
    CHECK(SwapCancel(c) == 0);
  });
}

REX_TEST_CASE("XamSwapDisc rejects a disc past the disc count", "[xam]") {
  auto fixture = NewDiscFixture(1, 2);
  fixture->RunOnGuestThread([](Caller& c) {
    SwapEvent event(c);
    CHECK(SwapDisc(c, 3, event) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK_FALSE(IsSet(c, event.handle));
    CHECK(SwapCancel(c) == 0);
  });
}

REX_TEST_CASE("XamSwapDisc denies a title without the multi disc swap privilege", "[xam]") {
  auto fixture = NewDiscFixture(1, 2, 0);
  fixture->RunOnGuestThread([](Caller& c) {
    SwapEvent event(c);
    CHECK(SwapDisc(c, 2, event) == rex::kernel::X_ERROR_ACCESS_DENIED);
    CHECK_FALSE(IsSet(c, event.handle));
    CHECK(SwapCancel(c) == 0);
  });
}

REX_TEST_CASE("XamSwapDisc mounts the configured disc and sets the event", "[xam][disc]") {
  rex::test::TempFolder discs{"rex_xam_discs_"};
  rex::test::WriteDisc(discs.path / "disc2", 2, 2, "disc two");
  auto fixture = NewDiscFixture(1, 2);
  const Disc2Root root(discs.path / "disc2");
  fixture->RunOnGuestThread([&](Caller& c) {
    SwapEvent first(c);
    CHECK(SwapDisc(c, 2, first) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(IsSet(c, first.handle));
    CHECK(GameData(*fixture) == "disc two");
    // The disc in the drive is now 2: asking again only sets the event.
    SwapEvent again(c);
    CHECK(SwapDisc(c, 2, again) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(IsSet(c, again.handle));
    SwapEvent back(c);
    CHECK(SwapDisc(c, 1, back) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(IsSet(c, back.handle));
  });
}

REX_TEST_CASE("XamSwapDisc with no usable disc warns with the setting and stays pending",
              "[xam][disc]") {
  rex::test::TempFolder discs{"rex_xam_discs_"};
  rex::test::WriteDisc(discs.path / "wrong", 1, 2, "disc one again");
  auto fixture = NewDiscFixture(1, 2);
  const bool configured = GENERATE(false, true);
  const Disc2Root root(configured ? discs.path / "wrong" : std::filesystem::path());
  LogLines log;
  {
    const auto sink = REX_LOGGER().AddSink(log);
    fixture->RunOnGuestThread([](Caller& c) {
      SwapEvent first(c);
      CHECK(SwapDisc(c, 2, first) == rex::kernel::X_ERROR_SUCCESS);
      CHECK_FALSE(IsSet(c, first.handle));
      CHECK(SwapCancel(c) == 1);
      CHECK(IsSet(c, first.handle));
    });
  }
  CHECK(log.text.find("XamSwapDisc: disc 2 stays pending") != std::string::npos);
  CHECK(log.text.find("title.disc2_root") != std::string::npos);
}

namespace {

/** Sets title.disc3_root for one test. */
struct Disc3Root {
  ~Disc3Root() { CHECK(rex::kernel::GetTitlePaths().disc3_root.Reset()); }
  void Set(const std::filesystem::path& root) {
    REQUIRE(rex::kernel::GetTitlePaths().disc3_root.Set(root));
  }
};

/** Sets the function InsertDisc calls before it commits, for one test. */
struct CommitHook {
  CommitHook(KernelFixture& fixture, std::function<void()> hook) : fixture(fixture) {
    StateOf(fixture.GetRuntime()).SetDiscCommitHook(std::move(hook));
  }
  ~CommitHook() { StateOf(fixture.GetRuntime()).SetDiscCommitHook({}); }
  KernelFixture& fixture;
};

}  // namespace

REX_TEST_CASE("XamSwapCancel while the disc is read keeps the old disc", "[xam][disc]") {
  rex::test::TempFolder discs{"rex_xam_discs_"};
  rex::test::WriteDisc(discs.path / "disc2", 2, 2, "disc two");
  auto fixture = NewDiscFixture(1, 2);
  const Disc2Root root(discs.path / "disc2");
  fixture->RunOnGuestThread([&](Caller& c) {
    SwapEvent first(c);
    rex::u32 cancelled = 0;
    {
      const CommitHook hook(*fixture, [&] {
        cancelled = SwapCancel(c);
        CHECK(IsSet(c, first.handle));
      });
      CHECK(SwapDisc(c, 2, first) == rex::kernel::X_ERROR_SUCCESS);
    }
    CHECK(cancelled == 1);
    CHECK(StateOf(fixture->GetRuntime()).GetInsertedDisc() == 1);
    CHECK(SwapCancel(c) == 0);
    SwapEvent second(c);
    CHECK(SwapDisc(c, 2, second) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(IsSet(c, second.handle));
    CHECK(GameData(*fixture) == "disc two");
  });
}

REX_TEST_CASE("A cancelled swap that still runs does not end the next one", "[xam][disc]") {
  rex::test::TempFolder discs{"rex_xam_discs_"};
  rex::test::WriteDisc(discs.path / "disc2", 2, 3, "disc two");
  auto fixture = NewDiscFixture(1, 3);
  const Disc2Root root(discs.path / "disc2");
  std::atomic<bool> paused = false;
  std::atomic<bool> release = false;
  const CommitHook hook(*fixture, [&] {
    paused = true;
    while (!release) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  fixture->RunOnGuestThread([&](Caller& c) {
    SwapEvent first(c);
    SwapEvent second(c);
    const rex::u32 kevent = first.kevent;
    const rex::u32 message = c.Alloc(4);
    const rex::u32 thread = c.Spawn([=](Caller& other) {
      CHECK(other.XAM("XamSwapDisc", {2, kevent, message}) == rex::kernel::X_ERROR_SUCCESS);
    });
    while (!paused) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(SwapCancel(c) == 1);
    CHECK(IsSet(c, first.handle));
    // Disc 3 has no root: its swap stays pending, whatever the first one does after.
    const rex::u32 next = c.Spawn([=, kevent3 = second.kevent](Caller& other) {
      CHECK(other.XAM("XamSwapDisc", {3, kevent3, message}) == rex::kernel::X_ERROR_SUCCESS);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    release = true;
    for (const rex::u32 handle : {thread, next}) {
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, 0}) == 0);
      CHECK(c.Kernel("NtClose", {handle}) == 0);
    }
    CHECK_FALSE(IsSet(c, second.handle));
    CHECK(StateOf(fixture->GetRuntime()).GetInsertedDisc() == 1);
    CHECK(SwapCancel(c) == 1);
    CHECK(IsSet(c, second.handle));
  });
}

REX_TEST_CASE("A swap cancelled during its read leaves a swap started since alone",
              "[xam][disc]") {
  rex::test::TempFolder discs{"rex_xam_discs_"};
  rex::test::WriteDisc(discs.path / "disc2", 2, 2, "disc two");
  auto fixture = NewDiscFixture(1, 2);
  const Disc2Root root(discs.path / "disc2");
  fixture->RunOnGuestThread([&](Caller& c) {
    SwapEvent first(c);
    SwapEvent second(c);
    const CommitHook hook(*fixture, [&] {
      CHECK(SwapCancel(c) == 1);
      // A second request that was past the check of the drive before the first one locked it.
      CHECK(rex::xam::CurrentXAM().BeginDiscSwap(second.kevent).has_value());
    });
    CHECK(SwapDisc(c, 2, first) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(StateOf(fixture->GetRuntime()).GetInsertedDisc() == 1);
    CHECK_FALSE(IsSet(c, second.handle));
    CHECK(SwapCancel(c) == 1);
    CHECK(IsSet(c, second.handle));
  });
}

REX_TEST_CASE("Random disc swaps and cancels match a model", "[xam][disc]") {
  rex::test::TempFolder discs{"rex_xam_discs_"};
  rex::test::WriteDisc(discs.path / "disc2", 2, 3, "disc 2");
  rex::test::WriteDisc(discs.path / "disc3", 3, 3, "disc 3");
  auto fixture = NewDiscFixture(1, 3);
  const Disc2Root root(discs.path / "disc2");
  Disc3Root root3;
  const unsigned seed = GENERATE(range(1u, 6u));
  INFO("seed " << seed);
  fixture->RunOnGuestThread([&](Caller& c) {
    std::mt19937 random(seed);
    auto pick = [&](int count) { return std::uniform_int_distribution<int>(0, count - 1)(random); };
    std::vector<std::unique_ptr<SwapEvent>> events;
    std::vector<bool> set;
    rex::u32 inserted = 1;
    std::optional<size_t> pending;
    bool good3 = false;
    root3.Set(discs.path / "disc2");
    for (int step = 0; step < 40; ++step) {
      INFO("step " << step);
      const int op = pick(8);
      if (op == 0) {
        good3 = !good3;
        root3.Set(discs.path / (good3 ? "disc3" : "disc2"));
      } else if (op == 1) {
        CHECK(SwapCancel(c) == (pending ? 1u : 0u));
        if (pending) {
          set[*pending] = true;
          pending.reset();
        }
      } else {
        const rex::u32 disc = static_cast<rex::u32>(1 + pick(3));
        const bool cancel = pick(3) == 0;
        events.push_back(std::make_unique<SwapEvent>(c));
        set.push_back(false);
        rex::u32 cancelled = 0;
        const CommitHook hook(*fixture, [&] {
          if (cancel) {
            cancelled = SwapCancel(c);
          }
        });
        const rex::u32 result = SwapDisc(c, disc, *events.back());
        if (pending) {
          CHECK(result == rex::kernel::X_ERROR_FUNCTION_FAILED);
        } else {
          CHECK(result == rex::kernel::X_ERROR_SUCCESS);
          if (disc == inserted) {
            set.back() = true;
          } else if (disc == 3 && !good3) {
            pending = events.size() - 1;
          } else {
            set.back() = true;
            CHECK(cancelled == (cancel ? 1u : 0u));
            // Disc 1 is the launch source, which needs no read but is committed the same way.
            if (!cancel) {
              inserted = disc;
            }
          }
        }
      }
      CHECK(StateOf(fixture->GetRuntime()).GetInsertedDisc() == inserted);
      for (size_t i = 0; i < events.size(); ++i) {
        INFO("event " << i);
        CHECK(IsSet(c, events[i]->handle) == set[i]);
      }
    }
    while (!events.empty()) {
      events.pop_back();
    }
  });
}

// PLAYER-NAME-PLAN.md: the name a save set chose reaches the guest, and never names a folder.
REX_TEST_CASE("The player name reaches the XAM name calls and the sign-in info", "[xam]") {
  // With an executable loaded, which the profile folder path takes its title ID from.
  const auto fixture = NewDiscFixture(1, 1);
  auto& runtime = fixture->GetRuntime();
  CHECK(runtime.GetPlayerName() == "User");
  const std::filesystem::path before = runtime.GetContentManager().ResolveGameUserContentPath();
  CHECK(before.filename() == "User");

  for (const std::string_view name : {"Max Power", "123456789012345", "User"}) {
    runtime.SetPlayerName(name);
    CHECK(runtime.GetPlayerName() == name);
    fixture->RunOnGuestThread([&](Caller& c) {
      const auto text = [&c](rex::u32 address) {
        std::string read;
        for (rex::u32 i = 0; i < 16 && c.Load8(address + i) != 0; ++i) {
          read.push_back(static_cast<char>(c.Load8(address + i)));
        }
        return read;
      };
      const rex::u32 buffer = c.Alloc(16);
      CHECK(c.XAM("XamUserGetName", {0, buffer, 16}) == 0);
      CHECK(text(buffer) == name);

      const rex::u32 wide = c.Alloc(32);
      CHECK(c.XAM("XamUserGetGamerTag", {0, wide, 16}) == 0);
      std::string tag;
      for (rex::u32 i = 0; i < 16 && c.Load8(wide + 2 * i + 1) != 0; ++i) {
        CHECK(c.Load8(wide + 2 * i) == 0);  // big endian UTF-16
        tag.push_back(static_cast<char>(c.Load8(wide + 2 * i + 1)));
      }
      CHECK(tag == name);

      const rex::u32 info = c.Alloc(40);
      CHECK(c.XAM("XamUserGetSigninInfo", {0, 0, info}) == 0);
      CHECK(text(info + 24) == name);
    });
    CHECK(runtime.GetContentManager().ResolveGameUserContentPath() == before);
  }
}
