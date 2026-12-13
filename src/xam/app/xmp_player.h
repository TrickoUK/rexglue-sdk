/**
 * @file        xam/app/xmp_player.h
 * @brief       Plays XMP title playlists: playlist state, song decoding and the music stream
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/apu/audio_driver.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::xam::apps {

class ISongDecoder;

/** A song added to a title playlist. */
struct XMPSong {
  /** Audio container format the title gives. The decoder probes the file and does not rely on it. */
  // NOLINTNEXTLINE(performance-enum-size): the title reads this u32 back
  enum class Format : u32 {
    kWma = 0, /**< Windows Media Audio. */
    kMp3 = 1,
  };

  u32 handle = 0;
  std::u16string file_path;
  std::u16string name;
  std::u16string artist;
  std::u16string album;
  std::u16string album_artist;
  std::u16string genre;
  u32 track_number = 0;
  u32 duration_ms = 0;
  Format format = Format::kWma;
};

/** A playlist created by the title. */
struct XMPPlaylist {
  u32 handle = 0;
  std::u16string name;
  u32 flags = 0;                               /**< Flags passed at creation. */
  std::vector<std::shared_ptr<XMPSong>> songs; /**< Songs in play order. */
};

/** Where the player sends its music, one 6 channel 48 kHz frame at a time. */
class IMusicOutput {
 public:
  virtual ~IMusicOutput() = default;

  /**
   * Opens the stream.
   *
   * @param on_frame_played Called once for every frame the output takes from the stream, on the
   *        output's own thread. It must not block.
   * @return Ok, or the reason no stream opened.
   */
  [[nodiscard]] virtual Result<void> Open(MoveOnlyFunction<void()> on_frame_played) = 0;
  /** Closes the stream and drops its queued frames. No callback runs after it returns. */
  virtual void Close() = 0;
  /** Queues a frame. Never waits. */
  [[nodiscard]] virtual Result<void> Submit(
      std::span<const f32, apu::kAudioFrameSamples> frame) = 0;
  /** The number of frames the stream may hold. */
  [[nodiscard]] virtual u32 GetQueueDepth() const = 0;
};

/** Returns an output on the app's audio system, or null when the app has none. */
std::unique_ptr<IMusicOutput> CreateAudioSystemMusicOutput();

/**
 * Keeps the title playlists and plays the active one on a worker thread: it loads each song from the
 * guest file system, decodes it, converts it to 48 kHz and queues it on a music stream of the audio
 * output with the title's volume. At the end of a song it moves on in the playback order and repeat
 * mode the title set, and reports each change of the playback state.
 */
class XMPPlayer {
 public:
  /** Playback state reported to the title. */
  enum class State : u8 {
    kIdle = 0,
    kPlaying = 1,
    kPaused = 2,
  };
  /** Playback order. */
  // NOLINTNEXTLINE(performance-enum-size): the title reads this u32 back
  enum class PlaybackMode : u32 {
    kInOrder = 0, /**< XMP_PLAYBACKMODE_INORDER. */
    kShuffle = 1, /**< XMP_PLAYBACKMODE_SHUFFLE. */
  };
  /** What happens after the last song. */
  // NOLINTNEXTLINE(performance-enum-size): the title reads this u32 back
  enum class RepeatMode : u32 {
    kPlaylist = 0, /**< XMP_REPEATMODE_PLAYLIST: start the playlist again. */
    kNoRepeat = 1, /**< XMP_REPEATMODE_NOREPEAT: stop. */
  };

  /** Samples in a captured frame: 256 stereo sample pairs, interleaved. */
  static constexpr u32 kCaptureFrameSamples = apu::kAudioChannelSamples * 2;

  /** Reads a whole file of the guest file system. */
  using SongLoader = std::function<Result<std::vector<u8>>(std::string_view guest_path)>;
  /** Opens a decoder on a loaded file. */
  using DecoderFactory =
      std::function<Result<std::unique_ptr<ISongDecoder>>(std::vector<u8> data)>;

  struct Config {
    /** When false, no song is decoded and the state changes only through the title's calls. */
    bool decode = true;
    SongLoader loader;
    /** Null opens SongDecoder, which decodes WMA and MP3 with FFmpeg. */
    DecoderFactory open_decoder;
    /** Creates the output when the first song plays. Null, or a null output, plays in silence. */
    std::function<std::unique_ptr<IMusicOutput>()> make_output;
    /** The user's music level, a factor read for every frame. Null is 1. */
    std::function<f32()> user_gain;
    /** Called after each change of the state, outside the player's lock. */
    std::function<void(State)> on_state_changed;
    /**
     * Receives every music frame while the title captures the output (SetCapture): 256 samples of
     * interleaved stereo at 48 kHz, with the user's level but not the title's volume. Called on the
     * worker thread, it must not block.
     */
    std::function<void(std::span<const f32, kCaptureFrameSamples>)> capture;
  };

