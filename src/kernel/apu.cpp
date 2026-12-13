#include "kernel/apu.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <thread>

#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/apu/audio_driver.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/platform/sync.h>

#include "kernel/thread_wait.h"
#include "kernel/xma/decoder.h"
#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

constexpr std::chrono::milliseconds kWorkerShutdownTimeout{500};
constexpr u32 kDefaultQueuedFrames = 8;

void FadeOut(std::array<f32, rex::apu::kAudioFrameSamples>& frame) {
  constexpr u32 kSamples = rex::apu::kAudioChannelSamples;
  for (u32 channel = 0; channel < rex::apu::kAudioFrameChannels; ++channel) {
    for (u32 n = 0; n < kSamples; ++n) {
      frame[(channel * kSamples) + n] *=
          static_cast<f32>(kSamples - 1 - n) / static_cast<f32>(kSamples);
    }
  }
}

}  // namespace

APU::APU(TitleRuntime& runtime, rex::apu::IAudioSystem* audio)
    : runtime_(runtime),
      audio_(audio),
      queued_frames_(audio ? audio->GetSettings().max_queued_frames.Get() : kDefaultQueuedFrames) {
  for (u32 i = 0; i < kMaxClients; ++i) {
    semaphores_[i] = platform::Semaphore::Create(0, static_cast<i32>(queued_frames_));
    wait_handles_[i] = semaphores_[i].get();
  }
  shutdown_event_ = platform::Event::CreateAutoResetEvent(false);
  wait_handles_[kMaxClients] = shutdown_event_.get();
  xma_decoder_ = std::make_unique<XMADecoder>(StateOf(runtime).GetFunctionDispatcher());
  if (audio_) {
    rex::apu::AudioSettings& settings = audio_->GetSettings();
    XMAOptions options;
    options.substream_skip = settings.xma_substream_skip.Get();
    options.split_header = settings.xma_split_header.Get();
    options.drain_frame = settings.xma_drain_frame.Get();
    options.stats = settings.xma_stats.Get();
    options.log_kicks = settings.xma_log_kicks.Get();
    options.dump_dir = settings.dump_dir.Get();
    options.dump_max_streams = settings.dump_max_streams.Get();
    if (!settings.pace_render_callbacks.Get()) {
      REXAPU_INFO("apu.pace_render_callbacks off: render callbacks run as the host device pulls");
    }
    diag_stats_ = options.stats;
    dump_dir_ = options.dump_dir;
    if (!options.substream_skip || !options.split_header || !options.drain_frame) {
      REXAPU_INFO("XMA fixes: substream_skip {} split_header {} drain_frame {}",
                  options.substream_skip, options.split_header, options.drain_frame);
    }
    if (options.stats || options.log_kicks || !options.dump_dir.empty()) {
      REXAPU_INFO("audio diagnostics: xma_stats {} xma_log_kicks {} dump_dir '{}'", options.stats,
                  options.log_kicks, options.dump_dir.string());
    }
    xma_decoder_->SetOptions(options);
  }
  resume_event_ = platform::Event::CreateAutoResetEvent(false);
}

APU::~APU() {
  Shutdown();
}

Result<void> APU::Setup() {
  if (X_STATUS status = xma_decoder_->Setup(); status != X_STATUS_SUCCESS) {
    return Err(StatusError(status));
  }
  worker_running_ = true;
  auto thread = std::make_unique<KernelThread>(runtime_, 128 * 1024, 0, [this]() {
    WorkerMain();
    return 0;
  });
  thread->SetName("Audio Worker");
  auto launched = runtime_.GetThreadRegistry().Launch(std::move(thread));
  if (!launched) {
    worker_running_ = false;
    return std::unexpected(launched.error());
  }
  worker_thread_ = *launched;
  return Ok();
}

namespace {

/** Calls guest functions on the audio worker's thread for the frame hook. */
class WorkerCaller final : public IGuestCaller {
 public:
  explicit WorkerCaller(TitleRuntime& runtime) : runtime_(runtime) {}

  u64 Call(u32 address, std::span<const u64> args) override {
    std::array<u64, 8> values{};
    REX_ASSERT(args.size() <= values.size());
    const size_t count = std::min(args.size(), values.size());
    std::copy_n(args.begin(), count, values.begin());
    return StateOf(runtime_).GetFunctionDispatcher()->Execute(
        KernelThread::GetCallingThread()->GetThreadState(), address, values.data(), count);
  }

 private:
  TitleRuntime& runtime_;
};

}  // namespace

