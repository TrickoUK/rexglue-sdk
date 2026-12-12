/**
 * @file        xam/app/xmp_decoder.h
 * @brief       Decodes XMP title playlist songs (WMA in ASF, MP3) to 48 kHz stereo
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

namespace rex::xam::apps {

/** A decoded song: interleaved stereo f32 at the song's own rate. */
class ISongDecoder {
 public:
  virtual ~ISongDecoder() = default;

  [[nodiscard]] virtual u32 GetSampleRate() const = 0;
  [[nodiscard]] virtual u32 GetSourceChannels() const = 0;
  /** A short name of the format, for the log. */
  [[nodiscard]] virtual const std::string& GetDescription() const = 0;

  /**
   * Decodes at least one more frame of the song, or nothing at the end.
   *
   * @param stereo Receives the samples, appended as interleaved left and right.
   * @return False at the end of the song or when the stream cannot be read further.
   */
  virtual bool DecodeMore(std::vector<f32>& stereo) = 0;
};

/**
 * Decodes one song file held in memory. The container is probed from the data (ASF or MP3), so a
 * song whose descriptor names the wrong format still plays. The output is interleaved stereo f32 at
 * the song's own rate: a mono song is copied to both channels and a song with more channels keeps
 * its first two.
 */
class SongDecoder final : public ISongDecoder {
 public:
  ~SongDecoder() override;
  SongDecoder(const SongDecoder&) = delete;
  SongDecoder& operator=(const SongDecoder&) = delete;

  /**
   * Opens a song.
   *
   * @param data The whole file.
   * @return The decoder, or the reason the file cannot be decoded.
   */
  [[nodiscard]] static Result<std::unique_ptr<SongDecoder>> Open(std::vector<u8> data);

  [[nodiscard]] u32 GetSampleRate() const override;
  [[nodiscard]] u32 GetSourceChannels() const override;
  /** The FFmpeg names of the container and the codec, for example "asf/wmav2". */
  [[nodiscard]] const std::string& GetDescription() const override;
  bool DecodeMore(std::vector<f32>& stereo) override;

 private:
  struct State;
  explicit SongDecoder(std::unique_ptr<State> state);
  std::unique_ptr<State> state_;
};

/**
 * Converts interleaved stereo from a song's rate to the 48 kHz of the audio output, by cubic
 * (Catmull-Rom) interpolation across calls. At 48 kHz the samples pass through unchanged.
 */
class StereoResampler {
 public:
  static constexpr u32 kOutputRate = 48000;

  explicit StereoResampler(u32 source_rate);

  /**
   * @param in Interleaved stereo at the source rate.
   * @param out Receives the 48 kHz samples, appended.
   */
  void Process(std::span<const f32> in, std::vector<f32>& out);

 private:
  u32 source_rate_;
  f64 step_;
  f64 position_ = 1.0;     /**< Position of the next output sample, in frames of pending_. */
  std::vector<f32> pending_; /**< Input frames not yet consumed, from one frame before position_. */
};

}  // namespace rex::xam::apps
