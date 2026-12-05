/**
 * @file        apu/wav_writer.h
 * @brief       WAV files and signal statistics for the audio diagnostics (apu.dump_dir,
 *              apu.xma_stats). Header only, shared by the kernel XMA decoder and the mixer.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <span>

#include <rex/types.h>

namespace rex::apu {

/**
 * Writes a little endian RIFF WAV file. The header is patched every second of audio and on Close,
 * so a run that is killed still leaves a playable file.
 */
class WavWriter {
 public:
  enum class Format : u16 { kPcm16 = 1, kFloat32 = 3 };

  WavWriter() = default;
  WavWriter(const WavWriter&) = delete;
  WavWriter& operator=(const WavWriter&) = delete;
  ~WavWriter() { Close(); }

  bool Open(const std::filesystem::path& path, u32 sample_rate, u32 channels, Format format) {
    Close();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    file_ = std::fopen(path.string().c_str(), "wb");
    if (!file_) {
      return false;
    }
    sample_rate_ = sample_rate;
    channels_ = channels;
    format_ = format;
    data_bytes_ = 0;
    since_patch_ = 0;
    WriteHeader();
    return true;
  }

  bool IsOpen() const { return file_ != nullptr; }
  u32 GetSampleRate() const { return sample_rate_; }
  u32 GetChannels() const { return channels_; }
  u64 GetDataBytes() const { return data_bytes_; }

  /** Appends little endian samples. */
  void Write(const void* bytes, size_t size) {
    if (!file_ || size == 0) {
      return;
    }
    std::fwrite(bytes, 1, size, file_);
    data_bytes_ += size;
    since_patch_ += size;
    if (since_patch_ >= BytesPerSecond()) {
      since_patch_ = 0;
      WriteHeader();
      std::fseek(file_, 0, SEEK_END);
    }
  }

  /** Appends big endian int16 samples, as the XMA decoder writes them for the guest. */
  void WriteBigEndianPcm16(const u8* bytes, size_t size) {
    i16 swapped[512];
    while (size >= 2) {
      const size_t count = std::min<size_t>(size / 2, std::size(swapped));
      for (size_t i = 0; i < count; ++i) {
        swapped[i] = static_cast<i16>((u16{bytes[i * 2]} << 8) | bytes[i * 2 + 1]);
      }
      Write(swapped, count * 2);
      bytes += count * 2;
      size -= count * 2;
    }
  }

  void Close() {
    if (!file_) {
      return;
    }
    WriteHeader();
    std::fclose(file_);
    file_ = nullptr;
  }

 private:
  u64 BytesPerSecond() const {
    return u64{sample_rate_} * channels_ * (format_ == Format::kPcm16 ? 2 : 4);
  }

  template <typename T>
  void Put(T value) {
    static_assert(std::endian::native == std::endian::little);
    std::fwrite(&value, sizeof(value), 1, file_);
  }

  void WriteHeader() {
    std::fseek(file_, 0, SEEK_SET);
    const u16 bytes_per_sample = format_ == Format::kPcm16 ? 2 : 4;
    const u32 data = static_cast<u32>(std::min<u64>(data_bytes_, 0xFFFFFF00u));
    std::fwrite("RIFF", 1, 4, file_);
    Put<u32>(36 + data);
    std::fwrite("WAVEfmt ", 1, 8, file_);
    Put<u32>(16);
    Put<u16>(static_cast<u16>(format_));
    Put<u16>(static_cast<u16>(channels_));
    Put<u32>(sample_rate_);
    Put<u32>(sample_rate_ * channels_ * bytes_per_sample);
    Put<u16>(static_cast<u16>(channels_ * bytes_per_sample));
    Put<u16>(static_cast<u16>(bytes_per_sample * 8));
    std::fwrite("data", 1, 4, file_);
    Put<u32>(data);
  }

  std::FILE* file_ = nullptr;
  u32 sample_rate_ = 0;
  u32 channels_ = 0;
  Format format_ = Format::kPcm16;
  u64 data_bytes_ = 0;
  u64 since_patch_ = 0;
};

/**
 * Level and zero crossing statistics of one channel. Program material (speech, music, engines)
 * crosses zero on a small share of samples, white noise on about half of them, so the zero
 * crossing rate tells decoded audio from garbage without listening.
 */
struct SignalStats {
  u64 samples = 0;
  u64 zero_crossings = 0;
  u64 non_finite = 0;
  f64 sum_squares = 0.0;
  f32 peak = 0.0f;
  f32 last = 0.0f;

  void Add(f32 sample) {
    if (!std::isfinite(sample)) {
      ++non_finite;
      return;
    }
    if (samples > 0 && ((sample >= 0.0f) != (last >= 0.0f))) {
      ++zero_crossings;
    }
    last = sample;
    sum_squares += f64{sample} * sample;
    peak = std::max(peak, std::fabs(sample));
    ++samples;
  }

  void Merge(const SignalStats& other) {
    samples += other.samples;
    zero_crossings += other.zero_crossings;
    non_finite += other.non_finite;
    sum_squares += other.sum_squares;
    peak = std::max(peak, other.peak);
  }

  f64 Rms() const { return samples ? std::sqrt(sum_squares / static_cast<f64>(samples)) : 0.0; }
  f64 ZeroCrossingRate() const {
    return samples > 1 ? static_cast<f64>(zero_crossings) / static_cast<f64>(samples - 1) : 0.0;
  }
  /** Rms in dB full scale, -120 for silence. */
  f64 RmsDb() const {
    const f64 rms = Rms();
    return rms > 1e-6 ? 20.0 * std::log10(rms) : -120.0;
  }
};

}  // namespace rex::apu
