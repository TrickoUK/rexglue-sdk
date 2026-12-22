/**
 * @file        tests/unit/ui/ui_system_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cstddef>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL_events.h>
#include <imgui.h>

#include <rex/hid/input_system.h>
#include <rex/platform/process.h>
#include <rex/platform/lock_order.h>
#include <rex/setting.h>
#include <rex/title.h>
#include <rex/settings_registry.h>
#include <rex/logging/logger.h>
#include <rex/ui/ui_system.h>
#include <rex/overlay_renderer.h>
#include <rex/ui/dialog.h>
#include <rex/ui/menu_font.h>
#include <rex/ui/ui_event.h>

#include "base/driver_context.h"
#include "ui/ui_control.h"
#include "ui_harness.h"

using rex::test_ui::g_ui;
using rex::test_ui::UIApp;

namespace {

class CountingListener final : public rex::ui::IUIEventListener {
 public:
  void OnUIEvent(const rex::ui::UIEvent&) override {}
  void OnInputEvent(rex::InputEvent& event) override {
    if (event.type == rex::InputEvent::Type::kKeyDown) {
      ++key_downs;
    }
    if (event.type == rex::InputEvent::Type::kWheel) {
      wheel_turns.push_back(event.scroll_y);
    }
  }
  int key_downs = 0;
  std::vector<rex::f32> wheel_turns;
};

class TextBoxDialog final : public rex::ui::DialogBase {
 public:
  bool Draw(ImGuiIO&) override {
    ImGui::Begin("text box");
    ImGui::SetKeyboardFocusHere();
    ImGui::InputText("text", text_, sizeof(text_));
    ImGui::End();
    return true;
  }

 private:
  char text_[32] = {};
};

class ExclusiveDialog final : public rex::ui::DialogBase {
 public:
  bool wants = true;

  bool Draw(ImGuiIO&) override { return true; }

  bool WantsExclusiveInput() const override { return wants; }
};

class ClosingDialog final : public rex::ui::DialogBase {
 public:
  ClosingDialog(int& closed, int& destroyed) : closed_(closed), destroyed_(destroyed) {}
  ~ClosingDialog() override { ++destroyed_; }

  bool Draw(ImGuiIO&) override { return false; }
  void OnClose() override { ++closed_; }

 private:
  int& closed_;
  int& destroyed_;
};

class NullRenderer final : public rex::IOverlayRenderer {
 public:
  void RenderOverlays(ImDrawData& draw_data) override {
    for (ImTextureData* texture : *draw_data.Textures) {
      if (texture->Status == ImTextureStatus_WantDestroy) {
        texture->SetStatus(ImTextureStatus_Destroyed);
      } else if (texture->Status != ImTextureStatus_OK) {
        texture->SetTexID(static_cast<ImTextureID>(1));
        texture->SetStatus(ImTextureStatus_OK);
      }
    }
  }
};

void Frames(UIApp& app, rex::ui::IUISystem& ui, NullRenderer& renderer, int count) {
  for (int i = 0; i < count; ++i) {
    ui.DrawOverlays(renderer);
    app.Pump();
  }
}

void DeliverButton(rex::InputEvent::Type type) {
  rex::test_ui::DeliverMouseButton(type, rex::MouseButton::kLeft);
}

void RunWithCallerContext(ImGuiContext* caller) {
  ImGui::SetCurrentContext(caller);
  {
    UIApp app;
    REQUIRE(app.Start());
    rex::ui::IUISystem& ui = app.GetUI();
    CHECK(ImGui::GetCurrentContext() == caller);
    NullRenderer renderer;
    ui.ShowPrompt({.title = "Title", .body = "Body"}, [](const rex::ui::PromptResult&) {});
    Frames(app, ui, renderer, 3);
    REQUIRE(ui.HasDialogs());
    CHECK(ImGui::GetCurrentContext() == caller);
    DeliverButton(rex::InputEvent::Type::kButtonDown);
    app.Pump();
    CHECK(ImGui::GetCurrentContext() == caller);
    DeliverButton(rex::InputEvent::Type::kButtonUp);
    app.Pump();
    CHECK(ImGui::GetCurrentContext() == caller);
    ui.CancelPrompts();
    CHECK(ImGui::GetCurrentContext() == caller);
    app.Shutdown();
    CHECK(ImGui::GetCurrentContext() == caller);
  }
  ImGui::SetCurrentContext(nullptr);
}

void DeliverMotion(rex::i32 x, rex::i32 y, rex::f32 dx, rex::f32 dy) {
  rex::test_ui::Deliver([=](rex::ui::IUIEventListener& listener) {
    rex::InputEvent event{.type = rex::InputEvent::Type::kMotion,
                          .x = static_cast<rex::f32>(x),
                          .y = static_cast<rex::f32>(y),
                          .dx = dx,
                          .dy = dy};
    listener.OnInputEvent(event);
  });
}

}  // namespace

REX_TEST_CASE("API serves the UI system only while the app runs", "[ui]") {
  UIApp app;
  CHECK(REX_INTERFACE(rex::ui::IUISystem) == nullptr);
  REQUIRE(app.Start());
  CHECK(REX_INTERFACE(rex::ui::IUISystem) == &app.GetUI());
  app.Shutdown();
  CHECK(REX_INTERFACE(rex::ui::IUISystem) == nullptr);
}

REX_TEST_CASE("headless loop runs", "[ui]") {
  UIApp app(false);
  app.configure = [](rex::ui::IUISystem& ui) {
    CHECK(ui.GetSettings().video_mode_width.SetText(rex::SettingLayer::kTitle, "1920"));
    CHECK(ui.GetSettings().video_mode_height.SetText(rex::SettingLayer::kTitle, "1080"));
  };
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  CHECK(ui.IsHeadless());
  CHECK_FALSE(ui.HasWindow());
  CHECK_FALSE(ui.GetNativeWindow());
  int ran = 0;
  ui.PostTask([&ran] { ++ran; });
  CHECK(ran == 0);
  CHECK(app.Pump());
  CHECK(ran == 1);
  CHECK(ui.GetVideoMode().width == 1920);
  CHECK(ui.GetVideoMode().height == 1080);
  app.Shutdown();
}

namespace {

std::vector<std::string> g_platform_boxes;

void RecordPlatformBox(rex::MessageType, std::string_view message) {
  g_platform_boxes.emplace_back(message);
}

struct PlatformBoxScope {
  PlatformBoxScope() {
    g_platform_boxes.clear();
    previous = rex::detail::SetMessageBoxForTest(&RecordPlatformBox);
  }
  ~PlatformBoxScope() { rex::detail::SetMessageBoxForTest(previous); }

  rex::detail::MessageBoxFunction previous;
};

}  // namespace

REX_TEST_CASE("message box falls back to the platform box when headless", "[ui]") {
  PlatformBoxScope boxes;
  UIApp app(false);
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(ui.IsHeadless());
  ui.ShowMessage(rex::MessageType::kError, "Title", "Body");
  CHECK(g_ui.boxes.empty());
  REQUIRE(g_platform_boxes.size() == 1);
  CHECK(g_platform_boxes[0] == "Title\n\nBody");
  rex::ui::ChoiceConfig choice;
  choice.title = "Title";
  choice.body = "Body";
  CHECK_FALSE(ui.ShowChoice(choice));
  CHECK(g_ui.boxes.empty());
  app.Shutdown();
}

REX_TEST_CASE("message box shows nothing when ui.driver is none", "[ui]") {
  PlatformBoxScope boxes;
  UIApp app(false);
  app.configure = [](rex::ui::IUISystem& ui) {
    CHECK(ui.GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
  };
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(ui.IsHeadless());
  ui.ShowMessage(rex::MessageType::kError, "Title", "Body");
  CHECK(g_ui.boxes.empty());
  CHECK(g_platform_boxes.empty());
  app.Shutdown();
}

REX_TEST_CASE("prompt cancels with no window", "[ui]") {
  UIApp app(false);
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  int calls = 0;
  bool canceled = false;
  ui.ShowPrompt({.title = "Prompt", .body = "Body"}, [&](const rex::ui::PromptResult& result) {
    ++calls;
    canceled = result.canceled;
  });
  app.Pump();
  CHECK(calls == 1);
  CHECK(canceled);
  app.Shutdown();
}

REX_TEST_CASE("window settings apply live", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(ui.HasWindow());
  CHECK(g_ui.fullscreen);
  const int before = g_ui.set_fullscreen_calls;
  REQUIRE(ui.GetSettings().fullscreen.SetText(rex::SettingLayer::kRuntime, "false"));
  app.Pump();
  CHECK(g_ui.set_fullscreen_calls == before + 1);
  CHECK_FALSE(g_ui.fullscreen);
  CHECK(g_ui.thread_of_last_call == std::this_thread::get_id());
  REQUIRE(ui.GetSettings().title.SetText(rex::SettingLayer::kRuntime, "Renamed"));
  app.Pump();
  CHECK(g_ui.title == "Renamed");
  app.Shutdown();
}

REX_TEST_CASE("the window opens at the window size when a resolution preset is set", "[ui]") {
  UIApp app;
  app.configure = [](rex::ui::IUISystem& ui) {
    CHECK(ui.GetSettings().resolution.SetText(rex::SettingLayer::kTitle, "1080p"));
    CHECK(ui.GetSettings().window_width.SetText(rex::SettingLayer::kTitle, "1600"));
    CHECK(ui.GetSettings().window_height.SetText(rex::SettingLayer::kTitle, "900"));
  };
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(ui.HasWindow());
  CHECK(g_ui.width == 1600);
  CHECK(g_ui.height == 900);
  CHECK(ui.GetVideoMode().width == 1920);
  CHECK(ui.GetVideoMode().height == 1080);
  app.Shutdown();
}

REX_TEST_CASE("a window size write resizes the window and a resolution preset write does not",
              "[ui]") {
  UIApp app;
  app.configure = [](rex::ui::IUISystem& ui) {
    CHECK(ui.GetSettings().resolution.SetText(rex::SettingLayer::kTitle, "1080p"));
    CHECK(ui.GetSettings().window_width.SetText(rex::SettingLayer::kTitle, "1600"));
    CHECK(ui.GetSettings().window_height.SetText(rex::SettingLayer::kTitle, "900"));
  };
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(ui.HasWindow());
  REQUIRE(ui.GetSettings().window_width.SetText(rex::SettingLayer::kRuntime, "1280"));
  REQUIRE(ui.GetSettings().window_height.SetText(rex::SettingLayer::kRuntime, "720"));
  app.Pump();
  CHECK(g_ui.width == 1280);
  CHECK(g_ui.height == 720);
  CHECK(ui.GetVideoMode().width == 1920);
  CHECK(ui.GetVideoMode().height == 1080);
  const int calls = g_ui.set_size_calls;
  REQUIRE(ui.GetSettings().resolution.SetText(rex::SettingLayer::kRuntime, "4k"));
  app.Pump();
  CHECK(g_ui.set_size_calls == calls);
  CHECK(g_ui.width == 1280);
  CHECK(g_ui.height == 720);
  CHECK(ui.GetVideoMode().width == 3840);
  CHECK(ui.GetVideoMode().height == 2160);
  app.Shutdown();
}

REX_TEST_CASE("ApplyWindowSize sizes the window from the window size after a user resize", "[ui]") {
  UIApp app;
  app.configure = [](rex::ui::IUISystem& ui) {
    CHECK(ui.GetSettings().resolution.SetText(rex::SettingLayer::kTitle, "1080p"));
    CHECK(ui.GetSettings().window_width.SetText(rex::SettingLayer::kTitle, "1600"));
    CHECK(ui.GetSettings().window_height.SetText(rex::SettingLayer::kTitle, "900"));
  };
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(ui.HasWindow());
  rex::test_ui::DeliverResize(1000, 600);
  app.Pump();
  const int calls = g_ui.set_size_calls;
  ui.ApplyWindowSize();
  app.Pump();
  CHECK(g_ui.set_size_calls == calls + 1);
  CHECK(g_ui.width == 1600);
  CHECK(g_ui.height == 900);
  ui.ApplyWindowSize();
  app.Pump();
  CHECK(g_ui.set_size_calls == calls + 2);
  app.Shutdown();
}

REX_TEST_CASE("ApplyWindowSize does nothing without a window", "[ui]") {
  UIApp app(false);
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE_FALSE(ui.HasWindow());
  ui.ApplyWindowSize();
  app.Pump();
  CHECK(g_ui.set_size_calls == 0);
  app.Shutdown();
}

REX_TEST_CASE("events reach input and listeners", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  CountingListener listener;
  auto listener_guard = ui.AddEventListener(listener);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kA);
  app.Pump();
  CHECK(app.GetInput().IsKeyDown(rex::VirtualKey::kA));
  CHECK(listener.key_downs == 1);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kA);
  app.Pump();
  CHECK_FALSE(app.GetInput().IsKeyDown(rex::VirtualKey::kA));
  listener_guard.Reset();
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kB);
  app.Pump();
  CHECK(listener.key_downs == 1);
  app.Shutdown();
}

REX_TEST_CASE("dropping the guard unsubscribes the event listener", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  CountingListener listener;
  { auto listener_guard = app.GetUI().AddEventListener(listener); }
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kA);
  app.Pump();
  CHECK(listener.key_downs == 0);
  app.Shutdown();
}

REX_TEST_CASE("a wheel turn keeps its fraction for listeners and truncates for input", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  CountingListener listener;
  auto listener_guard = ui.AddEventListener(listener);
  rex::test_ui::DeliverWheelTurn(60.0f / 120.0f);
  app.Pump();
  CHECK(app.GetInput().TakeWheel() == 0);
  rex::test_ui::DeliverWheelTurn(1.0f);
  app.Pump();
  CHECK(app.GetInput().TakeWheel() == 1);
  rex::test_ui::DeliverWheelTurn(-60.0f / 120.0f);
  app.Pump();
  CHECK(app.GetInput().TakeWheel() == 0);
  rex::test_ui::DeliverWheelTurn(239.0f / 120.0f);
  app.Pump();
  CHECK(app.GetInput().TakeWheel() == 1);
  rex::test_ui::DeliverWheelTurn(-239.0f / 120.0f);
  app.Pump();
  CHECK(app.GetInput().TakeWheel() == -1);
  listener_guard.Reset();
  REQUIRE(listener.wheel_turns.size() == 5);
  CHECK(listener.wheel_turns[0] == 0.5f);
  CHECK(listener.wheel_turns[1] == 1.0f);
  CHECK(listener.wheel_turns[2] == -0.5f);
  CHECK(listener.wheel_turns[3] == 239.0f / 120.0f);
  CHECK(listener.wheel_turns[4] == -239.0f / 120.0f);
  app.Shutdown();
}

REX_TEST_CASE("a lost focus releases keys", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kC);
  app.Pump();
  REQUIRE(app.GetInput().IsKeyDown(rex::VirtualKey::kC));
  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK_FALSE(app.GetUI().IsFocused());
  CHECK_FALSE(app.GetInput().IsKeyDown(rex::VirtualKey::kC));
  rex::test_ui::DeliverFocus(true);
  app.Pump();
  CHECK(app.GetUI().IsFocused());
  app.Shutdown();
}

REX_TEST_CASE("the window state is current when listeners see an event", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  ui.ShowPrompt({.title = "Title", .body = "Body"}, [](const rex::ui::PromptResult&) {});
  struct StateListener final : rex::ui::IUIEventListener {
    void OnUIEvent(const rex::ui::UIEvent& event) override {
      if (event.GetType() == rex::ui::UIEvent::Type::kFocus) {
        focused_in_event = ui->IsFocused();
      } else if (event.GetType() == rex::ui::UIEvent::Type::kResize) {
        ui->DrawOverlays(*renderer);
        display_width = ui->GetImGuiIO().DisplaySize.x;
      }
    }
    void OnInputEvent(rex::InputEvent&) override {}
    rex::ui::IUISystem* ui = nullptr;
    NullRenderer* renderer = nullptr;
    bool focused_in_event = true;
    rex::f32 display_width = 0.0f;
  } listener;
  listener.ui = &ui;
  listener.renderer = &renderer;
  auto guard = ui.AddEventListener(listener);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK_FALSE(listener.focused_in_event);
  rex::test_ui::DeliverFocus(true);
  app.Pump();
  CHECK(listener.focused_in_event);

  rex::test_ui::DeliverResize(800, 450);
  app.Pump();
  CHECK(listener.display_width == 800.0f);
  app.Shutdown();
}

REX_TEST_CASE("a post from another thread wakes the driver", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  const int before = g_ui.wake_calls;
  std::atomic<bool> posted{false};
  std::thread poster([&] { ui.PostTask([&posted] { posted = true; }); });
  poster.join();
  CHECK(g_ui.wake_calls > before);
  app.Pump();
  CHECK(posted.load());
  app.Shutdown();
}

REX_TEST_CASE("a locked pointer mode reports motion", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  app.GetInput().SetPointerMode(rex::PointerMode::kLocked);
  app.Pump();
  CHECK(g_ui.pointer_mode == rex::PointerMode::kLocked);
  DeliverMotion(100, 100, 5.0f, -3.0f);
  app.Pump();
  const rex::PointerDelta motion = app.GetInput().TakeMotion();
  CHECK(motion.dx == 5.0f);
  CHECK(motion.dy == -3.0f);
  app.GetInput().SetPointerMode(rex::PointerMode::kFree);
  app.Pump();
  CHECK(g_ui.pointer_mode == rex::PointerMode::kFree);
  app.Shutdown();
}

REX_TEST_CASE("an overlay with keyboard focus hides keys from the title", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  CountingListener listener;
  auto listener_guard = ui.AddEventListener(listener);
  TextBoxDialog dialog;
  auto dialog_guard = ui.AddDialog(dialog);
  NullRenderer renderer;
  for (int i = 0; i < 3; ++i) {
    ui.DrawOverlays(renderer);
    app.Pump();
  }
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kA);
  app.Pump();
  CHECK(listener.key_downs == 0);
  CHECK_FALSE(app.GetInput().IsKeyDown(rex::VirtualKey::kA));
  dialog_guard.Reset();
  ui.DrawOverlays(renderer);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kB);
  app.Pump();
  CHECK(listener.key_downs == 1);
  CHECK(app.GetInput().IsKeyDown(rex::VirtualKey::kB));
  listener_guard.Reset();
  app.Shutdown();
}

REX_TEST_CASE("an added dialog that wants exclusive input holds the input block", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  CHECK_FALSE(ui.IsExclusiveInputActive());
  ExclusiveDialog dialog;
  auto guard = ui.AddDialog(dialog);
  CHECK(ui.IsExclusiveInputActive());
  guard.Reset();
  CHECK_FALSE(ui.IsExclusiveInputActive());
  app.Shutdown();
}

REX_TEST_CASE("an added dialog releases the input block when it stops wanting exclusive input",
              "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  ExclusiveDialog dialog;
  auto guard = ui.AddDialog(dialog);
  REQUIRE(ui.IsExclusiveInputActive());
  dialog.wants = false;
  NullRenderer renderer;
  ui.DrawOverlays(renderer);
  CHECK_FALSE(ui.IsExclusiveInputActive());
  guard.Reset();
  app.Shutdown();
}

REX_TEST_CASE("a dropped dialog guard removes the dialog", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  TextBoxDialog dialog;
  {
    auto dialog_guard = ui.AddDialog(dialog);
    CHECK(ui.HasDialogs());
  }
  CHECK_FALSE(ui.HasDialogs());
  app.Shutdown();
}

REX_TEST_CASE("an old dialog guard does not remove a newer dialog at the same address", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  static_assert(sizeof(ClosingDialog) <= 256 && sizeof(TextBoxDialog) <= 256);
  alignas(std::max_align_t) unsigned char storage[256];
  int closed = 0;
  int destroyed = 0;
  auto* first = new (storage) ClosingDialog(closed, destroyed);
  rex::ScopeGuard old_guard = ui.AddDialog(*first);
  NullRenderer renderer;
  ui.DrawOverlays(renderer);
  REQUIRE_FALSE(ui.HasDialogs());
  first->~ClosingDialog();
  auto* second = new (storage) TextBoxDialog();
  REQUIRE(static_cast<void*>(second) == static_cast<void*>(first));
  rex::ScopeGuard new_guard = ui.AddDialog(*second);
  old_guard.Reset();
  CHECK(ui.HasDialogs());
  new_guard.Reset();
  CHECK_FALSE(ui.HasDialogs());
  second->~TextBoxDialog();
  app.Shutdown();
}

REX_TEST_CASE("a host-owned dialog is destroyed when it closes", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  int closed = 0;
  int destroyed = 0;
  ui.AddDialog(std::make_unique<ClosingDialog>(closed, destroyed));
  CHECK(ui.HasDialogs());
  NullRenderer renderer;
  for (int i = 0; i < 5 && ui.HasDialogs(); ++i) {
    ui.DrawOverlays(renderer);
    app.Pump();
  }
  CHECK_FALSE(ui.HasDialogs());
  CHECK(closed == 1);
  CHECK(destroyed == 1);
  app.Shutdown();
}

REX_TEST_CASE("a posted function that throws is logged and later work runs", "[ui]") {
  UIApp app(false);
  REQUIRE(app.Start());
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  bool later = false;
  app.GetUI().PostTask([] { throw std::runtime_error("pending function failed"); });
  app.GetUI().PostTask([&later] { later = true; });
  app.Pump();
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(0, messages);
  CHECK(std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
    return message.text.find("posted work failed, pending function failed") != std::string::npos;
  }));
  CHECK(later);
  app.Shutdown();
}

REX_TEST_CASE("a post to the UI thread from a worker returns while the UI thread is busy", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::IUIThread* ui = REX_INTERFACE(rex::IUIThread);
  REQUIRE(ui != nullptr);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  context.SetUI(ui);
  std::atomic<bool> ran{false};
  std::atomic<bool> returned{false};
  std::thread worker([&] {
    context.PostToUIThread([&ran] { ran = true; });
    returned = true;
  });
  worker.join();
  CHECK(returned.load());
  CHECK_FALSE(ran.load());
  app.Pump();
  CHECK(ran.load());
  context.SetUI(nullptr);
  app.Shutdown();
}

REX_TEST_CASE("RunSynchronous from a worker after Shutdown does not run and does not wait",
              "[ui]") {
  UIApp app(false);
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  app.Shutdown();
  bool ran = false;
  bool accepted = true;
  std::thread worker([&] { accepted = ui.RunSynchronous([&ran] { ran = true; }); });
  worker.join();
  CHECK_FALSE(accepted);
  CHECK_FALSE(ran);
}

REX_TEST_CASE("the preferred locales are empty without a window", "[ui]") {
  UIApp app(false);
  REQUIRE(app.Start());
  g_ui.locales = {{"ja", "JP"}};
  CHECK(app.GetUI().GetPreferredLocales().empty());
  app.Shutdown();
}

REX_TEST_CASE("a message from a worker thread returns without the UI thread running", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  std::thread worker([&] { ui.ShowMessage(rex::MessageType::kInfo, "Title", "Body"); });
  worker.join();
  CHECK(g_ui.boxes.size() == 1);
  app.Shutdown();
}

REX_TEST_CASE("a message from a worker thread without a window returns", "[ui]") {
  UIApp app(false);
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  std::thread worker([&] { ui.ShowMessage(rex::MessageType::kInfo, "Title", "Body"); });
  worker.join();
  CHECK(g_ui.boxes.empty());
  app.Shutdown();
}

REX_TEST_CASE("a prompt on an open window completes cancelled when the prompts are cancelled",
              "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  int calls = 0;
  bool canceled = false;
  ui.ShowPrompt({.title = "Prompt", .body = "Body"}, [&](const rex::ui::PromptResult& result) {
    ++calls;
    canceled = result.canceled;
  });
  Frames(app, ui, renderer, 3);
  CHECK(ui.HasDialogs());
  CHECK(calls == 0);
  ui.CancelPrompts();
  CHECK(calls == 1);
  CHECK(canceled);
  app.Shutdown();
}

REX_TEST_CASE("a prompt pending at Shutdown completes cancelled", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  int calls = 0;
  bool canceled = false;
  ui.ShowPrompt({.title = "Prompt", .body = "Body"}, [&](const rex::ui::PromptResult& result) {
    ++calls;
    canceled = result.canceled;
  });
  Frames(app, ui, renderer, 3);
  app.Shutdown();
  CHECK(calls == 1);
  CHECK(canceled);
}

REX_TEST_CASE("a text prompt returns the accepted text", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  int calls = 0;
  rex::ui::PromptResult answer;
  ui.ShowPrompt({.title = "Name", .text_input = true, .default_text = "abc"},
                [&](rex::ui::PromptResult result) {
                  ++calls;
                  answer = std::move(result);
                });
  Frames(app, ui, renderer, 4);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kReturn);
  app.Pump();
  Frames(app, ui, renderer, 2);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kReturn);
  app.Pump();
  Frames(app, ui, renderer, 2);
  REQUIRE(calls == 1);
  CHECK_FALSE(answer.canceled);
  CHECK(answer.button == 0);
  CHECK(answer.text == "abc");
  app.Shutdown();
}

REX_TEST_CASE("the pad answers a prompt that hides it from the title", "[ui][prompt]") {
  using rex::test_input::Buttons;
  using rex::test_input::g_fake;
  UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {rex::test_input::MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  rex::ui::IUISystem& ui = app.GetUI();
  rex::hid::IInputSystem& input = app.GetInput();
  NullRenderer renderer;
  int calls = 0;
  rex::ui::PromptResult answer;
  ui.ShowPrompt({.title = "Pick",
                 .buttons = {"First", "Second", "Third"},
                 .default_button = 1,
                 .cancelable = true},
                [&](rex::ui::PromptResult result) {
                  ++calls;
                  answer = std::move(result);
                });
  // A is held as the prompt opens: no answer.
  Frames(app, ui, renderer, 4);
  CHECK(calls == 0);
  CHECK(input.GetState(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(0);
  Frames(app, ui, renderer, 2);
  g_fake[0].states[1] = Buttons(rex::hid::kPadDPadRight);
  Frames(app, ui, renderer, 2);
  g_fake[0].states[1] = Buttons(0);
  Frames(app, ui, renderer, 2);
  CHECK(calls == 0);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  g_fake[0].presses[1] = rex::hid::kPadA;
  Frames(app, ui, renderer, 2);
  REQUIRE(calls == 1);
  CHECK_FALSE(answer.canceled);
  CHECK(answer.button == 2);
  CHECK_FALSE(ui.HasDialogs());
  CHECK_FALSE(ui.IsExclusiveInputActive());
  // The press that answered is not one the title sees, while it is held or after.
  CHECK(input.GetState(0)->state.buttons == 0);
  CHECK(*input.TakePadPresses(0) == 0);
  g_fake[0].states[1] = Buttons(0);
  CHECK(input.GetState(0)->state.buttons == 0);
  CHECK(*input.TakePadPresses(0) == 0);
  app.Shutdown();
}

REX_TEST_CASE("a stick held as a prompt closes does not reach the title", "[ui][prompt]") {
  using rex::test_input::Buttons;
  using rex::test_input::g_fake;
  UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {rex::test_input::MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  rex::ui::IUISystem& ui = app.GetUI();
  rex::hid::IInputSystem& input = app.GetInput();
  NullRenderer renderer;
  int calls = 0;
  ui.ShowPrompt({.title = "Pick", .buttons = {"First", "Second"}},
                [&](const rex::ui::PromptResult&) { ++calls; });
  Frames(app, ui, renderer, 2);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  g_fake[0].states[1].thumb_ly = -32000;
  Frames(app, ui, renderer, 2);
  REQUIRE(calls == 1);
  CHECK(input.GetState(0)->state.thumb_ly == 0);
  CHECK_FALSE(input.GetKeystroke(0, rex::hid::KeystrokeSource::kPad).has_value());
  g_fake[0].states[1] = Buttons(0);
  CHECK(input.GetState(0)->state.thumb_ly == 0);
  g_fake[0].states[1].thumb_ly = -32000;
  CHECK(input.GetState(0)->state.thumb_ly == -32000);
  app.Shutdown();
}

REX_TEST_CASE("a button held as its pad connects or the focus returns answers no prompt",
              "[ui][prompt]") {
  using rex::test_input::Buttons;
  using rex::test_input::g_fake;
  UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {rex::test_input::MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  int calls = 0;
  ui.ShowPrompt({.title = "Pick", .buttons = {"First", "Second"}},
                [&](const rex::ui::PromptResult&) { ++calls; });
  Frames(app, ui, renderer, 2);

  // A second pad, with A down.
  g_fake[0].states[2] = Buttons(rex::hid::kPadA);
  g_fake[0].devices.push_back(rex::test_input::MakePad(2, 1));
  ++g_fake[0].revision;
  Frames(app, ui, renderer, 3);
  CHECK(calls == 0);
  g_fake[0].states[2] = Buttons(0);
  Frames(app, ui, renderer, 2);
  CHECK(calls == 0);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  Frames(app, ui, renderer, 2);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  Frames(app, ui, renderer, 2);
  rex::test_ui::DeliverFocus(true);
  app.Pump();
  Frames(app, ui, renderer, 3);
  CHECK(calls == 0);

  g_fake[0].states[1] = Buttons(0);
  Frames(app, ui, renderer, 2);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  Frames(app, ui, renderer, 2);
  CHECK(calls == 1);
  app.Shutdown();
}

REX_TEST_CASE("a title polling its pad does not block a prompt", "[ui][prompt]") {
  using rex::test_input::Buttons;
  using rex::test_input::g_fake;
  UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {rex::test_input::MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  // As SDL's driver, whose read of a pad goes through the UI thread.
  g_fake[0].on_pump = [] { (void)g_fake[0].context->RunOnUIThread([] {}); };
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  int calls = 0;
  ui.ShowPrompt({.title = "Pick", .buttons = {"First", "Second"}},
                [&](const rex::ui::PromptResult&) { ++calls; });
  std::atomic<bool> stop{false};
  std::atomic<bool> stopped{false};
  std::atomic<int> reads{0};
  std::thread title([&] {
    while (!stop) {
      (void)app.GetInput().GetState(0);
      ++reads;
    }
    stopped = true;
  });
  for (int i = 0; i < 100 || reads < 10; ++i) {
    Frames(app, ui, renderer, 1);
  }
  stop = true;
  while (!stopped) {
    app.Pump();  // The last read waits for this thread.
  }
  title.join();
  CHECK(calls == 0);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  Frames(app, ui, renderer, 3);
  CHECK(calls == 1);
  g_fake[0].on_pump = nullptr;
  app.Shutdown();
}

REX_TEST_CASE("Esc cancels a cancelable prompt and leaves another open", "[ui][prompt]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  for (const bool cancelable : {false, true}) {
    int calls = 0;
    bool canceled = false;
    ui.ShowPrompt({.title = "Pick", .buttons = {"A", "B"}, .cancelable = cancelable},
                  [&](const rex::ui::PromptResult& result) {
                    ++calls;
                    canceled = result.canceled;
                  });
    Frames(app, ui, renderer, 4);
    rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kEscape);
    app.Pump();
    Frames(app, ui, renderer, 2);
    rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kEscape);
    app.Pump();
    Frames(app, ui, renderer, 2);
    CHECK(calls == (cancelable ? 1 : 0));
    CHECK(ui.HasDialogs() == !cancelable);
    ui.CancelPrompts();
    CHECK(calls == 1);
    CHECK(canceled);
  }
  app.Shutdown();
}

REX_TEST_CASE("a text prompt asks the window for typed characters", "[ui][prompt]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  ui.ShowPrompt({.title = "Pick"}, [](const rex::ui::PromptResult&) {});
  Frames(app, ui, renderer, 3);
  CHECK_FALSE(g_ui.text_input);
  ui.CancelPrompts();
  ui.ShowPrompt({.title = "Name", .text_input = true}, [](const rex::ui::PromptResult&) {});
  Frames(app, ui, renderer, 3);
  CHECK(g_ui.text_input);
  ui.CancelPrompts();
  CHECK_FALSE(g_ui.text_input);
  app.Shutdown();
}

REX_TEST_CASE("with no ImGui context current the window opens, takes input and closes",
              "[ui][imgui]") {
  RunWithCallerContext(nullptr);
}

REX_TEST_CASE("with another ImGui context current the window leaves it current", "[ui][imgui]") {
  ImGuiContext* caller = ImGui::CreateContext();
  RunWithCallerContext(caller);
  ImGui::DestroyContext(caller);
}

namespace {

/** What the fonts were while a dialog drew. */
struct FontsSeen {
  ImFont* overlay = nullptr;
  ImFont* menu = nullptr;
  ImFont* resized = nullptr;
  ImFont* after = nullptr;
  float overlay_size = 0.0f;
  float menu_size = 0.0f;
  float overlay_narrow = 0.0f;
  float overlay_wide = 0.0f;
  float menu_narrow = 0.0f;
  float menu_wide = 0.0f;
};

