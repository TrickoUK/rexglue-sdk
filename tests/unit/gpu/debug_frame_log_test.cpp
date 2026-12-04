/**
 * @file        tests/unit/gpu/debug_frame_log_test.cpp
 * @brief       LOCAL DEBUG TOOL (not for upstream): FRAMELOG v2 field formatting.
 */

#include "rex_test.h"

#include <array>
#include <cstring>
#include <memory>
#include <string>

#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/debug_frame_log.h"

namespace {

using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;
namespace xenos = rex::xenos;
namespace frame_log = rex::gpu::frame_log;

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

void WriteTextureFetch(RegisterFile& regs, u32 index, const xenos::TextureFetch& tf) {
  std::memcpy(&regs.values[std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0) +
                           6 * index],
              &tf, sizeof(tf));
}

bool Has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

}  // namespace

REX_TEST_CASE("FRAMELOG v2 draw fields cover depth format, A2C, blend, bins and VS textures",
              "[gpu][framelog]") {
  auto regs = std::make_unique<RegisterFile>();
  reg::RB_DEPTH_INFO depth{};
  depth.depth_format = xenos::DepthRenderTargetFormat::kD24FS8;
  Write(*regs, depth);
  reg::RB_COLORCONTROL cc{};
  cc.alpha_to_mask_enable = 1;
  cc.alpha_to_mask_offset0 = 3;
  cc.alpha_to_mask_offset1 = 1;
  cc.alpha_to_mask_offset2 = 0;
  cc.alpha_to_mask_offset3 = 2;
  cc.alpha_test_enable = 1;
  cc.alpha_func = xenos::CompareFunction::kGreaterEqual;
  Write(*regs, cc);
  reg::RB_COLOR_INFO ci0{};
  ci0.color_exp_bias = -5;
  (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[0]] = ci0.value;
  reg::RB_BLENDCONTROL off{};
  off.color_srcblend = xenos::BlendFactor::kOne;
  off.color_destblend = xenos::BlendFactor::kZero;
  off.alpha_srcblend = xenos::BlendFactor::kOne;
  off.alpha_destblend = xenos::BlendFactor::kZero;
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = off.value;
  reg::RB_BLENDCONTROL alpha = off;
  alpha.color_srcblend = xenos::BlendFactor::kSrcAlpha;
  alpha.color_destblend = xenos::BlendFactor::kOneMinusSrcAlpha;
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[1]] = alpha.value;

  xenos::TextureFetch tf{};
  tf.type = xenos::FetchConstantType::kTexture;
  tf.base_address = 0x0C937;
  tf.dimension = xenos::DataDimension::k2DOrStacked;
  tf.stacked = 1;
  tf.size_2d.width = 255;
  tf.size_2d.height = 127;
  tf.size_2d.stack_depth = 3;
  tf.exp_adjust = -2;
  tf.tiled = 1;
  WriteTextureFetch(*regs, 17, tf);

  const std::array<u32, 1> vs_fetch = {17};
  frame_log::DrawV2Extras extras;
  extras.bin_mask = 0x3;
  extras.bin_select = 0x2;
  extras.predicated = true;
  extras.memexport_vs = true;
  extras.rt_mask = 0x3;
  extras.vs_fetch_constants = vs_fetch;
  const std::string s = frame_log::FormatDrawV2(*regs, extras);
  INFO(s);
  CHECK(s.starts_with(" v2 zf=kD24FS8 cc=a2c1o3102 at=6"));
  CHECK(Has(s, " rt0x=eb-5:bloff"));
  CHECK(Has(s, " rt1x=eb0:blc"));
  CHECK_FALSE(Has(s, " rt2x="));
  CHECK(Has(s, " pred=1 bin=0000000000000003/0000000000000002 mx=v"));
  CHECK(Has(s, " vt17=0C937000:"));
  CHECK(Has(s, ":256x128T:stk"));
  CHECK(Has(s, " tx17=d4:xa-2:"));
}

REX_TEST_CASE("FRAMELOG v2 draw fields with nothing bound", "[gpu][framelog]") {
  auto regs = std::make_unique<RegisterFile>();
  const std::string s = frame_log::FormatDrawV2(*regs, {});
  CHECK(s == " v2 zf=kD24S8 cc=a2c0 at=- pred=0 bin=FFFFFFFFFFFFFFFF/FFFFFFFFFFFFFFFF mx=-");
}

REX_TEST_CASE("FRAMELOG v2 resolve fields give the vertex rect, window offset and final rect",
              "[gpu][framelog]") {
  auto regs = std::make_unique<RegisterFile>();
  reg::PA_SC_WINDOW_OFFSET win{};
  win.window_x_offset = 0;
  win.window_y_offset = 256;
  Write(*regs, win);
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.vtx_window_offset_enable = 1;
  Write(*regs, mode);
  reg::PA_SC_WINDOW_SCISSOR_BR wbr{};
  wbr.br_x = 1280;
  wbr.br_y = 720;
  Write(*regs, wbr);
  reg::PA_SC_SCREEN_SCISSOR_BR sbr{};
  sbr.br_x = 8192;
  sbr.br_y = 8192;
  Write(*regs, sbr);
  reg::RB_SURFACE_INFO si{};
  si.surface_pitch = 1280;
  si.msaa_samples = xenos::MSAASamples::k4X;
  Write(*regs, si);
  reg::RB_COPY_CONTROL cc{};
  cc.copy_src_select = 4;  // depth
  Write(*regs, cc);
  reg::RB_COPY_DEST_INFO di{};
  di.copy_dest_exp_bias = -1;
  di.copy_dest_array = 1;
  di.copy_dest_layer = 2;
  Write(*regs, di);

  // Endian 0 in the (zero) fetch constant: the floats are used as stored.
  const std::array<f32, 6> verts = {0.0f, 0.0f, 1280.0f, 0.0f, 1280.0f, 250.0f};
  const std::string s = frame_log::FormatResolveV2(*regs, verts.data(), false);
  INFO(s);
  CHECK(Has(s, " vrect=0,0-1280,250 win=0,256:1 sc=0,256-1280,976 rect=0,256-1280,512 "));
  CHECK(Has(s, " msaa=4 sample=0 depth=1 zf=kD24S8 srceb=0 exp=-1 "));
  CHECK(Has(s, " arr=1 layer=2 pred=0"));

  const std::string unreadable = frame_log::FormatResolveV2(*regs, nullptr, true);
  CHECK(Has(unreadable, " vrect=? "));
  CHECK(Has(unreadable, " rect=? "));
  CHECK(Has(unreadable, " pred=1"));
}
