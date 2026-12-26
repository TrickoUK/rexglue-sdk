/**
 * @file        tests/unit/app/menu_look_test.cpp
 * @brief       The launch menu, its Game management page and the screens around the game, drawn
 *              without a window: at every size and state no text leaves the screen, crosses the
 *              panel's edge or covers another text (prompts: tests/unit/ui/prompt_dialog_test.cpp).
 *              With REX_MENU_PICTURES=<folder> each one is
 *              also written there as a picture (.ppm), to look at.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>

#include <rex/launch_menu.h>
#include <rex/ui/menu_font.h>
#include <rex/ui/menu_style.h>

#include "app/boot_screens.h"
#include "app/launch_menu_dialog.h"
#include "ui/menu_input.h"
#include "ui/prompt.h"
#include "ui/roboto_medium.h"

namespace {

using rex::app::LaunchMenuDialog;
using rex::app::SaveSetsPage;
using rex::launch::LaunchMenuState;
using rex::launch::LaunchRow;
using rex::launch::MenuKey;
namespace colors = rex::ui::menu_colors;

constexpr const char* kLongName = "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW";

/** Writes ImGui's triangles as a picture, one sample a pixel. */
void WritePicture(const ImDrawData& data, const std::string& path) {
  const auto width = static_cast<int>(data.DisplaySize.x);
  const auto height = static_cast<int>(data.DisplaySize.y);
  std::vector<float> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 3, 0.0f);
  for (const ImDrawList* list : data.CmdLists) {
    for (const ImDrawCmd& command : list->CmdBuffer) {
      ImTextureData* texture = command.TexRef._TexData;
      if (!texture) {
        continue;
      }
      for (unsigned at = 0; at + 2 < command.ElemCount; at += 3) {
        std::array<const ImDrawVert*, 3> v{};
        for (unsigned i = 0; i < 3; ++i) {
          v[i] = &list->VtxBuffer[static_cast<int>(
              command.VtxOffset + list->IdxBuffer[static_cast<int>(command.IdxOffset + at + i)])];
        }
        const auto edge = [](const ImVec2& a, const ImVec2& b, float x, float y) {
          return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
        };
        float area = edge(v[0]->pos, v[1]->pos, v[2]->pos.x, v[2]->pos.y);
        if (area == 0.0f) {
          continue;
        }
        if (area < 0.0f) {
          std::swap(v[1], v[2]);
          area = -area;
        }
        // A pixel centre on an edge two triangles share belongs to one of them.
        const auto top_left = [](const ImVec2& a, const ImVec2& b) {
          return (a.y == b.y && b.x > a.x) || b.y < a.y;
        };
        const auto [x0, x1] = std::minmax({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x});
        const auto [y0, y1] = std::minmax({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y});
        const int left = static_cast<int>(std::floor(std::max({x0, command.ClipRect.x, 0.0f})));
        const int top = static_cast<int>(std::floor(std::max({y0, command.ClipRect.y, 0.0f})));
        const int right =
            std::min(width, static_cast<int>(std::ceil(std::min(x1, command.ClipRect.z))));
        const int bottom =
            std::min(height, static_cast<int>(std::ceil(std::min(y1, command.ClipRect.w))));
        for (int y = top; y < bottom; ++y) {
          for (int x = left; x < right; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float py = static_cast<float>(y) + 0.5f;
            std::array<float, 3> part{};
            bool inside = true;
            for (size_t i = 0; i < 3; ++i) {
              const ImVec2& a = v[(i + 1) % 3]->pos;
              const ImVec2& b = v[(i + 2) % 3]->pos;
              part[i] = edge(a, b, px, py) / area;
              inside = inside && (part[i] > 0.0f || (part[i] == 0.0f && top_left(a, b)));
            }
            if (!inside) {
              continue;
            }
            std::array<float, 4> color{};
            ImVec2 uv(0.0f, 0.0f);
            for (size_t i = 0; i < 3; ++i) {
              for (size_t c = 0; c < 4; ++c) {
                color[c] += part[i] * static_cast<float>((v[i]->col >> (8 * c)) & 0xFF) / 255.0f;
              }
              uv.x += part[i] * v[i]->uv.x;
              uv.y += part[i] * v[i]->uv.y;
            }
            // Bilinear, the atlas's alpha only: these screens draw no pictures.
            const float u = uv.x * static_cast<float>(texture->Width) - 0.5f;
            const float w = uv.y * static_cast<float>(texture->Height) - 0.5f;
            const float fu = u - std::floor(u);
            const float fw = w - std::floor(w);
            float alpha = 0.0f;
            for (int j = 0; j < 2; ++j) {
              for (int i = 0; i < 2; ++i) {
                const auto* texel = static_cast<const unsigned char*>(texture->GetPixelsAt(
                    std::clamp(static_cast<int>(std::floor(u)) + i, 0, texture->Width - 1),
                    std::clamp(static_cast<int>(std::floor(w)) + j, 0, texture->Height - 1)));
                alpha += (i ? fu : 1.0f - fu) * (j ? fw : 1.0f - fw) *
                         static_cast<float>(texel[texture->BytesPerPixel - 1]) / 255.0f;
              }
            }
            alpha *= color[3];
            float* out = &pixels[(static_cast<size_t>(y) * static_cast<size_t>(width) +
                                  static_cast<size_t>(x)) * 3];
            for (size_t c = 0; c < 3; ++c) {
              out[c] += (color[c] - out[c]) * alpha;
            }
          }
        }
      }
    }
  }
  std::string bytes;
  bytes.reserve(pixels.size());
  for (const float value : pixels) {
    bytes.push_back(static_cast<char>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f)));
  }
  std::ofstream file(path, std::ios::binary);
  file << "P6\n" << width << " " << height << "\n255\n" << bytes;
}

