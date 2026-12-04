/**
 * @file        gpu/xenos/debug_frame_log.h
 * @brief       LOCAL DEBUG TOOL (not for upstream): FRAMELOG v2 field formatting.
 *
 * The Vulkan command processor's one-frame log (REX_FRAMELOG_TRIGGER) prints the v1 draw and
 * resolve lines and then appends the " v2 ..." suffix built here, so tools that parse v1 keep
 * working. The functions are pure (registers in, text out) so they can be unit tested.
 *
 * Draw suffix:
 *   " v2 zf=<depth fmt> cc=a2c<0|1>[o<o0><o1><o2><o3>] at=<func|->"
 *   per active RT i: " rt<i>x=eb<exp bias>:bl<off|c<src>.<dst>.<op>a<src>.<dst>.<op>>"
 *   " pred=<0|1> bin=<mask:016X>/<select:016X> mx=<-|v|p|vp>"
 *   per VS texture binding: " vt<n>=<addr>:<fmt>:<w>x<h>[T][:3D|:cube|:stk]"
 *   per PS/VS texture binding: " tx<n>=d<depth>:xa<exp adjust>:sg<signs xyzw>:nf<num format>:
 *     p<pitch px>:m<min>-<max>[:stk]"
 * Resolve suffix:
 *   " v2 vrect=<x0>,<y0>-<x1>,<y1> win=<x>,<y>:<0|1> sc=<l>,<t>-<r>,<b> rect=<x0>,<y0>-<x1>,<y1>
 *    msaa=<1|2|4> sample=<n> depth=<0|1> zf=<depth fmt> srceb=<src RT exp bias> exp=<dest exp bias>
 *    dfmt=<dest texture fmt> num=<n> endian=<n> swap=<n> arr=<n> layer=<n> pred=<0|1>"
 * vrect = the resolve quad as the vertices give it (pixel centre applied, before window offset);
 * rect = after window offset, scissor clamp and 8-pixel alignment, i.e. what the copy touches
 * in EDRAM and (same coordinates) in the destination texture.
 */
#pragma once

#include <span>
#include <string>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>

#include "gpu/xenos/xenos_export.h"

namespace rex::gpu::frame_log {

struct DrawV2Extras {
  u64 bin_mask = ~u64(0);
  u64 bin_select = ~u64(0);
  bool predicated = false;
  bool memexport_vs = false;
  bool memexport_ps = false;
  /** Bit i set when render target i is written by the draw. */
  u32 rt_mask = 0;
  std::span<const u32> vs_fetch_constants;
  std::span<const u32> ps_fetch_constants;
};

/** The v1 texture token body: "<addr>:<fmt>:<w>x<h>[T][:3D|:cube]" plus ":stk" in v2. */
REX_GPU_XENOS_API std::string FormatTextureShort(const xenos::TextureFetch& tf, bool v2);
/** The v2 texture detail token body: "d<depth>:xa<..>:sg<..>:nf<..>:p<..>:m<..>-<..>[:stk]". */
REX_GPU_XENOS_API std::string FormatTextureDetail(const xenos::TextureFetch& tf);

REX_GPU_XENOS_API std::string FormatDrawV2(const xenos::RegisterFile& regs,
                                           const DrawV2Extras& extras);

/**
 * @param guest_vertices The six resolve vertex floats as stored in guest memory (endian from the
 *        fetch constant), or null when unreadable (vrect/rect then print "?").
 */
REX_GPU_XENOS_API std::string FormatResolveV2(const xenos::RegisterFile& regs,
                                              const f32* guest_vertices, bool predicated);

/** REX_LOG_MEMEXPORT: unset = off, "frame" = only in FRAMELOG frames, anything else = always. */
enum class MemexportLogMode { kOff, kFrame, kAlways };
REX_GPU_XENOS_API MemexportLogMode GetMemexportLogMode();

}  // namespace rex::gpu::frame_log
