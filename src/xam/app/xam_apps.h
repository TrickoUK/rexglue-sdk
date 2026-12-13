/**
 * @file        xam/app/xam_apps.h
 * @brief       The XAM, XGI, XLiveBase and XMP apps that serve guest app messages
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/kernel/xam/apps/xam_app.h, xgi_app.h,
 *              xlivebase_app.h and xmp_app.h (Ben Vanik, 2015 to 2020).
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>
#include <rex/xam/achievement_manager.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/app_manager.h>
#include <rex/platform/lock_order.h>
#include <rex/kernel/title_audio.h>

#include "xam/app/xmp_player.h"

namespace rex {
namespace xam {

namespace apps {

/** XAM app 0xFE, which serves content enumeration messages. */
class XAMApp : public rex::xam::XAMApplet {
 public:
  /**
   * @param title The kernel interfaces of the title the app serves.
   */
  XAMApp(const XAMKernelInterfaces& title, rex::xam::IContentManager& content);

  kernel::X_HRESULT DispatchMessageSync(u32 message, u32 buffer_ptr, u32 buffer_length) override;

 private:
  rex::xam::IContentManager& content_;
};

/** XGI app 0xFB, which serves XGI messages such as user contexts and properties. */
class XGIApp : public rex::xam::XAMApplet {
 public:
  /**
   * @param title The kernel interfaces of the title the app serves.
   * @param achievements The achievement manager of the title.
   */
  XGIApp(const XAMKernelInterfaces& title, rex::xam::IAchievementManager& achievements);

  kernel::X_HRESULT DispatchMessageSync(u32 message, u32 buffer_ptr, u32 buffer_length) override;

 private:
  rex::xam::IAchievementManager& achievements_;
};

/** XLiveBase app 0xFC, which serves online service queries such as the logon ID and NAT type. */
class XLiveBaseApp : public rex::xam::XAMApplet {
 public:
  /**
   * @param title The kernel interfaces of the title the app serves.
   */
  explicit XLiveBaseApp(const XAMKernelInterfaces& title);

  kernel::X_HRESULT DispatchMessageSync(u32 message, u32 buffer_ptr, u32 buffer_length) override;
};

/** XMP app 0xFA, which serves the music player state and title playlists. */
class XMPApp : public rex::xam::XAMApplet {
 public:
  using State = XMPPlayer::State;
  using PlaybackMode = XMPPlayer::PlaybackMode;
  using RepeatMode = XMPPlayer::RepeatMode;
  using Song = XMPSong;
  using Playlist = XMPPlaylist;
  /** Which side controls playback, as XMPSetPlaybackController names it. */
  // NOLINTNEXTLINE(performance-enum-size): holds the title u32 unchanged
  enum class PlaybackController : u32 {
    kTitle = 0,   /**< The title plays its own playlists. */
    kUser = 1,    /**< The user's music from the system player. */
    kDash = 2,    /**< The dashboard. */
    kMCE = 3,     /**< Media Center. */
    kRestore = 4, /**< A request only: give control back, which here is to the title. */
  };

  /**
   * @param title The kernel interfaces of the title the app serves.
   */
  explicit XMPApp(const XAMKernelInterfaces& title);
  /**
   * @param title The kernel interfaces of the title the app serves.
   * @param config How the player loads, decodes and outputs songs.
   */
  XMPApp(const XAMKernelInterfaces& title, XMPPlayer::Config config);
  ~XMPApp() override;

  /**
   * Writes the playback state.
   *
   * @param state_ptr Guest address that receives the State value.
   * @return X_E_SUCCESS.
   */
  kernel::X_HRESULT XMPGetStatus(u32 state_ptr);

