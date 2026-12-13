/**
 * @file        tests/unit/xam/xmp_player_test.cpp
 * @brief       XMP title playlist playback: playlist state, decoding, resampling and the music stream
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * All audio here is made up in the test: a WMA tone encoded in memory, MP3 frames of silence and
 * synthetic tone streams.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <numbers>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "xam/app/xmp_decoder.h"
#include "xam/app/xmp_player.h"

#if REXGLUE_XMP_DECODER
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>

const AVCodec* rex_test_wmav2_encoder(void);
const AVOutputFormat* rex_test_asf_muxer(void);
}
#endif

using rex::f32;
using rex::f64;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::xam::apps::IMusicOutput;
using rex::xam::apps::ISongDecoder;
using rex::xam::apps::SongDecoder;
using rex::xam::apps::StereoResampler;
using rex::xam::apps::XMPPlayer;
using rex::xam::apps::XMPPlaylist;
using rex::xam::apps::XMPSong;

namespace {

constexpr u32 kFrame = rex::apu::kAudioChannelSamples;

#if REXGLUE_XMP_DECODER
/** Writes muxer output into a vector, with seeking, so the ASF header gets its final sizes. */
struct MemoryWriter {
  std::vector<u8> data;
  size_t position = 0;

  static int Write(void* opaque, uint8_t* buffer, int size) {
    auto* self = static_cast<MemoryWriter*>(opaque);
    const size_t end = self->position + static_cast<size_t>(size);
    if (end > self->data.size()) {
      self->data.resize(end);
    }
    std::memcpy(self->data.data() + self->position, buffer, static_cast<size_t>(size));
    self->position = end;
    return size;
  }

  static int64_t Seek(void* opaque, int64_t offset, int whence) {
    auto* self = static_cast<MemoryWriter*>(opaque);
    if (whence & AVSEEK_SIZE) {
      return static_cast<int64_t>(self->data.size());
    }
    int64_t target = offset;
    if ((whence & ~AVSEEK_FORCE) == SEEK_CUR) {
      target += static_cast<int64_t>(self->position);
    } else if ((whence & ~AVSEEK_FORCE) == SEEK_END) {
      target += static_cast<int64_t>(self->data.size());
    }
    if (target < 0) {
      return AVERROR(EINVAL);
    }
    self->position = static_cast<size_t>(target);
    return target;
  }
};

/**
 * Encodes a made-up stereo tone as WMA v2 in an ASF file, in memory.
 *
 * @param frequency Tone frequency in Hz, the right channel one octave up.
 */
std::vector<u8> MakeWmaTone(u32 sample_rate, f64 seconds, f64 frequency, f32 amplitude) {
  const AVCodec* encoder = rex_test_wmav2_encoder();
  AVCodecContext* codec = avcodec_alloc_context3(encoder);
  REQUIRE(codec != nullptr);
  codec->sample_rate = static_cast<int>(sample_rate);
  codec->channels = 2;
  codec->channel_layout = AV_CH_LAYOUT_STEREO;
  codec->sample_fmt = AV_SAMPLE_FMT_FLTP;
  codec->bit_rate = 128000;
  codec->time_base = AVRational{1, static_cast<int>(sample_rate)};
  REQUIRE(avcodec_open2(codec, encoder, nullptr) == 0);

  MemoryWriter writer;
  AVFormatContext* format = nullptr;
  REQUIRE(avformat_alloc_output_context2(&format, const_cast<AVOutputFormat*>(rex_test_asf_muxer()),
                                         nullptr, nullptr) >= 0);
  constexpr int kBufferSize = 4096;
  auto* buffer = static_cast<u8*>(av_malloc(kBufferSize));
  format->pb = avio_alloc_context(buffer, kBufferSize, 1, &writer, nullptr, &MemoryWriter::Write,
                                  &MemoryWriter::Seek);
  format->pb->seekable = AVIO_SEEKABLE_NORMAL;
  format->flags |= AVFMT_FLAG_CUSTOM_IO;
  AVStream* stream = avformat_new_stream(format, nullptr);
  REQUIRE(stream != nullptr);
  REQUIRE(avcodec_parameters_from_context(stream->codecpar, codec) >= 0);
  stream->time_base = codec->time_base;
  REQUIRE(avformat_write_header(format, nullptr) >= 0);

  AVFrame* frame = av_frame_alloc();
  AVPacket* packet = av_packet_alloc();
  const auto total = static_cast<int64_t>(seconds * sample_rate);
  int64_t done = 0;
  auto drain = [&] {
    while (avcodec_receive_packet(codec, packet) == 0) {
      av_packet_rescale_ts(packet, codec->time_base, stream->time_base);
      packet->stream_index = stream->index;
      REQUIRE(av_interleaved_write_frame(format, packet) >= 0);
    }
  };
  while (done < total) {
    frame->nb_samples = codec->frame_size;
    frame->format = codec->sample_fmt;
    frame->channel_layout = codec->channel_layout;
    frame->channels = 2;
    frame->sample_rate = codec->sample_rate;
    REQUIRE(av_frame_get_buffer(frame, 0) == 0);
    for (int ch = 0; ch < 2; ++ch) {
      auto* out = reinterpret_cast<float*>(frame->data[ch]);
      for (int i = 0; i < frame->nb_samples; ++i) {
        const f64 t = static_cast<f64>(done + i) / sample_rate;
        out[i] = done + i < total ? amplitude * static_cast<f32>(std::sin(
                                                    2.0 * std::numbers::pi * frequency * (ch + 1) * t))
                                  : 0.0f;
      }
    }
    frame->pts = done;
    REQUIRE(avcodec_send_frame(codec, frame) == 0);
    av_frame_unref(frame);
    drain();
    done += codec->frame_size;
  }
  REQUIRE(avcodec_send_frame(codec, nullptr) == 0);
  drain();
  REQUIRE(av_write_trailer(format) == 0);

  av_packet_free(&packet);
  av_frame_free(&frame);
  avcodec_free_context(&codec);
  av_freep(&format->pb->buffer);
  avio_context_free(&format->pb);
  avformat_free_context(format);
  return writer.data;
}

