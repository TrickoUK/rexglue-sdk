/**
 * @file        gpu/xenos/debug_frame_log.cpp
 * @brief       LOCAL DEBUG TOOL (not for upstream): FRAMELOG v2 field formatting.
 */

#include "gpu/xenos/debug_frame_log.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>

#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/host/fixed_point.h"

namespace rex::gpu::frame_log {

namespace {
u32 TextureDepth(const xenos::TextureFetch& tf) {
  switch (tf.dimension) {
    case xenos::DataDimension::k3D:
      return tf.size_3d.depth + 1;
    case xenos::DataDimension::kCube:
      return tf.size_2d.stack_depth + 1;
    case xenos::DataDimension::k2DOrStacked:
      return tf.stacked ? tf.size_2d.stack_depth + 1 : 1;
    default:
      return 1;
  }
}

const char* SignChar(xenos::TextureSign s) {
  // 0 unsigned, 1 signed, 2 unsigned biased, 3 gamma.
  static const char* kChars[] = {"u", "s", "b", "g"};
  return kChars[static_cast<u32>(s) & 3];
}

std::string Blend(u32 raw) {
  xenos::reg::RB_BLENDCONTROL b;
  b.value = raw;
  const bool off = b.color_srcblend == xenos::BlendFactor::kOne &&
                   b.color_destblend == xenos::BlendFactor::kZero &&
                   b.color_comb_fcn == xenos::BlendOp::kAdd &&
                   b.alpha_srcblend == xenos::BlendFactor::kOne &&
                   b.alpha_destblend == xenos::BlendFactor::kZero &&
                   b.alpha_comb_fcn == xenos::BlendOp::kAdd;
  if (off) return "off";
  return std::format("c{}.{}.{}a{}.{}.{}", static_cast<u32>(b.color_srcblend),
                     static_cast<u32>(b.color_destblend), static_cast<u32>(b.color_comb_fcn),
                     static_cast<u32>(b.alpha_srcblend), static_cast<u32>(b.alpha_destblend),
                     static_cast<u32>(b.alpha_comb_fcn));
}
}  // namespace

std::string FormatTextureShort(const xenos::TextureFetch& tf, bool v2) {
  u32 w = 0, h = 0;
  if (tf.dimension == xenos::DataDimension::k3D) {
    w = tf.size_3d.width + 1;
    h = tf.size_3d.height + 1;
  } else if (tf.dimension != xenos::DataDimension::k1D) {
    w = tf.size_2d.width + 1;
    h = tf.size_2d.height + 1;
  } else {
    w = tf.size_1d.width + 1;
    h = 1;
  }
  return std::format("{:08X}:{}:{}x{}{}{}{}", static_cast<u32>(tf.base_address) << 12,
                     xenos::FormatInfo::Get(tf.format)->name, w, h, tf.tiled ? "T" : "",
                     tf.dimension == xenos::DataDimension::k3D     ? ":3D"
                     : tf.dimension == xenos::DataDimension::kCube ? ":cube"
                                                                   : "",
                     v2 && tf.dimension == xenos::DataDimension::k2DOrStacked && tf.stacked
                         ? ":stk"
                         : "");
}

std::string FormatTextureDetail(const xenos::TextureFetch& tf) {
  return std::format("d{}:xa{}:sg{}{}{}{}:nf{}:p{}:m{}-{}{}", TextureDepth(tf),
                     static_cast<i32>(tf.exp_adjust), SignChar(tf.sign_x), SignChar(tf.sign_y),
                     SignChar(tf.sign_z), SignChar(tf.sign_w), static_cast<u32>(tf.num_format),
                     static_cast<u32>(tf.pitch) << 5, static_cast<u32>(tf.mip_min_level),
                     static_cast<u32>(tf.mip_max_level),
                     tf.dimension == xenos::DataDimension::k2DOrStacked && tf.stacked ? ":stk"
                                                                                      : "");
}

std::string FormatDrawV2(const xenos::RegisterFile& regs, const DrawV2Extras& extras) {
  auto depth_info = regs.Get<xenos::reg::RB_DEPTH_INFO>();
  auto cc = regs.Get<xenos::reg::RB_COLORCONTROL>();
  std::string out = std::format(
      " v2 zf={} cc=a2c{}", xenos::GetDepthRenderTargetFormatName(depth_info.depth_format),
      static_cast<u32>(cc.alpha_to_mask_enable));
  if (cc.alpha_to_mask_enable) {
    out += std::format("o{}{}{}{}", static_cast<u32>(cc.alpha_to_mask_offset0),
                       static_cast<u32>(cc.alpha_to_mask_offset1),
                       static_cast<u32>(cc.alpha_to_mask_offset2),
                       static_cast<u32>(cc.alpha_to_mask_offset3));
  }
  if (cc.alpha_test_enable) {
    out += std::format(" at={}", static_cast<u32>(cc.alpha_func));
  } else {
    out += " at=-";
  }
  for (u32 i = 0; i < 4; ++i) {
    if (!(extras.rt_mask & (1u << i))) continue;
    auto ci = regs.Get<xenos::reg::RB_COLOR_INFO>(xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[i]);
    const u32 blend =
        regs[std::to_underlying(xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[i])];
    out += std::format(" rt{}x=eb{}:bl{}", i, static_cast<i32>(ci.color_exp_bias), Blend(blend));
  }
  out += std::format(" pred={} bin={:016X}/{:016X} mx={}", extras.predicated ? 1 : 0,
                     extras.bin_mask, extras.bin_select,
                     extras.memexport_vs ? (extras.memexport_ps ? "vp" : "v")
                                         : (extras.memexport_ps ? "p" : "-"));
  for (u32 fc : extras.vs_fetch_constants) {
    out += std::format(" vt{}={}", fc, FormatTextureShort(regs.GetTextureFetch(fc), true));
  }
  for (u32 fc : extras.vs_fetch_constants) {
    out += std::format(" tx{}={}", fc, FormatTextureDetail(regs.GetTextureFetch(fc)));
  }
  for (u32 fc : extras.ps_fetch_constants) {
    out += std::format(" tx{}={}", fc, FormatTextureDetail(regs.GetTextureFetch(fc)));
  }
  return out;
}

std::string FormatResolveV2(const xenos::RegisterFile& regs, const f32* guest_vertices,
                            bool predicated) {
  auto cc = regs.Get<xenos::reg::RB_COPY_CONTROL>();
  auto di = regs.Get<xenos::reg::RB_COPY_DEST_INFO>();
  auto si = regs.Get<xenos::reg::RB_SURFACE_INFO>();
  auto depth_info = regs.Get<xenos::reg::RB_DEPTH_INFO>();
  auto win = regs.Get<xenos::reg::PA_SC_WINDOW_OFFSET>();
  const bool win_enabled = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable;
  const bool is_depth = cc.copy_src_select >= xenos::kMaxColorRenderTargets;
  draw_state::Scissor scissor;
  draw_state::GetScissor(regs, scissor, false);
  const i32 sl = static_cast<i32>(scissor.offset[0]), st = static_cast<i32>(scissor.offset[1]);
  const i32 sr = sl + static_cast<i32>(scissor.extent[0]);
  const i32 sb = st + static_cast<i32>(scissor.extent[1]);

  std::string vrect = "?", rect = "?";
  if (guest_vertices) {
    // Same math as draw_state::GetResolveInfo.
    const auto fetch = regs.GetVertexFetch(0);
    const f32 half_pixel =
        regs.Get<xenos::reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero ? 0.5f
                                                                                         : 0.0f;
    i32 v[6];
    for (u32 i = 0; i < 6; ++i) {
      v[i] = FloatToD3D11Fixed16p8(xenos::GPUSwap(guest_vertices[i], fetch.endian) + half_pixel);
    }
    i32 x0 = (std::min({v[0], v[2], v[4]}) + 127) >> 8;
    i32 y0 = (std::min({v[1], v[3], v[5]}) + 127) >> 8;
    i32 x1 = (std::max({v[0], v[2], v[4]}) + 127) >> 8;
    i32 y1 = (std::max({v[1], v[3], v[5]}) + 127) >> 8;
    vrect = std::format("{},{}-{},{}", x0, y0, x1, y1);
    if (win_enabled) {
      x0 += win.window_x_offset;
      x1 += win.window_x_offset;
      y0 += win.window_y_offset;
      y1 += win.window_y_offset;
    }
    x0 = std::clamp(x0, sl, sr);
    x1 = std::clamp(x1, sl, sr);
    y0 = std::clamp(y0, st, sb);
    y1 = std::clamp(y1, st, sb);
    const i32 a = static_cast<i32>(xenos::kResolveAlignmentPixels);
    x0 &= ~(a - 1);
    y0 &= ~(a - 1);
    x1 = (x1 + a - 1) & ~(a - 1);
    y1 = (y1 + a - 1) & ~(a - 1);
    rect = std::format("{},{}-{},{}", x0, y0, x1, y1);
  }
  i32 src_exp_bias = 0;
  if (!is_depth) {
    src_exp_bias = regs.Get<xenos::reg::RB_COLOR_INFO>(
                           xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[cc.copy_src_select & 3])
                       .color_exp_bias;
  }
  return std::format(
      " v2 vrect={} win={},{}:{} sc={},{}-{},{} rect={} msaa={} sample={} depth={} zf={} srceb={} "
      "exp={} dfmt={} num={} endian={} swap={} arr={} layer={} pred={}",
      vrect, static_cast<i32>(win.window_x_offset), static_cast<i32>(win.window_y_offset),
      win_enabled ? 1 : 0, sl, st, sr, sb, rect, 1u << static_cast<u32>(si.msaa_samples),
      static_cast<u32>(cc.copy_sample_select), is_depth ? 1 : 0,
      xenos::GetDepthRenderTargetFormatName(depth_info.depth_format), src_exp_bias,
      static_cast<i32>(di.copy_dest_exp_bias),
      xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(di.copy_dest_format))->name,
      static_cast<u32>(di.copy_dest_number), static_cast<u32>(di.copy_dest_endian),
      static_cast<u32>(di.copy_dest_swap), static_cast<u32>(di.copy_dest_array),
      static_cast<u32>(di.copy_dest_layer), predicated ? 1 : 0);
}

MemexportLogMode GetMemexportLogMode() {
  static const MemexportLogMode mode = [] {
    const char* v = std::getenv("REX_LOG_MEMEXPORT");
    if (!v || !*v || std::strcmp(v, "0") == 0) return MemexportLogMode::kOff;
    if (std::strcmp(v, "frame") == 0) return MemexportLogMode::kFrame;
    return MemexportLogMode::kAlways;
  }();
  return mode;
}

}  // namespace rex::gpu::frame_log
