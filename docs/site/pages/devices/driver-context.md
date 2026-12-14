# Writing a Driver

A [driver](../reference/glossary.md#driver) is the host implementation that a [system](../reference/glossary.md#system) runs, such as SDL3 audio or Vulkan graphics. This page covers what a driver receives from the SDK. See [Write a Module](../app/modules.md#write-a-module) for how to package a driver in a driver module.

The graphics, audio, input and UI systems and their drivers exist before the first game launches and after the last one exits, and they hold no reference to a running game. They receive what they need at two points:

- When a driver starts, it receives an `IDriverContext` from `rex/driver_context.h`, which gives access to the settings registry, the logger and the UI thread.
- When a game launches, the runtime attaches it to each system. The system then receives the game interfaces it needs, and gives them back when the game exits.

## Driver Start

`IDriver::Initialize` receives the `IDriverContext`. A driver registers its settings and adds its log categories through it.

Some host libraries, such as SDL, must run on the thread that created the window. `IDriverContext::RunOnUIThread` runs a function on the UI thread and waits for it, and `PostToUIThread` queues a function there and returns immediately.

## Title Attach

`TitleRuntime::Launch` attaches the game to the systems with these interfaces:

| Type | Header | Purpose |
|---|---|---|
| `TitleInfo` | `rex/title.h` | Holds the title ID and the `VideoMode`. |
| `IPhysicalMemory` | `rex/guest.h` | Reads and writes guest physical memory. |
| `IPhysicalWriteWatch` | `rex/guest.h` | Reports writes to watched physical pages. |
| `IGuestInterrupts` | `rex/guest.h` | Starts host threads that can call into the game, and raises the graphics interrupt or another game function as an interrupt. |
| `IAchievementRegistry` | `rex/title.h` | Lists the achievements and their icons, and reports unlocks. |

Each system receives only what it uses:

- The graphics system receives `TitleInfo`, `IPhysicalMemory`, `IPhysicalWriteWatch` and `IGuestInterrupts`, and passes them to its driver in `IGraphicsDriver::AttachTitle`.
- The UI system receives `TitleInfo` and `IAchievementRegistry`, for the achievements overlay.
- The audio and input systems receive nothing. The kernel calls them through their public interfaces.

Several calls on these interfaces return a `ScopeGuard`, an object from `rex/utility.h` that runs a cleanup function once when it is destroyed. Destroying the guard undoes the call.

## Physical Memory

The Xenos GPU reads and writes memory by physical address, from `0` to `0x1FFFFFFF`, which is the range of `IPhysicalMemory`. See [Physical Memory](../runtime/memory.md#physical-memory) for how physical memory relates to the guest address space.

Calls ignore guest allocation and page protection. A range that ends above `0x20000000` fails with a `kMemory` error, and nothing is read or written.

`CopyToPhysical` notifies the write listeners of the pages it writes (see [Write Watches](#write-watches)). A write through the span that `GetWritablePhysicalSpan` returns notifies nobody.

### Fences

The game and the GPU signal each other through fences, 32 bit values in memory that one side writes and the other side waits on. `StoreRelease32` and `LoadAcquire32` write and read a fence:

- Both are atomic 32 bit accesses in big endian order.
- The address must be 4 byte aligned. A misaligned address returns a `kMemory` error.
- A `LoadAcquire32` that reads the value of a `StoreRelease32` sees every host write that the storing thread made before the store.

## Write Watches

A graphics driver keeps copies of guest memory on the host GPU, such as textures and vertex data. When the game writes that memory, the copies go stale. A write watch reports which pages changed. It calls a listener on the next write to a watched physical page. [Which Writes Call the Listeners](#which-writes-call-the-listeners) lists the writes and the pages that a watch covers.

A driver adds its listener once and then watches ranges:

```mermaid
sequenceDiagram
    participant D as Driver
    participant W as Write watch
    participant G as Guest thread
    D->>W: AddWriteListener
    W-->>D: ScopeGuard
    D->>W: WatchPhysicalWrites
    G->>W: Write to watched page
    W->>D: OnPhysicalWrite
    D-->>W: Range to unwatch
    D->>W: WatchPhysicalWrites
```

1. `AddWriteListener` adds the listener and returns a `ScopeGuard`. Destroying the guard removes the listener. Destroy the guard before the listener object.
2. `WatchPhysicalWrites` watches a range of physical addresses until the next write to it, and returns false when it could not watch every page in every view. A range that ends above `0x20000000` is ignored. `WatchPhysicalWritesAllOrNone` watches the whole range or nothing; use it when the driver trusts its copy only while the watch holds. `UnwatchPhysicalWrites` gives a range up.
3. On a write to a watched page, `OnPhysicalWrite(range, exact)` runs on the writing thread, with the write watch lock held. `range` is in physical addresses and covers whole host pages.
4. The `exact` argument selects one of two cases.

    | `exact` | Meaning | Return value |
    |---|---|---|
    | false | A write hit a watched page. | The largest range around `range` that the listener no longer needs watched, or `{0, 0xFFFFFFFF}` when it needs no range watched. |
    | true | The runtime unwatches exactly `range`, such as after `CopyToPhysical`. | Ignored. |

5. A watch fires once. To watch the range again, the driver calls `WatchPhysicalWrites` after the listener returns.

The Xenos drivers use write watches in two places.

- Shared memory is the driver's copy of guest memory on the GPU. It watches each range after the upload, and its listener marks the written pages for another upload.
- The primitive processor converts index data that the host GPU cannot read as it is. It watches that index data and removes its cached conversions when the data changes.

### Which Writes Call the Listeners

Watches are kept per host page, the size `rex::memory::GetPageSize` returns, and per physical view (see [Physical Memory](../runtime/memory.md#physical-memory)):

- `WatchPhysicalWrites` watches the host pages that cover the range in each of the three views.
- In each view, it watches only the pages the game may write there, by the host protection rule of that view: pages committed read write in the view, and pages the view did not allocate, because a released physical page stays writable through every view unless `runtime.protect_on_release` is set. It sets their host protection to read only.
- `WatchPhysicalWrites` also records the committed pages the game cannot write in a view, and a later Protect that makes them writable arms their watch (see below). They still count as unwatched in its result. `WatchPhysicalWritesAllOrNone` records none.
- When the host refuses that change, for example `mprotect` once the process reaches `vm.max_map_count` mappings, those pages stay unwatched and `WatchPhysicalWrites` returns false. It also returns false when it skipped a page the game cannot write in some view.
- `WatchPhysicalWritesAllOrNone` watches the whole range in every view, or undoes what it watched and returns false. It tells the `watcher` it was given of the range through `OnPhysicalWatched`, under the write watch lock, so a listener can count the pages it has watched.
- `UnwatchPhysicalWrites` unwatches the watched pages of a range in every view and calls the listeners for them as for a write.
- A watched page that is alone in its run splits the host mapping of each view in up to three, so it may cost up to 6 more mappings in the process (2 in each view). Watching many isolated pages can reach `vm.max_map_count` (65530 by default on many systems), after which the game's own allocations fail.
- When a host page holds several guest pages, as on macOS arm64, its protection is the combined protection of all the guest pages in it. A host page with any writable guest page is watched, and when its watch fires the page becomes writable again by the same rule.

These writes call the listeners:

- A write through a view address to a watched page faults. The [access violation handler](../runtime/memory.md#access-violation-handler) calls every listener on the writing thread with the physical range of that host page and `exact` false. This covers game code and host writes through `GuestMemory`.
- After the listeners return, the handler unwatches a range in the view that was written, restores write access to it, unwatches the same physical pages in the other two views, and resumes the write. The range is the overlap of the ranges the listeners return, extended to cover the written page and limited to the 4 MiB aligned block that holds it.
- `CopyToPhysical` writes the bytes, then calls the listeners once with the host pages that cover the range and `exact` true, when a view has a watched page in the range or one watched while the title could not write it, and unwatches exactly those pages in every view.
- Releasing or decommitting pages in a view calls the listeners with the host pages that cover the range and `exact` true, whether or not any page in it is watched, and unwatches them in every view.
- Setting pages in a view writable, read with write or write-combine, calls the listeners for the watched pages of that view with `exact` true and unwatches them in every view. A page watched while the title could not write it is not invalidated. Its watch is armed instead, so GPU written data stays valid until the first write after the change, which faults as above.
- Committing pages in any view, with `Alloc`, `AllocFixed` or `AllocRange` of a physical view, calls the listeners for the watched pages and unwatches them in every view. A page watched while it was free or decommitted, or while only another view had allocated it, would get write access from the commit, so its watch ends there: the listeners are called before the commit makes the page writable.
- Writes through `GetWritablePhysicalSpan`, `StoreRelease32` and other writes through the host mapping at `base + 0x100000000` call no listener.
- Writes by a device through a dma-buf of the guest memory file, such as a GPU writing resolve results, change no CPU page table entry: they call no listener and leave the page watched. A driver that relies on a watch must track such writes itself.

A watch fires once. After it fires, the page is unwatched in all three views until `WatchPhysicalWrites` covers it again, so a write through another view does not fire again.

### Write Watch Lock

A listener runs with the write watch lock held, and so does code between `LockWriteWatches` and the end of its guard. While a thread holds the lock it must not:

- Call `AddWriteListener`, `WatchPhysicalWrites`, `WatchPhysicalWritesAllOrNone`, `UnwatchPhysicalWrites`, `LockWriteWatches` or `CopyToPhysical`.
- Allocate, free or protect memory in a physical view, which takes the lock too.
- Destroy a listener guard.
- Take another `RankedMutex`.

Listeners run with no heap lock held, whether a fault, a copy, a release, a decommit or a commit calls them. So a listener may take its own lock while another thread holds that lock and queries a heap, such as with `QuerySize`.

The lock is a `RankedMutex` of the highest rank, `LockRank::kLeaf`, and is not recursive. A thread may take a `RankedMutex` only when its rank is above every rank the thread holds, and a Debug build reports a lock taken out of order.

`LockWriteWatches` takes the lock until the returned `ScopeGuard` is destroyed. A driver takes it while it changes the state that its listener reads, so no listener runs at the same time.

## Host Threads

Guest code runs only on a thread with a guest thread state and a guest stack, which the kernel creates. A driver thread that calls into the game, for example to raise an interrupt, must be such a thread. Start it with `IGuestInterrupts::StartHostThread(name, fn)`.

- The function receives a `std::stop_token` and returns when a stop is requested.
- The call returns a `Result` that holds a `ScopeGuard`. Destroying the guard requests the stop and waits for the thread to end.

The game registers a graphics interrupt callback, which the GPU calls at each vblank and at some command stream events. `RaiseGraphicsInterrupt(source, cpu)` runs that callback on the calling thread:

- On a thread that `StartHostThread` did not start, it returns a `kRuntime` error.
- It does nothing before the game sets a callback, and nothing while the game is terminating.
- A `cpu` of `0xFFFFFFFF` runs the callback as CPU 2.

`RaiseInterrupt(function, args, cpu)` runs any game function the same way, as an interrupt on the calling thread. A host that serves the GPU itself uses it for the callbacks a command buffer requests (D3D's `InsertCallback`):

- The function gets `args` in r3 and up, at most 5.
- It runs at DPC level with no TLS, with the thread's processor number set to `cpu`. Registers, IRQL and TLS come back afterwards, and the DPCs it queued run.
- It returns a `kRuntime` error on a thread that `StartHostThread` did not start, for more than 5 arguments, a `cpu` above 5 other than `0xFFFFFFFF` (CPU 2), or a function of 0. It does nothing while the game is terminating.

A host that is not a graphics system gets the interface from `TitleRuntime::GetGuestInterrupts()`, from `Launch` until `Unload`. It must destroy the guards of the threads it started when the guest threads have stopped (`TitleRuntime::OnGuestThreadsStopped`), because the title waits for them before it frees its systems.

## Achievements

`IAchievementRegistry` lists the achievements of the game with their unlock state, returns their icons as PNG data, and calls a function on each unlock. Only the UI system receives it. Project code reaches the achievements through `TitleRuntime::GetAchievementManager`. `Achievement::GetDescription` returns `description` for an unlocked achievement and `unachieved_description` for a locked one.

## Detach

When the game exits, the runtime detaches it from the systems and calls `IGraphicsDriver::DetachTitle`. In `DetachTitle`, destroy every `ScopeGuard` that the game interfaces returned (listener guards, host thread guards and unlock callback guards). The detach waits for them with no time limit, and a guard that is kept blocks the unload. Memory spans from `IPhysicalMemory` are invalid after the detach.