/**
 * Makes an MPEG-1 Layer III stream of silent frames: 44.1 kHz stereo at 128 kbit/s, every side info
 * field zero, so each frame decodes to 1152 silent samples.
 */
std::vector<u8> MakeSilentMp3(u32 frames) {
  constexpr size_t kFrameBytes = 417;  // 144 * 128000 / 44100, no padding.
  std::vector<u8> data(kFrameBytes * frames, 0);
  for (u32 i = 0; i < frames; ++i) {
    u8* header = data.data() + i * kFrameBytes;
    header[0] = 0xFF;
    header[1] = 0xFB;  // MPEG-1, Layer III, no CRC.
    header[2] = 0x90;  // 128 kbit/s, 44.1 kHz, no padding.
    header[3] = 0x00;  // Stereo.
  }
  return data;
}

/** Decodes a whole song. */
std::vector<f32> DecodeAll(SongDecoder& decoder) {
  std::vector<f32> out;
  while (decoder.DecodeMore(out)) {
  }
  return out;
}

#endif  // REXGLUE_XMP_DECODER

/** The frequency of a signal from its upward zero crossings. */
f64 MeasureFrequency(const std::vector<f32>& stereo, size_t channel, u32 rate, size_t skip) {
  size_t crossings = 0;
  size_t first = 0;
  size_t last = 0;
  const size_t frames = stereo.size() / 2;
  for (size_t i = skip + 1; i < frames - skip; ++i) {
    const f32 a = stereo[(i - 1) * 2 + channel];
    const f32 b = stereo[i * 2 + channel];
    if (a < 0.0f && b >= 0.0f) {
      if (crossings == 0) {
        first = i;
      }
      last = i;
      ++crossings;
    }
  }
  if (crossings < 2) {
    return 0.0;
  }
  return static_cast<f64>(crossings - 1) * rate / static_cast<f64>(last - first);
}

f32 Peak(const std::vector<f32>& stereo, size_t channel, size_t skip) {
  f32 peak = 0.0f;
  for (size_t i = skip; i + skip < stereo.size() / 2; ++i) {
    peak = std::max(peak, std::abs(stereo[i * 2 + channel]));
  }
  return peak;
}

/**
 * A synthetic song: the file holds "tone <hz> <frames> <rate>" and decodes to a stereo sine of that
 * many frames at that rate, in pieces of 1000 frames.
 */
