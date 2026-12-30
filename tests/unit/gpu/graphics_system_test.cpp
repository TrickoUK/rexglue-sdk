/**
 * @file        tests/unit/gpu/graphics_system_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <imgui.h>

#include <rex/cli.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/xenos_graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include "gpu/graphics_control.h"
#include <rex/logging/logger.h>
#include <rex/ppc/mmio.h>
#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/driver_module.h>
#include <rex/app_info.h>
#include <rex/kernel/title_runtime.h>
#include <rex/setting.h>
#include <rex/title.h>

#include "codegen/tool_runtime.h"
#include "kernel/title_state.h"
#include "kernel/title_fixture.h"
#include "temp_folder.h"
#include "test_memory.h"
#include "fake_title_context.h"
#include "ui/ui_harness.h"
#include <rex/app/app.h>
#include <rex/apu/audio_system.h>
#include <rex/hid/input_system.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

namespace {

using namespace std::chrono_literals;

struct FakeData {
  std::atomic<bool> every_wait_is_new_frame{true};
  std::atomic<rex::u32> new_frames{0};
  std::atomic<rex::u32> presents{0};
  std::atomic<rex::u32> ring_calls{0};
  std::atomic<rex::u32> write_back_calls{0};
  std::atomic<rex::u32> last_write_index{0};
  std::atomic<rex::u32> last_write_value{0};
  std::mutex mutex;
  std::vector<std::string> events;

  void Log(std::string event) {
    std::lock_guard lock(mutex);
    events.push_back(std::move(event));
  }

  std::vector<std::string> Events() {
    std::lock_guard lock(mutex);
    return events;
  }

  void Reset() {
    {
      std::lock_guard lock(mutex);
      events.clear();
    }
    every_wait_is_new_frame = true;
    new_frames = 0;
    presents = 0;
    ring_calls = 0;
    write_back_calls = 0;
    last_write_index = 0;
    last_write_value = 0;
  }
};

FakeData g_fake;

class PlainDriver final : public rex::gpu::IGraphicsDriver {
 public:
  std::string_view GetName() const override { return "plain"; }
  rex::Result<void> Initialize(rex::IDriverContext&) override { return {}; }
  void Shutdown() override {}
  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    std::this_thread::sleep_for(1ms);
    return {};
  }
  void ResizeSurface(rex::u32, rex::u32) override {}
  bool BeginPresent() override { return false; }
  void EndPresent() override {}
  void RenderOverlays(ImDrawData&) override {}
};

class FakeDriver final : public rex::gpu::IXenosGraphicsDriver {
 public:
  std::string_view GetName() const override { return "fake"; }
  rex::Result<void> Initialize(rex::IDriverContext&) override { return {}; }
  void Shutdown() override {}

  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    std::this_thread::sleep_for(1ms);
    g_fake.Log("wait");
    const bool fresh = g_fake.every_wait_is_new_frame.load();
    if (fresh) {
      ++g_fake.new_frames;
    }
    return {fresh};
  }
  void ResizeSurface(rex::u32 width, rex::u32 height) override {
    g_fake.Log("resize " + std::to_string(width) + " " + std::to_string(height));
  }
  rex::Result<void> SetSurface(const rex::NativeWindow& window) override {
    g_fake.Log(std::format("surface {:x}", reinterpret_cast<std::uintptr_t>(window.window)));
    return {};
  }
  bool BeginPresent() override {
    g_fake.Log("begin");
    return true;
  }
  void RenderOverlays(ImDrawData&) override { g_fake.Log("overlays"); }
  void EndPresent() override {
    g_fake.Log("end");
    ++g_fake.presents;
  }

  void InitializeRingBuffer(rex::u32, rex::u32) override { ++g_fake.ring_calls; }
  void EnableReadPointerWriteBack(rex::u32, rex::u32) override { ++g_fake.write_back_calls; }
  rex::u32 ReadRegister(rex::u32) override { return 7; }
  void WriteRegister(rex::u32 index, rex::u32 value) override {
    g_fake.last_write_index = index;
    g_fake.last_write_value = value;
  }
};

std::unique_ptr<rex::IDriver> CreateFake() {
  return std::make_unique<FakeDriver>();
}

std::unique_ptr<rex::IDriver> CreatePlain() {
  return std::make_unique<PlainDriver>();
}

class FakeGraphicsProvider final : public rex::Module, public rex::IDriverModule {
 public:
  REX_MODULE_NAME("fake_graphics")
  REX_SERVES(rex::IDriverModule)

  std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }

 private:
  static constexpr std::array<rex::DriverRegistration, 2> kDrivers = {
      rex::DriverRegistration{rex::DriverType::kGraphics, "fake", rex::GraphicsFamily::kXenos,
                              &CreateFake},
      rex::DriverRegistration{rex::DriverType::kGraphics, "plain", rex::GraphicsFamily::kXenos,
                              &CreatePlain}};
};

class GraphicsApp final : public rex::test::ObjectApp<rex::codegen::ToolApp> {
 public:
  explicit GraphicsApp(std::string driver, bool with_ui = false, std::string frame_limit = {},
                       rex::GraphicsFamily family = rex::GraphicsFamily::kXenos)
      : ObjectApp("graphics_test"),
        driver_(std::move(driver)),
        with_ui_(with_ui),
        frame_limit_(std::move(frame_limit)),
        family_(family) {
    // The window opens through the fake UI, whose state another test may have left behind.
    static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
    g_fake.Reset();
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitlePaths();
  }

  rex::Result<void> StartApp() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

  bool Pump() { return RunFrame(); }

  rex::Result<rex::codegen::ToolRuntime> OpenTitle() { return Open(folder_.path); }

  rex::gpu::IGraphicsControl* GetGraphicsControl() {
    return GetControlFactory().Get<rex::gpu::IGraphicsControl>();
  }

 protected:
  rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements requirements;
    requirements.graphics_family = family_;
    requirements.ui = with_ui_;
    return requirements;
  }

  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.push_back(&graphics_provider_);
    providers.push_back(&ui_provider_);
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(ToolApp::OnConfigure(settings));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetGraphics().GetSettings().driver.SetText(rex::SettingLayer::kTitle, driver_));
    if (with_ui_) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "fake"));
    }
    if (!frame_limit_.empty()) {
      REX_TRY_VOID(
          GetGraphics().GetSettings().frame_limit.SetText(rex::SettingLayer::kTitle, frame_limit_));
    }
    return rex::Ok();
  }

 private:
  rex::test::TempFolder folder_{"rex_graphics_"};
  FakeGraphicsProvider graphics_provider_;
  rex::test_ui::FakeUIProvider ui_provider_;
  std::string driver_;
  bool with_ui_;
  std::string frame_limit_;
  rex::GraphicsFamily family_;
};

struct WarningSink final : rex::log::ILogSink {
  void Write(const rex::log::Message& message) override {
    if (message.text.find("has no Xenos graphics driver") != std::string_view::npos) {
      ++count;
    }
  }
  void Flush() override {}
  std::atomic<int> count{0};
};

bool WaitFor(const std::function<bool()>& done) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return done();
}

constexpr rex::u32 kRegisterBase = rex::ppc::MMIOBlockBase(rex::ppc::MMIOBlock::kGPU);

}  // namespace

REX_TEST_CASE("present thread order", "[gpu]") {
  GraphicsApp app("fake");
  REQUIRE(app.StartApp());
  REQUIRE(WaitFor([] { return g_fake.presents.load() >= 3; }));
  app.Shutdown();

  const std::vector<std::string> events = g_fake.Events();
  const std::vector<std::string> pattern = {"wait", "begin", "end"};
  REQUIRE(events.size() >= 9);
  for (size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == pattern[i % pattern.size()]);
  }
}

REX_TEST_CASE("resize before begin", "[gpu]") {
  GraphicsApp app("fake", true);
  REQUIRE(app.StartApp());
  const std::string resize = "resize " + std::to_string(rex::test_ui::g_ui.width) + " " +
                             std::to_string(rex::test_ui::g_ui.height);
  REQUIRE(WaitFor([&] {
    for (const std::string& event : g_fake.Events()) {
      if (event == resize) {
        return true;
      }
    }
    return false;
  }));
  app.Shutdown();

  const std::vector<std::string> events = g_fake.Events();
  bool seen = false;
  for (size_t i = 0; i < events.size(); ++i) {
    if (events[i] == resize) {
      seen = true;
      REQUIRE(i + 1 < events.size());
      CHECK(events[i + 1] == "begin");
    }
  }
  CHECK(seen);
}

REX_TEST_CASE("a new native window reaches the driver before the next begin", "[gpu]") {
  GraphicsApp app("fake", true);
  REQUIRE(app.StartApp());
  REQUIRE(WaitFor([] { return g_fake.presents.load() >= 1; }));
  const auto has_event = [](std::string_view wanted) {
    for (const std::string& event : g_fake.Events()) {
      if (event == wanted) {
        return true;
      }
    }
    return false;
  };
  const auto deliver = [](rex::ui::UIEvent::Type type, std::uintptr_t native_window) {
    rex::test_ui::Deliver([type, native_window](rex::ui::IUIEventListener& listener) {
      rex::test_ui::g_ui.native_window = native_window;
      listener.OnUIEvent(rex::ui::UIEvent(type));
    });
  };
  deliver(rex::ui::UIEvent::Type::kMinimized, 0);
  app.Pump();
  REQUIRE(WaitFor([&] { return has_event("surface 0"); }));
  deliver(rex::ui::UIEvent::Type::kRestored, 0x5678);
  app.Pump();
  REQUIRE(WaitFor([&] { return has_event("surface 5678"); }));
  app.Shutdown();

  const std::vector<std::string> events = g_fake.Events();
  std::vector<std::string> surfaces;
  for (size_t i = 0; i < events.size(); ++i) {
    if (events[i].starts_with("surface")) {
      surfaces.push_back(events[i]);
      if (events[i] != "surface 1234") {
        REQUIRE(i + 1 < events.size());
        CHECK(events[i + 1] == "begin");
      }
    }
  }
  CHECK(surfaces == std::vector<std::string>{"surface 1234", "surface 0", "surface 5678"});
}

REX_TEST_CASE("frame limit paces presents", "[gpu]") {
  GraphicsApp app("fake", false, "50");
  REQUIRE(app.StartApp());
  REQUIRE(WaitFor([] { return g_fake.presents.load() >= 1; }));
  const rex::u32 first = g_fake.presents.load();
  const auto start = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(2s);
  const rex::u32 presented = g_fake.presents.load() - first;
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  app.Shutdown();
  CHECK(presented >= 50);
  CHECK(presented <= seconds * 50.0 + 2.0);
}

REX_TEST_CASE("API serves the graphics system only while the app runs", "[gpu]") {
  GraphicsApp app("fake");
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == nullptr);
  REQUIRE(app.StartApp());
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == &app.GetGraphics());
  app.Shutdown();
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == nullptr);
}

REX_TEST_CASE("frame stats count new frames", "[gpu]") {
  GraphicsApp app("fake");
  REQUIRE(app.StartApp());
  rex::gpu::IGraphicsSystem& graphics = app.GetGraphics();
  g_fake.every_wait_is_new_frame = false;
  const rex::u32 first = g_fake.presents.load();
  REQUIRE(WaitFor([&] { return g_fake.presents.load() >= first + 5; }));
  const rex::u32 started_with = g_fake.new_frames.load();
  const rex::u64 counted = graphics.GetFrameStats().frame_count;
  CHECK(counted <= started_with);
  g_fake.every_wait_is_new_frame = true;
  const rex::u32 before = g_fake.new_frames.load();
  REQUIRE(WaitFor([&] { return g_fake.new_frames.load() >= before + 10; }));
  g_fake.every_wait_is_new_frame = false;
  const rex::u32 settled = g_fake.presents.load();
  REQUIRE(WaitFor([&] { return g_fake.presents.load() >= settled + 3; }));

  const rex::gpu::FrameStats stats = graphics.GetFrameStats();
  CHECK(stats.frame_count == g_fake.new_frames.load());
  CHECK(stats.fps >= 0.0);

  graphics.ReportFrame();
  CHECK(graphics.GetFrameStats().frame_count == stats.frame_count + 1);
  app.Shutdown();
}

REX_TEST_CASE("an app that needs xenos refuses a graphics driver that is not xenos", "[gpu]") {
  GraphicsApp app("plain");
  const auto started = app.StartApp();
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("not a Xenos driver") != std::string::npos);
}

REX_TEST_CASE("vd calls with no driver at all do not warn", "[gpu]") {
  GraphicsApp app("none", false, {}, rex::GraphicsFamily::kNone);
  WarningSink sink;
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  auto sink_guard = REX_LOGGER().AddSink(sink);
  rex::gpu::IGraphicsSystem& graphics = app.GetGraphics();
  CHECK_FALSE(graphics.HasDriver());
  auto& state = StateOf(tool->GetRuntime());
  REQUIRE(state.AttachSystems(app.GetGraphicsControl(), nullptr, nullptr, nullptr, nullptr,
                              rex::VideoMode{}));
  state.InitializeGPURingBuffer(0x1000, 9);
  state.EnableGPUReadPointerWriteBack(0x2000, 6);
  CHECK(sink.count.load() == 0);
  sink_guard.Reset();
}

REX_TEST_CASE("vd calls and registers reach a xenos driver", "[gpu]") {
  GraphicsApp app("fake");
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  rex::gpu::IGraphicsSystem& graphics = app.GetGraphics();
  CHECK(graphics.HasDriver());
  auto& state = StateOf(tool->GetRuntime());
  REQUIRE(state.AttachSystems(app.GetGraphicsControl(), nullptr, nullptr, nullptr, nullptr,
                              rex::VideoMode{}));
  state.InitializeGPURingBuffer(0x1000, 9);
  state.EnableGPUReadPointerWriteBack(0x2000, 6);
  rex::ppc::MMIOStore32(kRegisterBase + 0x20 * 4, 0x55);
  CHECK(rex::ppc::MMIOLoad32(kRegisterBase + 0x20 * 4) == 7);
  CHECK(g_fake.ring_calls.load() == 1);
  CHECK(g_fake.write_back_calls.load() == 1);
  CHECK(g_fake.last_write_index.load() == 0x20);
  CHECK(g_fake.last_write_value.load() == 0x55);
}

REX_TEST_CASE("gpu debug reads the whole register file of a xenos driver", "[gpu]") {
  GraphicsApp app("fake");
  CHECK(REX_INTERFACE(rex::gpu::IGpuDebug) == nullptr);
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  auto& state = StateOf(tool->GetRuntime());
  REQUIRE(state.AttachSystems(app.GetGraphicsControl(), nullptr, nullptr, nullptr, nullptr,
                              rex::VideoMode{}));
  rex::gpu::IGpuDebug* debug = REX_INTERFACE(rex::gpu::IGpuDebug);
  REQUIRE(debug != nullptr);
  const rex::u32 count = debug->GetRegisterCount();
  CHECK(count == 0x5003u);  // rex::xenos::RegisterFile::kRegisterCount

  // Constants above the 0x4000-dword MMIO window are reachable (the fake driver reads 7).
  std::array<rex::u32, 4> out{1, 1, 1, 1};
  REQUIRE(debug->ReadRegisterFile(0x4FFE, 4, out.data()));
  CHECK(out == std::array<rex::u32, 4>{7, 7, 7, 7});

  out.fill(9);
  CHECK_FALSE(debug->ReadRegisterFile(count - 2, 4, out.data()));
  CHECK_FALSE(debug->ReadRegisterFile(count + 1, 0, out.data()));
  CHECK(out[0] == 9);
  CHECK(debug->ReadRegisterFile(count, 0, out.data()));
}

REX_TEST_CASE("gpu debug refuses reads without a xenos driver", "[gpu]") {
  GraphicsApp app("none", false, {}, rex::GraphicsFamily::kNone);
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  rex::gpu::IGpuDebug* debug = REX_INTERFACE(rex::gpu::IGpuDebug);
  REQUIRE(debug != nullptr);
  rex::u32 value = 5;
  CHECK_FALSE(debug->ReadRegisterFile(0x4000, 1, &value));
  CHECK(value == 5);
}

REX_TEST_CASE("GetProcessRuntime is the loaded runtime and null after Unload", "[gpu][runtime]") {
  rex::test::LoadedTitle loaded;
  CHECK(REX_RUNTIME() == &loaded.runtime);
  loaded.runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(REX_RUNTIME() == nullptr);
}

namespace settings_scope_tests {

namespace {

class GPUApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  explicit GPUApp(std::string driver, rex::GraphicsFamily family = rex::GraphicsFamily::kXenos)
      : ObjectApp("gpu_scope_test"), driver_(std::move(driver)), family_(family) {}

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

 protected:
  rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements requirements;
    requirements.graphics_family = family_;
    return requirements;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "none"));
    REX_TRY_VOID(GetGraphics().GetSettings().driver.SetText(rex::SettingLayer::kTitle, driver_));
    return rex::Ok();
  }

 private:
  std::string driver_;
  rex::GraphicsFamily family_;
  rex::test::TempFolder folder_{"rex_gpu_scope_"};
};

bool HasScope(std::string_view scope) {
  return !REX_SETTINGS().Enumerate(scope).empty();
}

}  // namespace

REX_TEST_CASE("with no provider the GPU scopes are absent", "[gpu][settings]") {
  GPUApp app("none", rex::GraphicsFamily::kNone);
  REQUIRE(app.Start());
  CHECK_FALSE(HasScope("gpu.xenos"));
  CHECK_FALSE(HasScope("gpu.vulkan"));
  CHECK_FALSE(HasScope("gpu.d3d12"));
  app.Shutdown();
}

REX_TEST_CASE("the null Xenos provider brings the gpu.xenos scope", "[gpu][settings]") {
  GPUApp app("null");
  REQUIRE(app.Start());
  CHECK(HasScope("gpu.xenos"));
  CHECK_FALSE(HasScope("gpu.vulkan"));
  CHECK_FALSE(HasScope("gpu.d3d12"));
  app.Shutdown();
}

REX_TEST_CASE("loading a provider adds its scope and unloading removes it", "[gpu][settings]") {
  GPUApp app("null");
  CHECK_FALSE(HasScope("gpu.xenos"));
  REQUIRE(app.Start());
  CHECK(HasScope("gpu.xenos"));
  app.Shutdown();
  CHECK_FALSE(HasScope("gpu.xenos"));
}

}  // namespace settings_scope_tests

namespace {

/** Attaches a title with no graphics driver and counts its vblank interrupts for a while. */
struct NullVblankRun {
  rex::u32 vblanks = 0;
  rex::u32 other = 0;
  rex::u32 after_detach = 0;
  double seconds = 0.0;
};

