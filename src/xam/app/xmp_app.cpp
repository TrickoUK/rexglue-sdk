/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "xam/app/xam_apps.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <format>

#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include <rex/logging/log_category.h>
#include "xam/categories.h"
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/title_audio.h>
#include <rex/module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/platform/thread.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include "xam/stub_log.h"
#include "xam/xam_module.h"
#include "xam/xam_state.h"

namespace rex {
namespace xam {

using namespace rex::kernel;
namespace apps {
using namespace rex::kernel;

namespace {

struct XMP_SONG_IN {
  be_u32 file_path;
  be_u32 name;
  be_u32 artist;
  be_u32 album;
  be_u32 album_artist;
  be_u32 genre;
  be_u32 track_number;
  be_u32 duration_ms;
  be_u32 format;
};
REX_STATIC_ASSERT_SIZE(XMP_SONG_IN, 36);

constexpr size_t kSongInfoTextLength = 40;

// XMP_SONGINFO as Xenia Canary lays it out: 40 character strings.
struct XMP_SONG_INFO {
  be_u32 handle;
  u8 unknown[572];
  be_u16 name[kSongInfoTextLength];
  be_u16 artist[kSongInfoTextLength];
  be_u16 album[kSongInfoTextLength];
  be_u16 album_artist[kSongInfoTextLength];
  be_u16 genre[kSongInfoTextLength];
  be_u32 track_number;
  be_u32 duration_ms;
  be_u32 format;
  be_u32 unknown_end;
};
REX_STATIC_ASSERT_SIZE(XMP_SONG_INFO, 0x3E0);
static_assert(offsetof(XMP_SONG_INFO, name) == 4 + 572);
static_assert(offsetof(XMP_SONG_INFO, track_number) == 4 + 572 + 400);

/** Writes a string into a fixed song info field, cut to fit with its terminator. */
void StoreSongText(be_u16 (&field)[kSongInfoTextLength], const std::u16string& text) {
  const size_t count = std::min(text.size(), kSongInfoTextLength - 1);
  for (size_t i = 0; i < kSongInfoTextLength; ++i) {
    field[i] = i < count ? static_cast<u16>(text[i]) : u16{0};
  }
}

}  // namespace

XMPPlayer::Config XMPApp::MakeDefaultConfig(const XAMKernelInterfaces& title) {
  XMPPlayer::Config config;
  const XMPSettings* settings = GetXMPSettings();
  config.decode = settings ? settings->music.Get() : true;
  filesystem::IFileSystem* file_system = &title.file_system;
  config.loader = [file_system](std::string_view path) -> Result<std::vector<u8>> {
    filesystem::OpenOptions options;
    options.require_file = true;
    auto opened = file_system->Open(path, options);
    if (!opened) {
      return Err<std::vector<u8>>(opened.error());
    }
    const u64 size = opened->file->GetInfo().size;
    constexpr u64 kMaxSongBytes = 256ull * 1024 * 1024;
    if (size > kMaxSongBytes) {
      return Err<std::vector<u8>>(ErrorCategory::kIO, std::format("the file is {} bytes", size));
    }
    std::vector<u8> data(static_cast<size_t>(size));
    size_t done = 0;
    while (done < data.size()) {
      auto read = opened->file->Read(std::span<u8>(data).subspan(done), done);
      if (!read) {
        return Err<std::vector<u8>>(read.error());
      }
      if (*read == 0) {
        break;
      }
      done += *read;
    }
    data.resize(done);
    return data;
  };
  config.make_output = [] { return CreateAudioSystemMusicOutput(); };
  config.user_gain = [] {
    const XMPSettings* settings = GetXMPSettings();
    return settings ? static_cast<f32>(settings->music_volume.Get()) : 1.0f;
  };
  return config;
}

XMPApp::XMPApp(const XAMKernelInterfaces& title) : XMPApp(title, MakeDefaultConfig(title)) {}

/** What the capture hook, the player's capture hook and the title's calls share. */
struct XMPApp::Capture {
  /** Frames held before the title gets the first one, against jitter between the two threads. */
  static constexpr size_t kPrebuffer = 2;
  /**
   * Frames held at most; above that the oldest is dropped. 32 frames (171 ms) take the burst the
   * player sends when a song starts (its stream's queue, 8 frames by default) and a stall of the
   * title's audio of about 120 ms; 8 frames dropped music at every song start.
   */
  static constexpr size_t kMaxQueued = 32;
  /** A render client not called for this long no longer paces the capture. */
  static constexpr auto kPaceTimeout = std::chrono::milliseconds(100);
  using Frame = std::array<f32, XMPPlayer::kCaptureFrameSamples>;

