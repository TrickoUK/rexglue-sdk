# SDK audio vs Xenia Canary and Xenia Edge: audit

Audited 2026-12-05, branch `audio-audit`. Compared:

- **SDK**: `src/kernel/xma/` (context, decoder, packet, register file), `src/kernel/apu.cpp`,
  `src/kernel/xboxkrnl/xboxkrnl_audio*.cpp`, `src/apu/` (audio system, mix, SDL3 driver).
  FFmpeg: `wmarti/FFmpeg` branch `xenia-ffmpeg-canary-full` (old API, `AVCodecContext::channels`).
- **Canary**: <https://github.com/xenia-canary/xenia-canary> at `f60fa203` (2026-12-05),
  `src/xenia/apu/` and `src/xenia/kernel/xboxkrnl/xboxkrnl_audio*.cc`.
  FFmpeg: `has207/FFmpeg` branch `xmaframes` (current FFmpeg, `ch_layout`).
- **Edge**: <https://github.com/has207/xenia-edge> at `057c0b54` (2026-12-06). A Canary fork
  (GitHub parent `xenia-canary/xenia-canary`, "Xbox 360 Emulator Research Project"), the base of
  Kiwi360 and other "Xenia Edge" projects. Same FFmpeg fork as Canary, upgraded 2026-02.

Canary selects the decoder with the `xma_decoder` cvar: `fake`, `master` (original Xenia),
`old`, `new` (default). The SDK's `XMAContext` is the same lineage as Canary's `XmaContextNew`:
Canary commit b575c684 (2026-05) took its `XmaContextNew` from the rexglue SDK, and both have
since diverged. Edge reworked `XmaContextNew` heavily in November 2026 (about 20 commits, some
from hardware tests, one co-authored with the SDK author). There is no newer decoder to port as a
whole: the useful parts are individual fixes, listed below.

Severity: **high** = can corrupt or lose a whole stream's audio, **medium** = audible glitches or
wrong timing for some streams, **low** = edge cases, bookkeeping, or no audible effect known.

Status: **fixed** = fixed on this branch (with kill switch and test), **diag** = the diagnostics
on this branch show whether a game hits it, **open** = known gap, not changed.

## XMA decoder (context)