void APU::SetFrameHook(AudioFrameHook hook) {
  std::shared_ptr<AudioFrameHook> next =
      hook ? std::make_shared<AudioFrameHook>(std::move(hook)) : nullptr;
  std::shared_ptr<AudioFrameHook> previous;
  std::unique_lock lock(hook_mutex_);
  if (frame_hook_ && next) {
    REXAPU_WARN("Audio worker: a frame hook replaces the one already set");
  }
  previous = std::move(frame_hook_);
  frame_hook_ = std::move(next);
  has_frame_hook_.store(frame_hook_ != nullptr, std::memory_order_release);
  // The owner of the old hook may free what it uses once this returns.
  if (hook_in_call_ && hook_thread_ != std::this_thread::get_id()) {
    if (!hook_idle_.wait_for(lock, std::chrono::seconds(2), [this] { return !hook_in_call_; })) {
      REXAPU_WARN("Audio worker: the frame hook in progress did not return in 2 s");
    }
  }
  lock.unlock();
  previous.reset();  // Outside the lock: the hook's captures may take their own locks.
}

void APU::RunFrameHook(u32 index) {
  if (!has_frame_hook_.load(std::memory_order_acquire)) {
    return;  // Titles with no hook pay no lock per callback.
  }
  std::shared_ptr<AudioFrameHook> hook;
  {
    std::lock_guard lock(hook_mutex_);
    if (!frame_hook_) {
      return;
    }
    hook = frame_hook_;
    hook_in_call_ = true;
    hook_thread_ = std::this_thread::get_id();
  }
  // Also runs when a thread stop is thrown through the hook.
  struct HookEnd {
    APU& apu;
    ~HookEnd() {
      {
        std::lock_guard lock(apu.hook_mutex_);
        apu.hook_in_call_ = false;
        apu.hook_thread_ = {};
      }
      apu.hook_idle_.notify_all();
    }
  } hook_end{*this};
  REX_PROFILE_SCOPE_TEXT("apu", "rex::kernel::APU->frame_hook");
  WorkerCaller caller(runtime_);
  (*hook)(caller, index);
}

bool APU::CallClient(u32 index, u32 closes) {
  u32 client_callback;
  u32 client_callback_arg;
  {
    std::lock_guard lock(mutex_);
    Client& client = clients_[index];
    if (client_closes_[index] != closes || !client.in_use || client.closing) {
      return false;  // closed since the credit was taken
    }
    client_callback = client.callback;
    client_callback_arg = client.wrapped_callback_arg;
    // UnregisterClient waits for this call before it frees the argument.
    client.in_call = true;
    client.call_thread = std::this_thread::get_id();
  }
  // Also runs when a thread stop is thrown through the callback: a waiting UnregisterClient
  // must not hang.
  struct CallEnd {
    APU& apu;
    u32 index;
    ~CallEnd() {
      std::lock_guard lock(apu.mutex_);
      Client& client = apu.clients_[index];
      client.in_call = false;
      if (client.defer_finish) {
        // The callback unregistered its own client: the close waited for this return.
        apu.FinishCloseLocked(index);
      }
      apu.call_done_.notify_all();
    }
  } call_end{*this, index};
  if (client_callback) {
    RunFrameHook(index);
    REX_PROFILE_SCOPE_TEXT("apu", "rex::kernel::APU->client_callback");
    u64 args[] = {client_callback_arg};
    const auto start = std::chrono::steady_clock::now();
    StateOf(runtime_).GetFunctionDispatcher()->Execute(
        KernelThread::GetCallingThread()->GetThreadState(), client_callback, args,
        std::size(args));
    if (diag_stats_) {
      // A callback that blocks waits on the title's mixer thread; one that returns at once
      // while the frames repeat (APU client ... repeats) hands over buffers it did not refill.
      const u64 us = static_cast<u64>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - start)
              .count());
      std::lock_guard lock(mutex_);
      ClientDiagnostics& diag = client_diag_[index];
      ++diag.callbacks;
      diag.callback_us += us;
      diag.callback_max_us = std::max(diag.callback_max_us, us);
    }
  }
  return true;
}

void APU::FinishCloseLocked(u32 index) {
  if (clients_[index].wrapped_callback_arg) {
    StateOf(runtime_).GetAddressSpace()->SystemHeapFree(clients_[index].wrapped_callback_arg);
  }
  clients_[index] = {};
  if (client_diag_[index].wav) {
    client_diag_[index].wav.reset();
  }
  platform::Semaphore* semaphore = semaphores_[index].get();
  while (platform::Wait(semaphore, false, std::chrono::milliseconds(0)) ==
         platform::WaitResult::kSuccess) {}
}