class FontDialog final : public rex::ui::DialogBase {
 public:
  explicit FontDialog(FontsSeen& seen) : seen_(seen) {}

  bool Draw(ImGuiIO&) override {
    seen_.overlay = ImGui::GetFont();
    seen_.overlay_size = ImGui::GetFontSize();
    seen_.overlay_narrow = ImGui::CalcTextSize("iiii").x;
    seen_.overlay_wide = ImGui::CalcTextSize("WWWW").x;
    {
      const rex::ui::MenuFontScope menu_font;
      seen_.menu = ImGui::GetFont();
      seen_.menu_size = ImGui::GetFontSize();
      ImGui::PushFont(nullptr, 40.0f);
      seen_.resized = ImGui::GetFont();
      seen_.menu_narrow = ImGui::CalcTextSize("iiii").x;
      seen_.menu_wide = ImGui::CalcTextSize("WWWW").x;
      ImGui::PopFont();
    }
    seen_.after = ImGui::GetFont();
    return true;
  }

 private:
  FontsSeen& seen_;
};

}  // namespace

REX_TEST_CASE("the menu font is proportional and the overlays keep the fixed-width default",
              "[ui][imgui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  FontsSeen seen;
  FontDialog dialog(seen);
  {
    const auto added = ui.AddDialog(dialog);
    Frames(app, ui, renderer, 2);
  }
  REQUIRE(seen.menu);
  CHECK(seen.menu != seen.overlay);
  CHECK(seen.resized == seen.menu);
  CHECK(seen.after == seen.overlay);
  CHECK(seen.menu_size == seen.overlay_size);
  CHECK(seen.overlay_narrow == seen.overlay_wide);
  CHECK(seen.menu_narrow > 0.0f);
  CHECK(seen.menu_wide > 2.0f * seen.menu_narrow);
  app.Shutdown();
}