| # | Feature | Canary | Edge | SDK | Likely symptom | Sev | Status |
|---|---|---|---|---|---|---|---|
| X1 | Multi-stream buffers: packet skip that runs past the end of the input buffer | Maps the index into the other buffer (`GetPacketHandle`), but when that buffer is not valid yet falls back to packet 0 | Continues at the matching packet of the next buffer, also before it is valid (37bf631a, "fixes dialog at low volume in Afro Samurai") | Always went to packet 0 of the next buffer, the first stream's packet. `GetNextPacket` (split frames) also took packet 0 | After the first buffer boundary every context of a 5.1 / multi-stream sound decodes stream 0: wrong channels, a decoder fed another stream's bits (garbage), or stalls | high | **fixed** (`apu.xma_substream_skip`) |
| X2 | Packet with no frame start in a multi-stream buffer | Follows that packet's own skip count (7015473a, "fixes LEGO games freezing") | Same, inside `FindNextFrame` | Scanned sequentially (`next_packet_index++`), stepping onto another stream and staying there for the rest of the buffer | Wrong stream decoded until the buffer ends | high | **fixed** (`apu.xma_substream_skip`) |
| X3 | Frame whose 15 bit size header is cut by the packet end | Counted (aee0871d, "fixes BGM glitching in musou games") | Counted | Counted only for XMA2 packets (header frame count); for XMA1 the frame was skipped and the next one decoded with a stale overlap | Two frames lost per occurrence, clicks | medium | **fixed** (`apu.xma_split_header`; upstream v0.15.0 fixed XMA1 the same way in 7098dd81, merged 2026-12-14 keeping our count, which also covers XMA2, and upstream's tests) |
| X4 | Work loop ends on exhausted input with part of a frame not yet output | Keeps consuming until the frame is out (6bef1fbe, "fixes NBA Live 06 deadlock") | Reworked: position stays on the frame until it is all out (0479d95c) | Left it; only a later kick could output it, and none comes for a finished one-shot | Truncated sound ends; a title polling for the tail can hang | medium | **fixed** (`apu.xma_drain_frame`) |
| X5 | Kick that makes no progress (bad offset, zero output blocks) | Stall detection (ade7e610) | Stall detection on offset, subframe and buffer (3ff76c96) | Could spin forever inside `Work` | Hang of the guest thread that kicked | medium | **fixed** (`apu.xma_drain_frame`) |
| X6 | DWORD 1 bits 24-26 | Start subframe of a decode position: skips that many subframes of the next frame, then clears it (a4ef31cd) | `decode_subframe`: subframe to decode from; also written back when a frame is part way out (725e6e96) | `output_buffer_padding`: extra blocks reserved after every frame, never cleared | Seeks / streamed starts replay up to 7 subframes; kicks write fewer frames than the title expects (slow fill, possible underruns) | medium | **diag** (`pad` in `apu.xma_stats` and `apu.xma_log_kicks`), open |
| X7 | Pass size in stereo | sdc counted in blocks (as SDK) | `subframe_decode_count` whole subframes, 2 blocks each in stereo (704708b2) | sdc blocks per pass, so half subframes in stereo | Stereo streams fill half as fast per kick; matters only if the title sizes its ring to sdc | medium | **diag** (`sdc`), open |
| X8 | Pass may cover the rest of a frame and the next frame | No | Yes, when both fit in sdc (9809e6fd, 61e743bb) | No | Fewer blocks per kick at sdc 8 | low | open |
| X9 | Seek detection: the title moves the read offset | Drops the rest of the current frame when the offset is not the one it stored (a4ef31cd) | Same, plus subframe and buffer (0479d95c) | Keeps outputting the old frame's remaining subframes | A few ms of the old position after a seek | low | open |
| X10 | Error status DWORD 2/3 | `error_status = 4` on a split frame with no next packet | Real codes: 1 output full, 2 no space, 4 no input, 8 wait for buffer; parser status 3/4 (c0f46496, c47e02cf) | `error_status = 4` only | Titles that read the status may stop or retry wrongly | low | open |
| X11 | Loop end frame | Decoded through `loop_subframe_end` before the jump (d44b582f) | Same, plus cut frames keep FFmpeg overlap via an FFmpeg flag (69b27016) | Same as Canary | Matches | - | matches |
| X12 | Loop end 0 / start 0 | `max(32, loop_end)` (a loop at the first frame) | A loop end of 0 never matches (eaf46042, "one-shot sounds looping their first frame") | Loop end below the header is no loop (f4ed3d73) | Matches Edge | - | matches |
| X13 | Context clear / release flushes the decoder | Recreates the codec after a clear (f4e27c99) | Flushes (ca3bfa8a), zeroes on create (3fdb7d5c) | Recreates on clear and release (`ResetDecoderState`) | Matches | - | matches |
| X14 | Decoder output alignment | Frame as FFmpeg returns it | Same | SDK only: delays output 192 samples (carry of the decoder's start padding, f24299f1) so loop wraps keep their last 192 samples | One frame of latency per stream; the first frame of a stream gives no output | low | open (SDK-specific, note when comparing dumps). The last frame (2027-01-01, after upstream's PR 841): a kick that starts without valid input outputs its first 2 blocks a channel, which need no next frame; the next such kick outputs the rest, with silence for the 192 samples of the next frame. A stream that goes on after the first has no gap; one that goes on after the second has 4 ms of silence. A title that never kicks again doesn't get the frame. Not known: whether a game needs it. Tests: `An XMA kick without input outputs the last frame of the stream`, `An XMA kick for room between two input buffers leaves no gap` |
| X15 | Packet with skip 0xFF | Next sequential packet, then the skip chain | `FindNextFrame` | Next sequential packet (scan), skip chain with X2 | Matches Canary with the fix | - | **fixed** with X2 |
| X16 | Output ring full vs empty (read == write) | `valid = 0` when full | Reports full over input that ran dry (0ce969b9) | `valid = 0` whenever read == write after the kick | Title may see a full ring as empty | low | open |
| X17 | Frame ending on the packet's last bit | Next packet's header | Next frame right after the next header whatever it says (0ce969b9) | Next packet's header | Drops a frame in rare encodes | low | open |
| X18 | Sample conversion | SIMD, rounds, saturates; scalar path rounds since 2372a541 | Same | SIMD, rounds, saturates; big endian s16 | Matches | - | matches |
| X19 | Sample rates 24/32/44.1/48 kHz, mono/stereo contexts | `kIdToSampleRate`, codec reopened on change | Same | Same | Matches | - | matches |
| X20 | FFmpeg | `has207/FFmpeg xmaframes`, current API | Same, plus cut frame flag | `wmarti/FFmpeg`, old API | Possible decoder fixes missing in the old fork; no known noise case | low | open |

## XMA decoder (registers, threading)

| # | Feature | Canary | Edge | SDK | Symptom | Sev | Status |
|---|---|---|---|---|---|---|---|
| R1 | Kick | Dedicated thread, kick blocks until done (`use_dedicated_xma_thread`) | Decodes on the kicking thread (1fae8f43) | Decodes on the kicking thread, worker as backup | Matches Edge | - | matches |
| R2 | Register 0x0601 (written 2/3 around a lock) | Ignored silently | Ignored | Logged once as unknown | The "XMA: Write to unknown register (0601)" line in every run, harmless | - | matches (log only) |
| R3 | Lock / clear / current context index | Same | Same | Same | - | - | matches |

## XAudio kernel exports and mixer

| # | Feature | Canary | Edge | SDK | Symptom | Sev | Status |
|---|---|---|---|---|---|---|---|
| A1 | `XAudioGetSpeakerConfig` | XConfig audio flags, default Dolby Digital + Pro Logic (0x10001) | XConfig, or the value from `XAudioSetSpeakerConfig` | 0x10001 with a 6 channel device, 1 with stereo | Matches Canary for 5.1 | - | matches |
| A2 | `XAudioSetSpeakerConfig` | Stub | Stores the value (returned by Get) | Stub | Title reading back its own setting gets the device value | low | open |
| A3 | Voice category volumes, change mask | 1.0, mask 0 | Implemented, music category ducked when the user plays music (14c63d97) | 1.0, mask 0 (as Canary) | None for titles | - | matches Canary |
| A4 | `XAudioQueryDriverPerformance` | Stub | Implemented (frames submitted/processed/dropped, latency) | Stub | Titles that adapt to latency get zeros | low | open |
| A5 | Render client frame | 6 ch x 256 big endian floats, planar | Same | Same, converted in `APU::SubmitFrame`, mixed in `apu/mix.cpp` (FL FR FC LFE SL SR) | Matches | - | matches |
| A6 | Pacing | Pacing audio driver (6e5b8324) | Pump off the global lock, late pumps made up (12e3b422) | Device pull; credits returned per played frame, 8 queued | Different timing, not noise | low | matches in effect |
| A7 | XMP (title music player) | Implemented | Implemented, host media apps | Title playlists play: `XMPPlayer` (`src/xam/app/xmp_player.cpp`) decodes WMA/MP3 songs with FFmpeg (ASF and MP3 demuxers), resamples to 48 kHz and queues them on their own audio stream with the title volume (-12 dB until the title sets one: the value Canary reports, chosen for the measured balance with game sound; Canary itself plays such titles at its XCONFIG music volume, 0.7) times `xmp.music_volume`; `xmp.music=false` turns decoding off. XMPSetPlaybackController fields read as (client, controller, lock word), as in Canary; the old reading stored the lock word as the controller and refused every title playlist. XMPCaptureOutput (merged 2026-12-13, sweep pmsw; PGR3 and Space Giraffe use it: Space Giraffe's backgrounds react to the music now): the title's callback gets each 256 sample frame (512 big-endian floats, interleaved stereo at 48 kHz, before the XMP volume; args buffer, context, title_render) on the APU audio worker right before a render client callback (`ITitleAudio::SetFrameHook`), and with title_render the XMP stream is silent, as xenia-edge's `AudioMediaPlayer::Pump`; the stub refused it, so a title that sets the XMP volume to 0 and mixes the captured music itself (PGR3: it submits the buffer straight to an XAudio voice) had none. `REX_XMP_CAPTURE=0` refuses it again. Not done: user playlists, media sources | Titles that play their soundtrack through XMP had no music; PGR3 (captures it) had none after that fix | high | **fixed** |
| A8 | Render client callback timing (console: audio interrupt, once per 256 sample frame) | Worker called per credit; the SDL driver asks for a 256 frame device buffer, so credits usually come back one at a time | Worker called per credit; the SDL driver does not ask for a buffer size (only its null `PacingAudioDriver` paces credits per frame) | Worker called per credit; credits came back in bursts of a whole host device buffer (about 4 frames) | Mixers that poll the submitted frame count (FMOD polled output) see the cursor jump a whole ring and replay old audio: Split/Second's 'machine noise' | high | **fixed** (`apu.pace_render_callbacks`) |
| A9 | Samples that are not finite in a render client's frame | Not compared | Not compared | The mix plays silence in place of the whole frame and logged nothing, so a title whose mixer state holds a NaN went silent for good without a trace | All sound stops, no error logged | high | **diag**: a warning once a stream has sent 94 such frames in a row (about 0.5 s), and another when it recovers, at most 4 of each per stream |
| A10 | `vexptefp` in the title's own mixer (decibels to gain) | Not compared | Not compared | The default fast form (`[vector_math]`) took `x - floor(x)` of any operand: -infinity (the level of a gain of 0) gave NaN, and a finite operand below -127 or from 129 up overflowed the exponent field into the sign or past it (128 up to 129 already gave +infinity), where the console gives 0 and +infinity | A title's mixer takes a NaN gain and its filters never recover | high | **fixed**: the operand is limited to -127 to 128 (`rex::ppc::simd::Exp2Fast`; kill switch `REX_VEXPTEFP_LIMIT=0`). The PPC instruction tests only run the exact form, so the fast one has unit tests of its own. The code is emitted into each title: a game gets the fix when it is built against an SDK that has it, and a pinned game keeps the old form until its next pin move |

## Why one game can be noise while another is fine

Both games import the same audio exports (`XAudioRegisterRenderDriverClient`,
`XAudioSubmitRenderDriverFrame`, `XMACreateContext`, `XMAReleaseContext`, `XAudioGetSpeakerConfig`,
`XAudioGetVoiceCategoryVolume`): XAudio2 and the XMA library are linked into each game and run as
recompiled PowerPC code. The SDK only decodes XMA into the ring the title gives it and plays the
6 channel float frames the title submits. So the noise comes from one of:

1. **The guest's own mixing (recompiled code).** XAudio2's mixer, sample rate converter, filters
   and any game DSP run on the CPU as VMX128 code. Split/Second's code (`splitsecond1` module) uses
   instructions Blur's never does: `lvewx` (85 sites), `lvewx128` (5), `vcfsx`, `vcmpbfp128.`,
   `vcmpgtuh`, `vadduhm`, `vsubuhm`, `lhbrx`, `lfdux`, `lwzux`. A wrong translation in that set (or
   in VSCR/rounding handling around them) would turn good XMA output into noise. Test: the XMA
   dumps are clean but `guest_client*.wav` is noise.
2. **Multi-stream XMA (X1, X2).** 5.1 and some streamed music is encoded as several interleaved
   streams, one context each. Before this branch every such context switched to stream 0 at the
   first buffer boundary, and a frameless packet sent it onto another stream. A context decoding
   another stream's packets feeds the wrong bits to FFmpeg. Test: `substream` > 0 in the stats.
   Fixed here.
3. **Decode position / padding field (X6) and stereo pass size (X7).** Titles that set DWORD 1
   bits 24-26, or size the output ring to `subframe_decode_count`, get a different fill pattern.
   Not noise by itself, but repeats and gaps. Test: `pad` and `sdc` in the stats.
4. **The title decodes something itself** (ADPCM, PCM, its own codec) and only uses XMA for some
   sounds: then (1) applies to those sounds.

The last case for the SDK side, a format or channel order error in the mixer, would hit Blur too,
and Blur records correctly, so it is the least likely.

## Split/Second after the multi-stream fixes: the title's mixer replays old chunks

Dumps of a Split/Second race (`race-30s-driving`, native, `apu.dump_dir`, `apu.xma_stats`) after
the fixes above, compared with Blur:

- **XMA output is real audio.** The `xma/` files (44.1 kHz, stereo XMA2, sdc 4, 16 block output
  rings) show engine, crash and music structure in spectrograms, no FFmpeg failures, peaks at full
  scale only on loud material. Rate, stride and byte order are right (a wrong one would be obvious
  in the spectrogram). The decoder runs inline at the kick, so a voice never waits for it.
- **The title's final mix is old audio repeated.** In `guest_client0_s1` (the 6 channel frames the
  title submits) 82-84% of the audible 256 sample frames are bit for bit equal to the frame 4
  before them (1024 samples), 70% to the one 8 before, 59% to the one 12 before, and none to the
  frame 1, 2 or 3 before. New audio comes in runs of 4 frames (sometimes 8), always starting at a
  multiple of 4, 8 to 92 frames apart, on average about 6 new 1024 sample chunks a second where 47
  are needed. Blur: no repeats. The discontinuity at every chunk boundary is the "machine noise".
- **The voices are consumed at the same slow rate.** In the `xma_stats` lines, a voice that plays
  through the window (ctx 4, 5, 7) writes about 650 blocks in 5 s, 8.4k samples a second, 19% of
  its 44.1 kHz rate. The title kicks a context when its mixer needs more input, so this matches
  the share of new mixer chunks: the mixer runs at about a fifth of real time and its output
  stage fills the gaps by handing out the last 1024 sample chunk again.
- **The submit side is on time.** 940 frames per 5 s are submitted (187.5 a second), so the
  render callback is called at the right rate and the host mixer plays every frame; the SDK copies
  each frame at submit time, so it cannot cause bit exact repeats.

So the wrong stage is the title's mixer (XAudio2 linked into the title, recompiled), and it is
starved or paced too slowly, not decoding wrongly. The render driver in `splitsecond1`
(callback `0x88B1AE90`, registered by `0x88B1B220`): the callback signals a request event when
frames were submitted before, waits (no timeout) for {stop, frame ready}, copies a 256 frame
buffer, submits it and counts it. The engine thread (`0x88B18BE8`) waits on its events with a
timeout of chunk/rate ms (about 21 ms for 1024 at 48 kHz) and renders passes; the chunk size it
reads from the driver is 1024 (0x400, 512 with the low latency speaker flag). All three driver
events are KEVENT headers the title builds in its own heap (request and ready synchronization,
stop notification), so the SDK resolves them from the dispatcher header. No SDK wait or event
semantic was found wrong for this pattern in reading. Likely causes, still to confirm with a run:

1. the thread that mixes new chunks (the one that kicks the XMA contexts) blocks or wakes late,
   on a lock it shares with the game thread or on a wait that returns well after its timeout;
2. guest thread priorities are ignored by default (`runtime.ignore_thread_priorities=true`), and
   the 360 runs the audio threads on their own hardware thread at high priority;
3. a time source the engine paces itself by runs at the wrong rate.

The diagnostics below (`kernel.wait_stats`, the repeat counter and callback time in the
`APU client` lines, the real time share in the `XMA ctx` lines) separate these in one run.

### Run with kernel.wait_stats (2026-12-05)

Two race runs (`ss-waitstats`, and `ss-waitstats-prio` with
`runtime.ignore_thread_priorities=false`): 81% and 86% repeated frames, the callback returns in
about 60 us on average, so it never waits long for the frame ready event. Priorities do not matter.

- The thread that writes the frames (`0x88B17AC8`, waits at `0x88B17B54` on 3 objects) waits about
  936 times in 5 s with no timeout, 5.3 ms on average: one wake per render request, as designed.
  The about 21 ms timeout of the engine loop is not used (the loop passes none), so nothing times
  out late.
- Every XMA context is kicked from one thread (guest 0x1A, unnamed), which runs the XAudio2
  processing pass that ends in the shadow context copy and kick (`0x88B00678`, called from the
  vtable method `0x88AFD1A0`). That thread made one wait (551 us, a critical section) in the whole
  run. It is never blocked in a kernel wait, so it is running, spinning, or sleeping through
  `KeDelayExecutionThread` / `NtYieldExecution`, which the first version of `kernel.wait_stats`
  did not record.
- Its output is 16-33% of real time while playing (the `XMA ctx` lines).

The cause is still open. `kernel.wait_stats` now also records delays and yields (`N delays` in
the line) and logs the CPU time of every thread from `/proc/self/task/*/schedstat` (on CPU and
waiting for a CPU, as shares of the window). One more run tells running, starved or sleeping
apart.

### Cause: render callbacks came in bursts of a host device buffer (fixed, A8)

Run `ss-audio3`: the thread that kicks the XMA contexts (guest 0x1A) is the **FMOD mixer thread**
(name string "FMOD mixer thread", created by `0x88B73DC8` through FMOD's thread class,
`0x88B66338`, whose loop `0x88B661E8` calls the update and then `Sleep(n)`). It sleeps 1 ms 4589
times in 5 s and is on the CPU 3-4%. FMOD's polled output mixes when the output's play cursor has
moved on to another block of its ring: the cursor is the count of frames the render callback has
submitted, and the ring is 4 frames of 256 samples.

On the console the audio interrupt calls the render callback once per 256 sample frame (every
5.33 ms), so the cursor moves one block at a time. The SDK called the callback whenever a credit
came back, and credits come back as the host device pulls its buffer: SDL3 on PipeWire pulls about
1024 samples at once, so 4 credits came together and the callback ran 4 times back to back, then
not for about 21 ms. Between two of FMOD's 1 ms polls the cursor jumped a whole ring and landed on
the same block, so FMOD mixed nothing and the output thread handed out the old ring again: the
lag-4 repeats. When a pull was not exactly 4 frames the cursor moved, and FMOD mixed new blocks,
which is why the new runs are 4 frames long and start at irregular multiples of 4.

Xenia Canary avoids it by asking SDL for a device buffer of one frame
(`SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES` = 256, `sdl_audio_driver.cc`), which SDL may not honour.
The SDK fix does not depend on the device: `apu.pace_render_callbacks` (default true) keeps the
calls of each render client at least 4.8 ms apart (90% of a frame, `kernel/render_callback_pacer.h`),
so a burst of credits is spread out like the interrupt would, and the average rate is still set by
the credits. Tests: "Render callback pacer spaces a burst of credits by about a frame" and "APU
calls a render client about once per frame, not in bursts" (`tests/unit/kernel/apu_test.cpp`; the
second also shows the burst with the switch off). Blur's mixer is driven by the callback itself, so
bursts did not hurt it. Likely cause until a run confirms it.