  static constexpr f32 kDefaultVolume = 0.251189f;

  explicit XMPPlayer(Config config);
  /** Calls Shutdown. */
  ~XMPPlayer();

  /**
   * Stops playback and tells the worker to close the music stream and end, without waiting for it.
   * Later calls keep the playlist state but play nothing.
   */
  void RequestStop();
  /** RequestStop, then waits for the worker to end. */
  void Shutdown();
  XMPPlayer(const XMPPlayer&) = delete;
  XMPPlayer& operator=(const XMPPlayer&) = delete;

  void AddPlaylist(std::unique_ptr<XMPPlaylist> playlist);
  /** Removes a playlist, and stops playback when it is the active one. False when unknown. */
  bool RemovePlaylist(u32 handle);

  /**
   * Plays a playlist.
   *
   * @param song_handle The song to start with, 0 for the first (a random one when shuffled).
   * @return False when the playlist is unknown.
   */
  bool Play(u32 playlist_handle, u32 song_handle);
  void Pause();
  void Continue();
  void Stop();
  /** Moves to the next song and plays it. False when no playlist with songs is active. */
  bool Next();
  /** Moves to the previous song and plays it. False when no playlist with songs is active. */
  bool Previous();

  void SetVolume(f32 volume);
  [[nodiscard]] f32 GetVolume() const;
  void SetBehavior(PlaybackMode playback_mode, RepeatMode repeat_mode, u32 flags);
  [[nodiscard]] PlaybackMode GetPlaybackMode() const;
  [[nodiscard]] RepeatMode GetRepeatMode() const;
  [[nodiscard]] u32 GetPlaybackFlags() const;

  /**
   * Hands the music to the title (XMPCaptureOutput): while on, every frame also goes to
   * Config::capture. When the title renders it, the music stream plays silence in its place (it
   * still runs, so the frames keep their pace); otherwise the stream plays it as usual.
   */
  void SetCapture(bool capture, bool title_renders);
  [[nodiscard]] bool IsCapturing() const;

  [[nodiscard]] State GetState() const;
  /** The current song, empty when no playlist with songs is active. */
  [[nodiscard]] std::shared_ptr<const XMPSong> GetCurrentSong() const;
  /** The index of the current song in the active playlist. */
  [[nodiscard]] size_t GetCurrentIndex() const;
  [[nodiscard]] bool HasPlaylist(u32 handle) const;

  /** Counters for tests and logs. */
  struct Stats {
    u64 songs_started = 0;  /**< Songs the worker opened. */
    u64 songs_finished = 0; /**< Songs decoded to their end. */
    u64 songs_failed = 0;   /**< Songs that did not load or decode. */
    u64 frames_submitted = 0;
    u64 frames_captured = 0; /**< Frames handed to Config::capture. */
  };
  [[nodiscard]] Stats GetStats() const;

 private:
  void StartWorkerLocked();
  void WorkerMain();
  /** Moves on after the song of `serial` ended or failed. */
  void SongEnded(u64 serial, bool failed);
  /** Sets the state under the lock and queues its notification; returns whether it changed. */
  bool SetStateLocked(State state);
  /** Sends the queued state notifications in order, outside the state lock. */
  void DeliverNotifications();
  size_t PickShuffledLocked(size_t avoid);

  Config config_;

  std::mutex notify_mutex_; /**< Taken before mutex_, held while notifications are sent. */
  mutable std::mutex mutex_;
  std::deque<State> pending_notifications_;
  std::condition_variable wake_;
  std::unordered_map<u32, std::shared_ptr<XMPPlaylist>> playlists_;
  std::shared_ptr<XMPPlaylist> active_;
  size_t index_ = 0;
  State state_ = State::kIdle;
  PlaybackMode playback_mode_ = PlaybackMode::kInOrder;
  RepeatMode repeat_mode_ = RepeatMode::kPlaylist;
  u32 playback_flags_ = 0;
  /**
   * The title volume before the title sets one: 0.251189 (-12 dB), the value Xenia Canary reports
   * through XMPGetVolume for a title that has not set it. Titles that never call XMPSetVolume (some
   * only read it) play their songs at this level. The playback level is chosen from the measured
   * balance with the game's own sound (full-scale masters were ~13 dB over it and clipped); Canary
   * plays such titles at its XCONFIG music volume (0.7, -3 dB) instead.
   */
  f32 volume_ = kDefaultVolume;
  /** Changes whenever another song must start, so the worker drops the one it decodes. */
  u64 song_serial_ = 0;
  u32 failures_in_row_ = 0;
  u32 credits_ = 0; /**< Frames the output can still take. */
  bool quit_ = false;
  bool capture_ = false;
  bool capture_title_renders_ = false;
  Stats stats_;
  std::minstd_rand random_{0x584D50u};
  std::thread worker_;
};

}  // namespace rex::xam::apps