void APU::WorkerMain() {
  using Clock = RenderCallbackPacer::Clock;
  // apu.pace_render_callbacks: a client whose credit came before its next call is due holds that
  // one credit (`held`) until then, while the worker goes on serving the other clients. Sleeping
  // in place for one client starved the others: with two clients the second got about half its
  // calls, and a title whose mixer advances once per call played at half speed.
  std::array<bool, kMaxClients> held{};
  std::array<u32, kMaxClients> held_closes{};
  std::array<u32, kMaxClients> pacer_closes{};
  std::array<platform::WaitHandle*, kMaxClients + 1> handles{};
  std::array<u32, kMaxClients + 1> handle_client{};
  while (worker_running_) {
    const bool pace = audio_ && audio_->GetSettings().pace_render_callbacks.Get();

    // 1. Call every held client whose time has come (all of them when pacing is off).
    for (u32 i = 0; i < kMaxClients && worker_running_; ++i) {
      if (!held[i]) {
        continue;
      }
      const auto now = Clock::now();
      if (pace && pacers_[i].Due(now) > now) {
        continue;
      }
      held[i] = false;
      if (CallClient(i, held_closes[i])) {
        pacers_[i].OnCall(now);
      }
    }
    if (!worker_running_) {
      break;
    }

    // 2. Wait for a credit of a client that holds none, or for the shutdown event, at most
    // until the earliest held call is due.
    size_t count = 0;
    std::optional<Clock::time_point> earliest;
    for (u32 i = 0; i < kMaxClients; ++i) {
      if (held[i]) {
        const auto due = pacers_[i].Due(Clock::now());
        earliest = earliest ? std::min(*earliest, due) : due;
        continue;
      }
      handle_client[count] = i;
      handles[count++] = semaphores_[i].get();
    }
    handle_client[count] = kMaxClients;
    handles[count++] = shutdown_event_.get();
    auto timeout = std::chrono::milliseconds(500);
    if (earliest) {
      const auto left = *earliest - Clock::now();
      if (left < std::chrono::milliseconds(1)) {
        // The wait counts whole milliseconds; finish a short one exactly.
        if (left > Clock::duration::zero()) {
          std::this_thread::sleep_until(*earliest);
        }
        continue;
      }
      timeout = std::chrono::duration_cast<std::chrono::milliseconds>(left);
    }
    auto result = platform::WaitAny(handles.data(), count, true, timeout);
    if (result.first == platform::WaitResult::kFailed) {
      REXAPU_WARN("Audio worker: WaitAny failed");
      continue;
    }
    if (result.first != platform::WaitResult::kSuccess) {
      continue;  // timeout: a held call may be due
    }
    const u32 index = handle_client[result.second];
    if (index == kMaxClients) {
      if (paused_) {
        pause_fence_.Signal();
        platform::Wait(resume_event_.get(), false);
      }
      continue;
    }
    {
      // The close count is read right after the wait returns: a credit is dropped only if a
      // close began after the worker took it. A close and re-registration between the wait
      // returning and this lock would still count that old credit for the new client (one
      // extra call, a window of microseconds).
      std::lock_guard lock(mutex_);
      held_closes[index] = client_closes_[index];
    }
    if (pacer_closes[index] != held_closes[index]) {
      // A new client in the slot is not delayed by the last call of the previous one.
      pacers_[index] = RenderCallbackPacer{};
      pacer_closes[index] = held_closes[index];
    }
    held[index] = true;  // called in step 1, now or when its pacing allows
  }
  worker_running_ = false;
}

void APU::StopWorker() {
  {
    std::lock_guard pause_lock(pause_mutex_);
    if (worker_running_) {
      xma_decoder_->Shutdown();
      worker_running_ = false;
      shutdown_event_->Set();
    }
    paused_ = false;
    if (parked_) {
      parked_ = false;
      resume_event_->Set();
    }
  }
  if (worker_thread_) {
    {
      if (ThreadPin pin = runtime_.GetThreadRegistry().FindByHandle(worker_thread_)) {
        pin->RequestStop();
        std::array<ThreadPin, 1> threads{std::move(pin)};
        WaitForThreadsToStop(threads, kWorkerShutdownTimeout, [](const ThreadPin&) {
          REXAPU_WARN("Audio worker still running after {} ms", kWorkerShutdownTimeout.count());
        });
      }
    }
    CloseOwned(runtime_.GetObjectTable(), worker_thread_);
    worker_thread_ = 0;
  }
}

void APU::Shutdown() {
  StopWorker();
  std::lock_guard lock(mutex_);
  for (Client& client : clients_) {
    if (!client.in_use) {
      continue;
    }
    audio_->CloseStream(client.stream);
    if (client.wrapped_callback_arg) {
      StateOf(runtime_).GetAddressSpace()->SystemHeapFree(client.wrapped_callback_arg);
    }
    client = {};
  }
  call_done_.notify_all();
}

