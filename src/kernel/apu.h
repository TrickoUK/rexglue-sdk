/**
 * @file        kernel/apu.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>

#include <rex/platform.h>
#include <rex/apu/audio_system.h>
#include <rex/platform/lock_order.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>
#include <rex/result.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/title_audio.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "apu/frame_repeat.h"
#include "kernel/render_callback_pacer.h"
#include "apu/wav_writer.h"

namespace rex {
namespace kernel {
class TitleRuntime;
}  // namespace kernel
}  // namespace rex

namespace rex::kernel {

class XMADecoder;

/** Owns 8 render client slots, the "Audio Worker" thread and the XMA decoder. */
class APU : public NonCopyable {
 public:
  static constexpr u32 kMaxClients = 8;

  /**
   * Creates the APU.
   *
   * @param runtime The runtime the worker belongs to.
   * @param audio The audio system the clients play through, null when the program has none and
   *        every client is refused.
   */
  APU(TitleRuntime& runtime, rex::apu::IAudioSystem* audio);

  ~APU();

  /**
   * Starts the XMA decoder and the audio worker.
   *
   * @return Ok, or a Runtime error with the decoder status as its code.
   */
  [[nodiscard]] Result<void> Setup();

  /** Stops the worker and the decoder and waits for the worker to end. */
  void StopWorker();

  /** Stops the worker and the decoder and closes every client stream. */
  void Shutdown();

  /**
   * Registers a render client and opens its stream.
   *
   * @param callback Guest function the worker calls once per credit.
   * @param callback_arg Title argument passed to the callback.
   * @return The slot index, or a Runtime error with code X_STATUS_NO_MEMORY when 8 clients are
   *         registered or X_STATUS_UNSUCCESSFUL when the audio system refuses the stream.
   */
  [[nodiscard]] Result<u32> RegisterClient(u32 callback, u32 callback_arg);

  /**
   * Closes a client stream and drains its credits.
   *
   * @param index A slot index from RegisterClient.
   */
  void UnregisterClient(u32 index);

  /**
   * Submits a title frame of a client.
   *
   * @param index A slot index from RegisterClient.
   * @param samples_ptr Guest address of the frame.
   */
  void SubmitFrame(u32 index, u32 samples_ptr);

  /** Parks or resumes the worker and the XMA decoder. A repeated value returns at once. */
  void SetPaused(bool paused);

  bool IsPaused() const { return paused_.load(); }

  /**
   * Plays silence in place of every frame the clients submit from now on. The next frame of each
   * client fades out, and every played frame still returns its credit.
   */
  void Silence();

  bool IsSilenced() const { return silenced_.load(); }

  XMADecoder& GetXMADecoder() { return *xma_decoder_; }

  /**
   * Returns the channel count of the audio device. The count is 6 or 2, and 2 with no audio system.
   */
  u32 GetOutputChannels() const;

  /** Returns the credits a slot holds. Used by tests. The credits are the semaphore count. */
  u32 CountCredits(u32 index);

  /**
   * Takes a credit without waiting. Used by tests.
   *
   * @return True when a credit was taken.
   */
  bool TakeCredit(u32 index);

  /**
   * Sets the hook the worker runs before each render client callback (ITitleAudio::SetFrameHook).
   * Replacing or clearing it waits up to 2 s for a call in progress, unless called from the hook.
   */
  void SetFrameHook(AudioFrameHook hook);

  /** Stops the worker without freeing the clients. Used by tests. */
  void StopWorkerForTests() { StopWorker(); }

 private:
  struct Client {
    rex::apu::AudioStreamID stream{};
    u32 callback = 0;
    u32 callback_arg = 0;
    u32 wrapped_callback_arg = 0;
    bool in_use = false;
    bool refused_logged = false;
    bool faded = false;
    /** UnregisterClient has begun: no new call starts; the slot is free once the close ends. */
    bool closing = false;
    /** A render callback of this client is running on `call_thread`. */
    bool in_call = false;
    /** The callback unregistered its own client: the call finishes the close on return. */
    bool defer_finish = false;
    std::thread::id call_thread{};
  };

  /** Per client diagnostics of the frames the title submits (apu.xma_stats, apu.dump_dir). */
  struct ClientDiagnostics {
    std::unique_ptr<rex::apu::WavWriter> wav;
    std::array<rex::apu::SignalStats, rex::apu::kAudioFrameChannels> window{};
    std::unique_ptr<rex::apu::FrameRepeatDetector<rex::apu::kAudioFrameSamples>> repeats;
    bool repeat_warned = false;
    u64 frames = 0;
    u32 sequence = 0;
    /** Host time the title's render callback ran in the current window. */
    u64 callbacks = 0;
    u64 callback_us = 0;
    u64 callback_max_us = 0;
  };

  void WorkerMain();
  /** Runs the frame hook, if one is set, before client `index`'s callback. */
  void RunFrameHook(u32 index);
  /** Runs client `index`'s render callback on the worker thread. */
  /** @return False when the credit was taken for a client that is gone or closing. */
  bool CallClient(u32 index, u32 closes);
  /** Frees the slot after a close. Caller holds mutex_ and no call is running. */
  void FinishCloseLocked(u32 index);
  void RecordFrame(u32 index, const std::array<f32, rex::apu::kAudioFrameSamples>& frame);
  void LogDiagnostics();

  TitleRuntime& runtime_;
  rex::apu::IAudioSystem* audio_;

  std::mutex hook_mutex_;
  std::condition_variable hook_idle_;
  std::shared_ptr<AudioFrameHook> frame_hook_;
  std::atomic<bool> has_frame_hook_{false};
  bool hook_in_call_ = false;
  std::thread::id hook_thread_{};
  u32 queued_frames_;
  std::unique_ptr<XMADecoder> xma_decoder_;
  std::atomic<bool> worker_running_{false};
  X_HANDLE worker_thread_ = 0;
  platform::RankedMutex mutex_{rex::platform::lock_rank::kObjectState};
  std::array<Client, kMaxClients> clients_{};
  /** Bumped when a close begins: the worker drops a credit taken before it, not a later one. */
  std::array<u32, kMaxClients> client_closes_{};
  std::condition_variable_any call_done_;
  std::array<std::unique_ptr<platform::Semaphore>, kMaxClients> semaphores_;
  std::unique_ptr<platform::Event> shutdown_event_;
  std::array<platform::WaitHandle*, kMaxClients + 1> wait_handles_{};
  std::mutex pause_mutex_;
  std::atomic<bool> paused_{false};
  std::atomic<bool> silenced_{false};
  bool parked_ = false;
  platform::Fence pause_fence_;
  std::unique_ptr<platform::Event> resume_event_;

  /** apu.pace_render_callbacks: spaces the calls of each client. Used by the worker thread only. */
  std::array<RenderCallbackPacer, kMaxClients> pacers_{};

  bool diag_stats_ = false;
  std::filesystem::path dump_dir_;
  std::array<ClientDiagnostics, kMaxClients> client_diag_;
  std::chrono::steady_clock::time_point next_diag_log_{};
};

}  // namespace rex::kernel
