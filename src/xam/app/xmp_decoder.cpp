#include "xam/app/xmp_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>

#if REXGLUE_XMP_DECODER
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
}
#endif

namespace rex::xam::apps {

#if REXGLUE_XMP_DECODER

namespace {

constexpr int kIOBufferSize = 32 * 1024;

std::string AVErrorText(int code) {
  char text[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(code, text, sizeof(text));
  return text;
}

/** Reads the song from memory for the demuxer. */
struct MemoryReader {
  std::vector<u8> data;
  size_t position = 0;

  static int Read(void* opaque, uint8_t* buffer, int size) {
    auto* self = static_cast<MemoryReader*>(opaque);
    const size_t left = self->data.size() - self->position;
    if (left == 0) {
      return AVERROR_EOF;
    }
    const size_t count = std::min<size_t>(left, static_cast<size_t>(size));
    std::memcpy(buffer, self->data.data() + self->position, count);
    self->position += count;
    return static_cast<int>(count);
  }

  static int64_t Seek(void* opaque, int64_t offset, int whence) {
    auto* self = static_cast<MemoryReader*>(opaque);
    const auto size = static_cast<int64_t>(self->data.size());
    if (whence & AVSEEK_SIZE) {
      return size;
    }
    int64_t target = 0;
    switch (whence & ~AVSEEK_FORCE) {
      case SEEK_SET:
        target = offset;
        break;
      case SEEK_CUR:
        target = static_cast<int64_t>(self->position) + offset;
        break;
      case SEEK_END:
        target = size + offset;
        break;
      default:
        return AVERROR(EINVAL);
    }
    if (target < 0 || target > size) {
      return AVERROR(EINVAL);
    }
    self->position = static_cast<size_t>(target);
    return target;
  }
};

/** Reads sample i of channel ch from a decoded frame as f32. */
f32 SampleAt(const AVFrame* frame, int ch, int i, int channels) {
  const auto format = static_cast<AVSampleFormat>(frame->format);
  const bool planar = av_sample_fmt_is_planar(format) != 0;
  const int plane = planar ? ch : 0;
  const int index = planar ? i : i * channels + ch;
  const u8* data = frame->extended_data[plane];
  switch (av_get_packed_sample_fmt(format)) {
    case AV_SAMPLE_FMT_FLT:
      return reinterpret_cast<const float*>(data)[index];
    case AV_SAMPLE_FMT_DBL:
      return static_cast<f32>(reinterpret_cast<const double*>(data)[index]);
    case AV_SAMPLE_FMT_S16:
      return static_cast<f32>(reinterpret_cast<const int16_t*>(data)[index]) / 32768.0f;
    case AV_SAMPLE_FMT_S32:
      return static_cast<f32>(static_cast<f64>(reinterpret_cast<const int32_t*>(data)[index]) /
                              2147483648.0);
    case AV_SAMPLE_FMT_U8:
      return (static_cast<f32>(data[index]) - 128.0f) / 128.0f;
    default:
      return 0.0f;
  }
}

}  // namespace

struct SongDecoder::State {
  MemoryReader reader;
  AVIOContext* io = nullptr;
  AVFormatContext* format = nullptr;
  AVCodecContext* codec = nullptr;
  AVPacket* packet = nullptr;
  AVFrame* frame = nullptr;
  int stream_index = -1;
  bool demux_done = false;
  bool finished = false;
  std::string description;

  ~State() {
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&codec);
    avformat_close_input(&format);
    if (io) {
      av_freep(&io->buffer);
      avio_context_free(&io);
    }
  }