/** The menus' ImGui context, with their font, at a display size. */
class Screen {
 public:
  explicit Screen(ImVec2 size) : context_(ImGui::CreateContext()) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.BackendFlags |=
        ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
    io.DisplaySize = size;
    io.DeltaTime = 1.0f / 60.0f;
    const auto font = rex::ui::GetRobotoMediumCompressed();
    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;
    rex::ui::kMenuFontName.copy(config.Name, sizeof(config.Name) - 1);
    io.Fonts->AddFontFromMemoryCompressedTTF(const_cast<rex::u8*>(font.data()),
                                             static_cast<int>(font.size()), 20.0f, &config);
  }
  ~Screen() {
    rex::ui::g_drawn_menu_text = nullptr;
    for (ImTextureData* texture : ImGui::GetPlatformIO().Textures) {
      texture->SetStatus(ImTextureStatus_Destroyed);
    }
    ImGui::DestroyContext(context_);
  }
  Screen(const Screen&) = delete;
  Screen& operator=(const Screen&) = delete;

  /** Draws two frames and gives the second one's menu texts; writes the picture when asked. */
  std::vector<rex::ui::DrawnMenuText> Draw(const std::string& name,
                                           const std::function<void()>& draw) {
    std::vector<rex::ui::DrawnMenuText> texts;
    for (int frame = 0; frame < 2; ++frame) {
      texts.clear();
      ImGui::NewFrame();
      rex::ui::g_drawn_menu_text = &texts;
      draw();
      rex::ui::g_drawn_menu_text = nullptr;
      ImGui::Render();
      for (ImTextureData* texture : ImGui::GetPlatformIO().Textures) {
        if (texture->Status != ImTextureStatus_Destroyed) {
          texture->SetTexID(1);
          texture->SetStatus(ImTextureStatus_OK);
        }
      }
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing sets the environment meanwhile
    if (const char* folder = std::getenv("REX_MENU_PICTURES")) {
      const ImVec2 size = ImGui::GetIO().DisplaySize;
      WritePicture(*ImGui::GetDrawData(),
                   std::format("{}/{}-{}x{}.ppm", folder, name, static_cast<int>(size.x),
                               static_cast<int>(size.y)));
    }
    return texts;
  }

 private:
  ImGuiContext* context_;
};

