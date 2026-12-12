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
#include <cstring>
#include <format>

#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include <rex/logging/log_category.h>
#include "xam/categories.h"
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_registry.h>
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

XMPApp::XMPApp(const XAMKernelInterfaces& title, XMPPlayer::Config config)
    : rex::xam::XAMApplet(title, 0xFA) {
  if (!config.decode) {
    REXXAM_INFO("XMP: title playlist music is off (xmp.music=false)");
  }
  config.on_state_changed = [this](XMPPlayer::State state) {
    BroadcastNotification(kMsgStateChanged, static_cast<u32>(state));
  };
  player_ = std::make_unique<XMPPlayer>(std::move(config));
}

XMPApp::~XMPApp() {
  // Stops the worker before the title's state goes away.
  player_.reset();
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
      REXXAM_DEBUG("XMPCaptureOutput(...)");
      REX_ASSERT_ALWAYS("XMP output unimplemented");
      return kernel::X_E_FAIL;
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