NullVblankRun RunNullVblanks(GraphicsApp& app, rex::codegen::ToolRuntime& tool,
                             std::chrono::milliseconds duration) {
  NullVblankRun run;
  // The opened title's address space: only one may exist at a time.
  rex::test::FakeTitleContext title(*StateOf(tool.GetRuntime()).GetAddressSpace());
  rex::gpu::IGraphicsControl* control = app.GetGraphicsControl();
  REQUIRE(control != nullptr);
  rex::TitleInfo info;
  info.video_mode.refresh_rate = 60.0f;
  const auto start = std::chrono::steady_clock::now();
  REQUIRE(control->AttachTitle(info, title, title, title));
  std::this_thread::sleep_for(duration);
  run.vblanks = title.vblank_interrupts.load();
  run.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  control->DetachTitle();
  const rex::u32 detached = title.vblank_interrupts.load();
  std::this_thread::sleep_for(100ms);
  run.after_detach = title.vblank_interrupts.load() - detached;
  run.other = title.other_interrupts.load();
  return run;
}

}  // namespace

// The display controller raises vblank interrupts whether or not a GPU driver runs. A project that
// presents with its own renderer loads no driver; titles that count vblanks for game time (one tick
// per vblank, as Split/Second's main loop does) ran at half speed at 30 fps without them.
REX_TEST_CASE("with no driver the title still gets vblank interrupts at the refresh rate",
              "[gpu]") {
  GraphicsApp app("none", false, {}, rex::GraphicsFamily::kNone);
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  CHECK_FALSE(app.GetGraphics().HasDriver());
  const NullVblankRun run = RunNullVblanks(app, *tool, 500ms);
  CAPTURE(run.vblanks, run.seconds);
  // 60 Hz with slack for a loaded machine; never more than the clock allows plus one catch-up.
  CHECK(run.vblanks >= static_cast<rex::u32>(run.seconds * 60.0 * 0.5));
  CHECK(run.vblanks <= static_cast<rex::u32>(run.seconds * 60.0) + 5);
  CHECK(run.other == 0);
  CHECK(run.after_detach == 0);
}