/** What is wrong with where the texts are; empty when nothing is. */
std::string Faults(const std::vector<rex::ui::DrawnMenuText>& texts, ImVec2 size, float panel) {
  std::string faults;
  const auto inside = [](float value, float low, float high) {
    return value > low && value < high;
  };
  for (size_t i = 0; i < texts.size(); ++i) {
    const auto& a = texts[i];
    if (a.low.x < 0.0f || a.low.y < 0.0f || a.high.x > size.x || a.high.y > size.y) {
      faults += std::format("off the screen: '{}'\n", a.text);
    }
    if (inside(panel, a.low.x, a.high.x)) {
      faults += std::format("over the panel's edge: '{}'\n", a.text);
    }
    for (size_t j = i + 1; j < texts.size(); ++j) {
      const auto& b = texts[j];
      // The empty rows above and below a font's letters may touch.
      const float slack = std::min(a.high.y - a.low.y, b.high.y - b.low.y) * 0.2f;
      if (a.layer == b.layer && a.low.x < b.high.x - 1.0f && b.low.x < a.high.x - 1.0f &&
          a.low.y < b.high.y - slack && b.low.y < a.high.y - slack) {
        faults += std::format("'{}' covers '{}'\n", a.text, b.text);
      }
    }
  }
  return faults;
}

bool Shows(const std::vector<rex::ui::DrawnMenuText>& texts, std::string_view text) {
  return std::any_of(texts.begin(), texts.end(),
                     [&](const auto& drawn) { return drawn.text.find(text) != std::string::npos; });
}

float PanelEdge(ImVec2 size) {
  const float unit = std::min(std::max(size.y / 720.0f, 0.5f), size.x / 960.0f);
  return std::clamp(size.x / unit * 0.3125f, 300.0f, 400.0f) * unit;
}

constexpr std::array<ImVec2, 7> kSizes = {ImVec2(2560, 1080), ImVec2(640, 480),
                                          ImVec2(1280, 720), ImVec2(1920, 1080), ImVec2(3840, 2160),
                                          ImVec2(1280, 800), ImVec2(1024, 768)};

LaunchRow Row(std::string label, std::string group, std::vector<std::string> labels, int value,
              std::string note = {}) {
  LaunchRow row;
  row.id = label;
  row.label = std::move(label);
  row.group = std::move(group);
  row.help = "What this row does, in the two or three lines that an option's help usually takes "
             "in the panel beside the list.";
  row.notes.assign(labels.size(), note);
  row.labels = std::move(labels);
  row.current = value;
  row.base = value;
  return row;
}