class ToneDecoder final : public ISongDecoder {
 public:
  ToneDecoder(f64 hz, u64 frames, u32 rate) : hz_(hz), frames_(frames), rate_(rate) {}
  u32 GetSampleRate() const override { return rate_; }
  u32 GetSourceChannels() const override { return 2; }
  const std::string& GetDescription() const override { return name_; }
  bool DecodeMore(std::vector<f32>& stereo) override {
    if (done_ >= frames_) {
      return false;
    }
    const u64 count = std::min<u64>(1000, frames_ - done_);
    for (u64 i = 0; i < count; ++i) {
      const auto v = static_cast<f32>(
          0.5 * std::sin(2.0 * std::numbers::pi * hz_ * static_cast<f64>(done_ + i) / rate_));
      stereo.push_back(v);
      stereo.push_back(v);
    }
    done_ += count;
    return true;
  }

 private:
  f64 hz_;
  u64 frames_;
  u32 rate_;
  u64 done_ = 0;
  std::string name_ = "tone";
};

/** Takes every frame at once, as a device that never runs out of room, and keeps them. */
class RecordingOutput final : public IMusicOutput {
 public:
  struct Shared {
    std::mutex mutex;
    std::vector<std::vector<f32>> frames;
    u32 opens = 0;
    u32 closes = 0;
    bool hold = false; /**< When set, frames are kept queued and no callback runs. */
  };

  explicit RecordingOutput(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

  rex::Result<void> Open(rex::MoveOnlyFunction<void()> on_frame_played) override {
    std::lock_guard lock(shared_->mutex);
    ++shared_->opens;
    played_ = std::move(on_frame_played);
    return rex::Ok();
  }
  void Close() override {
    std::lock_guard lock(shared_->mutex);
    ++shared_->closes;
    played_ = nullptr;
  }
  rex::Result<void> Submit(std::span<const f32, rex::apu::kAudioFrameSamples> frame) override {
    bool hold;
    {
      std::lock_guard lock(shared_->mutex);
      shared_->frames.emplace_back(frame.begin(), frame.end());
      hold = shared_->hold;
    }
    if (!hold && played_) {
      played_();
    }
    return rex::Ok();
  }
  u32 GetQueueDepth() const override { return 8; }

 private:
  std::shared_ptr<Shared> shared_;
  rex::MoveOnlyFunction<void()> played_;
};

/** Collects the state notifications. */
struct Notifications {
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<XMPPlayer::State> states;

  void Add(XMPPlayer::State state) {
    {
      std::lock_guard lock(mutex);
      states.push_back(state);
    }
    changed.notify_all();
  }
  bool WaitFor(XMPPlayer::State state, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, timeout,
                            [&] { return !states.empty() && states.back() == state; });
  }
  std::vector<XMPPlayer::State> Get() {
    std::lock_guard lock(mutex);
    return states;
  }
};

std::unique_ptr<XMPPlaylist> MakePlaylist(u32 handle, const std::vector<std::u16string>& paths,
                                          u32 first_song_handle = 100) {
  auto playlist = std::make_unique<XMPPlaylist>();
  playlist->handle = handle;
  for (size_t i = 0; i < paths.size(); ++i) {
    auto song = std::make_shared<XMPSong>();
    song->handle = first_song_handle + static_cast<u32>(i);
    song->file_path = paths[i];
    playlist->songs.push_back(std::move(song));
  }
  return playlist;
}

/** A player with no decoding, to check the playlist state alone. */
struct StatePlayer {
  Notifications notes;
  XMPPlayer player{[this] {
    XMPPlayer::Config config;
    config.decode = false;
    config.on_state_changed = [this](XMPPlayer::State s) { notes.Add(s); };
    return config;
  }()};
};

/** A player that decodes tone songs into a recording output. */
struct TonePlayer {
  Notifications notes;
  std::shared_ptr<RecordingOutput::Shared> output = std::make_shared<RecordingOutput::Shared>();
  std::map<std::string, std::string> files;  // Guest path to "tone <hz> <frames> <rate>".
  std::atomic<f32> user_gain{1.0f};
  std::unique_ptr<XMPPlayer> player;