Result<u32> APU::RegisterClient(u32 callback, u32 callback_arg) {
  if (!audio_) {
    REXAPU_ERROR("the program has no audio system, a render client is refused");
    return Err<u32>(StatusError(X_STATUS_UNSUCCESSFUL));
  }
  std::lock_guard lock(mutex_);
  // A closing client is still in_use, so its slot is not handed out before the close ends.
  auto free = std::ranges::find_if(clients_, [](const Client& c) { return !c.in_use; });
  if (free == clients_.end()) {
    return Err<u32>(StatusError(X_STATUS_NO_MEMORY));
  }
  const u32 index = static_cast<u32>(free - clients_.begin());
  platform::Semaphore* semaphore = semaphores_[index].get();
  auto stream = audio_->OpenStream([semaphore] { semaphore->Release(1, nullptr); });
  if (!stream) {
    REXAPU_ERROR("the audio system refused a stream, {}", stream.error().message);
    return Err<u32>(StatusError(X_STATUS_UNSUCCESSFUL));
  }
  semaphore->Release(static_cast<i32>(queued_frames_), nullptr);
  const u32 ptr = StateOf(runtime_).GetAddressSpace()->SystemHeapAlloc(0x4);
  *StateOf(runtime_).GetAddressSpace()->TranslateVirtual<be_u32*>(ptr) = callback_arg;
  *free = {*stream, callback, callback_arg, ptr, true};
  return index;
}

void APU::UnregisterClient(u32 index) {
  REX_PROFILE_SCOPE("apu");
  std::unique_lock lock(mutex_);
  if (index >= kMaxClients || !clients_[index].in_use || clients_[index].closing) {
    return;
  }
  Client& client = clients_[index];
  client.closing = true;  // no new call starts, and the slot stays taken until the close ends
  ++client_closes_[index];
  audio_->CloseStream(client.stream);
  if (client.in_call) {
    if (client.call_thread == std::this_thread::get_id()) {
      // Called from the client's own render callback: the call finishes the close on return.
      client.defer_finish = true;
      return;
    }
    call_done_.wait(lock, [&] { return !clients_[index].in_call; });
  }
  FinishCloseLocked(index);
}

void APU::SubmitFrame(u32 index, u32 samples_ptr) {
  REX_PROFILE_SCOPE("apu");
  std::lock_guard lock(mutex_);
  if (index >= kMaxClients || !clients_[index].in_use || clients_[index].closing) {
    return;  // a closing client's stream may be reused by the next registration
  }
  Client& client = clients_[index];
  const bool silenced = silenced_.load(std::memory_order_acquire);
  std::array<f32, rex::apu::kAudioFrameSamples> frame{};
  if (!silenced || !client.faded) {
    const auto* samples =
        StateOf(runtime_).GetAddressSpace()->TranslateVirtual<const be_f32*>(samples_ptr);
    for (size_t i = 0; i < frame.size(); ++i) {
      frame[i] = samples[i];
    }
    if (silenced) {
      FadeOut(frame);
      client.faded = true;
    }
  }
  if (diag_stats_ || !dump_dir_.empty()) {
    RecordFrame(index, frame);
  }
  if (auto submitted = audio_->Submit(client.stream, frame); !submitted && !client.refused_logged) {
    client.refused_logged = true;
    REXAPU_WARN("the audio system refused a frame for client {}, {}", index,
                submitted.error().message);
  }
}

void APU::RecordFrame(u32 index,
                      const std::array<f32, rex::apu::kAudioFrameSamples>& frame) {
  constexpr u32 kSamples = rex::apu::kAudioChannelSamples;
  constexpr u32 kChannels = rex::apu::kAudioFrameChannels;
  ClientDiagnostics& diag = client_diag_[index];
  ++diag.frames;
  if (diag_stats_) {
    if (!diag.repeats) {
      diag.repeats =
          std::make_unique<rex::apu::FrameRepeatDetector<rex::apu::kAudioFrameSamples>>();
    }
    diag.repeats->Add(frame);
    for (u32 channel = 0; channel < kChannels; ++channel) {
      for (u32 n = 0; n < kSamples; ++n) {
        diag.window[channel].Add(frame[channel * kSamples + n]);
      }
    }
  }
  if (!dump_dir_.empty()) {
    if (!diag.wav) {
      diag.wav = std::make_unique<rex::apu::WavWriter>();
      const auto path = dump_dir_ / std::format("guest_client{}_s{}_48000hz_6ch.wav", index,
                                                diag.sequence++);
      if (!diag.wav->Open(path, rex::apu::kAudioSampleRate, kChannels,
                          rex::apu::WavWriter::Format::kFloat32)) {
        REXAPU_WARN("cannot write {}", path.string());
      }
    }
    if (diag.wav->IsOpen()) {
      // The guest frame is six sequential channels, a WAV file interleaves them.
      std::array<f32, rex::apu::kAudioFrameSamples> interleaved;
      for (u32 n = 0; n < kSamples; ++n) {
        for (u32 channel = 0; channel < kChannels; ++channel) {
          interleaved[n * kChannels + channel] = frame[channel * kSamples + n];
        }
      }
      diag.wav->Write(interleaved.data(), sizeof(interleaved));
    }
  }
  if (diag_stats_) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= next_diag_log_) {
      next_diag_log_ = now + std::chrono::seconds(5);
      LogDiagnostics();
    }
  }
}

