/**
 * @file        tests/unit/codegen/vector_math_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"
#include "ppc_words.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "codegen/codegen_context.h"
#include "codegen/codegen_writer.h"
#include "codegen/module_stub.h"

namespace fs = std::filesystem;
using namespace rex::codegen;

namespace {

using rex::test::Encode;

constexpr u32 kBase = 0x82000000;
constexpr u32 kVexptefp = 0x1080198A;  // vexptefp v4,v3
constexpr u32 kVexptefp128 = 0x1A80AEB5;  // vexptefp128 v52,v53
constexpr u32 kVmaxfp = 0x1023240A;  // vmaxfp v1,v3,v4
constexpr u32 kVminfp = 0x1023244A;  // vminfp v1,v3,v4
constexpr u32 kVmaddfp = 0x1023216E;   // vmaddfp v1,v3,v5,v4
constexpr u32 kVnmsubfp = 0x1023216F;  // vnmsubfp v1,v3,v5,v4
constexpr u32 kVmsum3fp128 = 0x14232190;  // vmsum3fp128 v1,v3,v4
constexpr u32 kVmsum4fp128 = 0x142321D0;  // vmsum4fp128 v1,v3,v4
constexpr u32 kBlr = 0x4E800020;

std::string EmitFunction(std::string_view name, u32 word, VectorMath mode) {
  const rex::test::TempFolder folder(std::string("rexglue_vector_math_") + std::string(name) + "_");
  const fs::path& root = folder.path;
  const std::vector<u8> data = Encode({word, kBlr});
  StubModule module;
  module.Load(kBase, data.data(), data.size());

  RecompilerConfig config;
  config.project_name = "testproj";
  config.out_directory_path = "generated";
  config.vector_math.vexptefp = mode;
  config.vector_math.vmaxfp = mode;
  config.vector_math.vminfp = mode;
  config.vector_math.vmsum3fp128 = mode;
  config.vector_math.vmsum4fp128 = mode;
  CodegenContext ctx = CodegenContext::Create(BinaryView::FromModule(module), std::move(config));
  ctx.SetConfigDir(root);
  ctx.GetAnalysisState().format = "xex";
  ctx.GetAnalysisState().load_address = kBase;
  ctx.GetAnalysisState().entry_point = kBase;
  ctx.GetAnalysisState().image_size = static_cast<u32>(data.size());
  auto* node = ctx.graph.AddFunction(kBase, 8, FunctionAuthority::kDiscovered, true);
  REQUIRE(node != nullptr);
  node->Discover({{kBase, 8}}, {}, {});
  node->Seal();

  CodegenWriter writer(ctx);
  REQUIRE(writer.Write(false));
  std::ifstream in(root / "generated" / "testproj_recomp.0.cpp", std::ios::binary);
  std::string code{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  rex::test::RemoveTree(root);
  return code;
}

bool Contains(const std::string& text, std::string_view needle) {
  return text.find(needle) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("fast vexptefp goes through the form that limits its operand", "[codegen][vector]") {
  const std::string code = EmitFunction("exp2_fast", kVexptefp, VectorMath::kFast);
  CHECK(Contains(code,
                 "simde_mm_store_ps(ctx.v4.f32, "
                 "rex::ppc::simd::Exp2Fast(simde_mm_load_ps(ctx.v3.f32)));"));
}

REX_TEST_CASE("fast vexptefp128 goes through the same form", "[codegen][vector]") {
  const std::string code = EmitFunction("exp2_fast_128", kVexptefp128, VectorMath::kFast);
  CAPTURE(code);
  CHECK(Contains(code,
                 "simde_mm_store_ps(ctx.v52.f32, "
                 "rex::ppc::simd::Exp2Fast(simde_mm_load_ps(ctx.v53.f32)));"));
}

REX_TEST_CASE("exact vexptefp uses the console's table", "[codegen][vector]") {
  CHECK(Contains(EmitFunction("exp2_exact", kVexptefp, VectorMath::kExact),
                 "rex::ppc::simd::Exp2Estimate("));
}

REX_TEST_CASE("vmaxfp and vminfp keep a NaN operand only when exact", "[codegen][vector]") {
  constexpr std::string_view kOperands =
      "(simde_mm_load_ps(ctx.v3.f32), simde_mm_load_ps(ctx.v4.f32)));";
  const auto expect = [&](std::string_view name, u32 word, VectorMath mode,
                          std::string_view function) {
    const std::string code = EmitFunction(name, word, mode);
    CAPTURE(code);
    CHECK(Contains(code, "simde_mm_store_ps(ctx.v1.f32, rex::ppc::simd::" + std::string(function) +
                             std::string(kOperands)));
  };
  expect("max_fast", kVmaxfp, VectorMath::kFast, "Maximum");
  expect("max_exact", kVmaxfp, VectorMath::kExact, "MaximumExact");
  expect("min_fast", kVminfp, VectorMath::kFast, "Minimum");
  expect("min_exact", kVminfp, VectorMath::kExact, "MinimumExact");
}

REX_TEST_CASE("vmaddfp and vnmsubfp round once without a manifest key", "[codegen][vector]") {
  const auto expect = [&](std::string_view name, u32 word, std::string_view function) {
    const std::string code = EmitFunction(name, word, VectorMath::kFast);
    CAPTURE(code);
    const size_t call =
        code.find("simde_mm_store_ps(ctx.v1.f32, rex::ppc::simd::" + std::string(function) +
                  "(simde_mm_load_ps(ctx.v3.f32), simde_mm_load_ps(ctx.v5.f32), "
                  "simde_mm_load_ps(ctx.v4.f32), ctx.vscr.nj));");
    REQUIRE(call != std::string::npos);
    CHECK_FALSE(Contains(code, "simde_mm_mul_ps"));
    // The function relies on the host flush bits, so they are set before it.
    const size_t mode = code.find("EnterVmxMode");
    CHECK(mode < call);
  };
  expect("madd", kVmaddfp, "MultiplyAdd");
  expect("nmsub", kVnmsubfp, "NegativeMultiplySubtract");
}

REX_TEST_CASE("The dot products are the host's unless the manifest asks for exact ones",
              "[codegen][vector]") {
  const auto expect = [&](std::string_view name, u32 word, std::string_view function) {
    const std::string fast = EmitFunction(name, word, VectorMath::kFast);
    CAPTURE(fast);
    CHECK(Contains(fast, "simde_mm_dp_ps"));
    CHECK_FALSE(Contains(fast, function));

    const std::string exact = EmitFunction(name, word, VectorMath::kExact);
    CAPTURE(exact);
    const size_t call = exact.find("simde_mm_store_ps(ctx.v1.f32, rex::ppc::simd::" +
                                   std::string(function) +
                                   "(simde_mm_load_ps(ctx.v3.f32), "
                                   "simde_mm_load_ps(ctx.v4.f32), ctx.vscr.nj));");
    REQUIRE(call != std::string::npos);
    CHECK_FALSE(Contains(exact, "simde_mm_dp_ps"));
    // The function relies on the host flush bits, so they are set before it.
    CHECK(exact.find("EnterVmxMode") < call);
  };
  expect("dot3", kVmsum3fp128, "DotProduct3");
  expect("dot4", kVmsum4fp128, "DotProduct4");
}
