/**
 * @file        tests/unit/kernel/handles_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <rex/kernel/kernel_settings.h>
#include <rex/kernel/object/event_object.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/function_dispatcher.h>
#include <memory>
#include <rex/kernel/types/io.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/title_runtime.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"
#include <algorithm>
#include <vector>
#include <rex/logging/logger.h>
#include <rex/logging/log_category.h>
#include "kernel/kernel_fixture.h"

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kInvalidHandle = rex::kernel::X_STATUS_INVALID_HANDLE;
constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;
u32 Poll(Caller& c) {
  return c.AllocQuad(0);
}
bool ObjectAlive(Caller& c, u32 address) {
  return static_cast<bool>(c.GetRuntime().GetObjectTable().GetByAddress(address));
}
}  // namespace

REX_TEST_CASE("handles: duplicate close and reuse", "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 copy_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("NtDuplicateObject", {handle, copy_ptr, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 copy = c.Load32(copy_ptr);
    CHECK(copy != handle);
    CHECK(c.Kernel("NtSetEvent", {copy, 0}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtSetEvent", {copy, 0}) == 0);
    CHECK(c.Kernel("NtClose", {copy}) == 0);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 reused = c.Load32(handle_ptr);
    CHECK(reused >= 0xF8000004);
    CHECK((reused & 3) == 0);
    c.Kernel("NtClose", {reused});
  });
}

REX_TEST_CASE("handles: close of pseudo and bad handles returns a status", "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.Kernel("NtClose", {0}) == kInvalidHandle);
    CHECK(c.Kernel("NtClose", {0xFFFFFFFF}) == kInvalidHandle);
    CHECK(c.Kernel("NtClose", {0xF8FFFFF0}) == kInvalidHandle);
    CHECK(c.Kernel("NtClose", {0x12345678}) == kInvalidHandle);
  });
}

REX_TEST_CASE("handles: a closed handle stays invalid", "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtClose", {handle}) == kInvalidHandle);
  });
}

REX_TEST_CASE("handles: a pointer reference keeps the object after the last NtClose",
              "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 object_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 object = c.Load32(object_ptr);
    CHECK(object != 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == kInvalidHandle);
    CHECK(ObjectAlive(c, object));
    CHECK(static_cast<bool>(
        c.GetRuntime().GetObjectTable().Resolve<rex::kernel::EventObject>(object)));
    CHECK(c.Kernel("ObDereferenceObject", {object}) == 0);
    CHECK_FALSE(ObjectAlive(c, object));
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == kInvalidHandle);
  });
}

REX_TEST_CASE("handles: an object held only by a pointer reference needs no handle",
              "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 object_ptr = c.Alloc(4);
    const u32 opened_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 object = c.Load32(object_ptr);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    {
      const auto held = c.GetRuntime().GetObjectTable().GetByAddress(object);
      REQUIRE(held);
      CHECK(held.GetKernelObject().handles.empty());
    }
    CHECK(c.Kernel("KeWaitForSingleObject", {object, 0, 0, 0, Poll(c)}) == 0);
    CHECKED_ELSE(c.Kernel("ObOpenObjectByPointer", {object, opened_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 opened = c.Load32(opened_ptr);
    CHECK(c.Kernel("NtSetEvent", {opened, 0}) == 0);
    CHECK(c.Kernel("NtClose", {opened}) == 0);
    {
      const auto held = c.GetRuntime().GetObjectTable().GetByAddress(object);
      REQUIRE(held);
      CHECK(held.GetKernelObject().handles.empty());
    }
    CHECK(c.Kernel("ObDereferenceObject", {object}) == 0);
    CHECK_FALSE(ObjectAlive(c, object));
  });
}

REX_TEST_CASE("handles: a thread held only by a pointer reference is found without a handle",
              "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto ran = std::make_shared<std::atomic<bool>>(false);
    const u32 handle = c.Spawn([ran](Caller&) { ran->store(true); }, 1);
    const u32 object_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 object = c.Load32(object_ptr);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    {
      const auto held = c.GetRuntime().GetObjectTable().GetByAddress(object);
      REQUIRE(held);
      CHECK(held.GetKernelObject().handles.empty());
    }
    // KeResumeThread returns the previous suspend count of the thread, created suspended.
    CHECK(c.Kernel("KeResumeThread", {object}) == 1);
    CHECK(c.Kernel("KeWaitForSingleObject", {object, 0, 0, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(ran->load());
    CHECK(c.Kernel("ObDereferenceObject", {object}) == 0);
  });
}

REX_TEST_CASE("handles: ObDereferenceObject leaves a guest initialised event alone",
              "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 1});
    CHECK(c.Kernel("ObDereferenceObject", {event}) == 0);
    CHECK(ObjectAlive(c, event));
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, Poll(c)}) == 0);
    const auto old = c.GetRuntime().GetObjectTable().GetByAddress(event);
    REQUIRE(old);
    c.Kernel("KeInitializeEvent", {event, 1, 0});
    const auto current = c.GetRuntime().GetObjectTable().GetByAddress(event);
    REQUIRE(current);
    CHECK(&current.GetKernelObject() != &old.GetKernelObject());
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, Poll(c)}) == kTimeout);
  });
}

REX_TEST_CASE("handles: ObReferenceObject keeps the object after the last NtClose",
              "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 object = c.GetRuntime().GetObjectTable().Get(handle).GetGuestAddress();
    REQUIRE(object != 0);
    c.Kernel("ObReferenceObject", {object});
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(ObjectAlive(c, object));
    CHECK(c.Kernel("ObDereferenceObject", {object}) == 0);
    CHECK_FALSE(ObjectAlive(c, object));
  });
}

REX_TEST_CASE("handles: ObReferenceObject and ObDereferenceObject net to zero on a guest event",
              "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 1});
    c.Kernel("ObReferenceObject", {event});
    CHECK(c.Kernel("ObDereferenceObject", {event}) == 0);
    const auto held = c.GetRuntime().GetObjectTable().GetByAddress(event);
    REQUIRE(held);
    CHECK(held.GetKernelObject().pointer_refs == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, Poll(c)}) == 0);
  });
}

REX_TEST_CASE("handles: ObReferenceObject ignores an address with no object", "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    c.Kernel("ObReferenceObject", {c.Alloc(0x10)});
    c.Kernel("ObReferenceObject", {0});
  });
}

REX_TEST_CASE("handles: ObDereferenceObject and ObOpenObjectByPointer reject a null object",
              "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECK(c.Kernel("ObDereferenceObject", {0}) == 0);
    CHECK(c.Kernel("ObOpenObjectByPointer", {0, handle_ptr}) != 0);
  });
}

REX_TEST_CASE("handles: ObOpenObjectByPointer returns a closable handle", "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("ObOpenObjectByPointer", {event, handle_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == kInvalidHandle);
  });
}

REX_TEST_CASE("handles: every open has its own handle closed once", "[kernel][handles]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const u32 first_ptr = c.Alloc(4);
    const u32 second_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("ObOpenObjectByPointer", {event, first_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECKED_ELSE(c.Kernel("ObOpenObjectByPointer", {event, second_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 first = c.Load32(first_ptr);
    const u32 second = c.Load32(second_ptr);
    CHECK(first != second);
    CHECK(c.Kernel("NtClose", {first}) == 0);
    CHECK(c.Kernel("NtClose", {first}) == kInvalidHandle);
    CHECK(c.Kernel("NtSetEvent", {second, 0}) == 0);
    CHECK(c.Kernel("NtClose", {second}) == 0);
    CHECK(c.Kernel("NtSetEvent", {second, 0}) == kInvalidHandle);
  });
}

REX_TEST_CASE("names: case insensitive open and OBJ_OPENIF", "[kernel][names]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 again_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, c.AllocAttributes("TestEvent"), 0, 0}) ==
                 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtCreateEvent",
                   {again_ptr, c.AllocAttributes("testevent", rex::kernel::kObjOpenIf), 0, 0}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_EXISTS);
    const u32 created = c.Load32(again_ptr);
    CHECK(created != handle);
    CHECK(c.Kernel("ObOpenObjectByName", {c.AllocAttributes("TESTEVENT"), 0, 0, again_ptr}) == 0);
    const u32 opened = c.Load32(again_ptr);
    CHECK(opened != handle);
    CHECK(opened != created);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtClose", {created}) == 0);
    CHECK(c.Kernel("NtSetEvent", {opened, 0}) == 0);
    CHECK(c.Kernel("NtClose", {opened}) == 0);
    CHECK(c.Kernel("ObOpenObjectByName", {c.AllocAttributes("TestEvent"), 0, 0, again_ptr}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
  });
}

REX_TEST_CASE("names: without OBJ_OPENIF an existing name collides and stores handle 0",
              "[kernel][names]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 again_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateMutant", {handle_ptr, c.AllocAttributes("Once"), 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    c.Store32(again_ptr, 0xDEADBEEF);
    CHECK(c.Kernel("NtCreateMutant", {again_ptr, c.AllocAttributes("Once"), 0}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_COLLISION);
    CHECK(c.Load32(again_ptr) == 0);
    c.Store32(again_ptr, 0xDEADBEEF);
    CHECK(c.Kernel("NtCreateEvent", {again_ptr, c.AllocAttributes("Once"), 0, 0}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_COLLISION);
    CHECK(c.Load32(again_ptr) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
    CHECK(c.Kernel("NtCreateMutant", {again_ptr, c.AllocAttributes("Once"), 0}) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(again_ptr)}) == 0);
  });
}

REX_TEST_CASE("names: another type with OBJ_OPENIF is a type mismatch with handle 0",
              "[kernel][names]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 other_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateSemaphore", {handle_ptr, c.AllocAttributes("Shared"), 1, 2}) ==
                 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 semaphore = c.Load32(handle_ptr);
    c.Store32(other_ptr, 0xDEADBEEF);
    CHECK(c.Kernel("NtCreateEvent",
                   {other_ptr, c.AllocAttributes("Shared", rex::kernel::kObjOpenIf), 0, 0}) ==
          rex::kernel::X_STATUS_OBJECT_TYPE_MISMATCH);
    CHECK(c.Load32(other_ptr) == 0);
    CHECK(c.Kernel("ObOpenObjectByName", {c.AllocAttributes("Shared"), 0, 0, other_ptr}) == 0);
    const u32 opened = c.Load32(other_ptr);
    CHECK(opened != semaphore);
    CHECK(c.Kernel("NtReleaseSemaphore", {opened, 1, 0}) == 0);
    c.Kernel("NtClose", {opened});
    c.Kernel("NtClose", {semaphore});
  });
}

REX_TEST_CASE("names: a create with no name makes a new object each time", "[kernel][names]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 first_ptr = c.Alloc(4);
    const u32 second_ptr = c.Alloc(4);
    const u32 third_ptr = c.Alloc(4);
    CHECK(c.Kernel("NtCreateEvent", {first_ptr, 0, 0, 0}) == 0);
    CHECK(c.Kernel("NtCreateEvent", {second_ptr, c.AllocAttributes(""), 0, 0}) == 0);
    CHECK(c.Kernel("NtCreateEvent",
                   {third_ptr, c.AllocAttributes("", rex::kernel::kObjOpenIf), 0, 0}) == 0);
    const u32 first = c.Load32(first_ptr);
    const u32 second = c.Load32(second_ptr);
    const u32 third = c.Load32(third_ptr);
    CHECK(first != second);
    CHECK(second != third);
    CHECK(first != third);
    c.Kernel("NtClose", {first});
    c.Kernel("NtClose", {second});
    c.Kernel("NtClose", {third});
  });
}

REX_TEST_CASE("waits: wait any and wait all", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 handles = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 first = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 second = c.Load32(handle_ptr);
    c.Store32(handles, first);
    c.Store32(handles + 4, second);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 1, 1, 0, Poll(c)}) == kTimeout);
    c.Kernel("NtSetEvent", {second, 0});
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 1, 1, 0, Poll(c)}) == 1);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 0, 1, 0, Poll(c)}) == kTimeout);
    c.Kernel("NtSetEvent", {first, 0});
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 0, 1, 0, Poll(c)}) == 0);
    c.Store32(handles + 4, 0xF8001230);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 0, 1, 0, Poll(c)}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    c.Kernel("NtClose", {first});
    c.Kernel("NtClose", {second});
  });
}

REX_TEST_CASE("waits: a wait for all can't name an object twice", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 handles = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 event = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("NtDuplicateObject", {event, handle_ptr, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 copy = c.Load32(handle_ptr);
    c.Store32(handles, event);
    c.Store32(handles + 4, event);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 0, 1, 0, Poll(c)}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER_MIX);
    c.Store32(handles + 4, copy);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 0, 1, 0, Poll(c)}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER_MIX);
    // A wait for any may name it twice.
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 1, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {65, handles, 0, 1, 0, Poll(c)}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    c.Kernel("NtClose", {copy});
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: signal and wait", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 signal = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 wait = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {signal, wait, 0, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {wait, signal, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {0xF8001230, wait, 0, 0, Poll(c)}) ==
          kInvalidHandle);

    // Signaling a mutant releases it once: the next acquire is the first again.
    CHECK(c.Kernel("NtCreateMutant", {handle_ptr, 0, 1}) == 0);
    const u32 mutant = c.Load32(handle_ptr);
    const u32 previous = c.Alloc(4);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {mutant, signal, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {mutant, signal, 1, 0, Poll(c)}) ==
          rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {mutant, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {mutant, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    // A full semaphore refuses the signal: nothing is waited on, and the mutant to wait on gets no
    // owner.
    CHECK(c.Kernel("NtCreateSemaphore", {handle_ptr, 0, 1, 1}) == 0);
    const u32 semaphore = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {semaphore, mutant, 1, 0, Poll(c)}) ==
          rex::kernel::X_STATUS_SEMAPHORE_LIMIT_EXCEEDED);
    CHECK(c.Kernel("NtReleaseMutant", {mutant, 0}) == rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    c.Kernel("NtClose", {semaphore});
    c.Kernel("NtClose", {mutant});
    c.Kernel("NtClose", {signal});
    c.Kernel("NtClose", {wait});
  });
}

namespace {

u32 AddNonWaitable(Caller& c) {
  auto added = c.GetRuntime().GetObjectTable().Emplace<rex::kernel::SymbolicLinkObject>(
      rex::kernel::AddOptions{}, "a", "b");
  REQUIRE(added);
  return *added;
}

u32 NewEvent(Caller& c, u32 signaled) {
  const u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, signaled}) == 0);
  return c.Load32(handle_ptr);
}

u32 WaitHandles(Caller& c, std::initializer_list<u32> handles, u32 wait_type) {
  const u32 array = c.Alloc(static_cast<u32>(handles.size() * 4));
  u32 offset = 0;
  for (const u32 handle : handles) {
    c.Store32(array + offset, handle);
    offset += 4;
  }
  return c.Kernel("NtWaitForMultipleObjectsEx",
                  {static_cast<u32>(handles.size()), array, wait_type, 1, 0, Poll(c)});
}

}  // namespace

REX_TEST_CASE("waits: a handle with nothing to wait on counts as signaled", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 idle = AddNonWaitable(c);
    const u32 event = NewEvent(c, 0);
    SECTION("wait") {
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {idle, 1, 0, Poll(c)}) == 0);
      CHECK(WaitHandles(c, {event, idle}, 1) == 1);
      CHECK(WaitHandles(c, {idle, event}, 1) == 0);
      CHECK(WaitHandles(c, {event, idle}, 0) == kTimeout);
      // A wait for all naming one object twice fails, whatever the object.
      CHECK(WaitHandles(c, {idle, idle}, 0) == rex::kernel::X_STATUS_INVALID_PARAMETER_MIX);
      c.Kernel("NtSetEvent", {event, 0});
      CHECK(WaitHandles(c, {event, idle}, 0) == 0);
    }
    SECTION("signal and wait") {
      CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {event, idle, 0, 0, Poll(c)}) == 0);
      // The event is signaled though the other object has nothing to wait on.
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, Poll(c)}) == 0);
      c.Kernel("NtSetEvent", {event, 0});
      CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {idle, event, 0, 0, Poll(c)}) == 0);
    }
    SECTION("signal and wait with an APC queued") {
      const u32 routine =
          StateOf(c.GetRuntime())
              .GetFunctionDispatcher()
              ->AllocateThunk(+[](PPCContext& ctx, u8*) { ctx.r3.u64 = 0; }, 0);
      const u32 timer_ptr = c.Alloc(4);
      CHECK(c.Kernel("NtCreateTimer", {timer_ptr, 0, 0}) == 0);
      const u32 timer = c.Load32(timer_ptr);
      auto* thread = rex::kernel::KernelThread::GetCallingThread();
      thread->EnqueueAPC(routine, 0, 0, 0);
      CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {event, idle, 1, 1, Poll(c)}) == 0);
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, Poll(c)}) == 0);
      // A timer is no object to signal, with an APC queued or without.
      CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {timer, event, 1, 1, Poll(c)}) ==
            rex::kernel::X_STATUS_USER_APC);
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {timer, 1, 0, Poll(c)}) == kTimeout);
      CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {timer, event, 1, 0, Poll(c)}) ==
            kTimeout);
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {timer, 1, 0, Poll(c)}) == kTimeout);
      c.Kernel("NtClose", {timer});
    }
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: a handle closed during a wait completes the wait", "[kernel][waits][pin]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    auto result = std::make_shared<std::promise<u32>>();
    auto done = result->get_future();
    const u32 waiter = c.Spawn([handle, result](Caller& w) {
      result->set_value(
          w.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, w.AllocQuad(-20000000)}));
    });
    c.Kernel("NtClose", {handle});
    CHECKED_ELSE(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 outcome = done.get();
    CHECK((outcome == kTimeout || outcome == kInvalidHandle));
    c.Kernel("NtClose", {waiter});
  });
}

REX_TEST_CASE("handles: a lookup whose object lost its last handle takes no reference",
              "[kernel][handles][pin]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto& table = c.GetRuntime().GetObjectTable();
    auto added =
        table.Emplace<rex::kernel::SymbolicLinkObject>(rex::kernel::AddOptions{}, "a", "b");
    if (!added) {
      FAIL("the symbolic link was not added");
      return;
    }
    const auto object = table.Get(*added);
    REQUIRE(object);
    REQUIRE(table.Close(*added));

    CHECK(rex::kernel::ToXStatus(table.Open(object)) == kInvalidHandle);
    CHECK(rex::kernel::ToXStatus(table.Reference(object)) == kInvalidHandle);
    CHECK(rex::kernel::ToXStatus(table.Dereference(object)) == kInvalidHandle);
  });
}

using rex::kernel::AddOptions;
using rex::kernel::CloseOwned;
using rex::kernel::SymbolicLinkObject;

REX_TEST_CASE("CloseOwned closes the handle it is given", "[kernel][close_owned]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto& table = c.GetRuntime().GetObjectTable();
    auto added = table.Emplace<SymbolicLinkObject>(AddOptions{}, "a", "b");
    if (!added) {
      FAIL("the symbolic link was not added");
      return;
    }
    CloseOwned(table, *added);
    CHECK_FALSE(table.Close(*added));
  });
}

REX_TEST_CASE("CloseOwned logs a handle that does not close", "[kernel][close_owned]") {
  KernelFixture fixture;
  rex::Logger* logger = &REX_LOGGER();
  REQUIRE(logger);
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger->AddSink(sink);
  fixture.RunOnGuestThread(
      [](Caller& c) { CloseOwned(c.GetRuntime().GetObjectTable(), 0xF8FFFFF0); });
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(0, messages);
  sink_guard.Reset();
  CHECK(std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
    return message.text.starts_with("Handle F8FFFFF0 did not close, ");
  }));
}

REX_TEST_CASE("handles: a wait past kernel.long_wait_report_ms is reported and still completes",
              "[kernel][handles]") {
  KernelFixture fixture;
  REQUIRE(fixture.GetRuntime().GetKernelSettings().long_wait_report_ms.Set(50u));
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const u64 mark = sink.GetLatestSequence();
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    auto& table = c.GetRuntime().GetObjectTable();
    auto setter = std::async(std::launch::async, [&table, handle] {
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      if (auto event = table.Get<rex::kernel::EventObject>(handle)) {
        event->Set();
      }
    });
    // No timeout: the report after 50 ms must not end the wait.
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, 0}) == 0);
    setter.get();
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> captured;
  sink.CopySince(mark, captured);
  const auto reports = std::ranges::count_if(captured, [](const auto& message) {
    return message.text.find("kernel.long_wait_report_ms") != std::string::npos &&
           message.text.find("(timeout none)") != std::string::npos;
  });
  CHECK(reports == 1);
}

REX_TEST_CASE("handles: a long-wait report does not make a timed wait run past its timeout",
              "[kernel][handles]") {
  KernelFixture fixture;
  REQUIRE(fixture.GetRuntime().GetKernelSettings().long_wait_report_ms.Set(100u));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    const auto start = std::chrono::steady_clock::now();
    // 150 ms: the report comes at 100 ms, the wait still ends at 150 ms.
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-1500000)}) == kTimeout);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed >= std::chrono::milliseconds(145));
    CHECK(elapsed < std::chrono::milliseconds(1000));
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}