## Diagnostics

All off by default (`--apu.<name>=<value>` or `--kernel.<name>=<value>` on the command line, or
the title config):

- `apu.xma_stats=true`: every 5 s (from the render client's submit thread) and when a stream is
  cleared or released, one line per active XMA context:
  `XMA ctx <id> [periodic|cleared|released] <rate> Hz <n>ch sdc <n> pad <n> out_blocks <n> loop <n> | kicks frames fail blocks loops swaps skipFF substream xma2 xma1 nodata stalls reinit refused held | output <%> of real time since the last line | ch0 rms <dBFS> peak zcr`,
  and per render client `APU client <i> frames <n> | ch<k> <dBFS> pk <peak> zcr <rate> ...` and
  `APU client <i> window: <n> frames, <n> silent, <n> repeat an earlier frame (<%>) lag<L> <n> ... | callbacks <n> avg <us> max <us>`.
  The zero crossing rate (zcr) is the share of samples where the sign changes: program material is
  well under 0.1, white noise about 0.5. `fail` counts frames FFmpeg rejected. The real time share
  is about 100% for a voice that plays all the time. A repeat is a non silent frame equal bit for
  bit to one of the 8 before it; a mixer never does that, so a high share means the title hands
  out buffers it did not refill, and the lag is the length of its ring. Over 25% logs a warning
  once per client. The callback time shows whether the title's callback blocks on its mixer (long)
  or returns at once.
- `apu.xma_log_kicks=N`: the full context state (buffers, packet counts, valid bits, read offset,
  rate, stereo, sdc, pad, output ring, loop fields, error status) at the first N kicks, locks and
  clears of each context.
- `apu.dump_dir=<folder>`: `xma/ctxNNN_sNNNN_<rate>hz_<ch>ch.wav` (16 bit PCM exactly as written
  into the title's output ring, one file per stream, capped by `apu.dump_max_streams`, default
  512), `guest_client<i>_s0_48000hz_6ch.wav` (float, the title's final mix as submitted), and
  `host_mix_s<n>_48000hz_<ch>ch.wav` (float, what the SDL device gets). Headers are rewritten every
  second, so files of a killed run still play.
- `kernel.wait_stats=true`: every 5 s, the 24 guest waits with the most blocked time, by thread
  (guest ID, OS ID as in the `t<number>` of log lines, name) and calling address (guest LR at the
  wait export), with object count, timeout, number of waits, average and maximum time, how many
  timed out and the worst return past the timeout. `KeDelayExecutionThread` and `NtYieldExecution` count as `delays`. After it, a second list gives every thread's CPU time in the window (Linux, from `/proc/self/task/*/schedstat`): on CPU, and waiting for a CPU. Look up the thread that kicks the XMA contexts
  (the `t<number>` of the `XMA ctx` kick lines with `apu.xma_log_kicks`) and see where it blocks.

Reading the dumps: clean `xma/` files and a noisy `guest_client` file point at the guest mixer
(recompiled code, case 1). Noisy `xma/` files point at the decoder (cases 2, 3). A clean
`guest_client` and a noisy `host_mix` point at the SDK mixer. Repeats in `guest_client` (the
`APU client ... window` line) point at the guest mixer's pacing rather than its arithmetic.

## Fix kill switches

`REX_XMA_LAZY_DECODER=0` (environment): an FFmpeg decoder for each of the 320 contexts from the start, as before 2026-12-27. By
default a context has one from a stream's first frame to Clear or Release. Each takes 469 KB, and Blur used about 110 of the 320 in 10 minutes: its
process is 163 MB smaller after 10 minutes of races. A 5.1 stream is three stereo contexts. Sound compared in Blur and Split/Second (6 channel host mix, on and off).

`apu.xma_substream_skip`, `apu.xma_split_header`, `apu.xma_drain_frame`, `apu.pace_render_callbacks`
(all default `true`).
Tests: `tests/unit/kernel/xma_decoder_test.cpp` ("keeps its stream across the input buffer
boundary", "follows the skip count of a packet with no frame start", "A frame header cut by the
packet end", "An XMA kick that runs out of input outputs the rest of its frame"), each checking
both the fixed and the old behaviour. The diagnostics have `tests/unit/apu/wav_writer_test.cpp`
and "dump_dir writes the host mix as a float WAV file" (`audio_system_test.cpp`),
`tests/unit/apu/frame_repeat_test.cpp` and `tests/unit/kernel/wait_stats_test.cpp`.