  TonePlayer() {
    XMPPlayer::Config config;
    config.loader = [this](std::string_view path) -> rex::Result<std::vector<u8>> {
      auto it = files.find(std::string(path));
      if (it == files.end()) {
        return rex::Err<std::vector<u8>>(rex::ErrorCategory::kIO, "no such file");
      }
      return std::vector<u8>(it->second.begin(), it->second.end());
    };
    config.open_decoder =
        [](std::vector<u8> data) -> rex::Result<std::unique_ptr<ISongDecoder>> {
      const std::string text(data.begin(), data.end());
      f64 hz = 0;
      unsigned long long frames = 0;
      u32 rate = 0;
      if (std::sscanf(text.c_str(), "tone %lf %llu %u", &hz, &frames, &rate) != 3) {
        return rex::Err<std::unique_ptr<ISongDecoder>>(rex::ErrorCategory::kIO, "not a tone");
      }
      return std::unique_ptr<ISongDecoder>(std::make_unique<ToneDecoder>(hz, frames, rate));
    };
    config.make_output = [this] { return std::make_unique<RecordingOutput>(output); };
    config.user_gain = [this] { return user_gain.load(); };
    config.on_state_changed = [this](XMPPlayer::State s) { notes.Add(s); };
    config.capture = [this](std::span<const f32, XMPPlayer::kCaptureFrameSamples> frame) {
      std::lock_guard lock(capture_mutex);
      captured.emplace_back(frame.begin(), frame.end());
    };
    player = std::make_unique<XMPPlayer>(std::move(config));
  }

  std::vector<std::vector<f32>> Frames() {
    std::lock_guard lock(output->mutex);
    return output->frames;
  }

  std::vector<std::vector<f32>> Captured() {
    std::lock_guard lock(capture_mutex);
    return captured;
  }

  std::mutex capture_mutex;
  std::vector<std::vector<f32>> captured;  // Frames handed to the capture hook.
};

bool WaitUntil(const std::function<bool()>& done,
               std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!done()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

}  // namespace

// --- Decoding --------------------------------------------------------------------------------

#if REXGLUE_XMP_DECODER
REX_TEST_CASE("xmp: a WMA song decodes to its tone at its own rate", "[xam][xmp]") {
  const auto file = MakeWmaTone(44100, 1.0, 441.0, 0.5f);
  REQUIRE(file.size() > 1000);
  auto opened = SongDecoder::Open(file);
  REQUIRE(opened.has_value());
  SongDecoder& decoder = **opened;
  CHECK(decoder.GetSampleRate() == 44100);
  CHECK(decoder.GetSourceChannels() == 2);
  CHECK(decoder.GetDescription() == "asf/wmav2");
  const auto pcm = DecodeAll(decoder);
  const size_t frames = pcm.size() / 2;
  CHECK(frames >= 44100 - 4096);
  CHECK(frames <= 44100 + 4096);
  CHECK(MeasureFrequency(pcm, 0, 44100, 4096) == Catch::Approx(441.0).epsilon(0.01));
  CHECK(MeasureFrequency(pcm, 1, 44100, 4096) == Catch::Approx(882.0).epsilon(0.01));
  CHECK(Peak(pcm, 0, 4096) == Catch::Approx(0.5).epsilon(0.1));
}

REX_TEST_CASE("xmp: an MP3 song decodes, found by probing the data", "[xam][xmp]") {
  auto opened = SongDecoder::Open(MakeSilentMp3(40));
  REQUIRE(opened.has_value());
  SongDecoder& decoder = **opened;
  CHECK(decoder.GetSampleRate() == 44100);
  CHECK(decoder.GetSourceChannels() == 2);
  CHECK(decoder.GetDescription().starts_with("mp3/mp3"));
  const auto pcm = DecodeAll(decoder);
  // 40 frames of 1152 samples, less the decoder's start delay.
  CHECK(pcm.size() / 2 >= 38 * 1152);
  CHECK(pcm.size() / 2 <= 40 * 1152);
  CHECK(Peak(pcm, 0, 0) == 0.0f);
}

REX_TEST_CASE("xmp: a file that is not a song does not open", "[xam][xmp]") {
  CHECK_FALSE(SongDecoder::Open({}).has_value());
  std::vector<u8> noise(4096);
  for (size_t i = 0; i < noise.size(); ++i) {
    noise[i] = static_cast<u8>(i * 7 + 3);
  }
  CHECK_FALSE(SongDecoder::Open(noise).has_value());
}

#endif  // REXGLUE_XMP_DECODER

