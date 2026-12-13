#include "xam/app/xmp_player.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>

#include <rex/apu/audio_system.h>
#include <rex/module.h>
#include <rex/platform/thread.h>
#include <rex/string/text.h>

#include "xam/app/xmp_decoder.h"
#include "xam/categories.h"

namespace rex::xam::apps {

namespace {

constexpr u32 kFrameSamples = apu::kAudioChannelSamples;
constexpr auto kFramePeriod =
    std::chrono::nanoseconds(1'000'000'000LL * apu::kAudioChannelSamples / apu::kAudioSampleRate);

class AudioSystemMusicOutput final : public IMusicOutput {
 public:
  explicit AudioSystemMusicOutput(apu::IAudioSystem& audio) : audio_(audio) {}
  ~AudioSystemMusicOutput() override { Close(); }

  Result<void> Open(MoveOnlyFunction<void()> on_frame_played) override {
    Close();
    auto stream = audio_.OpenStream(std::move(on_frame_played));
    if (!stream) {
      return Err(stream.error());
    }
    stream_ = *stream;
    return Ok();
  }

  void Close() override {
    if (stream_) {
      audio_.CloseStream(*stream_);
      stream_.reset();
    }
  }

  Result<void> Submit(std::span<const f32, apu::kAudioFrameSamples> frame) override {
    if (!stream_) {
      return Err(ErrorCategory::kRuntime, "the music stream is not open");
    }
    return audio_.Submit(*stream_, frame);
  }

  u32 GetQueueDepth() const override { return audio_.GetSettings().max_queued_frames.Get(); }

 private:
  apu::IAudioSystem& audio_;
  std::optional<apu::AudioStreamID> stream_;
};

f64 ToDecibels(f64 level) {
  return level > 0.0 ? 20.0 * std::log10(level) : -200.0;
}

}  // namespace

std::unique_ptr<IMusicOutput> CreateAudioSystemMusicOutput() {
  apu::IAudioSystem* audio = REX_INTERFACE(apu::IAudioSystem);
  if (!audio) {
    return nullptr;
  }
  return std::make_unique<AudioSystemMusicOutput>(*audio);
}

XMPPlayer::XMPPlayer(Config config) : config_(std::move(config)) {}

XMPPlayer::~XMPPlayer() {
  Shutdown();
}

void XMPPlayer::RequestStop() {
  {
    std::lock_guard lock(mutex_);
    quit_ = true;
    // The title is stopping: no notification is sent for this.
    active_.reset();
    index_ = 0;
    ++song_serial_;
    state_ = State::kIdle;
    pending_notifications_.clear();
  }
  wake_.notify_all();
}

void XMPPlayer::Shutdown() {
  RequestStop();
  if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
    worker_.join();
  }
}

void XMPPlayer::AddPlaylist(std::unique_ptr<XMPPlaylist> playlist) {
  std::lock_guard lock(mutex_);
  const u32 handle = playlist->handle;
  playlists_.insert_or_assign(handle, std::shared_ptr<XMPPlaylist>(std::move(playlist)));
}

bool XMPPlayer::RemovePlaylist(u32 handle) {
  {
    std::lock_guard lock(mutex_);
    auto it = playlists_.find(handle);
    if (it == playlists_.end()) {
      return false;
    }
    if (active_ == it->second) {
      active_.reset();
      index_ = 0;
      ++song_serial_;
      SetStateLocked(State::kIdle);
    }
    playlists_.erase(it);
  }
  wake_.notify_all();
  DeliverNotifications();
  return true;
}

bool XMPPlayer::Play(u32 playlist_handle, u32 song_handle) {
  {
    std::lock_guard lock(mutex_);
    auto it = playlists_.find(playlist_handle);
    if (it == playlists_.end()) {
      return false;
    }
    active_ = it->second;
    index_ = 0;
    failures_in_row_ = 0;
    ++song_serial_;
    const auto& songs = active_->songs;
    if (songs.empty()) {
      REXXAM_WARN("XMP: playlist {:08X} has no songs, nothing plays", playlist_handle);
      SetStateLocked(State::kIdle);
    } else {
      bool found = song_handle == 0;
      if (song_handle) {
        auto song = std::ranges::find_if(songs, [&](const auto& s) { return s->handle == song_handle; });
        if (song != songs.end()) {
          index_ = static_cast<size_t>(song - songs.begin());
          found = true;
        } else {
          REXXAM_WARN("XMP: song {:08X} is not in playlist {:08X}, playing its first song",
                      song_handle, playlist_handle);
        }
      }
      if (found && song_handle == 0 && playback_mode_ == PlaybackMode::kShuffle) {
        index_ = PickShuffledLocked(songs.size());
      }
      SetStateLocked(State::kPlaying);
      if (config_.decode) {
        StartWorkerLocked();
      }
    }
  }
  wake_.notify_all();
  DeliverNotifications();
  return true;
}

void XMPPlayer::Pause() {
  {
    std::lock_guard lock(mutex_);
    if (state_ == State::kPlaying) {
      SetStateLocked(State::kPaused);
    }
  }
  wake_.notify_all();
  DeliverNotifications();
}

void XMPPlayer::Continue() {
  {
    std::lock_guard lock(mutex_);
    if (state_ == State::kPaused) {
      SetStateLocked(State::kPlaying);
    }
  }
  wake_.notify_all();
  DeliverNotifications();
}

void XMPPlayer::Stop() {
  {
    std::lock_guard lock(mutex_);
    active_.reset();
    index_ = 0;
    ++song_serial_;
    SetStateLocked(State::kIdle);
  }
  wake_.notify_all();
  DeliverNotifications();
}

bool XMPPlayer::Next() {
  {
    std::lock_guard lock(mutex_);
    if (!active_ || active_->songs.empty()) {
      return false;
    }
    const size_t count = active_->songs.size();
    index_ = playback_mode_ == PlaybackMode::kShuffle ? PickShuffledLocked(index_)
                                                      : (index_ + 1) % count;
    failures_in_row_ = 0;
    ++song_serial_;
    SetStateLocked(State::kPlaying);
    if (config_.decode) {
      StartWorkerLocked();
    }
  }
  wake_.notify_all();
  DeliverNotifications();
  return true;
}

bool XMPPlayer::Previous() {
  {
    std::lock_guard lock(mutex_);
    if (!active_ || active_->songs.empty()) {
      return false;
    }
    const size_t count = active_->songs.size();
    index_ = index_ ? index_ - 1 : count - 1;
    failures_in_row_ = 0;
    ++song_serial_;
    SetStateLocked(State::kPlaying);
    if (config_.decode) {
      StartWorkerLocked();
    }
  }
  wake_.notify_all();
  DeliverNotifications();
  return true;
}

void XMPPlayer::SetVolume(f32 volume) {
  std::lock_guard lock(mutex_);
  volume_ = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 0.0f;
}

f32 XMPPlayer::GetVolume() const {
  std::lock_guard lock(mutex_);
  return volume_;
}

void XMPPlayer::SetBehavior(PlaybackMode playback_mode, RepeatMode repeat_mode, u32 flags) {
  std::lock_guard lock(mutex_);
  playback_mode_ = playback_mode;
  repeat_mode_ = repeat_mode;
  playback_flags_ = flags;
}

XMPPlayer::PlaybackMode XMPPlayer::GetPlaybackMode() const {
  std::lock_guard lock(mutex_);
  return playback_mode_;
}

XMPPlayer::RepeatMode XMPPlayer::GetRepeatMode() const {
  std::lock_guard lock(mutex_);
  return repeat_mode_;
}

u32 XMPPlayer::GetPlaybackFlags() const {
  std::lock_guard lock(mutex_);
  return playback_flags_;
}

void XMPPlayer::SetCapture(bool capture, bool title_renders) {
  std::lock_guard lock(mutex_);
  capture_ = capture;
  capture_title_renders_ = capture && title_renders;
}

bool XMPPlayer::IsCapturing() const {
  std::lock_guard lock(mutex_);
  return capture_;
}

XMPPlayer::State XMPPlayer::GetState() const {
  std::lock_guard lock(mutex_);
  return state_;
}

std::shared_ptr<const XMPSong> XMPPlayer::GetCurrentSong() const {
  std::lock_guard lock(mutex_);
  if (!active_ || index_ >= active_->songs.size()) {
    return nullptr;
  }
  return active_->songs[index_];
}

size_t XMPPlayer::GetCurrentIndex() const {
  std::lock_guard lock(mutex_);
  return index_;
}

bool XMPPlayer::HasPlaylist(u32 handle) const {
  std::lock_guard lock(mutex_);
  return playlists_.contains(handle);
}

XMPPlayer::Stats XMPPlayer::GetStats() const {
  std::lock_guard lock(mutex_);
  return stats_;
}

bool XMPPlayer::SetStateLocked(State state) {
  if (state_ == state) {
    return false;
  }
  state_ = state;
  pending_notifications_.push_back(state);
  return true;
}

void XMPPlayer::DeliverNotifications() {
  // Changes are queued under the state lock in the order they happen and sent in that order, so a
  // title never sees an older state after a newer one when the worker and a title thread race.
  std::lock_guard deliver(notify_mutex_);
  for (;;) {
    State state;
    {
      std::lock_guard lock(mutex_);
      if (pending_notifications_.empty()) {
        return;
      }
      state = pending_notifications_.front();
      pending_notifications_.pop_front();
    }
    if (config_.on_state_changed) {
      config_.on_state_changed(state);
    }
  }
}

size_t XMPPlayer::PickShuffledLocked(size_t avoid) {
  const size_t count = active_ ? active_->songs.size() : 0;
  if (count <= 1) {
    return 0;
  }
  // A song other than `avoid` (avoid == count accepts every song).
  const size_t choices = avoid < count ? count - 1 : count;
  size_t pick = std::uniform_int_distribution<size_t>(0, choices - 1)(random_);
  if (avoid < count && pick >= avoid) {
    ++pick;
  }
  return pick;
}

void XMPPlayer::StartWorkerLocked() {
  if (!worker_.joinable() && !quit_) {
    worker_ = std::thread([this] { WorkerMain(); });
  }
}

void XMPPlayer::SongEnded(u64 serial, bool failed) {
  {
    std::lock_guard lock(mutex_);
    if (failed) {
      ++stats_.songs_failed;
    } else {
      ++stats_.songs_finished;
    }
    if (serial != song_serial_ || state_ == State::kIdle) {
      return;  // The title already moved on.
    }
    const size_t count = active_ ? active_->songs.size() : 0;
    failures_in_row_ = failed ? failures_in_row_ + 1 : 0;
    if (count == 0 || failures_in_row_ >= count) {
      if (count) {
        REXXAM_WARN("XMP: no song of the playlist could be played, playback stops");
      }
      active_.reset();
      index_ = 0;
      ++song_serial_;
      SetStateLocked(State::kIdle);
    } else if (playback_mode_ == PlaybackMode::kShuffle) {
      index_ = PickShuffledLocked(index_);
      ++song_serial_;
    } else if (index_ + 1 < count) {
      ++index_;
      ++song_serial_;
    } else if (repeat_mode_ == RepeatMode::kNoRepeat) {
      REXXAM_INFO("XMP: the playlist ended");
      active_.reset();
      index_ = 0;
      ++song_serial_;
      SetStateLocked(State::kIdle);
    } else {
      index_ = 0;
      ++song_serial_;
    }
  }
  wake_.notify_all();
  DeliverNotifications();
}

void XMPPlayer::WorkerMain() {
  platform::SetCurrentThreadName("XMP Music Player");

  std::unique_ptr<IMusicOutput> output;
  bool output_made = false;
  bool warned_no_output = false;
  bool output_open = false;
  bool paced_by_clock = false;
  auto clock_next = std::chrono::steady_clock::now();

  std::unique_ptr<ISongDecoder> decoder;
  std::unique_ptr<StereoResampler> resampler;
  std::vector<f32> decoded;
  std::vector<f32> ready;  // 48 kHz stereo waiting to be queued.
  size_t ready_pos = 0;
  bool song_done = false;  // The decoder reached the end; `ready` holds the rest.
  bool song_had_samples = false;
  u64 loaded_serial = 0;
  f32 applied_gain = 0.0f;
  bool gain_set = false;

  // Level of the current song after the title's volume, for the log.
  u64 song_frames = 0;
  f64 song_peak = 0.0;
  f64 song_square_sum = 0.0;
  std::string song_label;
  bool song_captured = false;  // The title captured the last frame.
  auto log_song_level = [&](std::string_view what) {
    const f64 seconds = static_cast<f64>(song_frames) * kFrameSamples / apu::kAudioSampleRate;
    const f64 samples = static_cast<f64>(song_frames) * kFrameSamples * 2;
    const f64 rms = samples > 0 ? std::sqrt(song_square_sum / samples) : 0.0;
    REXXAM_INFO("XMP: {} {}: {:.1f} s queued, peak {:.1f} dBFS, rms {:.1f} dBFS{}", what,
                song_label, seconds, ToDecibels(song_peak), ToDecibels(rms),
                song_captured ? " (captured by the title)" : "");
  };

  std::array<f32, apu::kAudioFrameSamples> frame{};
  std::array<f32, kCaptureFrameSamples> captured{};

  for (;;) {
    std::shared_ptr<XMPSong> to_load;
    size_t load_index = 0;
    size_t load_count = 0;
    f32 title_volume = 1.0f;
    bool capture = false;
    bool title_renders = false;
    {
      std::unique_lock lock(mutex_);
      if (state_ != State::kPlaying && output_open) {
        lock.unlock();
        output->Close();
        output_open = false;
        continue;
      }
      wake_.wait(lock, [&] {
        return quit_ || (state_ != State::kPlaying && output_open) ||
               (state_ == State::kPlaying &&
                (song_serial_ != loaded_serial || !output_open || paced_by_clock || credits_ > 0));
      });
      if (quit_) {
        break;
      }
      if (state_ != State::kPlaying) {
        continue;  // Paused or stopped: the stream closes at the top of the loop.
      }
      if (song_serial_ != loaded_serial) {
        loaded_serial = song_serial_;
        if (active_ && index_ < active_->songs.size()) {
          to_load = active_->songs[index_];
          load_index = index_;
          load_count = active_->songs.size();
        }
        if (decoder && song_frames) {
          log_song_level("left");
        }
        decoder.reset();
        resampler.reset();
        ready.clear();
        ready_pos = 0;
        song_done = false;
        song_had_samples = false;
        song_frames = 0;
        song_peak = 0.0;
        song_square_sum = 0.0;
      }
      title_volume = volume_;
      capture = capture_ && config_.capture;
      title_renders = capture && capture_title_renders_;
    }

    if (to_load) {
      if (paced_by_clock && !output_open) {
        // The stream did not open for the last song; try again for this one.
        paced_by_clock = false;
        output_made = false;
      }
      const std::string path = string::ToUTF8(to_load->file_path);
      song_label = std::format("song {}/{} '{}'", load_index + 1, load_count, path);
      {
        std::lock_guard lock(mutex_);
        ++stats_.songs_started;
      }
      auto data = config_.loader ? config_.loader(path)
                                 : Err<std::vector<u8>>(ErrorCategory::kIO, "no song loader");
      if (!data) {
        REXXAM_WARN("XMP: {} did not load: {}", song_label, data.error().message);
        SongEnded(loaded_serial, true);
        continue;
      }
      const size_t bytes = data->size();
      Result<std::unique_ptr<ISongDecoder>> opened =
          config_.open_decoder ? config_.open_decoder(std::move(*data))
                               : Result<std::unique_ptr<ISongDecoder>>(nullptr);
      if (!config_.open_decoder) {
        auto ffmpeg = SongDecoder::Open(std::move(*data));
        if (ffmpeg) {
          opened = std::unique_ptr<ISongDecoder>(std::move(*ffmpeg));
        } else {
          opened = Err<std::unique_ptr<ISongDecoder>>(ffmpeg.error());
        }
      }
      if (!opened || !*opened) {
        REXXAM_WARN("XMP: {} cannot be decoded: {}", song_label,
                    opened ? std::string("no decoder") : opened.error().message);
        SongEnded(loaded_serial, true);
        continue;
      }
      decoder = std::move(*opened);
      resampler = std::make_unique<StereoResampler>(decoder->GetSampleRate());
      REXXAM_INFO("XMP: playing {} ({} bytes, {}, {} Hz, {} ch)", song_label, bytes,
                  decoder->GetDescription(), decoder->GetSampleRate(),
                  decoder->GetSourceChannels());
    }

    if (!decoder) {
      // Playing with no song to decode cannot happen; the serial changes with every song.
      std::unique_lock lock(mutex_);
      wake_.wait_for(lock, std::chrono::milliseconds(50));
      continue;
    }

    if (!output_made) {
      output_made = true;
      if (config_.make_output) {
        output = config_.make_output();
      }
      if (!output && !warned_no_output) {
        REXXAM_WARN("XMP: no audio output, songs play in silence");
        warned_no_output = true;
      }
    }
    if (!output_open && !paced_by_clock) {
      if (output) {
        u32 depth = output->GetQueueDepth();
        {
          // The callback may run before Open returns, so the credits are set first.
          std::lock_guard lock(mutex_);
          credits_ = depth;
        }
        auto opened = output->Open([this] {
          {
            std::lock_guard lock(mutex_);
            ++credits_;
          }
          wake_.notify_all();
        });
        if (opened) {
          output_open = true;
        } else {
          if (!warned_no_output) {
            REXXAM_WARN("XMP: the music stream did not open ({}), songs play in silence",
                        opened.error().message);
            warned_no_output = true;
          }
          output.reset();
          paced_by_clock = true;
          clock_next = std::chrono::steady_clock::now();
        }
      } else {
        paced_by_clock = true;
        clock_next = std::chrono::steady_clock::now();
      }
    }

    // Fill one frame of 48 kHz stereo.
    while (!song_done && ready.size() - ready_pos < size_t{kFrameSamples} * 2) {
      decoded.clear();
      const bool more = decoder->DecodeMore(decoded);
      song_had_samples = song_had_samples || !decoded.empty();
      if (!more) {
        song_done = true;
        // Three silent frames push the resampler's last input frames out.
        decoded.insert(decoded.end(), 6, 0.0f);
      }
      if (ready_pos > 0 && ready_pos >= ready.size() / 2) {
        ready.erase(ready.begin(), ready.begin() + static_cast<std::ptrdiff_t>(ready_pos));
        ready_pos = 0;
      }
      resampler->Process(decoded, ready);
    }
    const size_t available = (ready.size() - ready_pos) / 2;
    if (available == 0 && song_done) {
      log_song_level("finished");
      decoder.reset();
      // A song that gave no sound counts as failed, so a playlist of only such songs stops.
      SongEnded(loaded_serial, !song_had_samples);
      continue;
    }

    const f32 user_gain = config_.user_gain ? config_.user_gain() : 1.0f;
    const f32 user_level = std::max(user_gain, 0.0f);
    // A title that renders the captured music mixes it at its own level: the stream is silent.
    const f32 target_gain =
        title_renders ? 0.0f : std::clamp(title_volume, 0.0f, 1.0f) * user_level;
    if (!gain_set) {
      applied_gain = target_gain;
      gain_set = true;
    }
    const size_t count = std::min<size_t>(available, kFrameSamples);
    frame.fill(0.0f);
    f32* left = frame.data();
    f32* right = frame.data() + kFrameSamples;
    const f32* in = ready.data() + ready_pos;
    for (size_t i = 0; i < count; ++i) {
      // Ramp a volume change over one frame, so it does not click.
      const f32 gain =
          applied_gain + (target_gain - applied_gain) * static_cast<f32>(i + 1) / kFrameSamples;
      left[i] = in[i * 2] * gain;
      right[i] = in[i * 2 + 1] * gain;
    }
    if (capture) {
      // The captured music has the user's level but not the title's volume (xenia-edge: titles
      // that capture set the XMP volume to 0 and play the frames through their own mixer).
      captured.fill(0.0f);
      for (size_t i = 0; i < count; ++i) {
        captured[i * 2] = in[i * 2] * user_level;
        captured[i * 2 + 1] = in[i * 2 + 1] * user_level;
      }
    }
    // The level log measures what is heard: the captured music when the title renders it.
    for (size_t i = 0; i < count; ++i) {
      const f64 l = title_renders ? captured[i * 2] : left[i];
      const f64 r = title_renders ? captured[i * 2 + 1] : right[i];
      song_peak = std::max({song_peak, std::abs(l), std::abs(r)});
      song_square_sum += l * l + r * r;
    }
    applied_gain = target_gain;
    ready_pos += count * 2;
    ++song_frames;
    if (capture) {
      config_.capture(captured);
      std::lock_guard lock(mutex_);
      ++stats_.frames_captured;
    }
    if (capture != song_captured && song_frames > 1) {
      REXXAM_INFO("XMP: {} {} the title", song_label,
                  capture ? "is now captured by" : "is no longer captured by");
    }
    song_captured = capture;

    if (output_open) {
      {
        std::lock_guard lock(mutex_);
        if (credits_ > 0) {
          --credits_;
        }
      }
      if (auto submitted = output->Submit(frame); !submitted) {
        REXXAM_DEBUG("XMP: a music frame was dropped: {}", submitted.error().message);
      } else {
        std::lock_guard lock(mutex_);
        ++stats_.frames_submitted;
      }
    } else {
      {
        std::lock_guard lock(mutex_);
        ++stats_.frames_submitted;
      }
      clock_next += kFramePeriod;
      const auto now = std::chrono::steady_clock::now();
      if (clock_next < now - std::chrono::milliseconds(100)) {
        clock_next = now;
      }
      std::unique_lock lock(mutex_);
      wake_.wait_until(lock, clock_next, [&] { return quit_ || song_serial_ != loaded_serial; });
    }
  }
  if (output_open) {
    output->Close();
  }
}

}  // namespace rex::xam::apps