namespace {

class OneAchievement final : public rex::IAchievementRegistry {
 public:
  std::vector<rex::Achievement> GetAchievements() override { return {}; }
  rex::Result<std::vector<std::byte>> GetAchievementIcon(rex::u32) override {
    return rex::Err<std::vector<std::byte>>(rex::ErrorCategory::kNotFound, "no icon");
  }
  rex::ScopeGuard OnAchievementUnlocked(
      rex::MoveOnlyFunction<void(const rex::Achievement&)> fn) override {
    unlock = std::move(fn);
    return {};
  }

  rex::MoveOnlyFunction<void(const rex::Achievement&)> unlock;
};

/** Reads the size the menu font was last selected at, 0 before a dialog has selected it. */
class MenuFontProbe final : public rex::ui::DialogBase {
 public:
  bool Draw(ImGuiIO&) override {
    const ImFont* font = rex::ui::FindMenuFont();
    size = font && font->LastBaked ? font->LastBaked->Size : 0.0f;
    return true;
  }

  float size = 0.0f;
};

}  // namespace

REX_TEST_CASE("the achievement toast draws in the menu font", "[ui][imgui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  OneAchievement achievements;
  REQUIRE(app.GetUIControl()->AttachTitle({}, achievements));
  REQUIRE(achievements.unlock);
  MenuFontProbe probe;
  {
    const auto added = ui.AddDialog(probe);
    Frames(app, ui, renderer, 2);
    CHECK(probe.size == 0.0f);
    rex::Achievement first;
    first.label = "First";
    first.gamerscore = 10;
    achievements.unlock(first);
    Frames(app, ui, renderer, 2);
    CHECK(probe.size == 13.0f);
  }
  app.GetUIControl()->DetachTitle();
  app.Shutdown();
}