REX_TEST_CASE("xmp: the resampler turns 44.1 kHz into 48 kHz at the same pitch", "[xam][xmp]") {
  constexpr u32 kIn = 44100;
  std::vector<f32> in;
  for (u32 i = 0; i < kIn; ++i) {
    const auto v = static_cast<f32>(0.8 * std::sin(2.0 * std::numbers::pi * 1000.0 * i / kIn));
    in.push_back(v);
    in.push_back(-v);
  }
  StereoResampler resampler(kIn);
  std::vector<f32> out;
  // In uneven pieces, so the state carried between calls is used.
  size_t pos = 0;
  for (size_t piece = 1; pos < in.size(); piece = piece * 3 % 997 + 1) {
    const size_t count = std::min(in.size() - pos, piece * 2);
    resampler.Process(std::span<const f32>(in).subspan(pos, count), out);
    pos += count;
  }
  const size_t frames = out.size() / 2;
  CHECK(frames >= 48000 - 4);
  CHECK(frames <= 48000);
  CHECK(MeasureFrequency(out, 0, 48000, 100) == Catch::Approx(1000.0).epsilon(0.002));
  CHECK(Peak(out, 0, 100) == Catch::Approx(0.8).epsilon(0.01));
  // The channels stay apart.
  for (size_t i = 100; i < frames - 100; ++i) {
    REQUIRE(out[i * 2] == Catch::Approx(-out[i * 2 + 1]).margin(1e-6));
  }
}

REX_TEST_CASE("xmp: the resampler passes 48 kHz through unchanged", "[xam][xmp]") {
  StereoResampler resampler(48000);
  const std::vector<f32> in = {0.1f, 0.2f, 0.3f, 0.4f};
  std::vector<f32> out;
  resampler.Process(in, out);
  CHECK(out == in);
}

// --- Playlist state --------------------------------------------------------------------------

REX_TEST_CASE("xmp: play, pause, continue and stop change the state and notify once each",
              "[xam][xmp]") {
  StatePlayer p;
  p.player.AddPlaylist(MakePlaylist(5, {u"game:\\a.wma", u"game:\\b.wma"}));
  CHECK(p.player.GetState() == XMPPlayer::State::kIdle);
  CHECK_FALSE(p.player.Play(6, 0));
  REQUIRE(p.player.Play(5, 0));
  CHECK(p.player.GetState() == XMPPlayer::State::kPlaying);
  p.player.Continue();  // Not paused: nothing changes.
  p.player.Pause();
  CHECK(p.player.GetState() == XMPPlayer::State::kPaused);
  p.player.Pause();
  p.player.Continue();
  CHECK(p.player.GetState() == XMPPlayer::State::kPlaying);
  p.player.Stop();
  CHECK(p.player.GetState() == XMPPlayer::State::kIdle);
  CHECK(p.player.GetCurrentSong() == nullptr);
  p.player.Pause();  // Idle: nothing changes.
  using S = XMPPlayer::State;
  CHECK(p.notes.Get() == std::vector<S>{S::kPlaying, S::kPaused, S::kPlaying, S::kIdle});
}

REX_TEST_CASE("xmp: play starts at the song asked for, and next and previous wrap", "[xam][xmp]") {
  StatePlayer p;
  p.player.AddPlaylist(MakePlaylist(5, {u"a", u"b", u"c"}, 100));
  REQUIRE(p.player.Play(5, 101));
  CHECK(p.player.GetCurrentIndex() == 1);
  CHECK(p.player.GetCurrentSong()->file_path == u"b");
  CHECK(p.player.Next());
  CHECK(p.player.GetCurrentIndex() == 2);
  CHECK(p.player.Next());
  CHECK(p.player.GetCurrentIndex() == 0);
  CHECK(p.player.Previous());
  CHECK(p.player.GetCurrentIndex() == 2);
  // An unknown song starts the playlist from the top.
  REQUIRE(p.player.Play(5, 999));
  CHECK(p.player.GetCurrentIndex() == 0);
  // Next on a paused player plays.
  p.player.Pause();
  CHECK(p.player.Next());
  CHECK(p.player.GetState() == XMPPlayer::State::kPlaying);
}

REX_TEST_CASE("xmp: shuffle never repeats the song that just played", "[xam][xmp]") {
  StatePlayer p;
  p.player.AddPlaylist(MakePlaylist(5, {u"a", u"b", u"c", u"d"}));
  p.player.SetBehavior(XMPPlayer::PlaybackMode::kShuffle, XMPPlayer::RepeatMode::kPlaylist, 0);
  REQUIRE(p.player.Play(5, 0));
  std::vector<int> seen(4, 0);
  for (int i = 0; i < 200; ++i) {
    const size_t before = p.player.GetCurrentIndex();
    REQUIRE(p.player.Next());
    const size_t after = p.player.GetCurrentIndex();
    REQUIRE(after < 4);
    REQUIRE(after != before);
    ++seen[after];
  }
  for (int count : seen) {
    CHECK(count > 20);
  }
}