REX_TEST_CASE("gpu.null_vblank=false turns the no-driver vblank interrupts off", "[gpu]") {
  GraphicsApp app("none", false, {}, rex::GraphicsFamily::kNone);
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  REQUIRE(app.GetGraphics().GetSettings().null_vblank.SetText(rex::SettingLayer::kRuntime,
                                                              "false"));
  const NullVblankRun run = RunNullVblanks(app, *tool, 200ms);
  CHECK(run.vblanks == 0);
}

REX_TEST_CASE("gpu.vblank_rate sets the no-driver vblank rate", "[gpu]") {
  GraphicsApp app("none", false, {}, rex::GraphicsFamily::kNone);
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  REQUIRE(app.GetGraphics().GetSettings().vblank_rate.SetText(rex::SettingLayer::kRuntime, "20"));
  const NullVblankRun run = RunNullVblanks(app, *tool, 500ms);
  CAPTURE(run.vblanks, run.seconds);
  CHECK(run.vblanks >= static_cast<rex::u32>(run.seconds * 20.0 * 0.5));
  CHECK(run.vblanks <= static_cast<rex::u32>(run.seconds * 20.0) + 5);
}

namespace {

/** Notes each submission, and how many read pointers the title was given before it. */
struct NotingConsumer final : rex::gpu::IRingConsumer {
  explicit NotingConsumer(rex::test::FakeTitleContext& title_context) : title(title_context) {}
  void OnSubmit(const rex::gpu::RingSubmission& submission) override {
    calls.push_back(std::format("{:X}+{:X} {:X}..{:X} after {}", submission.address,
                                submission.size, submission.from, submission.to,
                                title.GetStores().size()));
  }
  std::vector<std::string> Take() { return std::exchange(calls, {}); }