/** 14 rows of the list, in every state, and two tick boxes beside Play. */
std::vector<LaunchRow> ManyRows() {
  std::vector<LaunchRow> rows;
  rows.push_back(Row("Save set", "Game", {"Main save", "Test level save"}, 0, "active"));
  rows.push_back(Row("Game management", "Game", {"Open"}, 0));
  rows.back().page = "game_management";
  rows.push_back(Row("Resolution scale", "Graphics", {"1x", "1.25x", "1.5x", "2x"}, 2, "default"));
  rows.push_back(Row("Frame rate", "Graphics", {"30 fps", "60 fps"}, 1));
  rows.back().restart = true;
  rows.push_back(Row("Dynamic resolution", "Graphics", {"Off", "On"}, 0));
  rows.push_back(Row("Anisotropic filtering", "Graphics", {"Game's own", "4x", "8x", "16x"}, 3));
  rows.back().locked = "set on the command line, so the menu cannot change it for this start";
  rows.push_back(Row("Vertical sync", "Graphics", {"On", "Off"}, 0));
  rows.back().locked = "set by the title";
  rows.push_back(Row("Sharpening", "Graphics", {"Low", "High"}, -1));
  rows.back().custom = "Custom (0.3333333333333333333333)";
  rows.push_back(
      Row(std::format("A label {}", kLongName), "Sound", {kLongName, "B"}, 0, kLongName));
  rows.push_back(Row("Volume", "Sound", {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"}, 5));
  rows.push_back(Row("Only with 30 fps", "Controls", {"Off", "On"}, 1));
  rows.back().needs_option = "Frame rate";
  rows.back().needs_value = "30 fps";
  rows.push_back(Row("Vibration", "Controls", {"Off", "On"}, 1));
  rows.push_back(Row("Player's language", "Controls", {"English", "German"}, 0));
  rows.push_back(Row("Show at start", "This menu", {"On", "Off"}, 0));
  rows.push_back(Row("Skip the videos", "Play", {"On", "Off"}, 0));
  rows.back().beside_play = true;
  rows.push_back(Row("Show the frame rate", "Play", {"On", "Off"}, 1));
  rows.back().beside_play = true;
  return rows;
}

rex::app::LaunchMenuContent Content(std::string title, std::string player, std::string set) {
  return {.title = std::move(title),
          .info = {{"Version", "1.0.0-local+0123456789abcdef.renderer.0123456789abcdef.sdk"},
                   {"Title update", "2"},
                   {"Add-ons", "3 packs"}},
          .player = [player = std::move(player), set = std::move(set)](std::string_view) {
            return rex::app::LaunchMenuPlayer{.name = player, .set = set};
          },
          .waiting = [] { return size_t{2}; }};
}

/** Save sets in memory, with the longest texts where the page allows them. */
class Sets final : public rex::app::ISaveSetsModel {
 public:
  explicit Sets(int count) {
    for (int i = 0; i < count; ++i) {
      rex::saves::SetInfo set;
      set.id = std::format("s{}", i);
      set.name = i == 0 ? "Main save" : i == 2 ? std::string(kLongName) : std::format("Save {}", i);
      set.player_name = i == 2 ? "WWWWWWWWWWWWWWW" : "Night Rider";
      set.active = i == 0;
      set.last_played = i == 1 ? "" : "2026-12-18 15:30:12";
      set.source_note = i == 2 ? "Imported from Xbox 360 on 18 Dec 2026, from two packages" : "";
      sets.push_back(set);
    }
  }
  std::vector<rex::saves::SetInfo> List() override { return sets; }
  std::string CheckName(std::string_view, std::string_view) override { return name_refusal; }
  std::string UniqueName(std::string_view base) override { return std::string(base); }
  std::string CheckCanAdd() override { return {}; }
  std::string CheckPlayerNameChange(std::string_view) override {
    return "This set has been played: its saves belong to its player name, so it cannot change.";
  }
  std::string DefaultPlayerName() override { return "Night Rider"; }
  std::string Details(std::string_view) override {
    return "Size 1.2 MB. Created 18 Dec 2026 15:30.";
  }
  rex::Result<std::string> Create(std::string_view, std::string_view) override {
    return std::string("s0");
  }
  rex::Result<std::string> Duplicate(std::string_view, std::string_view) override {
    return std::string("s0");
  }
  rex::Result<void> Rename(std::string_view, std::string_view) override { return rex::Ok(); }
  rex::Result<void> SetPlayerName(std::string_view, std::string_view) override { return rex::Ok(); }
  rex::Result<void> Delete(std::string_view, std::string_view) override { return rex::Ok(); }
  rex::app::SaveSetsImport Waiting() override { return waiting; }
  std::string DefaultImportName() override { return "Xbox save 18 Dec 2026"; }
  rex::Result<rex::saves::ImportIntoSetsResult> ImportNew(std::string_view,
                                                          std::string_view) override {
    return Imported();
  }
  rex::Result<rex::saves::ImportIntoSetsResult> ImportActive() override { return Imported(); }

  static rex::Result<rex::saves::ImportIntoSetsResult> Imported() {
    rex::saves::ImportIntoSetsResult result;
    result.message = std::format("Nothing was imported. The package {} could not be read: it ends "
                                 "before its last block, so it was left where it is.",
                                 kLongName);
    return result;
  }

  std::vector<rex::saves::SetInfo> sets;
  std::string name_refusal;
  rex::app::SaveSetsImport waiting;
};

/** Draws a menu with `page` (or none) at a size and checks its texts. */
std::vector<rex::ui::DrawnMenuText> CheckMenu(const std::string& name, ImVec2 size,
                                              LaunchMenuState& state,
                                              rex::app::LaunchMenuContent content,
                                              std::unique_ptr<SaveSetsPage>& page) {
  Screen screen(size);
  LaunchMenuDialog dialog(state, std::move(content), page);
  auto texts = screen.Draw(name, [&] { CHECK(dialog.Draw(ImGui::GetIO())); });
  INFO(name << " at " << size.x << "x" << size.y);
  CHECK(Faults(texts, size, PanelEdge(size)) == "");
  CHECK_FALSE(texts.empty());
  return texts;
}

/** Status lines of the renderer while it lives. */
struct StatusLines {
  StatusLines() {
    auto& menu = rex::launch::GetLaunchMenu();
    menu.SetStatusLine("look-shaders", [this] {
      return rex::launch::LaunchStatus{on ? "Compiling shaders  1234 of 4407" : "", 0.28f};
    });
    menu.SetStatusLine("look-long", [this] {
      return rex::launch::LaunchStatus{on ? std::format("Reading {}", kLongName) : "", -1.0f};
    });
  }
  ~StatusLines() {
    auto& menu = rex::launch::GetLaunchMenu();
    menu.SetStatusLine("look-shaders", [] { return rex::launch::LaunchStatus{}; });
    menu.SetStatusLine("look-long", [] { return rex::launch::LaunchStatus{}; });
  }
  bool on = true;
};

/** Gives the accent its default back when it ends. */
struct AccentRestore {
  ~AccentRestore() { (void)rex::launch::GetLaunchMenu().GetSettings().accent.Reset(); }
};

}  // namespace

REX_TEST_CASE("menu look: the main menu fits with every row focused", "[app][menu_look]") {
  std::unique_ptr<SaveSetsPage> page;
  const StatusLines status;
  for (const ImVec2 size : kSizes) {
    LaunchMenuState state(ManyRows(), 30, rex::ui::MenuNow());
    auto texts = CheckMenu("menu-play", size, state,
                           Content("Split/Second", "Night Rider", "Main save"), page);
    CHECK(Shows(texts, "Starting in"));
    CHECK(Shows(texts, "Night Rider"));
    CHECK(Shows(texts, "Compiling shaders"));
    CHECK(Shows(texts, "Skip the videos"));
    for (int i = 0; i < 14; ++i) {
      state.Press(MenuKey::kUp, 0.0);
      const LaunchRow& row = state.GetRows()[static_cast<size_t>(state.GetFocus())];
      texts = CheckMenu(std::format("menu-row{}", state.GetFocus()), size, state,
                        Content("Split/Second", "Night Rider", "Main save"), page);
      // The focused row is in view, and what is said of it.
      CHECK(std::count_if(texts.begin(), texts.end(), [&](const auto& text) {
              return text.text.substr(0, 7) == row.label.substr(0, 7);
            }) >= 2);
      CHECK(Shows(texts, "Locked:") == !row.locked.empty());
      CHECK_FALSE(Shows(texts, "Starting in"));
    }
    CHECK(state.GetFocus() == 0);
  }
}

REX_TEST_CASE("menu look: long names, no store, defaults and a box beside Play",
              "[app][menu_look]") {
  std::unique_ptr<SaveSetsPage> page;
  const std::string long_title = "Transformers: War for Cybertron Special Collector's Edition";
  for (const ImVec2 size : kSizes) {
    LaunchMenuState state(ManyRows(), 0, 0.0);
    state.Press(MenuKey::kRight, 0.0);
    REQUIRE(state.IsBesidePlayFocused());
    state.Press(MenuKey::kAccept, 0.0);
    CheckMenu("menu-long", size, state, Content(long_title, "WWWWWWWWWWWWWWW", kLongName), page);
    state.Press(MenuKey::kDefaults, 0.0);
    auto texts = CheckMenu("menu-defaults", size, state, Content("Blur", "", ""), page);
    CHECK(Shows(texts, "Save sets unavailable"));
    CHECK(Shows(texts, "Press Y again"));
  }
}

REX_TEST_CASE("menu look: the Game management page fits in every view", "[app][menu_look]") {
  for (const ImVec2 size : kSizes) {
    LaunchMenuState state(ManyRows(), 0, 0.0);
    const auto content = [] { return Content("Split/Second", "Night Rider", "Main save"); };
    for (const int count : {1, 3, 20}) {
      Sets model(count);
      model.waiting.lines.assign(25, std::format("{}  (1.2 MB)", kLongName));
      model.waiting.ignored = 3;
      model.waiting.partial = true;
      auto page = std::make_unique<SaveSetsPage>(model, "s1");
      const auto check = [&](const std::string& name) {
        return CheckMenu(std::format("page{}-{}", count, name), size, state, content(), page);
      };
      auto texts = check("list");
      CHECK(Shows(texts, "ACTIVE"));
      page->Press(MenuKey::kAccept);
      REQUIRE(page->GetView() == SaveSetsPage::View::kActions);
      texts = check("actions");
      CHECK(Shows(texts, "This set has been played"));
      page->Press(MenuKey::kDown);  // Rename
      page->Press(MenuKey::kAccept);
      REQUIRE(page->GetView() == SaveSetsPage::View::kKeyboard);
      page->Type(kLongName);
      model.name_refusal = std::format("There is a save set named {} already.", kLongName);
      page->Press(MenuKey::kStart);
      texts = check("keyboard");
      CHECK(Shows(texts, "There is a save set"));
      page->Press(MenuKey::kBack);
      model.name_refusal.clear();
      REQUIRE(page->GetView() == SaveSetsPage::View::kList);
      for (int i = 0; i < page->GetItemCount() && !page->IsImportFocused(); ++i) {
        page->Press(MenuKey::kDown);
        if (count == 20 && i == count / 2) {
          const std::string focused = page->GetSets()[static_cast<size_t>(page->GetFocus())].name;
          CHECK(Shows(check("middle"), focused.substr(0, 7)));
        }
      }
      REQUIRE(page->IsImportFocused());
      texts = check("import-row");
      CHECK(Shows(texts, "2 saves waiting"));
      page->Press(MenuKey::kAccept);
      REQUIRE(page->GetView() == SaveSetsPage::View::kImport);
      texts = check("import");
      CHECK(Shows(texts, "more"));
      CHECK(Shows(texts, "keeps progress in its profile"));
      page->Press(MenuKey::kDown);  // Into the active set
      page->Press(MenuKey::kAccept);
      texts = check("import-failed");
      CHECK(Shows(texts, "Nothing was imported."));
    }
  }
}

REX_TEST_CASE("menu look: a menu without rows, and the check itself", "[app][menu_look]") {
  std::unique_ptr<SaveSetsPage> page;
  const ImVec2 size(1280, 720);
  LaunchMenuState state({}, 0, 0.0);
  const auto texts = CheckMenu("menu-empty", size, state, Content("Blur", "User", "Main"), page);
  CHECK(Shows(texts, "Play"));
  Screen screen(size);
  const auto faults = [&](float x, float width) {
    return Faults(screen.Draw("broken",
                              [&] {
                                rex::ui::MenuPainter paint(ImGui::GetBackgroundDrawList(), 1.0f);
                                paint.Text(x, 100.0f, 20.0f, colors::kText, "one text");
                                paint.Text(x + width, 100.0f, 20.0f, colors::kText, "another");
                              }),
                  size, 400.0f);
  };
  CHECK(faults(500.0f, 200.0f) == "");
  CHECK(faults(500.0f, 20.0f).find("covers") != std::string::npos);
  CHECK(faults(1250.0f, 200.0f).find("off the screen: 'another'") != std::string::npos);
  CHECK(faults(-20.0f, 200.0f).find("off the screen: 'one text'") != std::string::npos);
  CHECK(faults(380.0f, 200.0f).find("over the panel's edge") != std::string::npos);
}

REX_TEST_CASE("menu look: the accent colour can always be read", "[app][menu_look]") {
  using rex::ui::Contrast;
  CHECK(rex::ui::ParseMenuColor("#FF7A30") == IM_COL32(255, 122, 48, 255));
  CHECK(rex::ui::ParseMenuColor("#ff7a30") == IM_COL32(255, 122, 48, 255));
  for (const char* wrong : {"", "FF7A30", "#FF7A3", "#FF7A3G", "#FF7A3000", "orange"}) {
    CHECK_FALSE(rex::ui::ParseMenuColor(wrong).has_value());
    CHECK(rex::ui::MakeMenuStyle(wrong).accent == IM_COL32(255, 122, 48, 255));
  }
  for (const int red : {0, 51, 102, 153, 204, 255}) {
    for (const int green : {0, 51, 102, 153, 204, 255}) {
      for (const int blue : {0, 51, 102, 153, 204, 255}) {
        const auto style =
            rex::ui::MakeMenuStyle(std::format("#{:02X}{:02x}{:02X}", red, green, blue));
        INFO(red << " " << green << " " << blue);
        CHECK(Contrast(style.accent, style.on_accent) >= 4.0f);
        CHECK(Contrast(style.accent_text, colors::kFocus) >= 4.5f);
      }
    }
  }
  CHECK(Contrast(colors::kFaint, colors::kFocus) >= 3.0f);
  for (const ImU32 color : {colors::kText, colors::kDim, colors::kWarn, colors::kError}) {
    CHECK(Contrast(color, colors::kFocus) >= 4.5f);
  }
}

REX_TEST_CASE("menu look: light and dark accents, and the other screens", "[app][menu_look]") {
  auto& accent = rex::launch::GetLaunchMenu().GetSettings().accent;
  const AccentRestore restore;
  rex::launch::GetLaunchMenu().SetAccent("#102030");
  CHECK(rex::ui::GetMenuStyle().accent == IM_COL32(0x10, 0x20, 0x30, 255));
  const ImVec2 size(1280, 720);
  std::unique_ptr<SaveSetsPage> page;
  for (const char* color : {"#FF7A30", "#F5E663", "#1B2A6B"}) {
    REQUIRE(accent.Set(color));
    const std::string name(color + 1);
    LaunchMenuState state(ManyRows(), 0, 0.0);
    CheckMenu("accent-" + name, size, state, Content("Blur", "User", "Main save"), page);
    state.Press(MenuKey::kUp, 0.0);
    CheckMenu("accent-row-" + name, size, state, Content("Blur", "User", "Main save"), page);
    Screen screen(size);
    const auto check = [&](const std::string& what, const std::function<void()>& draw) {
      const auto texts = screen.Draw(what + "-" + name, draw);
      INFO(what);
      CHECK(texts.size() >= 3);
      CHECK(Faults(texts, size, -1.0f) == "");
    };
    using rex::app::InstallView;
    check("install", [] {
      rex::app::DrawInstallScreen({.what = "game files", .done = 3u << 30, .total = u64{7} << 30},
                                  "Split/Second", "/userdata/roms/game");
    });
    check("prepare", [] {
      rex::app::DrawInstallScreen(
          {.what = "Preparing the game", .done = 12, .total = 40, .preparing = true},
          "Split/Second", "/userdata/roms/game");
    });
    check("install-error", [] {
      rex::app::DrawInstallScreen({.error = "The game files were not found."}, "Split/Second",
                                  "/userdata/roms/ports/a long folder name/game");
    });
    check("game-files", [] {
      rex::app::GameFilesReport report;
      report.heading = "The title update is missing";
      report.lines = {"This game needs title update 2.", "Put it beside the game files."};
      report.detail = "default.xex: 0123456789abcdef, needs fedcba9876543210";
      rex::app::DrawGameFilesScreen(report, "Split/Second");
    });
    {
      rex::ui::PromptDialog prompt(
          {.title = "Save the game?", .body = "It takes 1 MB.", .buttons = {"Yes", "No"}},
          rex::ui::PromptDone([](rex::ui::PromptResult) {}));
      screen.Draw("prompt-" + name, [&] { CHECK(prompt.Draw(ImGui::GetIO())); });
    }
  }
}

// Not a check: draws the menu for tools/accent/accent.py, which picks a colour for a game. Each line
// of the file REX_MENU_PREVIEW names is "<picture name>|<title>|#RRGGBB".
REX_TEST_CASE("menu preview", "[.menu_preview]") {
  // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing sets the environment meanwhile
  const char* list = std::getenv("REX_MENU_PREVIEW");
  REQUIRE(list != nullptr);
  const AccentRestore restore;
  auto& accent = rex::launch::GetLaunchMenu().GetSettings().accent;
  std::vector<LaunchRow> rows;
  rows.push_back(Row("Save set", "Game", {"Main save", "New save"}, 0));
  rows.push_back(Row("Frame rate", "Graphics", {"30 fps", "60 fps"}, 1));
  rows.push_back(Row("Resolution scale", "Graphics", {"1x", "1.25x", "1.5x", "2x"}, 2));
  rows.push_back(Row("Dynamic resolution", "Graphics", {"Off", "On"}, 0));
  rows.push_back(Row("Vertical sync", "Graphics", {"Off", "On"}, 1));
  rows.push_back(Row("Show this menu at start", "This menu", {"Off", "On"}, 1));
  std::unique_ptr<SaveSetsPage> page;
  std::ifstream file(list);
  for (std::string line; std::getline(file, line);) {
    const size_t first = line.find('|');
    const size_t last = line.rfind('|');
    INFO(line);
    REQUIRE((first != std::string::npos && last > first));
    REQUIRE(accent.Set(line.substr(last + 1)));
    LaunchMenuState state(rows, 0, 0.0);
    auto content = Content(line.substr(first + 1, last - first - 1), "User", "Main save");
    content.info.resize(1);
    CheckMenu(line.substr(0, first), ImVec2(1280, 720), state, std::move(content), page);
  }
}