REX_TEST_CASE("xmp: deleting the playing playlist stops playback", "[xam][xmp]") {
  StatePlayer p;
  p.player.AddPlaylist(MakePlaylist(5, {u"a"}));
  p.player.AddPlaylist(MakePlaylist(6, {u"b"}));
  REQUIRE(p.player.Play(5, 0));
  CHECK(p.player.RemovePlaylist(6));
  CHECK(p.player.GetState() == XMPPlayer::State::kPlaying);
  CHECK(p.player.RemovePlaylist(5));
  CHECK(p.player.GetState() == XMPPlayer::State::kIdle);
  CHECK_FALSE(p.player.RemovePlaylist(5));
  CHECK_FALSE(p.player.Next());
}

REX_TEST_CASE("xmp: an empty playlist plays nothing", "[xam][xmp]") {
  StatePlayer p;
  p.player.AddPlaylist(MakePlaylist(5, {}));
  REQUIRE(p.player.Play(5, 0));
  CHECK(p.player.GetState() == XMPPlayer::State::kIdle);
  CHECK_FALSE(p.player.Next());
  CHECK_FALSE(p.player.Previous());
}

REX_TEST_CASE("xmp: the title volume starts at -12 dB and is kept between 0 and 1", "[xam][xmp]") {
  StatePlayer p;
  CHECK(p.player.GetVolume() == XMPPlayer::kDefaultVolume);
  p.player.SetVolume(0.25f);
  CHECK(p.player.GetVolume() == 0.25f);
  p.player.SetVolume(3.0f);
  CHECK(p.player.GetVolume() == 1.0f);
  p.player.SetVolume(-1.0f);
  CHECK(p.player.GetVolume() == 0.0f);
  p.player.SetVolume(std::nanf(""));
  CHECK(p.player.GetVolume() == 0.0f);
}

// --- Playback --------------------------------------------------------------------------------

REX_TEST_CASE("xmp: songs play in order into the front channels and the playlist ends",
              "[xam][xmp]") {
  TonePlayer p;
  p.files["game:\\one.wma"] = "tone 1000 4800 48000";   // 0.1 s, 18.75 frames.
  p.files["game:\\two.mp3"] = "tone 1000 2205 22050";   // 0.1 s at 22.05 kHz.
  p.player->AddPlaylist(MakePlaylist(5, {u"game:\\one.wma", u"game:\\two.mp3"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kNoRepeat, 0);
  p.player->SetVolume(1.0f);
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));
  using S = XMPPlayer::State;
  CHECK(p.notes.Get() == std::vector<S>{S::kPlaying, S::kIdle});
  const auto stats = p.player->GetStats();
  CHECK(stats.songs_started == 2);
  CHECK(stats.songs_finished == 2);
  CHECK(stats.songs_failed == 0);

  const auto frames = p.Frames();
  // 19 frames for each song (the last one padded with silence); the resampler holds back two.
  CHECK(frames.size() >= 38);
  CHECK(frames.size() <= 40);
  f32 front = 0.0f;
  f32 others = 0.0f;
  for (const auto& frame : frames) {
    REQUIRE(frame.size() == rex::apu::kAudioFrameSamples);
    for (u32 ch = 0; ch < rex::apu::kAudioFrameChannels; ++ch) {
      for (u32 i = 0; i < kFrame; ++i) {
        const f32 v = std::abs(frame[ch * kFrame + i]);
        (ch < 2 ? front : others) = std::max(ch < 2 ? front : others, v);
      }
    }
  }
  CHECK(front == Catch::Approx(0.5).epsilon(0.02));
  CHECK(others == 0.0f);
  // The stream closes when playback stops.
  REQUIRE(WaitUntil([&] {
    std::lock_guard lock(p.output->mutex);
    return p.output->closes == p.output->opens;
  }));
}