  rex::test::FakeTitleContext& title;
  std::vector<std::string> calls;
};

}  // namespace

// The GPU takes what lies between its read pointer and the write pointer the title stores, and only
// then reports it as read. A project without a driver gets the same through IGuestRing.
REX_TEST_CASE("with no driver a consumer reads the ring before it reads as free", "[gpu]") {
  GraphicsApp app("none", false, {}, rex::GraphicsFamily::kNone);
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  REQUIRE(app.GetGraphics().GetSettings().null_vblank.SetText(rex::SettingLayer::kRuntime,
                                                              "false"));
  rex::gpu::IGuestRing* ring = REX_INTERFACE(rex::gpu::IGuestRing);
  REQUIRE(ring != nullptr);
  auto& state = StateOf(tool->GetRuntime());
  rex::test::FakeTitleContext title(*state.GetAddressSpace());
  rex::gpu::IGraphicsControl* control = app.GetGraphicsControl();
  REQUIRE(control != nullptr);
  REQUIRE(control->AttachTitle(rex::TitleInfo{}, title, title, title));
  NotingConsumer consumer(title);
  ring->SetConsumer(&consumer);
  constexpr rex::u32 kWritePointer = 0x714 / 4;  // CP_RB_WPTR
  const auto submit = [&](rex::u32 to) { control->WriteRegister(kWritePointer, to); };
  using Calls = std::vector<std::string>;

  submit(8);  // No ring yet.
  CHECK(consumer.Take().empty());

  control->InitializeRingBuffer(0x00012000, 12);  // 4096 quadwords.
  submit(0x20);
  CHECK(consumer.Take() == Calls{"12000+2000 0..20 after 0"});
  submit(0x20);  // The same pointer again is nothing new, not a full ring.
  CHECK(consumer.Take().empty());
  submit(0x1FF0);
  submit(0x10);  // Around the end.
  CHECK(consumer.Take() ==
        Calls{"12000+2000 20..1FF0 after 0", "12000+2000 1FF0..10 after 0"});
  submit(0x2000);  // Outside: passed over, and the next one starts where the last good one ended.
  submit(0x30);
  CHECK(consumer.Take() == Calls{"12000+2000 10..30 after 0"});

  // Its read pointer moves once the consumer has returned.
  control->EnableReadPointerWriteBack(0x00011000, 6);
  submit(0x40);
  submit(0x50);
  CHECK(consumer.Take() == Calls{"12000+2000 30..40 after 0", "12000+2000 40..50 after 1"});
  REQUIRE(title.GetStores().size() == 2);
  CHECK(title.GetStores()[1].address == 0x11000);
  CHECK(title.GetStores()[1].value == 0x50);

  // A new ring starts at 0, whatever was stored for the old one. Any physical view names it.
  control->InitializeRingBuffer(0xA0014000, 11);
  submit(0x60);
  CHECK(consumer.Take() == Calls{"14000+1000 0..60 after 2"});

  ring->SetConsumer(nullptr);
  submit(0x70);
  ring->SetConsumer(&consumer);
  submit(0x80);  // What was submitted meanwhile is gone.
  CHECK(consumer.Take() == Calls{"14000+1000 70..80 after 4"});

  // A title can give a ring of its own, which need not start a page.
  control->InitializeRingBuffer(0xBFFF4120, 11);
  submit(0x20);
  CHECK(consumer.Take() == Calls{"1FFF4120+1000 0..20 after 5"});
  ring->SetConsumer(nullptr);
  control->DetachTitle();
}