  std::mutex mutex;
  std::condition_variable idle; /**< A callback returned. */
  std::deque<Frame> frames;
  u32 callback = 0;
  u32 context = 0;
  bool title_render = false;  /**< As the title asked. */
  bool title_renders = false; /**< In effect: asked, and the title controls playback. */
  u32 buffer = 0;             /**< Guest buffer the callback gets. */
  bool quit = false;
  bool primed = false;
  bool in_call = false;
  std::thread::id call_thread;
  /** The render client whose calls pace the capture: one frame before each of its calls. */
  std::optional<u32> pace_client;
  std::chrono::steady_clock::time_point pace_seen;
  u64 calls = 0;
  u64 dropped = 0;
  u64 underruns = 0;
};

namespace {

/** REX_XMP_CAPTURE=0 refuses XMPCaptureOutput, as before the capture was supported. */
bool CaptureEnabled() {
  const char* value = std::getenv("REX_XMP_CAPTURE");
  return !(value && value[0] == '0');
}

}  // namespace

XMPApp::XMPApp(const XAMKernelInterfaces& title, XMPPlayer::Config config)
    : rex::xam::XAMApplet(title, 0xFA), capture_(std::make_shared<Capture>()) {
  if (!config.decode) {
    REXXAM_INFO("XMP: title playlist music is off (xmp.music=false)");
  }
  config.on_state_changed = [this, capture = capture_](XMPPlayer::State state) {
    if (state != XMPPlayer::State::kPlaying) {
      // Paused or stopped: the title gets no frames of the music that went before (xenia-edge
      // calls back only while playing).
      std::lock_guard lock(capture->mutex);
      capture->frames.clear();
      capture->primed = false;
    }
    BroadcastNotification(kMsgStateChanged, static_cast<u32>(state));
  };
  config.capture = [capture = capture_](std::span<const f32, XMPPlayer::kCaptureFrameSamples> in) {
    std::lock_guard lock(capture->mutex);
    if (capture->quit || !capture->callback) {
      return;
    }
    if (capture->frames.size() >= Capture::kMaxQueued) {
      // Nothing takes the frames as fast as they come (no render client, or it fell behind).
      if (capture->dropped++ == 0) {
        REXXAM_WARN("XMP: captured music frames are dropped: the title's audio does not take them");
      }
      REXXAM_DEBUG("XMP: capture queue full, frame dropped ({} so far)", capture->dropped);
      capture->frames.pop_front();
    }
    std::ranges::copy(in, capture->frames.emplace_back().begin());
  };
  player_ = std::make_unique<XMPPlayer>(std::move(config));
}

XMPApp::~XMPApp() {
  // Stops the worker before the title's state goes away.
  player_.reset();
  StopCapture(true);
  // Read before the capture lock: hook_mutex_ is never taken inside it.
  const bool has_hook = HasFrameHook();
  std::lock_guard lock(capture_->mutex);
  if (capture_->calls || capture_->dropped) {
    REXXAM_INFO("XMP: {} music frames went to the title's capture callback, {} dropped, {} "
                "underruns",
                capture_->calls, capture_->dropped, capture_->underruns);
  }
  if (capture_->buffer && !capture_->in_call && !has_hook) {
    title_.heap.SystemHeapFree(capture_->buffer);
    capture_->buffer = 0;
  }
}

bool XMPApp::HasFrameHook() {
  std::lock_guard lock(hook_mutex_);
  return hook_owner_ != nullptr;
}

void XMPApp::StopTitleAudio() {
  player_->RequestStop();
  StopCapture(false);
}

void XMPApp::StopCapture(bool remove_hook) {
  {
    std::lock_guard lock(capture_->mutex);
    capture_->quit = true;
    capture_->frames.clear();
  }
  std::lock_guard lock(hook_mutex_);
  if (remove_hook && hook_owner_) {
    // Waits for a call in progress, so the buffer can be freed after.
    hook_owner_->SetFrameHook(nullptr);
    hook_owner_ = nullptr;
  }
}

void XMPApp::UpdateCaptureRouting() {
  // The player is told under the capture lock, so two title threads cannot leave it with the
  // routing of the older call. The player never takes the capture lock while it holds its own.
  std::lock_guard lock(capture_->mutex);
  const bool capture = capture_->callback != 0 && !capture_->quit;
  const bool title_renders =
      capture && capture_->title_render && controller_.load() == PlaybackController::kTitle;
  capture_->title_renders = title_renders;
  player_->SetCapture(capture, title_renders);
}

kernel::AudioFrameHook XMPApp::MakeCaptureHook() {
  return [capture = capture_, membase = membase_](kernel::IGuestCaller& caller, u32 client) {
    Capture::Frame frame;
    u32 target;
    u64 args[3];
    {
      std::lock_guard lock(capture->mutex);
      if (capture->quit || !capture->callback) {
        return;
      }
      // One frame before each call of one render client: the title's mix takes one buffer per
      // audio frame (a title with two clients would otherwise get two frames per mix).
      const auto now = std::chrono::steady_clock::now();
      if (capture->pace_client != client) {
        if (capture->pace_client && now - capture->pace_seen < Capture::kPaceTimeout) {
          return;
        }
        capture->pace_client = client;
      }
      capture->pace_seen = now;
      if (!capture->primed) {
        if (capture->frames.size() < Capture::kPrebuffer) {
          return;
        }
        capture->primed = true;
      }
      if (capture->frames.empty()) {
        capture->primed = false;
        ++capture->underruns;
        REXXAM_DEBUG("XMP: capture queue empty at a render call ({} so far)", capture->underruns);
        return;
      }
      frame = capture->frames.front();
      capture->frames.pop_front();
      target = capture->callback;
      args[0] = capture->buffer;
      args[1] = capture->context;
      args[2] = capture->title_renders ? 1 : 0;
      capture->in_call = true;
      capture->call_thread = std::this_thread::get_id();
    }
    // Also runs when a thread stop is thrown through the callback.
    struct CallEnd {
      Capture& capture;
      ~CallEnd() {
        {
          std::lock_guard lock(capture.mutex);
          capture.in_call = false;
          capture.call_thread = {};
          ++capture.calls;
        }
        capture.idle.notify_all();
      }
    } call_end{*capture};
    // The title may hand this buffer straight to an XAudio voice, which reads it during its
    // next mix: that mix runs in the render callback that follows, before the next frame.
    auto* out = membase.TranslateVirtual<be_f32*>(static_cast<u32>(args[0]));
    for (size_t i = 0; i < frame.size(); ++i) {
      out[i] = frame[i];
    }
    caller.Call(target, args);
  };
}

kernel::X_HRESULT XMPApp::XMPCaptureOutput(u32 callback, u32 context, bool title_render) {
  REXXAM_DEBUG("XMPCaptureOutput({:08X}, {:08X}, {})", callback, context, title_render);
  if (!CaptureEnabled()) {
    REXXAM_WARN("XMPCaptureOutput refused (REX_XMP_CAPTURE=0): the title's music is not heard");
    return kernel::X_E_FAIL;
  }
  {
    std::unique_lock lock(capture_->mutex);
    if (capture_->quit) {
      return kernel::X_E_FAIL;
    }
    if (callback && !capture_->buffer) {
      capture_->buffer =
          title_.heap.SystemHeapAlloc(XMPPlayer::kCaptureFrameSamples * sizeof(f32));
      if (!capture_->buffer) {
        REXXAM_WARN("XMPCaptureOutput: no guest memory for the capture buffer");
        return kernel::X_E_FAIL;
      }
    }
    if (capture_->callback != callback || capture_->context != context) {
      capture_->frames.clear();
      capture_->primed = false;
    }
    capture_->callback = callback;
    capture_->context = context;
    capture_->title_render = title_render;
    // The title may free the old context once this returns; a callback that replaces itself
    // cannot wait for its own return.
    if (capture_->in_call && capture_->call_thread != std::this_thread::get_id()) {
      if (!capture_->idle.wait_for(lock, std::chrono::seconds(2),
                                   [&] { return !capture_->in_call; })) {
        REXXAM_WARN("XMPCaptureOutput: the capture callback in progress did not return in 2 s");
      }
    }
  }
  if (callback) {
    // Installed once; the lock keeps two first calls from installing it twice.
    std::lock_guard lock(hook_mutex_);
    if (!hook_owner_) {
      hook_owner_ = title_audio_ ? title_audio_ : REX_INTERFACE(kernel::ITitleAudio);
      if (hook_owner_) {
        hook_owner_->SetFrameHook(MakeCaptureHook());
      } else {
        REXXAM_WARN("XMPCaptureOutput: no title audio, the captured music is not heard");
      }
    }
  }
  UpdateCaptureRouting();
  return kernel::X_E_SUCCESS;
}

void XMPApp::BroadcastNotification(u32 id, u32 data) {
  // The worker thread reports song changes too, so the state is looked up rather than required.
  if (XAMState* xam = FindCurrentXAM()) {
    xam->GetTitle().notifier.BroadcastNotification(id, data);
  }
}

kernel::X_HRESULT XMPApp::XMPGetStatus(u32 state_ptr) {
  if (!CurrentTitle().threads.GetCallingThread()->IsMainThread()) {
    // Titles poll this in a loop, the delay keeps them from starving other threads.
    CurrentTitle().threads.SleepCurrentThread(std::chrono::milliseconds(1));
  }

  REXXAM_TRACE("XMPGetStatus({:08X})", state_ptr);
  *membase_.TranslateVirtual<be_u32*>(state_ptr) = static_cast<u32>(player_->GetState());
  return kernel::X_E_SUCCESS;
}

kernel::X_HRESULT XMPApp::XMPCreateTitlePlaylist(u32 songs_ptr, u32 song_count,
                                                 u32 playlist_name_ptr,
                                                 const std::u16string& playlist_name, u32 flags,
                                                 u32 out_song_handles, u32 out_playlist_handle) {
  REXXAM_DEBUG(
      "XMPCreateTitlePlaylist({:08X}, {:08X}, {:08X}({}), {:08X}, {:08X}, "
      "{:08X})",
      songs_ptr, song_count, playlist_name_ptr, rex::string::ToUTF8(playlist_name), flags,
      out_song_handles, out_playlist_handle);
  auto playlist = std::make_unique<Playlist>();
  {
    std::lock_guard lock(mutex_);
    playlist->handle = ++next_playlist_handle_;
  }
  playlist->name = playlist_name;
  playlist->flags = flags;
  if (songs_ptr) {
    for (u32 i = 0; i < song_count; ++i) {
      auto song = std::make_shared<Song>();
      {
        std::lock_guard lock(mutex_);
        song->handle = ++next_song_handle_;
      }
      const auto& in = membase_.TranslateVirtual<const XMP_SONG_IN*>(songs_ptr)[i];
      auto read_string = [this](u32 address) {
        if (!address) {
          return std::u16string();
        }
        return memory::load_and_swap<std::u16string>(membase_.TranslateVirtual(address));
      };
      song->file_path = read_string(in.file_path);
      song->name = read_string(in.name);
      song->artist = read_string(in.artist);
      song->album = read_string(in.album);
      song->album_artist = read_string(in.album_artist);
      song->genre = read_string(in.genre);
      song->track_number = in.track_number;
      song->duration_ms = in.duration_ms;
      song->format = static_cast<Song::Format>(u32{in.format});
      REXXAM_DEBUG("XMP: playlist {:08X} song {} {:08X} '{}' format {}", playlist->handle, i,
                   song->handle, rex::string::ToUTF8(song->file_path),
                   static_cast<u32>(song->format));
      if (out_song_handles) {
        *membase_.TranslateVirtual<be_u32*>(out_song_handles + (i * 4)) = song->handle;
      }
      playlist->songs.emplace_back(std::move(song));
    }
  }
  if (out_playlist_handle) {
    *membase_.TranslateVirtual<be_u32*>(out_playlist_handle) = playlist->handle;
  }
  REXXAM_INFO("XMP: title playlist {:08X} '{}' created with {} songs", playlist->handle,
              rex::string::ToUTF8(playlist_name), playlist->songs.size());
  player_->AddPlaylist(std::move(playlist));
  return kernel::X_E_SUCCESS;
}

kernel::X_HRESULT XMPApp::XMPDeleteTitlePlaylist(u32 playlist_handle) {
  REXXAM_DEBUG("XMPDeleteTitlePlaylist({:08X})", playlist_handle);
  if (!player_->RemovePlaylist(playlist_handle)) {
    REXXAM_FAIL(kernel::X_E_NOTFOUND, "Playlist {:08X} not found", playlist_handle);
  }
  return kernel::X_E_SUCCESS;
}

kernel::X_HRESULT XMPApp::XMPPlayTitlePlaylist(u32 playlist_handle, u32 song_handle) {
  REXXAM_DEBUG("XMPPlayTitlePlaylist({:08X}, {:08X})", playlist_handle, song_handle);
  if (!player_->HasPlaylist(playlist_handle)) {
    REXXAM_FAIL(kernel::X_E_NOTFOUND, "Playlist {:08X} not found", playlist_handle);
  }
  if (controller_ != PlaybackController::kTitle) {
    REXXAM_WARN("XMPPlayTitlePlaylist: the playback controller is {}, not the title",
                static_cast<u32>(controller_.load()));
    return kernel::X_E_SUCCESS;
  }
  player_->Play(playlist_handle, song_handle);
  BroadcastNotification(kMsgPlaybackBehaviorChanged, 1);
  return kernel::X_E_SUCCESS;
}

kernel::X_HRESULT XMPApp::XMPContinue() {
  REXXAM_DEBUG("XMPContinue()");
  player_->Continue();
  return kernel::X_E_SUCCESS;
}

kernel::X_HRESULT XMPApp::XMPStop(u32 no_wait) {
  REXXAM_DEBUG("XMPStop({:08X})", no_wait);
  player_->Stop();
  return kernel::X_E_SUCCESS;
}

kernel::X_HRESULT XMPApp::XMPPause() {
  REXXAM_DEBUG("XMPPause()");
  player_->Pause();
  return kernel::X_E_SUCCESS;
}

kernel::X_HRESULT XMPApp::XMPNext() {
  REXXAM_DEBUG("XMPNext()");
  return player_->Next() ? kernel::X_E_SUCCESS : kernel::X_E_NOTFOUND;
}

kernel::X_HRESULT XMPApp::XMPPrevious() {
  REXXAM_DEBUG("XMPPrevious()");
  return player_->Previous() ? kernel::X_E_SUCCESS : kernel::X_E_NOTFOUND;
}

kernel::X_HRESULT XMPApp::DispatchMessageSync(u32 message, u32 buffer_ptr, u32 buffer_length) {
  switch (message) {
    case 0x00070002: {
      REX_ASSERT(!buffer_length || buffer_length == 12);
      struct {
        be_u32 xmp_client;
        be_u32 storage_ptr;
        be_u32 song_handle;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 12);

      u32 playlist_handle = *membase_.TranslateVirtual<const be_u32*>(args->storage_ptr);
      REX_ASSERT(args->xmp_client == 0x00000002);
      return XMPPlayTitlePlaylist(playlist_handle, args->song_handle);
    }
    case 0x00070003: {
      REX_ASSERT(!buffer_length || buffer_length == 4);
      REX_ASSERT(*membase_.TranslateVirtual<const be_u32*>(buffer_ptr) == 0x00000002);
      return XMPContinue();
    }
    case 0x00070004: {
      REX_ASSERT(!buffer_length || buffer_length == 8);
      struct {
        be_u32 xmp_client;
        be_u32 unk;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 8);

      return XMPStop(args->unk);
    }
    case 0x00070005: {
      REX_ASSERT(!buffer_length || buffer_length == 4);
      REX_ASSERT(*membase_.TranslateVirtual<const be_u32*>(buffer_ptr) == 0x00000002);
      return XMPPause();
    }
    case 0x00070006: {
      REX_ASSERT(!buffer_length || buffer_length == 4);
      REX_ASSERT(*membase_.TranslateVirtual<const be_u32*>(buffer_ptr) == 0x00000002);
      return XMPNext();
    }
    case 0x00070007: {
      REX_ASSERT(!buffer_length || buffer_length == 4);
      REX_ASSERT(*membase_.TranslateVirtual<const be_u32*>(buffer_ptr) == 0x00000002);
      return XMPPrevious();
    }
    case 0x00070008: {
      REX_ASSERT(!buffer_length || buffer_length == 16);
      struct {
        be_u32 xmp_client;
        be_u32 playback_mode;
        be_u32 repeat_mode;
        be_u32 flags;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 16);

      REX_ASSERT(args->xmp_client == 0x00000002 || args->xmp_client == 0x00000000);
      REXXAM_DEBUG("XMPSetPlaybackBehavior({:08X}, {:08X}, {:08X})",
                   static_cast<u32>(args->playback_mode), static_cast<u32>(args->repeat_mode),
                   static_cast<u32>(args->flags));
      player_->SetBehavior(static_cast<PlaybackMode>(static_cast<u32>(args->playback_mode)),
                           static_cast<RepeatMode>(static_cast<u32>(args->repeat_mode)),
                           args->flags);
      BroadcastNotification(kMsgPlaybackBehaviorChanged, 0);
      return kernel::X_E_SUCCESS;
    }
    case 0x00070009: {
      REX_ASSERT(!buffer_length || buffer_length == 8);
      struct {
        be_u32 xmp_client;
        be_u32 state_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 8);

      REX_ASSERT(args->xmp_client == 0x00000002);
      return XMPGetStatus(args->state_ptr);
    }
    case 0x0007000B: {
      REX_ASSERT(!buffer_length || buffer_length == 8);
      struct {
        be_u32 xmp_client;
        be_u32 volume_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 8);

      REX_ASSERT(args->xmp_client == 0x00000002);
      REXXAM_DEBUG("XMPGetVolume({:08X})", static_cast<u32>(args->volume_ptr));
      *membase_.TranslateVirtual<be_f32*>(args->volume_ptr) = player_->GetVolume();
      return kernel::X_E_SUCCESS;
    }
    case 0x0007000C: {
      REX_ASSERT(!buffer_length || buffer_length == 8);
      struct {
        be_u32 xmp_client;
        be_f32 value;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 8);

      REX_ASSERT(args->xmp_client == 0x00000002);
      REXXAM_DEBUG("XMPSetVolume({:g})", static_cast<f32>(args->value));
      player_->SetVolume(args->value);
      return kernel::X_E_SUCCESS;
    }
    case 0x0007000D: {
      REX_ASSERT(!buffer_length || buffer_length == 36);
      struct {
        be_u32 xmp_client;
        be_u32 storage_ptr;
        be_u32 storage_size;
        be_u32 songs_ptr;
        be_u32 song_count;
        be_u32 playlist_name_ptr;
        be_u32 flags;
        be_u32 song_handles_ptr;
        be_u32 playlist_handle_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 36);

      *membase_.TranslateVirtual<be_u32*>(args->playlist_handle_ptr) = args->storage_ptr;
      REX_ASSERT(args->xmp_client == 0x00000002 || args->xmp_client == 0x00000000);
      std::u16string playlist_name;
      if (!args->playlist_name_ptr) {
        playlist_name = u"";
      } else {
        playlist_name = memory::load_and_swap<std::u16string>(
            membase_.TranslateVirtual(args->playlist_name_ptr));
      }
      // storage_ptr is a XamAlloc of storage_size bytes.
      REX_ASSERT(static_cast<u32>(args->storage_size) ==
                 4 + static_cast<u32>(args->song_count) * 128);
      return XMPCreateTitlePlaylist(args->songs_ptr, args->song_count, args->playlist_name_ptr,
                                    playlist_name, args->flags, args->song_handles_ptr,
                                    args->storage_ptr);
    }
    case 0x0007000E: {
      REX_ASSERT(!buffer_length || buffer_length == 12);
      struct {
        be_u32 xmp_client;
        be_u32 unk_ptr;
        be_u32 info_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 12);

      auto* info = membase_.TranslateVirtual<XMP_SONG_INFO*>(args->info_ptr);
      REX_ASSERT(args->xmp_client == 0x00000002);
      REX_ASSERT(args->unk_ptr == 0);
      REXXAM_DEBUG("XMPGetCurrentSong({:08X}, {:08X})", static_cast<u32>(args->unk_ptr),
                   static_cast<u32>(args->info_ptr));
      auto song = player_->GetCurrentSong();
      if (!song) {
        return kernel::X_E_FAIL;
      }
      std::memset(info, 0, sizeof(XMP_SONG_INFO));
      info->handle = song->handle;
      StoreSongText(info->name, song->name);
      StoreSongText(info->artist, song->artist);
      StoreSongText(info->album, song->album);
      StoreSongText(info->album_artist, song->album_artist);
      StoreSongText(info->genre, song->genre);
      info->track_number = song->track_number;
      info->duration_ms = song->duration_ms;
      info->format = static_cast<u32>(song->format);
      return kernel::X_E_SUCCESS;
    }
    case 0x00070013: {
      REX_ASSERT(!buffer_length || buffer_length == 8);
      struct {
        be_u32 xmp_client;
        be_u32 storage_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 8);

      u32 playlist_handle = *membase_.TranslateVirtual<const be_u32*>(args->storage_ptr);
      REX_ASSERT(args->xmp_client == 0x00000002 || args->xmp_client == 0x00000000);
      return XMPDeleteTitlePlaylist(playlist_handle);
    }
    case 0x0007001A: {
      REX_ASSERT(!buffer_length || buffer_length == 12);
      struct {
        be_u32 xmp_client;
        be_u32 controller;
        be_u32 locked;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 12);

      // The fields are the client, the controller asked for and a lock word. A title (client 2)
      // takes control with controller 0 (XMPOverrideBackgroundMusic) or gives it back with 4
      // (XMPRestoreBackgroundMusic); no system music plays here, so control stays with the title.
      // The lock word is only reported back.
      const auto requested = static_cast<PlaybackController>(static_cast<u32>(args->controller));
      REXXAM_DEBUG("XMPSetPlaybackController({:08X}, {:08X}, {:08X})",
                   static_cast<u32>(args->xmp_client), static_cast<u32>(args->controller),
                   static_cast<u32>(args->locked));
      controller_ =
          requested == PlaybackController::kRestore ? PlaybackController::kTitle : requested;
      controller_locked_ = args->locked != 0;
      UpdateCaptureRouting();
      BroadcastNotification(kMsgPlaybackControllerChanged,
                            controller_ == PlaybackController::kTitle ? 1 : 0);
      return kernel::X_E_SUCCESS;
    }
    case 0x0007001B: {
      REX_ASSERT(!buffer_length || buffer_length == 12);
      struct {
        be_u32 xmp_client;
        be_u32 controller_ptr;
        be_u32 locked_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 12);

      REX_ASSERT(args->xmp_client == 0x00000002);
      REXXAM_DEBUG("XMPGetPlaybackController({:08X}, {:08X}, {:08X})",
                   static_cast<u32>(args->xmp_client), static_cast<u32>(args->controller_ptr),
                   static_cast<u32>(args->locked_ptr));
      *membase_.TranslateVirtual<be_u32*>(args->controller_ptr) =
          static_cast<u32>(controller_.load());
      *membase_.TranslateVirtual<be_u32*>(args->locked_ptr) = controller_locked_ ? 1 : 0;
      return kernel::X_E_SUCCESS;
    }
    case 0x00070029: {
      REX_ASSERT(!buffer_length || buffer_length == 16);
      struct {
        be_u32 xmp_client;
        be_u32 playback_mode_ptr;
        be_u32 repeat_mode_ptr;
        be_u32 unk3_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 16);

      REX_ASSERT(args->xmp_client == 0x00000002 || args->xmp_client == 0x00000000);
      REXXAM_DEBUG("XMPGetPlaybackBehavior({:08X}, {:08X}, {:08X})",
                   static_cast<u32>(args->playback_mode_ptr),
                   static_cast<u32>(args->repeat_mode_ptr), static_cast<u32>(args->unk3_ptr));
      if (args->playback_mode_ptr) {
        *membase_.TranslateVirtual<be_u32*>(args->playback_mode_ptr) =
            static_cast<u32>(player_->GetPlaybackMode());
      }
      if (args->repeat_mode_ptr) {
        *membase_.TranslateVirtual<be_u32*>(args->repeat_mode_ptr) = static_cast<u32>(player_->GetRepeatMode());
      }
      if (args->unk3_ptr) {
        *membase_.TranslateVirtual<be_u32*>(args->unk3_ptr) = player_->GetPlaybackFlags();
      }
      return kernel::X_E_SUCCESS;
    }
    case 0x0007002E: {
      REX_ASSERT(!buffer_length || buffer_length == 12);
      // Size query for the XamAlloc whose result is passed to message 0x0007000D.
      struct {
        be_u32 xmp_client;
        be_u32 song_count;
        be_u32 size_ptr;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 12);

      REX_ASSERT(args->xmp_client == 0x00000002 || args->xmp_client == 0x00000000);
      *membase_.TranslateVirtual<be_u32*>(args->size_ptr) =
          4 + static_cast<u32>(args->song_count) * 128;
      return kernel::X_E_SUCCESS;
    }
    case 0x0007003D: {
      REX_ASSERT(!buffer_length || buffer_length == 16);
      struct {
        be_u32 xmp_client;
        be_u32 callback;
        be_u32 context;
        be_u32 title_render;
      }* args = membase_.TranslateVirtual<decltype(args)>(buffer_ptr);
      REX_STATIC_ASSERT_SIZE(decltype(*args), 16);
      return XMPCaptureOutput(args->callback, args->context, args->title_render != 0);
    }
    default:
      break;
  }
  REXXAM_FAIL(kernel::X_E_FAIL,
              "Unimplemented XMP message app={:08X}, msg={:08X}, arg1={:08X}, "
              "arg2={:08X}",
              GetAppID(), message, buffer_ptr, buffer_length);
}

}  // namespace apps

}  // namespace xam
}  // namespace rex