void APU::LogDiagnostics() {
  for (u32 i = 0; i < kMaxClients; ++i) {
    ClientDiagnostics& diag = client_diag_[i];
    if (!clients_[i].in_use || diag.window[0].samples == 0) {
      continue;
    }
    std::string channels;
    for (u32 channel = 0; channel < rex::apu::kAudioFrameChannels; ++channel) {
      const rex::apu::SignalStats& st = diag.window[channel];
      channels += std::format(" | ch{} {:.1f} dBFS pk {:.3f} zcr {:.3f}", channel, st.RmsDb(),
                              st.peak, st.ZeroCrossingRate());
      if (st.non_finite) {
        channels += std::format(" nonfinite {}", st.non_finite);
      }
    }
    REXAPU_INFO("APU client {} frames {}{}", i, diag.frames, channels);
    if (diag.repeats) {
      const auto& rep = *diag.repeats;
      std::string lags;
      for (u32 l = 0; l < rep.by_lag().size(); ++l) {
        if (rep.by_lag()[l]) {
          lags += std::format(" lag{} {}", l + 1, rep.by_lag()[l]);
        }
      }
      REXAPU_INFO(
          "APU client {} window: {} frames, {} silent, {} repeat an earlier frame ({:.0f}%){} | "
          "callbacks {} avg {} us max {} us",
          i, rep.frames(), rep.silent(), rep.repeats(), rep.RepeatRatio() * 100.0, lags,
          diag.callbacks, diag.callbacks ? diag.callback_us / diag.callbacks : 0,
          diag.callback_max_us);
      // A real mixer never repeats a non silent frame bit for bit. Repeats at one lag mean the
      // title replays a ring of that many frames, its mixer is not producing new audio in time.
      if (!diag.repeat_warned && rep.frames() - rep.silent() >= 200 && rep.RepeatRatio() > 0.25) {
        diag.repeat_warned = true;
        REXAPU_WARN(
            "APU client {}: {:.0f}% of the audible frames repeat the frame {} before them; the "
            "title's mixer replays old buffers, it is not producing new audio in real time",
            i, rep.RepeatRatio() * 100.0, rep.DominantLag());
      }
      diag.repeats->ResetCounts();
    }
    diag.callbacks = diag.callback_us = diag.callback_max_us = 0;
    diag.window = {};
  }
  xma_decoder_->LogStats();
}

void APU::Silence() {
  silenced_.store(true, std::memory_order_release);
}

u32 APU::GetOutputChannels() const {
  return audio_ ? audio_->GetOutputChannels() : 2;
}

void APU::SetPaused(bool paused) {
  std::lock_guard pause_lock(pause_mutex_);
  if (paused_ == paused) {
    return;
  }
  paused_ = paused;
  if (paused) {
    if (worker_running_) {
      shutdown_event_->Set();
      pause_fence_.Wait();
      parked_ = true;
    }
    xma_decoder_->Pause();
  } else {
    if (parked_) {
      parked_ = false;
      resume_event_->Set();
    }
    xma_decoder_->Resume();
  }
}

u32 APU::CountCredits(u32 index) {
  platform::Semaphore* semaphore = semaphores_[index].get();
  u32 count = 0;
  while (platform::Wait(semaphore, false, std::chrono::milliseconds(0)) ==
         platform::WaitResult::kSuccess) {
    ++count;
  }
  if (count > 0) {
    semaphore->Release(static_cast<i32>(count), nullptr);
  }
  return count;
}

bool APU::TakeCredit(u32 index) {
  return platform::Wait(semaphores_[index].get(), false, std::chrono::milliseconds(0)) ==
         platform::WaitResult::kSuccess;
}

}  // namespace rex::kernel