REX_TEST_CASE("Shutdown joins a worker that waits on the UI thread with a dialog open", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  ui.ShowPrompt({.title = "Prompt", .body = "Body"}, [](const rex::ui::PromptResult&) {});
  Frames(app, ui, renderer, 3);
  REQUIRE(ui.HasDialogs());
  std::atomic<bool> running{true};
  std::atomic<bool> entered{false};
  std::atomic<bool> finished{false};
  std::thread worker([&] {
    NullRenderer worker_renderer;
    while (running.load()) {
      entered = true;
      ui.DrawOverlays(worker_renderer);
    }
    finished = true;
  });
  while (!entered.load()) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  app.on_release = [&] {
    running = false;
    while (!finished.load() && app.GetUIControl()->ServePosts(std::chrono::milliseconds(2))) {}
    worker.join();
  };
  app.Shutdown();
  CHECK_FALSE(worker.joinable());
}

REX_TEST_CASE("DrawOverlays returns while a title unloads and builds frames again after", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  ui.ShowPrompt({.title = "Prompt", .body = "Body"}, [](const rex::ui::PromptResult&) {});
  Frames(app, ui, renderer, 3);
  REQUIRE(ui.HasDialogs());
  app.GetUIControl()->SetTitleStopping(true);
  std::atomic<bool> finished{false};
  std::thread worker([&] {
    NullRenderer worker_renderer;
    ui.DrawOverlays(worker_renderer);
    finished = true;
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const bool returned = finished.load();
  while (!finished.load() && app.GetUIControl()->ServePosts(std::chrono::milliseconds(2))) {}
  worker.join();
  CHECK(returned);

  app.GetUIControl()->SetTitleStopping(false);
  struct CountingRenderer final : rex::IOverlayRenderer {
    void RenderOverlays(ImDrawData& draw_data) override {
      ++frames;
      inner.RenderOverlays(draw_data);
    }
    NullRenderer inner;
    int frames = 0;
  } counting;
  ui.DrawOverlays(counting);
  CHECK(counting.frames == 1);
  app.Shutdown();
}

REX_TEST_CASE("SetTitleStopping wakes a waiting DrawOverlays and runs no other post", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  NullRenderer renderer;
  ui.ShowPrompt({.title = "Prompt", .body = "Body"}, [](const rex::ui::PromptResult&) {});
  Frames(app, ui, renderer, 3);
  REQUIRE(ui.HasDialogs());
  bool unrelated_ran = false;
  ui.PostTask([&] { unrelated_ran = true; });
  std::atomic<bool> finished{false};
  std::atomic<int> frames{0};
  std::thread worker([&] {
    struct CountingRenderer final : rex::IOverlayRenderer {
      void RenderOverlays(ImDrawData&) override { ++frames; }
      std::atomic<int> frames{0};
    } counting;
    ui.DrawOverlays(counting);
    frames = counting.frames.load();
    finished = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  REQUIRE_FALSE(finished.load());
  app.GetUIControl()->SetTitleStopping(true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const bool returned = finished.load();
  CHECK_FALSE(unrelated_ran);
  while (!finished.load() && app.GetUIControl()->ServePosts(std::chrono::milliseconds(2))) {}
  worker.join();
  CHECK(returned);
  CHECK(frames == 0);
  app.GetUIControl()->SetTitleStopping(false);
  CHECK_FALSE(unrelated_ran);
  CHECK(app.GetUIControl()->ServePosts(std::chrono::milliseconds(0)));
  CHECK(unrelated_ran);
  app.Shutdown();
}

REX_TEST_CASE("a worker in RunSynchronous runs its work on the UI thread while Shutdown waits",
              "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  const std::thread::id ui_thread = std::this_thread::get_id();
  std::atomic<bool> entered{false};
  std::atomic<bool> finished{false};
  std::atomic<bool> ran{false};
  std::thread::id ran_on;
  bool accepted = false;
  std::thread worker([&] {
    entered = true;
    accepted = ui.RunSynchronous([&] {
      ran_on = std::this_thread::get_id();
      ran = true;
    });
    finished = true;
  });
  while (!entered.load()) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  app.on_release = [&] {
    while (!finished.load() && app.GetUIControl()->ServePosts(std::chrono::milliseconds(2))) {}
    worker.join();
  };
  app.Shutdown();
  CHECK(accepted);
  CHECK(ran.load());
  CHECK(ran_on == ui_thread);
}

REX_TEST_CASE("RunSynchronous after the UI system stopped returns without running", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  app.Shutdown();
  bool ran = false;
  CHECK_FALSE(ui.RunSynchronous([&] { ran = true; }));
  CHECK_FALSE(ran);
  std::thread other([&] { CHECK_FALSE(ui.RunSynchronous([&] { ran = true; })); });
  other.join();
  CHECK_FALSE(ran);
}

REX_TEST_CASE("the UI starts without an input system and shows bindings as text", "[ui][bind]") {
  UIApp app;
  app.without_input = true;
  REQUIRE(app.Start());
  auto found = REX_SETTINGS().Find("ui.bind.console");
  REQUIRE(found);
  CHECK((*found)->GetText().empty());
  REQUIRE(REX_SETTINGS().SetText("ui.bind.console", "Ctrl+K"));
  CHECK((*found)->GetText() == "Ctrl+K");
  CHECK(app.Pump());
  app.Shutdown();
}

namespace {
std::atomic<int> g_change_violations{0};
void CountChangeViolation(rex::platform::LockRank, rex::platform::LockRank) {
  ++g_change_violations;
}
}  // namespace

REX_TEST_CASE("RunSynchronous inside a setting change function returns without running", "[ui]") {
  UIApp app;
  REQUIRE(app.Start());
  rex::ui::IUISystem& ui = app.GetUI();
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 since = sink.GetLatestSequence();
  g_change_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountChangeViolation);
  bool armed = false;
  bool ran = false;
  bool accepted = true;
  {
    auto watch = ui.GetSettings().title.Bind([&](const std::string&) {
      if (armed) {
        accepted = ui.RunSynchronous([&] { ran = true; });
      }
    });
    armed = true;
    REQUIRE(ui.GetSettings().title.Set("refused inside a change call"));
  }
  rex::platform::SetLockOrderHandler(previous);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> lines;
  sink.CopySince(since, lines);
  int errors = 0;
  for (const auto& line : lines) {
    errors += line.level == rex::log::Level::kError &&
              line.text.find("setting change function") != std::string::npos;
  }
  CHECK(errors == 1);
  CHECK_FALSE(accepted);
  CHECK_FALSE(ran);
#ifndef REXGLUE_LOCK_RANK_CHECKS
  CHECK(g_change_violations == 0);
#else
  CHECK(g_change_violations == 1);
#endif
  CHECK(ui.RunSynchronous([&] { ran = true; }));
  CHECK(ran);
}

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

/** An app on the SDL driver's offscreen video driver, whose loop SDL cannot wake. */
struct OffscreenLoop {
  OffscreenLoop() {
    app.sdl_video_driver = "offscreen";
    app.configure = [this](rex::ui::IUISystem& system) {
      ui = &system;
      REQUIRE(
          system.GetSettings().cursor_timeout.SetText(rex::SettingLayer::kTitle, "0").has_value());
    };
    REQUIRE(app.Start().has_value());
    control = app.GetUIControl();
    REQUIRE(control != nullptr);
    for (int frame = 0; frame < 3; ++frame) {
      REQUIRE(control->RunFrame(0));
    }
  }

  UIApp app;
  rex::ui::IUISystem* ui = nullptr;
  rex::ui::IUIControl* control = nullptr;
};

/** The value that the given part of them is below, 0.5 for the median. */
Clock::duration Quantile(std::vector<Clock::duration> values, double part) {
  std::ranges::sort(values);
  return values[static_cast<size_t>(part * static_cast<double>(values.size() - 1))];
}

long long Microseconds(Clock::duration value) {
  return std::chrono::duration_cast<std::chrono::microseconds>(value).count();
}

/** Under ctest's 60 s, so that a run whose posts never arrive fails with its checks. */
constexpr auto kPostsLimit = 30s;

/**
 * Serves the loop on the way out until the posting threads have ended, so that leaving a test early
 * does not leave a join waiting on RunSynchronous. Declared after the threads, to run before they
 * are joined.
 */
struct ServeUntilPosted {
  ~ServeUntilPosted() {
    while (posting.load() > 0 && control.ServePosts(1ms)) {}
    // What the threads posted last refers to the test's locals.
    control.ServePosts(0ms);
  }

  rex::ui::IUIControl& control;
  const std::atomic<int>& posting;
};

}  // namespace

REX_TEST_CASE("a driver that cannot be woken is never waited on", "[ui][system]") {
  UIApp app;
  rex::ui::IUISystem* ui = nullptr;
  app.configure = [&](rex::ui::IUISystem& system) { ui = &system; };
  g_ui.can_wake = false;
  REQUIRE(app.Start().has_value());
  rex::ui::IUIControl* control = app.GetUIControl();
  REQUIRE(control->RunFrame(0));
  g_ui.longest_wait = 0;
  g_ui.wake_calls = 0;

  std::atomic<bool> posted{false};
  std::jthread poster([&] {
    std::this_thread::sleep_for(20ms);
    ui->PostTask([&] { posted = true; });
  });
  while (!posted) {
    REQUIRE(control->RunFrame(60000));
  }
  poster.join();
  CHECK(g_ui.gather_calls > 0);

  std::atomic<bool> delivered{false};
  std::jthread host([&] {
    std::this_thread::sleep_for(20ms);
    rex::test_ui::Deliver([&](rex::ui::IUIEventListener&) { delivered = true; });
  });
  while (!delivered) {
    REQUIRE(control->RunFrame(60000));
  }
  host.join();

  // A post made by the UI thread while it delivers an event runs in the same frame.
  bool from_event = false;
  rex::test_ui::Deliver(
      [&](rex::ui::IUIEventListener&) { ui->PostTask([&] { from_event = true; }); });
  REQUIRE(control->RunFrame(60000));
  CHECK(from_event);

  std::jthread ender([&] {
    std::this_thread::sleep_for(20ms);
    control->EndFrameLoop();
  });
  while (control->RunFrame(60000)) {}
  CHECK(g_ui.longest_wait == 0);
  CHECK(g_ui.wake_calls == 0);
}

// REXUI_SDL_OFFSCREEN_WAKE=0 fails this one: SDL then sleeps up to 1 ms before it sees a post.
REX_TEST_CASE("offscreen, a post to a waiting UI loop runs promptly", "[ui][system][sdl3]") {
  OffscreenLoop loop;
  if (!loop.ui->HasWindow()) {
    SKIP("no display is available");
  }
  constexpr int kPosts = 201;
  std::vector<Clock::duration> round_trips;
  std::atomic<bool> done{false};
  std::atomic<int> posting{1};
  std::jthread caller([&] {
    for (int i = 0; i < kPosts; ++i) {
      // Long enough for the loop to be waiting again.
      std::this_thread::sleep_for(200us);
      const Clock::time_point start = Clock::now();
      (void)loop.ui->RunSynchronous([] {});
      round_trips.push_back(Clock::now() - start);
    }
    loop.ui->PostTask([&] { done = true; });
    --posting;
  });
  {
    const ServeUntilPosted serve{*loop.control, posting};
    const Clock::time_point begun = Clock::now();
    while (!done && Clock::now() - begun < kPostsLimit) {
      REQUIRE(loop.control->RunFrame(1000));
    }
  }
  caller.join();
  REQUIRE(done);
  // The lower quartile: a loaded machine delays many wake ups, but not three of every four.
  const Clock::duration quartile = Quantile(round_trips, 0.25);
  WARN("round trip of a post, microseconds, lower quartile "
       << Microseconds(quartile) << ", median " << Microseconds(Quantile(round_trips, 0.5)));
  CHECK(quartile < 400us);
}

REX_TEST_CASE("offscreen, posts from the UI thread and nested loops run", "[ui][system][sdl3]") {
  OffscreenLoop loop;
  if (!loop.ui->HasWindow()) {
    SKIP("no display is available");
  }
  bool nested = false;
  bool inline_ran = false;
  loop.ui->PostTask([&] {
    loop.ui->PostTask([&] { nested = true; });
    (void)loop.ui->RunSynchronous([&] { inline_ran = true; });
  });
  REQUIRE(loop.control->RunFrame(0));
  CHECK(nested);
  CHECK(inline_ran);

  // A loop inside the loop, as a wait on the UI thread runs, takes another thread's post.
  std::atomic<bool> served{false};
  std::jthread poster([&] {
    std::this_thread::sleep_for(20ms);
    loop.ui->PostTask([&] { served = true; });
  });
  const Clock::time_point start = Clock::now();
  while (!served && Clock::now() - start < 5s) {
    REQUIRE(loop.control->ServePosts(10s));
  }
  CHECK(served);
  CHECK(Clock::now() - start < 5s);

  // A frame run from inside a posted function takes another thread's post too.
  std::atomic<bool> framed{false};
  bool seen_inside = false;
  std::jthread late([&] {
    std::this_thread::sleep_for(20ms);
    loop.ui->PostTask([&] { framed = true; });
  });
  loop.ui->PostTask([&] {
    const Clock::time_point begun = Clock::now();
    while (!framed && Clock::now() - begun < 5s && loop.control->RunFrame(1000)) {}
    seen_inside = framed;
  });
  REQUIRE(loop.control->RunFrame(0));
  CHECK(seen_inside);
  late.join();
  REQUIRE(loop.control->RunFrame(0));
}

REX_TEST_CASE("offscreen, an SDL event ends the wait of the UI loop", "[ui][system][sdl3]") {
  OffscreenLoop loop;
  if (!loop.ui->HasWindow()) {
    SKIP("no display is available");
  }
  const Uint32 type = SDL_RegisterEvents(1);
  REQUIRE(type != 0);
  std::vector<Clock::duration> latencies;
  for (int i = 0; i < 21; ++i) {
    Clock::time_point pushed;
    std::jthread host([&] {
      std::this_thread::sleep_for(5ms);
      SDL_Event event{};
      event.type = type;
      pushed = Clock::now();
      SDL_PushEvent(&event);
    });
    REQUIRE(loop.control->RunFrame(2000));
    const Clock::time_point seen = Clock::now();
    host.join();
    latencies.push_back(seen - pushed);
  }
  const Clock::duration median = Quantile(latencies, 0.5);
  WARN("median time to see an SDL event, microseconds: " << Microseconds(median));
  CHECK(median < 100ms);
}

REX_TEST_CASE("offscreen, the idle UI loop waits out its time", "[ui][system][sdl3]") {
  OffscreenLoop loop;
  if (!loop.ui->HasWindow()) {
    SKIP("no display is available");
  }
#if !REX_PLATFORM_WIN32
  const auto cpu_time = [] {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return std::chrono::seconds(now.tv_sec) + std::chrono::nanoseconds(now.tv_nsec);
  };
  const auto cpu_before = cpu_time();
#endif
  int frames = 0;
  const Clock::time_point start = Clock::now();
  while (Clock::now() - start < 1s) {
    REQUIRE(loop.control->RunFrame(1000));
    ++frames;
  }
  CHECK(frames < 5);
#if !REX_PLATFORM_WIN32
  const auto cpu = std::chrono::duration_cast<std::chrono::milliseconds>(cpu_time() - cpu_before);
  WARN("CPU time of 1 s idle, milliseconds: " << cpu.count());
  CHECK(cpu < 250ms);
#endif
}

REX_TEST_CASE("offscreen, many threads posting to the UI loop all get run", "[ui][system][sdl3]") {
  OffscreenLoop loop;
  if (!loop.ui->HasWindow()) {
    SKIP("no display is available");
  }
  constexpr int kThreads = 8;
  constexpr int kCalls = 500;
  std::atomic<int> ran{0};
  std::atomic<int> finished{0};
  std::atomic<int> posting{kThreads};
  std::vector<std::jthread> posters;
  posters.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    posters.emplace_back([&, t] {
      for (int i = 0; i < kCalls; ++i) {
        if (i % 2 == 0) {
          (void)loop.ui->RunSynchronous([&] { ++ran; });
        } else {
          loop.ui->PostTask([&] { ++ran; });
        }
        if ((i + t) % 16 == 0) {
          std::this_thread::sleep_for(50us);
        }
      }
      loop.ui->PostTask([&] { ++finished; });
      --posting;
    });
  }
  {
    const ServeUntilPosted serve{*loop.control, posting};
    const Clock::time_point start = Clock::now();
    while (finished < kThreads && Clock::now() - start < kPostsLimit) {
      REQUIRE(loop.control->RunFrame(1000));
    }
  }
  CHECK(finished == kThreads);
  CHECK(ran == kThreads * kCalls);
}