  /**
   * Creates a playlist from songs in guest memory.
   *
   * @param songs_ptr Guest address of the song descriptors, or 0 for an empty playlist.
   * @param song_count Number of song descriptors.
   * @param playlist_name_ptr Guest address of the playlist name, used only for logging.
   * @param playlist_name The playlist name as a UTF-16 string.
   * @param flags Playlist flags.
   * @param out_song_handles Guest address of an array that receives the song handles, or 0 to skip.
   * @param out_playlist_handle Guest address that receives the playlist handle, or 0 to skip.
   * @return X_E_SUCCESS.
   */
  kernel::X_HRESULT XMPCreateTitlePlaylist(u32 songs_ptr, u32 song_count, u32 playlist_name_ptr,
                                           const std::u16string& playlist_name, u32 flags,
                                           u32 out_song_handles, u32 out_playlist_handle);
  /**
   * Deletes a playlist and stops playback when it was the active one.
   *
   * @return X_E_SUCCESS, or X_E_NOTFOUND when the handle is unknown.
   */
  kernel::X_HRESULT XMPDeleteTitlePlaylist(u32 playlist_handle);
  /**
   * Starts playing a playlist.
   *
   * @param song_handle Handle of the song to start with, 0 for the first.
   * @return X_E_SUCCESS, or X_E_NOTFOUND when the handle is unknown.
   */
  kernel::X_HRESULT XMPPlayTitlePlaylist(u32 playlist_handle, u32 song_handle);
  /**
   * Resumes paused playback.
   *
   * @return X_E_SUCCESS.
   */
  kernel::X_HRESULT XMPContinue();
  /**
   * Stops playback and clears the active playlist.
   *
   * @param no_wait The title does not wait for the stop, the same here.
   * @return X_E_SUCCESS.
   */
  kernel::X_HRESULT XMPStop(u32 no_wait);
  /**
   * Pauses playback when a song is playing.
   *
   * @return X_E_SUCCESS.
   */
  kernel::X_HRESULT XMPPause();
  /**
   * Advances to the next song of the active playlist, wrapping at the end.
   *
   * @return X_E_SUCCESS, or X_E_NOTFOUND when no playlist is active.
   */
  kernel::X_HRESULT XMPNext();
  /**
   * Moves to the previous song of the active playlist, wrapping at the start.
   *
   * @return X_E_SUCCESS, or X_E_NOTFOUND when no playlist is active.
   */
  kernel::X_HRESULT XMPPrevious();

  /**
   * XMPCaptureOutput: hands the music to a title callback. The audio worker calls
   * `callback(buffer, context, title_renders)` once per 256 sample frame while music plays, right
   * before the title's render callback (ITitleAudio::SetFrameHook), with `buffer` the guest address
   * of 512 big-endian floats (interleaved stereo at 48 kHz, before the title's XMP volume). The
   * title may submit `buffer` itself to an XAudio voice, so it is only written between the title's
   * mixes. When `title_render` is set and the title controls playback, the title plays the frames
   * and the XMP stream is silent. Rule from xenia-edge (AudioMediaPlayer::SetCaptureCallback and
   * Pump, run on its audio worker). A zero callback ends the capture; a change waits for a
   * callback in progress, unless the callback itself makes it. REX_XMP_CAPTURE=0 refuses the call
   * (X_E_FAIL), as before the capture was supported.
   *
   * @return X_E_SUCCESS, or X_E_FAIL when refused or no buffer could be allocated.
   */
  kernel::X_HRESULT XMPCaptureOutput(u32 callback, u32 context, bool title_render);

  kernel::X_HRESULT DispatchMessageSync(u32 message, u32 buffer_ptr, u32 buffer_length) override;

  /** Stops playback for good as the title stops; the workers end on their own. */
  void StopTitleAudio();

  /** For tests: where the frame hook goes instead of the title's audio worker. */
  void UseTitleAudio(kernel::ITitleAudio* audio) { title_audio_ = audio; }

  /** The player, for tests. */
  XMPPlayer& GetPlayer() { return *player_; }

  /** The player settings from the xmp settings, a loader on the title's file system and the audio output. */
  static XMPPlayer::Config MakeDefaultConfig(const XAMKernelInterfaces& title);

 private:
  static const u32 kMsgStateChanged = 0x0A000001;
  static const u32 kMsgPlaybackBehaviorChanged = 0x0A000002;
  static const u32 kMsgPlaybackControllerChanged = 0x0A000003;

  void BroadcastNotification(u32 id, u32 data);
  /** Tells the player and the capture worker whether the title renders the captured music. */
  void UpdateCaptureRouting();
  /** Ends the capture; with `remove_hook`, also removes the frame hook (waiting for a call). */
  void StopCapture(bool remove_hook);
  /** The frame hook that hands the queued music frames to the title's callback. */
  kernel::AudioFrameHook MakeCaptureHook();

  struct Capture;
  /** The capture state, shared with the frame hook and the player's capture hook. */
  std::shared_ptr<Capture> capture_;
  /** Where the frame hook is installed, null until the first capture. */
  kernel::ITitleAudio* hook_owner_ = nullptr;
  std::mutex hook_mutex_; /**< Guards hook_owner_; taken before capture_->mutex, never inside it. */
  bool HasFrameHook();
  kernel::ITitleAudio* title_audio_ = nullptr;

  std::atomic<PlaybackController> controller_{PlaybackController::kTitle};
  std::atomic<bool> controller_locked_{false};

  std::unique_ptr<XMPPlayer> player_;
  rex::platform::RankedMutex mutex_{rex::platform::LockRank::kLeaf};
  u32 next_playlist_handle_ = 1;
  u32 next_song_handle_ = 1;
};

}  // namespace apps

}  // namespace xam
}  // namespace rex