REX_TEST_CASE("xmp: repeat starts the playlist again", "[xam][xmp]") {
  TonePlayer p;
  p.files["a"] = "tone 500 960 48000";
  p.files["b"] = "tone 500 960 48000";
  p.player->AddPlaylist(MakePlaylist(5, {u"a", u"b"}));
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(WaitUntil([&] { return p.player->GetStats().songs_finished >= 5; }));
  CHECK(p.player->GetState() == XMPPlayer::State::kPlaying);
  p.player->Stop();
  CHECK(p.player->GetState() == XMPPlayer::State::kIdle);
}

REX_TEST_CASE("xmp: a song that does not load is skipped, and a playlist of only those stops",
              "[xam][xmp]") {
  TonePlayer p;
  p.files["good"] = "tone 500 960 48000";
  p.files["bad"] = "not a song";
  p.player->AddPlaylist(MakePlaylist(5, {u"missing", u"bad", u"good"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kNoRepeat, 0);
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));
  auto stats = p.player->GetStats();
  CHECK(stats.songs_failed == 2);
  CHECK(stats.songs_finished == 1);

  p.player->AddPlaylist(MakePlaylist(6, {u"missing", u"bad"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kPlaylist, 0);
  REQUIRE(p.player->Play(6, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));
  stats = p.player->GetStats();
  CHECK(stats.songs_failed == 4);
}

REX_TEST_CASE("xmp: the title and user volumes scale the music", "[xam][xmp]") {
  TonePlayer p;
  p.files["a"] = "tone 1000 9600 48000";
  p.player->AddPlaylist(MakePlaylist(5, {u"a"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kNoRepeat, 0);
  p.player->SetVolume(0.5f);
  p.user_gain = 0.5f;
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));
  f32 peak = 0.0f;
  for (const auto& frame : p.Frames()) {
    for (u32 i = 0; i < kFrame * 2; ++i) {
      peak = std::max(peak, std::abs(frame[i]));
    }
  }
  CHECK(peak == Catch::Approx(0.5 * 0.25).epsilon(0.02));
}

namespace {

/** The largest front channel sample of the stream frames. */
f32 FrontPeak(const std::vector<std::vector<f32>>& frames) {
  f32 peak = 0.0f;
  for (const auto& frame : frames) {
    for (u32 i = 0; i < kFrame * 2; ++i) {
      peak = std::max(peak, std::abs(frame[i]));
    }
  }
  return peak;
}

/** The captured frames joined into one interleaved stereo signal. */
std::vector<f32> JoinCaptured(const std::vector<std::vector<f32>>& frames) {
  std::vector<f32> joined;
  for (const auto& frame : frames) {
    REQUIRE(frame.size() == XMPPlayer::kCaptureFrameSamples);
    joined.insert(joined.end(), frame.begin(), frame.end());
  }
  return joined;
}

}  // namespace

REX_TEST_CASE("xmp: a captured song the title renders goes to it before its volume, the stream "
              "is silent",
              "[xam][xmp]") {
  TonePlayer p;
  p.files["a"] = "tone 1000 9600 48000";  // 0.2 s.
  p.player->AddPlaylist(MakePlaylist(5, {u"a"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kNoRepeat, 0);
  // As a title that captures the music: XMP volume 0, the title renders the frames.
  p.player->SetVolume(0.0f);
  p.user_gain = 0.5f;
  p.player->SetCapture(true, true);
  CHECK(p.player->IsCapturing());
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));

  const auto frames = p.Frames();
  const auto captured = p.Captured();
  CHECK(frames.size() >= 37);
  CHECK(captured.size() == frames.size());
  CHECK(p.player->GetStats().frames_captured == captured.size());
  // The stream still runs (it paces the frames) but plays nothing.
  CHECK(FrontPeak(frames) == 0.0f);
  // The title gets the tone, interleaved, with the user's level and not the XMP volume of 0.
  const auto joined = JoinCaptured(captured);
  CHECK(Peak(joined, 0, 100) == Catch::Approx(0.5 * 0.5).epsilon(0.02));
  CHECK(Peak(joined, 1, 100) == Catch::Approx(0.5 * 0.5).epsilon(0.02));
  CHECK(MeasureFrequency(joined, 0, 48000, 100) == Catch::Approx(1000.0).epsilon(0.005));
  CHECK(MeasureFrequency(joined, 1, 48000, 100) == Catch::Approx(1000.0).epsilon(0.005));
}

REX_TEST_CASE("xmp: a captured song the title does not render also plays on the stream",
              "[xam][xmp]") {
  TonePlayer p;
  p.files["a"] = "tone 1000 9600 48000";
  p.player->AddPlaylist(MakePlaylist(5, {u"a"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kNoRepeat, 0);
  p.player->SetVolume(0.5f);
  p.player->SetCapture(true, false);
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));
  CHECK(FrontPeak(p.Frames()) == Catch::Approx(0.5 * 0.5).epsilon(0.02));
  CHECK(Peak(JoinCaptured(p.Captured()), 0, 100) == Catch::Approx(0.5).epsilon(0.02));
}

REX_TEST_CASE("xmp: without a capture, nothing goes to the capture hook", "[xam][xmp]") {
  TonePlayer p;
  p.files["a"] = "tone 1000 4800 48000";
  p.player->AddPlaylist(MakePlaylist(5, {u"a"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kNoRepeat, 0);
  p.player->SetVolume(1.0f);
  p.player->SetCapture(true, true);
  p.player->SetCapture(false, true);  // Ended again before playing.
  CHECK_FALSE(p.player->IsCapturing());
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));
  CHECK(p.Captured().empty());
  CHECK(FrontPeak(p.Frames()) == Catch::Approx(0.5).epsilon(0.02));
}

REX_TEST_CASE("xmp: pause closes the stream and continue goes on with the same song",
              "[xam][xmp]") {
  TonePlayer p;
  p.files["long"] = "tone 1000 4800000 48000";  // 100 s.
  p.player->AddPlaylist(MakePlaylist(5, {u"long"}));
  {
    std::lock_guard lock(p.output->mutex);
    p.output->hold = true;  // The queue fills and the player waits.
  }
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(WaitUntil([&] { return p.Frames().size() == 8; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK(p.Frames().size() == 8);  // No more than the queue holds.
  p.player->Pause();
  REQUIRE(WaitUntil([&] {
    std::lock_guard lock(p.output->mutex);
    return p.output->closes == 1;
  }));
  p.player->Continue();
  REQUIRE(WaitUntil([&] { return p.Frames().size() == 16; }));
  CHECK(p.player->GetStats().songs_started == 1);
  p.player->Stop();
}

REX_TEST_CASE("xmp: with decoding off, play only changes the state", "[xam][xmp]") {
  Notifications notes;
  std::atomic<int> loads{0};
  XMPPlayer::Config config;
  config.decode = false;
  config.loader = [&](std::string_view) -> rex::Result<std::vector<u8>> {
    ++loads;
    return rex::Err<std::vector<u8>>(rex::ErrorCategory::kIO, "no");
  };
  config.on_state_changed = [&](XMPPlayer::State s) { notes.Add(s); };
  XMPPlayer player(std::move(config));
  player.AddPlaylist(MakePlaylist(5, {u"a"}));
  REQUIRE(player.Play(5, 0));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(player.GetState() == XMPPlayer::State::kPlaying);
  CHECK(loads == 0);
}

REX_TEST_CASE("xmp: a repeating playlist of songs that give no sound stops", "[xam][xmp]") {
  TonePlayer p;
  p.files["empty"] = "tone 500 0 48000";
  p.player->AddPlaylist(MakePlaylist(5, {u"empty", u"empty"}));
  p.player->SetBehavior(XMPPlayer::PlaybackMode::kInOrder, XMPPlayer::RepeatMode::kPlaylist, 0);
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(p.notes.WaitFor(XMPPlayer::State::kIdle));
  CHECK(p.player->GetStats().songs_failed == 2);
}

REX_TEST_CASE("xmp: shutdown stops playback, closes the stream and plays nothing after",
              "[xam][xmp]") {
  TonePlayer p;
  p.files["long"] = "tone 1000 4800000 48000";
  p.player->AddPlaylist(MakePlaylist(5, {u"long"}));
  {
    std::lock_guard lock(p.output->mutex);
    p.output->hold = true;  // The worker fills the queue and waits.
  }
  REQUIRE(p.player->Play(5, 0));
  REQUIRE(WaitUntil([&] { return p.Frames().size() == 8; }));
  p.player->Shutdown();
  CHECK(p.player->GetState() == XMPPlayer::State::kIdle);
  {
    std::lock_guard lock(p.output->mutex);
    CHECK(p.output->opens == 1);
    CHECK(p.output->closes == 1);
  }
  const size_t frames = p.Frames().size();
  REQUIRE(p.player->Play(5, 0));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(p.Frames().size() == frames);
  CHECK(p.player->GetStats().songs_started == 1);
}