// Two threads of a title may store the pointer at once. Each store submits what lies behind the
// other's, and none is lost.
REX_TEST_CASE("with no driver no store of the write pointer is lost to another", "[gpu]") {
  GraphicsApp app("none", false, {}, rex::GraphicsFamily::kNone);
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  REQUIRE(app.GetGraphics().GetSettings().null_vblank.SetText(rex::SettingLayer::kRuntime,
                                                              "false"));
  auto& state = StateOf(tool->GetRuntime());
  rex::test::FakeTitleContext title(*state.GetAddressSpace());
  rex::gpu::IGraphicsControl* control = app.GetGraphicsControl();
  REQUIRE(control->AttachTitle(rex::TitleInfo{}, title, title, title));
  struct Counting final : rex::gpu::IRingConsumer {
    void OnSubmit(const rex::gpu::RingSubmission& /*submission*/) override { calls.fetch_add(1); }
    std::atomic<rex::u64> calls{0};
  } consumer;
  rex::gpu::IGuestRing* ring = REX_INTERFACE(rex::gpu::IGuestRing);
  ring->SetConsumer(&consumer);
  constexpr rex::u32 kEach = 200000;
  control->InitializeRingBuffer(0x00012000, 19);  // 2^20 dwords: every store has a place of its own.
  const auto store = [&](rex::u32 first) {
    for (rex::u32 i = 0; i < kEach; ++i) {
      control->WriteRegister(0x714 / 4, first + 2 * i);
    }
  };
  std::thread other([&] { store(2); });
  store(1);
  other.join();
  CHECK(consumer.calls.load() == 2 * kEach);
  ring->SetConsumer(nullptr);
  control->DetachTitle();
}

REX_TEST_CASE("with a driver the ring's consumer gets nothing", "[gpu]") {
  GraphicsApp app("fake");
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  auto& state = StateOf(tool->GetRuntime());
  rex::test::FakeTitleContext title(*state.GetAddressSpace());
  NotingConsumer consumer(title);
  rex::gpu::IGuestRing* ring = REX_INTERFACE(rex::gpu::IGuestRing);
  REQUIRE(ring != nullptr);
  ring->SetConsumer(&consumer);
  app.GetGraphicsControl()->InitializeRingBuffer(0x12000, 12);
  app.GetGraphicsControl()->WriteRegister(0x714 / 4, 0x20);
  CHECK(consumer.calls.empty());
  CHECK(g_fake.last_write_value.load() == 0x20);
  ring->SetConsumer(nullptr);
}
