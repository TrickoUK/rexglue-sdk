/**
 * @file        tests/unit/apu/wav_writer_test.cpp
 * @brief       WAV files and signal statistics of the audio diagnostics
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <numbers>
#include <vector>

#include "apu/wav_writer.h"
#include "temp_folder.h"

namespace {

std::vector<char> ReadAll(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

template <typename T>
T At(const std::vector<char>& bytes, size_t offset) {
  T value{};
  std::memcpy(&value, bytes.data() + offset, sizeof(T));
  return value;
}

}  // namespace

REX_TEST_CASE("WavWriter stores big endian XMA samples as a little endian PCM file", "[apu]") {
  rex::test::TempFolder folder("rex_wav_");
  const auto path = folder.path / "sub" / "x.wav";
  {
    rex::apu::WavWriter wav;
    REQUIRE(wav.Open(path, 44100, 2, rex::apu::WavWriter::Format::kPcm16));
    // Two stereo frames as the decoder writes them for the guest: 0x1234, -2, 0x7FFF, -32768.
    const rex::u8 big_endian[] = {0x12, 0x34, 0xFF, 0xFE, 0x7F, 0xFF, 0x80, 0x00};
    wav.WriteBigEndianPcm16(big_endian, sizeof(big_endian));
  }
  const auto bytes = ReadAll(path);
  REQUIRE(bytes.size() == 44 + 8);
  CHECK(std::string(bytes.data(), 4) == "RIFF");
  CHECK(At<rex::u32>(bytes, 4) == 36 + 8);
  CHECK(std::string(bytes.data() + 8, 8) == "WAVEfmt ");
  CHECK(At<rex::u16>(bytes, 20) == 1);
  CHECK(At<rex::u16>(bytes, 22) == 2);
  CHECK(At<rex::u32>(bytes, 24) == 44100);
  CHECK(At<rex::u32>(bytes, 28) == 44100 * 4);
  CHECK(At<rex::u16>(bytes, 32) == 4);
  CHECK(At<rex::u16>(bytes, 34) == 16);
  CHECK(std::string(bytes.data() + 36, 4) == "data");
  CHECK(At<rex::u32>(bytes, 40) == 8);
  CHECK(At<rex::i16>(bytes, 44) == 0x1234);
  CHECK(At<rex::i16>(bytes, 46) == -2);
  CHECK(At<rex::i16>(bytes, 48) == 0x7FFF);
  CHECK(At<rex::i16>(bytes, 50) == -32768);
}

REX_TEST_CASE("WavWriter keeps a playable header while the file is still open", "[apu]") {
  rex::test::TempFolder folder("rex_wav_");
  const auto path = folder.path / "open.wav";
  rex::apu::WavWriter wav;
  REQUIRE(wav.Open(path, 1000, 1, rex::apu::WavWriter::Format::kFloat32));
  // Just over one second of audio patches the header without a Close.
  std::vector<rex::f32> samples(1001, 0.25f);
  wav.Write(samples.data(), samples.size() * sizeof(rex::f32));
  std::fflush(nullptr);
  const auto bytes = ReadAll(path);
  REQUIRE(bytes.size() >= 44);
  CHECK(At<rex::u16>(bytes, 20) == 3);
  CHECK(At<rex::u32>(bytes, 40) == 1001 * sizeof(rex::f32));
  wav.Close();
}

REX_TEST_CASE("SignalStats tells a tone from noise by its zero crossing rate", "[apu]") {
  rex::apu::SignalStats tone;
  for (int n = 0; n < 48000; ++n) {
    tone.Add(0.5f * static_cast<rex::f32>(std::sin(2.0 * std::numbers::pi * 440.0 * n / 48000.0)));
  }
  CHECK(std::fabs(tone.ZeroCrossingRate() - 2.0 * 440.0 / 48000.0) < 1e-3);
  CHECK(std::fabs(tone.Rms() - 0.5 / std::sqrt(2.0)) < 1e-3);
  CHECK(std::fabs(tone.peak - 0.5f) < 1e-3f);

  rex::apu::SignalStats noise;
  rex::u32 state = 12345;
  for (int n = 0; n < 48000; ++n) {
    state = state * 1664525u + 1013904223u;
    noise.Add(static_cast<rex::f32>(state >> 8) / static_cast<rex::f32>(1u << 24) - 0.5f);
  }
  CHECK(noise.ZeroCrossingRate() > 0.4);

  rex::apu::SignalStats bad;
  bad.Add(std::numeric_limits<rex::f32>::quiet_NaN());
  bad.Add(0.1f);
  CHECK(bad.non_finite == 1);
  CHECK(bad.samples == 1);
}