  /** Converts the frame held in `frame` to stereo and appends it. */
  void AppendFrame(std::vector<f32>& stereo) const {
    // The frame's own count: a stream may change its channel count between frames.
    const int channels = std::max(1, frame->channels);
    const int count = frame->nb_samples;
    const size_t base = stereo.size();
    stereo.resize(base + static_cast<size_t>(count) * 2);
    f32* out = stereo.data() + base;
    for (int i = 0; i < count; ++i) {
      const f32 left = SampleAt(frame, 0, i, channels);
      const f32 right = channels > 1 ? SampleAt(frame, 1, i, channels) : left;
      out[i * 2] = left;
      out[i * 2 + 1] = right;
    }
  }
};

SongDecoder::SongDecoder(std::unique_ptr<State> state) : state_(std::move(state)) {}

SongDecoder::~SongDecoder() = default;

Result<std::unique_ptr<SongDecoder>> SongDecoder::Open(std::vector<u8> data) {
  static std::once_flag log_level_once;
  std::call_once(log_level_once, [] { av_log_set_level(AV_LOG_ERROR); });

  using Out = std::unique_ptr<SongDecoder>;
  if (data.empty()) {
    return Err<Out>(ErrorCategory::kIO, "the song file is empty");
  }
  auto state = std::make_unique<State>();
  state->reader.data = std::move(data);
  auto* buffer = static_cast<u8*>(av_malloc(kIOBufferSize));
  if (!buffer) {
    return Err<Out>(ErrorCategory::kMemory, "out of memory for the song reader");
  }
  state->io = avio_alloc_context(buffer, kIOBufferSize, 0, &state->reader, &MemoryReader::Read,
                                 nullptr, &MemoryReader::Seek);
  if (!state->io) {
    av_free(buffer);
    return Err<Out>(ErrorCategory::kMemory, "out of memory for the song reader");
  }
  state->format = avformat_alloc_context();
  if (!state->format) {
    return Err<Out>(ErrorCategory::kMemory, "out of memory for the song demuxer");
  }
  state->format->pb = state->io;
  state->format->flags |= AVFMT_FLAG_CUSTOM_IO;
  if (int ret = avformat_open_input(&state->format, nullptr, nullptr, nullptr); ret < 0) {
    // avformat_open_input frees the context on failure.
    state->format = nullptr;
    return Err<Out>(ErrorCategory::kIO,
                    std::format("the song container is not recognised ({})", AVErrorText(ret)));
  }
  if (int ret = avformat_find_stream_info(state->format, nullptr); ret < 0) {
    return Err<Out>(ErrorCategory::kIO,
                    std::format("the song streams cannot be read ({})", AVErrorText(ret)));
  }
  state->stream_index =
      av_find_best_stream(state->format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (state->stream_index < 0) {
    return Err<Out>(ErrorCategory::kIO, "the song has no audio stream");
  }
  const AVCodecParameters* parameters = state->format->streams[state->stream_index]->codecpar;
  const AVCodec* decoder = avcodec_find_decoder(parameters->codec_id);
  if (!decoder) {
    return Err<Out>(ErrorCategory::kIO,
                    std::format("no decoder for the song codec {}",
                                avcodec_get_name(parameters->codec_id)));
  }
  state->codec = avcodec_alloc_context3(decoder);
  if (!state->codec) {
    return Err<Out>(ErrorCategory::kMemory, "out of memory for the song decoder");
  }
  if (int ret = avcodec_parameters_to_context(state->codec, parameters); ret < 0) {
    return Err<Out>(ErrorCategory::kIO,
                    std::format("the song codec parameters are invalid ({})", AVErrorText(ret)));
  }
  if (int ret = avcodec_open2(state->codec, decoder, nullptr); ret < 0) {
    return Err<Out>(ErrorCategory::kIO,
                    std::format("the song decoder did not open ({})", AVErrorText(ret)));
  }
  if (state->codec->sample_rate <= 0 || state->codec->channels <= 0) {
    return Err<Out>(ErrorCategory::kIO, "the song has no sample rate or channels");
  }
  state->packet = av_packet_alloc();
  state->frame = av_frame_alloc();
  if (!state->packet || !state->frame) {
    return Err<Out>(ErrorCategory::kMemory, "out of memory for the song decoder");
  }
  state->description = std::format("{}/{}", state->format->iformat->name, decoder->name);
  return Out(new SongDecoder(std::move(state)));
}

u32 SongDecoder::GetSampleRate() const {
  return static_cast<u32>(state_->codec->sample_rate);
}

u32 SongDecoder::GetSourceChannels() const {
  return static_cast<u32>(state_->codec->channels);
}

const std::string& SongDecoder::GetDescription() const {
  return state_->description;
}

bool SongDecoder::DecodeMore(std::vector<f32>& stereo) {
  State& s = *state_;
  if (s.finished) {
    return false;
  }
  const size_t before = stereo.size();
  // Bounded so a stream that yields no frames cannot spin forever.
  for (int attempts = 0; attempts < 4096; ++attempts) {
    int ret = avcodec_receive_frame(s.codec, s.frame);
    if (ret == 0) {
      s.AppendFrame(stereo);
      av_frame_unref(s.frame);
      if (stereo.size() > before) {
        return true;
      }
      continue;
    }
    if (ret == AVERROR_EOF) {
      s.finished = true;
      return stereo.size() > before;
    }
    if (ret != AVERROR(EAGAIN)) {
      // A corrupt frame: skip it and keep reading packets.
      if (ret == AVERROR_INVALIDDATA) {
        continue;
      }
      s.finished = true;
      return stereo.size() > before;
    }
    if (s.demux_done) {
      s.finished = true;
      return stereo.size() > before;
    }
    ret = av_read_frame(s.format, s.packet);
    if (ret < 0) {
      s.demux_done = true;
      avcodec_send_packet(s.codec, nullptr);  // Drain.
      continue;
    }
    if (s.packet->stream_index == s.stream_index) {
      ret = avcodec_send_packet(s.codec, s.packet);
      // AVERROR_INVALIDDATA drops one bad packet; the next ones still decode.
      (void)ret;
    }
    av_packet_unref(s.packet);
  }
  s.finished = true;
  return stereo.size() > before;
}

#else  // REXGLUE_XMP_DECODER

struct SongDecoder::State {};

SongDecoder::SongDecoder(std::unique_ptr<State> state) : state_(std::move(state)) {}

SongDecoder::~SongDecoder() = default;

Result<std::unique_ptr<SongDecoder>> SongDecoder::Open(std::vector<u8>) {
  return Err<std::unique_ptr<SongDecoder>>(
      ErrorCategory::kIO, "this build has no WMA or MP3 decoder (REXGLUE_XMP_DECODER is off)");
}

u32 SongDecoder::GetSampleRate() const {
  return 0;
}

u32 SongDecoder::GetSourceChannels() const {
  return 0;
}

const std::string& SongDecoder::GetDescription() const {
  static const std::string kNone;
  return kNone;
}

bool SongDecoder::DecodeMore(std::vector<f32>&) {
  return false;
}

#endif  // REXGLUE_XMP_DECODER

StereoResampler::StereoResampler(u32 source_rate)
    : source_rate_(source_rate ? source_rate : kOutputRate),
      step_(static_cast<f64>(source_rate_) / static_cast<f64>(kOutputRate)) {
  // One silent frame before the first input, the p0 of the first interpolation.
  pending_.assign(2, 0.0f);
}

void StereoResampler::Process(std::span<const f32> in, std::vector<f32>& out) {
  if (source_rate_ == kOutputRate) {
    out.insert(out.end(), in.begin(), in.end());
    return;
  }
  pending_.insert(pending_.end(), in.begin(), in.end());
  const size_t frames = pending_.size() / 2;
  const f32* p = pending_.data();
  // Output sample at position x uses frames floor(x)-1 .. floor(x)+2.
  while (position_ + 2.0 < static_cast<f64>(frames)) {
    const auto i = static_cast<size_t>(position_);
    const auto t = static_cast<f32>(position_ - static_cast<f64>(i));
    for (size_t ch = 0; ch < 2; ++ch) {
      const f32 p0 = p[(i - 1) * 2 + ch];
      const f32 p1 = p[i * 2 + ch];
      const f32 p2 = p[(i + 1) * 2 + ch];
      const f32 p3 = p[(i + 2) * 2 + ch];
      const f32 a = -0.5f * p0 + 1.5f * p1 - 1.5f * p2 + 0.5f * p3;
      const f32 b = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
      const f32 c = -0.5f * p0 + 0.5f * p2;
      out.push_back(((a * t + b) * t + c) * t + p1);
    }
    position_ += step_;
  }
  // Keep the frame before position_ and everything after it.
  const size_t keep_from = std::min(static_cast<size_t>(position_) - 1, frames);
  if (keep_from > 0) {
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(keep_from * 2));
    position_ -= static_cast<f64>(keep_from);
  }
}

}  // namespace rex::xam::apps
