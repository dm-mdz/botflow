// HarmonyOS NEXT AVCodecKit hardware decoder + OHAudio Opus downlink/mic uplink +
// pure-C11 third/afar-client + shared af_mob_gesture N-API bridge.

#include <napi/native_api.h>
#include <hilog/log.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcodec_audiocodec.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_averrors.h>
#include <multimedia/player_framework/native_avformat.h>
#include <native_window/external_window.h>
#include <ohaudio/native_audiocapturer.h>
#include <ohaudio/native_audiorenderer.h>
#include <ohaudio/native_audiostreambuilder.h>

#include "af_mob_client.h"
#include "af_mob_gesture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0xBF01
#define LOG_TAG "BotFlowVideoNapi"

namespace {

constexpr int kMaxConsecutiveErrors = 8;
constexpr int kInputWaitTimeoutMs = 150;
constexpr size_t kMaxAnnexBFrameBytes = 8u * 1024u * 1024u;
constexpr uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};
constexpr int32_t kAudioSampleRate = 48000;
constexpr int32_t kAudioDownChannels = 2;
constexpr int32_t kAudioUpChannels = 1;
constexpr size_t kAudioRingMaxBytes = 48000u * 2u * 2u * 160u / 1000u;
constexpr size_t kMicFrameBytes = 960u * 2u;
constexpr size_t kMicAccumMaxBytes = 48000u * 1u * 2u * 200u / 1000u;  // 19200B = 200ms @ 48kHz mono s16le

struct InputSlot { uint32_t index = 0; OH_AVBuffer *buffer = nullptr; };

static bool HasAnnexBStartCode(const uint8_t *d, size_t n) {
    return (n >= 4 && d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 1) ||
           (n >= 3 && d[0] == 0 && d[1] == 0 && d[2] == 1);
}

static void AppendAnnexB(std::vector<uint8_t> &dst, const uint8_t *d, size_t n) {
    if (d == nullptr || n == 0) return;
    if (!HasAnnexBStartCode(d, n)) dst.insert(dst.end(), kAnnexBStartCode, kAnnexBStartCode + 4);
    dst.insert(dst.end(), d, d + n);
}

static void AppendBoundedPcm(std::deque<uint8_t> &ring, const uint8_t *src, size_t len) {
    if (len == 0) return;
    if (ring.size() + len > kAudioRingMaxBytes) {
        size_t drop = std::min(ring.size(), ring.size() + len - kAudioRingMaxBytes);
        ring.erase(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    if (src != nullptr) ring.insert(ring.end(), src, src + len);
    else ring.insert(ring.end(), len, 0u);
}

template <typename T>
static void DispatchTsfn(napi_threadsafe_function fn, T *ev) {
    if (fn == nullptr || napi_call_threadsafe_function(fn, ev, napi_tsfn_nonblocking) != napi_ok) delete ev;
}

class OhosVideoDecoderSession {
public:
    ~OhosVideoDecoderSession() { Release(); }

    using FirstFrameCb = void (*)(void *);
    void SetFirstFrameCallback(FirstFrameCb cb, void *user) {
        first_frame_cb_ = cb;
        first_frame_user_ = user;
    }

    bool Init(uint64_t surface_id, int32_t width, int32_t height, bool prefer_hevc,
              const uint8_t *csd_data, size_t csd_len) {
        Release();
        if (width <= 0 || height <= 0 || surface_id == 0) return false;
        if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(surface_id, &window_) != 0 || window_ == nullptr) {
            Release(); return false;
        }
        decoder_ = OH_VideoDecoder_CreateByMime(prefer_hevc ? OH_AVCODEC_MIMETYPE_VIDEO_HEVC : OH_AVCODEC_MIMETYPE_VIDEO_AVC);
        if (decoder_ == nullptr && prefer_hevc) decoder_ = OH_VideoDecoder_CreateByMime(OH_AVCODEC_MIMETYPE_VIDEO_AVC);
        if (decoder_ == nullptr) { Release(); return false; }

        OH_AVCodecCallback cb{&OnCodecError, &OnStreamChanged, &OnNeedInputBuffer, &OnNewOutputBuffer};
        if (OH_VideoDecoder_RegisterCallback(decoder_, cb, this) != AV_ERR_OK ||
            (!ConfigureFormat(width, height, true) && !ConfigureFormat(width, height, false)) ||
            OH_VideoDecoder_SetSurface(decoder_, window_) != AV_ERR_OK ||
            OH_VideoDecoder_Prepare(decoder_) != AV_ERR_OK) {
            Release(); return false;
        }
        surface_id_ = surface_id; width_ = width; height_ = height; prefer_hevc_ = prefer_hevc;
        running_.store(true); hw_failed_.store(false); consecutive_errors_.store(0); rendered_frames_.store(0);
        if (OH_VideoDecoder_Start(decoder_) != AV_ERR_OK) { Release(); return false; }
        OH_LOG_INFO(LOG_APP, "VDec Init OK sid=%{public}llu %{public}dx%{public}d hevc=%{public}d csd=%{public}zu",
                    static_cast<unsigned long long>(surface_id), width, height, prefer_hevc ? 1 : 0, csd_len);
        if (csd_data != nullptr && csd_len > 0) {
            if (!PushBuffer(csd_data, csd_len, 0, AVCODEC_BUFFER_FLAGS_CODEC_DATA)) {
                OH_LOG_WARN(LOG_APP, "VDec initial CSD push deferred (will inline on IDR)");
            }
        }
        return true;
    }

    bool DecodeAnnexB(const uint8_t *data, size_t len, int64_t pts_us, uint32_t av_flags) {
        if (!running_.load() || hw_failed_.load() || decoder_ == nullptr) return false;
        if (data == nullptr || len == 0 || !PushBuffer(data, len, pts_us, av_flags)) { NoteError(); return false; }
        consecutive_errors_.store(0);
        return true;
    }

    bool DecodeAvcNalu(const uint8_t *nalu, size_t len, int64_t pts_us) {
        if (!running_.load() || hw_failed_.load() || decoder_ == nullptr || nalu == nullptr || len == 0) return false;
        std::vector<uint8_t> framed;
        const uint8_t *p = nalu; size_t pn = len;
        if (!HasAnnexBStartCode(nalu, len)) { AppendAnnexB(framed, nalu, len); p = framed.data(); pn = framed.size(); }
        size_t off = (pn >= 4 && p[2] == 0 && p[3] == 1) ? 4 : 3;
        uint32_t flags = (off < pn && (p[off] & 0x1F) == 5) ? AVCODEC_BUFFER_FLAGS_SYNC_FRAME : AVCODEC_BUFFER_FLAGS_NONE;
        return DecodeAnnexB(p, pn, pts_us, flags);
    }

    void Flush() {
        if (!running_.load() || decoder_ == nullptr) return;
        { std::lock_guard<std::mutex> lock(queue_mu_); input_queue_.clear(); }
        if (OH_VideoDecoder_Flush(decoder_) == AV_ERR_OK) { (void)OH_VideoDecoder_Start(decoder_); consecutive_errors_.store(0); }
        else NoteError();
    }

    void Release() {
        running_.store(false);
        { std::lock_guard<std::mutex> lock(queue_mu_); input_queue_.clear(); }
        queue_cv_.notify_all();
        if (decoder_ != nullptr) { (void)OH_VideoDecoder_Stop(decoder_); (void)OH_VideoDecoder_Destroy(decoder_); decoder_ = nullptr; }
        if (window_ != nullptr) { OH_NativeWindow_DestroyNativeWindow(window_); window_ = nullptr; }
        surface_id_ = 0; width_ = 0; height_ = 0; prefer_hevc_ = false;
        hw_failed_.store(false); consecutive_errors_.store(0);
    }

    bool IsReadyFor(uint64_t sid, int32_t w, int32_t h, bool hevc) const {
        return running_.load() && !hw_failed_.load() && decoder_ != nullptr &&
               surface_id_ == sid && width_ == w && height_ == h && prefer_hevc_ == hevc;
    }
    bool IsRunning() const { return running_.load() && !hw_failed_.load() && decoder_ != nullptr; }

private:
    bool ConfigureFormat(int32_t w, int32_t h, bool low_lat) {
        OH_AVFormat *fmt = OH_AVFormat_Create();
        if (fmt == nullptr) return false;
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_WIDTH, w);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_HEIGHT, h);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_NV12);
        if (low_lat) OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY, 1);
        int32_t ret = OH_VideoDecoder_Configure(decoder_, fmt);
        OH_AVFormat_Destroy(fmt);
        return ret == AV_ERR_OK;
    }

    bool PushBuffer(const uint8_t *data, size_t len, int64_t pts_us, uint32_t flags) {
        InputSlot slot{};
        {
            std::unique_lock<std::mutex> lock(queue_mu_);
            if (!queue_cv_.wait_for(lock, std::chrono::milliseconds(kInputWaitTimeoutMs),
                    [this]() { return !input_queue_.empty() || !running_.load() || hw_failed_.load(); }) ||
                !running_.load() || hw_failed_.load() || input_queue_.empty()) return false;
            slot = input_queue_.front(); input_queue_.pop_front();
        }
        auto requeue = [this, &slot]() {
            if (slot.buffer == nullptr || !running_.load()) return;
            { std::lock_guard<std::mutex> lock(queue_mu_); input_queue_.push_front(slot); }
            queue_cv_.notify_one();
        };
        uint8_t *dst = slot.buffer ? OH_AVBuffer_GetAddr(slot.buffer) : nullptr;
        int32_t cap = slot.buffer ? OH_AVBuffer_GetCapacity(slot.buffer) : 0;
        if (dst == nullptr || cap <= 0 || len > static_cast<size_t>(cap)) { requeue(); return false; }
        std::memcpy(dst, data, len);
        OH_AVCodecBufferAttr attr{pts_us, static_cast<int32_t>(len), 0, flags};
        if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK) { requeue(); return false; }
        return OH_VideoDecoder_PushInputBuffer(decoder_, slot.index) == AV_ERR_OK;
    }

    void NoteError() { if (consecutive_errors_.fetch_add(1) + 1 >= kMaxConsecutiveErrors) { hw_failed_.store(true); queue_cv_.notify_all(); } }
    static void OnCodecError(OH_AVCodec *, int32_t code, void *u) { OH_LOG_ERROR(LOG_APP, "VDec err %{public}d", code); if (u) static_cast<OhosVideoDecoderSession *>(u)->NoteError(); }
    static void OnStreamChanged(OH_AVCodec *, OH_AVFormat *, void *) {}
    static void OnNeedInputBuffer(OH_AVCodec *, uint32_t idx, OH_AVBuffer *buf, void *u) {
        auto *s = static_cast<OhosVideoDecoderSession *>(u);
        if (s == nullptr || !s->running_.load()) return;
        { std::lock_guard<std::mutex> lock(s->queue_mu_); s->input_queue_.push_back({idx, buf}); }
        s->queue_cv_.notify_one();
    }
    static void OnNewOutputBuffer(OH_AVCodec *c, uint32_t idx, OH_AVBuffer *, void *u) {
        auto *s = static_cast<OhosVideoDecoderSession *>(u);
        if (c == nullptr) return;
        if (s != nullptr && s->running_.load()) {
            (void)OH_VideoDecoder_RenderOutputBuffer(c, idx);
            if (s->rendered_frames_.fetch_add(1) == 0) {
                OH_LOG_INFO(LOG_APP, "VDec first frame rendered %{public}dx%{public}d", s->width_, s->height_);
                if (s->first_frame_cb_ != nullptr) s->first_frame_cb_(s->first_frame_user_);
            }
        } else {
            (void)OH_VideoDecoder_FreeOutputBuffer(c, idx);
        }
    }

    OHNativeWindow *window_ = nullptr; OH_AVCodec *decoder_ = nullptr;
    uint64_t surface_id_ = 0; int32_t width_ = 0; int32_t height_ = 0; bool prefer_hevc_ = false;
    FirstFrameCb first_frame_cb_ = nullptr; void *first_frame_user_ = nullptr;
    std::mutex queue_mu_; std::condition_variable queue_cv_; std::deque<InputSlot> input_queue_;
    std::atomic<bool> running_{false}; std::atomic<bool> hw_failed_{false}; std::atomic<int> consecutive_errors_{0};
    std::atomic<uint64_t> rendered_frames_{0};
};

class OhosOpusAudioPlayer {
public:
    ~OhosOpusAudioPlayer() { Stop(); }

    bool Start() {
        std::lock_guard<std::mutex> codec_lock(codec_mu_);
        StopLocked();
        codec_ = OH_AudioCodec_CreateByMime(OH_AVCODEC_MIMETYPE_AUDIO_OPUS, false);
        if (codec_ == nullptr) return false;
        OH_AVCodecCallback cb{&OnCodecError, &OnStreamChanged, &OnNeedInputBuffer, &OnNewOutputBuffer};
        OH_AVFormat *fmt = OH_AVFormat_Create();
        if (fmt == nullptr) { StopLocked(); return false; }
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_AUD_SAMPLE_RATE, kAudioSampleRate);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_AUD_CHANNEL_COUNT, kAudioDownChannels);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_AUDIO_SAMPLE_FORMAT, SAMPLE_S16LE);
        bool ok = OH_AudioCodec_RegisterCallback(codec_, cb, this) == AV_ERR_OK &&
                  OH_AudioCodec_Configure(codec_, fmt) == AV_ERR_OK && OH_AudioCodec_Prepare(codec_) == AV_ERR_OK;
        OH_AVFormat_Destroy(fmt);
        if (!ok) { StopLocked(); return false; }

        OH_AudioStreamBuilder *b = nullptr;
        if (OH_AudioStreamBuilder_Create(&b, AUDIOSTREAM_TYPE_RENDERER) != AUDIOSTREAM_SUCCESS || !b) { StopLocked(); return false; }
        OH_AudioStreamBuilder_SetSamplingRate(b, kAudioSampleRate);
        OH_AudioStreamBuilder_SetChannelCount(b, kAudioDownChannels);
        OH_AudioStreamBuilder_SetSampleFormat(b, AUDIOSTREAM_SAMPLE_S16LE);
        OH_AudioStreamBuilder_SetEncodingType(b, AUDIOSTREAM_ENCODING_TYPE_RAW);
        OH_AudioStreamBuilder_SetLatencyMode(b, AUDIOSTREAM_LATENCY_MODE_FAST);
        OH_AudioStreamBuilder_SetRendererInfo(b, AUDIOSTREAM_USAGE_MUSIC);
        OH_AudioRenderer_Callbacks rcb{}; rcb.OH_AudioRenderer_OnWriteData = &OnRendererWriteData;
        OH_AudioStreamBuilder_SetRendererCallback(b, rcb, this);
        OH_AudioStream_Result gr = OH_AudioStreamBuilder_GenerateRenderer(b, &renderer_);
        OH_AudioStreamBuilder_Destroy(b);
        if (gr != AUDIOSTREAM_SUCCESS || renderer_ == nullptr) { StopLocked(); return false; }

        accepting_buffers_.store(true, std::memory_order_release);
        if (OH_AudioCodec_Start(codec_) != AV_ERR_OK || OH_AudioRenderer_Start(renderer_) != AUDIOSTREAM_SUCCESS) {
            StopLocked();
            return false;
        }
        running_.store(true, std::memory_order_release);
        return true;
    }

    void Stop() {
        running_.store(false, std::memory_order_release);
        accepting_buffers_.store(false, std::memory_order_release);
        in_cv_.notify_all();
        std::lock_guard<std::mutex> codec_lock(codec_mu_);
        StopLocked();
    }

    bool IsRunning() const { return running_.load(std::memory_order_acquire); }

    void FeedOpus(const uint8_t *opus, uint32_t len, uint64_t pts_us, uint16_t samples, bool silence) {
        if (!running_.load(std::memory_order_acquire)) return;
        if (silence || opus == nullptr || len == 0) {
            std::lock_guard<std::mutex> l(pcm_mu_);
            if (!running_.load(std::memory_order_acquire)) return;
            AppendBoundedPcm(pcm_ring_, nullptr, static_cast<size_t>(samples > 0 ? samples : 960u) * kAudioDownChannels * 2u);
            return;
        }
        std::lock_guard<std::mutex> codec_lock(codec_mu_);
        if (!running_.load(std::memory_order_acquire) || codec_ == nullptr) return;
        InputSlot slot{};
        {
            std::unique_lock<std::mutex> l(in_mu_);
            if (!in_cv_.wait_for(l, std::chrono::milliseconds(12), [this]() {
                    return !in_queue_.empty() || !running_.load(std::memory_order_acquire);
                }) || !running_.load(std::memory_order_acquire) || in_queue_.empty()) {
                return;
            }
            slot = in_queue_.front();
            in_queue_.pop_front();
        }
        uint8_t *dst = slot.buffer ? OH_AVBuffer_GetAddr(slot.buffer) : nullptr;
        int32_t cap = slot.buffer ? OH_AVBuffer_GetCapacity(slot.buffer) : 0;
        if (!dst || cap <= 0 || len > static_cast<uint32_t>(cap)) {
            std::lock_guard<std::mutex> l(in_mu_);
            in_queue_.push_front(slot);
            return;
        }
        std::memcpy(dst, opus, len);
        OH_AVCodecBufferAttr attr{static_cast<int64_t>(pts_us), static_cast<int32_t>(len), 0, AVCODEC_BUFFER_FLAGS_NONE};
        if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) == AV_ERR_OK) {
            (void)OH_AudioCodec_PushInputBuffer(codec_, slot.index);
        } else {
            std::lock_guard<std::mutex> l(in_mu_);
            in_queue_.push_front(slot);
        }
    }

private:
    void StopLocked() {
        running_.store(false, std::memory_order_release);
        accepting_buffers_.store(false, std::memory_order_release);
        { std::lock_guard<std::mutex> l(in_mu_); in_queue_.clear(); }
        in_cv_.notify_all();
        if (renderer_) { (void)OH_AudioRenderer_Stop(renderer_); (void)OH_AudioRenderer_Release(renderer_); renderer_ = nullptr; }
        if (codec_) { (void)OH_AudioCodec_Stop(codec_); (void)OH_AudioCodec_Destroy(codec_); codec_ = nullptr; }
        { std::lock_guard<std::mutex> l(in_mu_); in_queue_.clear(); }
        { std::lock_guard<std::mutex> l(pcm_mu_); pcm_ring_.clear(); }
    }

    static void OnCodecError(OH_AVCodec *, int32_t c, void *) { OH_LOG_WARN(LOG_APP, "ADec err %{public}d", c); }
    static void OnStreamChanged(OH_AVCodec *, OH_AVFormat *, void *) {}
    static void OnNeedInputBuffer(OH_AVCodec *, uint32_t idx, OH_AVBuffer *buf, void *u) {
        auto *s = static_cast<OhosOpusAudioPlayer *>(u);
        if (!s || !s->accepting_buffers_.load(std::memory_order_acquire)) return;
        { std::lock_guard<std::mutex> l(s->in_mu_); s->in_queue_.push_back({idx, buf}); }
        s->in_cv_.notify_one();
    }
    static void OnNewOutputBuffer(OH_AVCodec *c, uint32_t idx, OH_AVBuffer *buf, void *u) {
        auto *s = static_cast<OhosOpusAudioPlayer *>(u);
        if (s && s->running_.load(std::memory_order_acquire) && buf) {
            OH_AVCodecBufferAttr attr{};
            if (OH_AVBuffer_GetBufferAttr(buf, &attr) == AV_ERR_OK && attr.size > 0) {
                const uint8_t *src = OH_AVBuffer_GetAddr(buf);
                if (src) {
                    std::lock_guard<std::mutex> l(s->pcm_mu_);
                    AppendBoundedPcm(s->pcm_ring_, src + attr.offset, static_cast<size_t>(attr.size));
                }
            }
        }
        if (c) (void)OH_AudioCodec_FreeOutputBuffer(c, idx);
    }
    static int32_t OnRendererWriteData(OH_AudioRenderer *, void *u, void *buf, int32_t len) {
        if (!buf || len <= 0) return 0;
        auto *dst = static_cast<uint8_t *>(buf); auto *s = static_cast<OhosOpusAudioPlayer *>(u);
        size_t need = static_cast<size_t>(len), copied = 0;
        if (s && s->running_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> l(s->pcm_mu_);
            copied = std::min(need, s->pcm_ring_.size());
            for (size_t i = 0; i < copied; ++i) dst[i] = s->pcm_ring_[i];
            if (copied > 0) s->pcm_ring_.erase(s->pcm_ring_.begin(), s->pcm_ring_.begin() + static_cast<std::ptrdiff_t>(copied));
        }
        if (copied < need) std::memset(dst + copied, 0, need - copied);
        return 0;
    }

    std::mutex codec_mu_;
    OH_AVCodec *codec_ = nullptr; OH_AudioRenderer *renderer_ = nullptr;
    std::mutex in_mu_; std::condition_variable in_cv_; std::deque<InputSlot> in_queue_;
    std::mutex pcm_mu_; std::deque<uint8_t> pcm_ring_;
    std::atomic<bool> accepting_buffers_{false}; std::atomic<bool> running_{false};
};

class OhosOpusMicCapturer {
public:
    using SendOpusFn = void (*)(void *user, const uint8_t *opus, uint32_t len, uint16_t samples);
    ~OhosOpusMicCapturer() { Stop(); }

    bool Start(SendOpusFn send_fn, void *user) {
        std::lock_guard<std::mutex> codec_lock(codec_mu_);
        StopLocked();
        send_fn_ = send_fn; user_ = user;
        codec_ = OH_AudioCodec_CreateByMime(OH_AVCODEC_MIMETYPE_AUDIO_OPUS, true);
        if (!codec_) { StopLocked(); return false; }
        OH_AVCodecCallback cb{&OnCodecError, &OnStreamChanged, &OnNeedInputBuffer, &OnNewOutputBuffer};
        OH_AVFormat *fmt = OH_AVFormat_Create();
        if (!fmt) { StopLocked(); return false; }
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_AUD_SAMPLE_RATE, kAudioSampleRate);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_AUD_CHANNEL_COUNT, kAudioUpChannels);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_AUDIO_SAMPLE_FORMAT, SAMPLE_S16LE);
        OH_AVFormat_SetLongValue(fmt, OH_MD_KEY_BITRATE, 64000);
        bool ok = OH_AudioCodec_RegisterCallback(codec_, cb, this) == AV_ERR_OK &&
                  OH_AudioCodec_Configure(codec_, fmt) == AV_ERR_OK && OH_AudioCodec_Prepare(codec_) == AV_ERR_OK;
        OH_AVFormat_Destroy(fmt);
        if (!ok) { StopLocked(); return false; }

        OH_AudioStreamBuilder *b = nullptr;
        if (OH_AudioStreamBuilder_Create(&b, AUDIOSTREAM_TYPE_CAPTURER) != AUDIOSTREAM_SUCCESS || !b) { StopLocked(); return false; }
        OH_AudioStreamBuilder_SetSamplingRate(b, kAudioSampleRate);
        OH_AudioStreamBuilder_SetChannelCount(b, kAudioUpChannels);
        OH_AudioStreamBuilder_SetSampleFormat(b, AUDIOSTREAM_SAMPLE_S16LE);
        OH_AudioStreamBuilder_SetEncodingType(b, AUDIOSTREAM_ENCODING_TYPE_RAW);
        OH_AudioStreamBuilder_SetLatencyMode(b, AUDIOSTREAM_LATENCY_MODE_FAST);
        OH_AudioStreamBuilder_SetCapturerInfo(b, AUDIOSTREAM_SOURCE_TYPE_VOICE_COMMUNICATION);
        OH_AudioCapturer_Callbacks ccb{}; ccb.OH_AudioCapturer_OnReadData = &OnCapturerReadData;
        OH_AudioStreamBuilder_SetCapturerCallback(b, ccb, this);
        OH_AudioStream_Result gr = OH_AudioStreamBuilder_GenerateCapturer(b, &capturer_);
        OH_AudioStreamBuilder_Destroy(b);
        if (gr != AUDIOSTREAM_SUCCESS || !capturer_) { StopLocked(); return false; }

        accepting_buffers_.store(true, std::memory_order_release);
        if (OH_AudioCodec_Start(codec_) != AV_ERR_OK || OH_AudioCapturer_Start(capturer_) != AUDIOSTREAM_SUCCESS) {
            StopLocked();
            return false;
        }
        running_.store(true, std::memory_order_release);
        return true;
    }

    void Stop() {
        running_.store(false, std::memory_order_release);
        accepting_buffers_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> codec_lock(codec_mu_);
        StopLocked();
    }

    bool IsRunning() const { return running_.load(std::memory_order_acquire); }

private:
    void StopLocked() {
        running_.store(false, std::memory_order_release);
        accepting_buffers_.store(false, std::memory_order_release);
        if (capturer_) { (void)OH_AudioCapturer_Stop(capturer_); (void)OH_AudioCapturer_Release(capturer_); capturer_ = nullptr; }
        { std::lock_guard<std::mutex> l(in_mu_); in_queue_.clear(); pcm_accum_.clear(); pts_us_ = 0; }
        if (codec_) { (void)OH_AudioCodec_Stop(codec_); (void)OH_AudioCodec_Destroy(codec_); codec_ = nullptr; }
        { std::lock_guard<std::mutex> l(in_mu_); in_queue_.clear(); pcm_accum_.clear(); pts_us_ = 0; }
        send_fn_ = nullptr; user_ = nullptr;
    }

    static void OnCodecError(OH_AVCodec *, int32_t c, void *) { OH_LOG_WARN(LOG_APP, "AEnc err %{public}d", c); }
    static void OnStreamChanged(OH_AVCodec *, OH_AVFormat *, void *) {}
    static void OnNeedInputBuffer(OH_AVCodec *, uint32_t idx, OH_AVBuffer *buf, void *u) {
        auto *s = static_cast<OhosOpusMicCapturer *>(u);
        if (s && s->accepting_buffers_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> l(s->in_mu_);
            s->in_queue_.push_back({idx, buf});
        }
    }
    static void OnNewOutputBuffer(OH_AVCodec *c, uint32_t idx, OH_AVBuffer *buf, void *u) {
        auto *s = static_cast<OhosOpusMicCapturer *>(u);
        if (s && s->running_.load(std::memory_order_acquire) && s->send_fn_ && buf) {
            OH_AVCodecBufferAttr attr{};
            if (OH_AVBuffer_GetBufferAttr(buf, &attr) == AV_ERR_OK && attr.size > 0) {
                const uint8_t *ptr = OH_AVBuffer_GetAddr(buf);
                if (ptr) s->send_fn_(s->user_, ptr + attr.offset, static_cast<uint32_t>(attr.size), 960u);
            }
        }
        if (c) (void)OH_AudioCodec_FreeOutputBuffer(c, idx);
    }
    static int32_t OnCapturerReadData(OH_AudioCapturer *, void *u, void *buf, int32_t len) {
        auto *s = static_cast<OhosOpusMicCapturer *>(u);
        if (!s || !s->running_.load(std::memory_order_acquire) || !buf || len <= 0) return 0;
        const auto *src = static_cast<const uint8_t *>(buf);
        const size_t n = static_cast<size_t>(len);
        {
            std::lock_guard<std::mutex> l(s->in_mu_);
            if (n >= kMicAccumMaxBytes) {
                s->pcm_accum_.assign(src + (n - kMicAccumMaxBytes), src + n);
            } else {
                if (s->pcm_accum_.size() + n > kMicAccumMaxBytes) {
                    const size_t drop = s->pcm_accum_.size() + n - kMicAccumMaxBytes;
                    s->pcm_accum_.erase(s->pcm_accum_.begin(), s->pcm_accum_.begin() + static_cast<std::ptrdiff_t>(drop));
                }
                s->pcm_accum_.insert(s->pcm_accum_.end(), src, src + n);
            }
        }
        while (s->running_.load(std::memory_order_acquire)) {
            InputSlot slot{};
            int64_t frame_pts_us = 0;
            uint8_t frame_pcm[kMicFrameBytes];
            {
                std::lock_guard<std::mutex> l(s->in_mu_);
                if (!s->running_.load(std::memory_order_acquire) || s->pcm_accum_.size() < kMicFrameBytes || s->in_queue_.empty()) break;
                slot = s->in_queue_.front();
                s->in_queue_.pop_front();
                std::memcpy(frame_pcm, s->pcm_accum_.data(), kMicFrameBytes);
                s->pcm_accum_.erase(s->pcm_accum_.begin(), s->pcm_accum_.begin() + static_cast<std::ptrdiff_t>(kMicFrameBytes));
                frame_pts_us = s->pts_us_;
                s->pts_us_ += 20000;
            }
            uint8_t *dst = slot.buffer ? OH_AVBuffer_GetAddr(slot.buffer) : nullptr;
            int32_t cap = slot.buffer ? OH_AVBuffer_GetCapacity(slot.buffer) : 0;
            if (!dst || cap < static_cast<int32_t>(kMicFrameBytes)) {
                std::lock_guard<std::mutex> l(s->in_mu_);
                s->in_queue_.push_front(slot);
                break;
            }
            std::memcpy(dst, frame_pcm, kMicFrameBytes);
            OH_AVCodecBufferAttr attr{frame_pts_us, static_cast<int32_t>(kMicFrameBytes), 0, AVCODEC_BUFFER_FLAGS_NONE};
            if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) == AV_ERR_OK && s->codec_ != nullptr) {
                (void)OH_AudioCodec_PushInputBuffer(s->codec_, slot.index);
            } else {
                std::lock_guard<std::mutex> l(s->in_mu_);
                s->in_queue_.push_front(slot);
                break;
            }
        }
        return 0;
    }

    std::mutex codec_mu_;
    OH_AVCodec *codec_ = nullptr; OH_AudioCapturer *capturer_ = nullptr;
    SendOpusFn send_fn_ = nullptr; void *user_ = nullptr;
    std::mutex in_mu_; std::deque<InputSlot> in_queue_; std::vector<uint8_t> pcm_accum_;
    int64_t pts_us_ = 0; std::atomic<bool> accepting_buffers_{false}; std::atomic<bool> running_{false};
};

// ---- TSFN Payloads & JS Marshaling ----

struct StateEv { int32_t state = 0; int32_t err = 0; std::string reason; };
struct MetricsEv { af_mob_metrics_st m{}; bool ad = false; bool au = false; };
struct VideoSizeEv { uint16_t w = 0; uint16_t h = 0; };
struct SecInputEv { bool active = false; };
struct RelayTxEv { uint8_t ch = 0; uint8_t flags = 0; std::vector<uint8_t> data; };
struct HoldRingEv { int32_t phase = 0; float x = 0; float y = 0; float progress = 0; };
struct HapticEv { int32_t style = 0; };
struct CursorEv { float nx = 0.5f; float ny = 0.5f; };

static napi_value CreateMetricsObject(napi_env env, const af_mob_metrics_st &m, bool ad, bool au) {
    napi_value obj = nullptr; napi_create_object(env, &obj);
    auto u64 = [&](const char *k, uint64_t v) { napi_value nv = nullptr; napi_create_double(env, static_cast<double>(v), &nv); napi_set_named_property(env, obj, k, nv); };
    auto bl = [&](const char *k, bool v) { napi_value bv = nullptr; napi_get_boolean(env, v, &bv); napi_set_named_property(env, obj, k, bv); };
    u64("fps", m.fps); u64("rttMs", m.rtt_ms); u64("lossPermille", m.loss_permille);
    u64("vidRxPkts", m.vid_rx_pkts); u64("vidFecRecovered", m.vid_fec_recovered);
    u64("vidFramesOk", m.vid_frames_ok); u64("vidFramesLost", m.vid_frames_lost);
    u64("aeadErrors", m.aead_errors); u64("inTxPkts", m.in_tx_pkts);
    bl("audioDownActive", ad); bl("audioUpActive", au);
    return obj;
}

static void CallJsOnState(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<StateEv> ev(static_cast<StateEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, a[3]{}; napi_get_undefined(env, &u);
    napi_create_int32(env, ev->state, &a[0]); napi_create_int32(env, ev->err, &a[1]);
    napi_create_string_utf8(env, ev->reason.c_str(), ev->reason.size(), &a[2]);
    napi_call_function(env, u, cb, 3, a, nullptr);
}
static void CallJsOnMetrics(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<MetricsEv> ev(static_cast<MetricsEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, a[1]{CreateMetricsObject(env, ev->m, ev->ad, ev->au)};
    napi_get_undefined(env, &u); napi_call_function(env, u, cb, 1, a, nullptr);
}
static void CallJsOnVideoSize(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<VideoSizeEv> ev(static_cast<VideoSizeEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, a[2]{}; napi_get_undefined(env, &u);
    napi_create_uint32(env, ev->w, &a[0]); napi_create_uint32(env, ev->h, &a[1]);
    napi_call_function(env, u, cb, 2, a, nullptr);
}
static void CallJsOnSecInput(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<SecInputEv> ev(static_cast<SecInputEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, a[1]{}; napi_get_undefined(env, &u);
    napi_get_boolean(env, ev->active, &a[0]); napi_call_function(env, u, cb, 1, a, nullptr);
}
static void CallJsOnRelayTx(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<RelayTxEv> ev(static_cast<RelayTxEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, ab = nullptr, u8 = nullptr; void *p = nullptr;
    napi_get_undefined(env, &u);
    if (napi_create_arraybuffer(env, ev->data.size(), &p, &ab) != napi_ok) return;
    if (!ev->data.empty() && p) std::memcpy(p, ev->data.data(), ev->data.size());
    if (napi_create_typedarray(env, napi_uint8_array, ev->data.size(), ab, 0, &u8) != napi_ok) return;
    napi_value a[3]{nullptr, nullptr, u8};
    napi_create_uint32(env, ev->ch, &a[0]); napi_create_uint32(env, ev->flags, &a[1]);
    napi_call_function(env, u, cb, 3, a, nullptr);
}
static void CallJsOnHoldRing(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<HoldRingEv> ev(static_cast<HoldRingEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, a[4]{}; napi_get_undefined(env, &u);
    napi_create_int32(env, ev->phase, &a[0]); napi_create_double(env, ev->x, &a[1]);
    napi_create_double(env, ev->y, &a[2]); napi_create_double(env, ev->progress, &a[3]);
    napi_call_function(env, u, cb, 4, a, nullptr);
}
static void CallJsOnHaptic(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<HapticEv> ev(static_cast<HapticEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, a[1]{}; napi_get_undefined(env, &u);
    napi_create_int32(env, ev->style, &a[0]); napi_call_function(env, u, cb, 1, a, nullptr);
}
static void CallJsOnCursorMoved(napi_env env, napi_value cb, void *, void *d) {
    std::unique_ptr<CursorEv> ev(static_cast<CursorEv *>(d)); if (!env || !cb || !ev) return;
    napi_value u = nullptr, a[2]{}; napi_get_undefined(env, &u);
    napi_create_double(env, ev->nx, &a[0]); napi_create_double(env, ev->ny, &a[1]);
    napi_call_function(env, u, cb, 2, a, nullptr);
}

struct AfarTsfnSet {
    napi_threadsafe_function on_state = nullptr, on_metrics = nullptr, on_video_size = nullptr,
                             on_sec_input = nullptr, on_relay_tx = nullptr, on_hold_ring = nullptr,
                             on_haptic = nullptr, on_cursor_moved = nullptr;
    void ReleaseAll() {
        napi_threadsafe_function *all[] = {&on_state, &on_metrics, &on_video_size, &on_sec_input,
                                           &on_relay_tx, &on_hold_ring, &on_haptic, &on_cursor_moved};
        for (auto *f : all) { if (*f) { napi_release_threadsafe_function(*f, napi_tsfn_abort); *f = nullptr; } }
    }
};

class OhosAfarMobEngine {
public:
    ~OhosAfarMobEngine() { Close("dtor"); }

    bool BindSurface(uint64_t sid) {
        if (sid == 0) return false;
        bool need_idr = false;
        {
            std::lock_guard<std::mutex> l(dec_mu_);
            const bool surface_changed = (surface_id_ != sid);
            if (surface_changed) decoder_.Release();
            surface_id_ = sid;
            if (video_width_ > 0 && video_height_ > 0 && !cached_csd_.empty()) {
                if (!decoder_.IsReadyFor(surface_id_, video_width_, video_height_, video_is_hevc_)) {
                    (void)decoder_.Init(surface_id_, video_width_, video_height_, video_is_hevc_, cached_csd_.data(), cached_csd_.size());
                    need_idr = true;
                }
            } else if (surface_changed) {
                need_idr = true;
            }
            OH_LOG_INFO(LOG_APP, "Afar BindSurface sid=%{public}llu changed=%{public}d csd=%{public}zu req_idr=%{public}d",
                        static_cast<unsigned long long>(sid), surface_changed ? 1 : 0, cached_csd_.size(), need_idr ? 1 : 0);
        }
        if (need_idr) (void)ReqIdr();
        return true;
    }
    void UnbindSurface() { std::lock_guard<std::mutex> l(dec_mu_); surface_id_ = 0; decoder_.Release(); }

    int Open(const af_mob_ticket_st &ticket, bool is_mac, af_mob_gesture_mode_t tmode, AfarTsfnSet &&tsfns) {
        Close("superseded");
        af_mob_callbacks_st cbs{};
        cbs.user_data = this;
        cbs.on_video_config = &CbOnVideoConfig;
        cbs.on_video_size_changed = &CbOnVideoSizeChanged;
        cbs.on_video_frame = &CbOnVideoFrame;
        cbs.on_audio_opus = &CbOnAudioOpus;
        cbs.on_state = &CbOnState;
        cbs.on_metrics = &CbOnMetrics;
        cbs.on_sec_input = &CbOnSecInput;
        cbs.on_relay_tx = &CbOnRelayTx;

        af_mob_session_t *ns = af_mob_session_create(&cbs);
        if (!ns) { tsfns.ReleaseAll(); return AF_MOB_ERR_NOMEM; }
        {
            std::lock_guard<std::mutex> l(dec_mu_);
            cached_csd_.clear(); video_is_hevc_ = true;
            video_width_ = ticket.init_width > 0 ? ticket.init_width : 1920;
            video_height_ = ticket.init_height > 0 ? ticket.init_height : 1080;
            decoder_.SetFirstFrameCallback(&CbOnFirstFrame, this);
            decoder_.Release();
        }
        {
            std::lock_guard<std::mutex> l(gesture_mu_);
            af_mob_gesture_config_t gcfg{tmode, is_mac, AF_MOB_GESTURE_TRACKPAD_GAIN_DEFAULT, 0.0f, 0.0f};
            af_mob_gesture_callbacks_t gcbs{this, &GCbMouseAbs, &GCbMouseBtn, &GCbMouseRelWheel,
                                            &GCbTouch, &GCbKeyChord, &GCbHoldRing, &GCbHaptic};
            af_mob_gesture_init(&gesture_, &gcfg, &gcbs);
            gesture_inited_ = true;
        }
        { std::lock_guard<std::mutex> l(tsfn_mu_); tsfns_ = tsfns; }
        {
            std::lock_guard<std::mutex> l(sess_mu_);
            sess_ = ns; audio_port_ = ticket.audio_port;
            want_audio_down_ = ticket.audio_down; want_audio_up_ = ticket.audio_up;
        }
        int rc = af_mob_session_start(ns, &ticket);
        if (rc != AF_MOB_OK) { Close("start_failed"); return rc; }
        bool has_surface = false;
        { std::lock_guard<std::mutex> l(dec_mu_); has_surface = (surface_id_ != 0); }
        if (has_surface) af_mob_req_idr(ns);
        SyncAudioPipelines(ticket.audio_down && ticket.audio_port > 0, ticket.audio_up && ticket.audio_port > 0);
        return AF_MOB_OK;
    }

    void Close(const char *reason) {
        { std::lock_guard<std::mutex> l(gesture_mu_); if (gesture_inited_) { af_mob_gesture_cancel_all(&gesture_, 0.0); gesture_inited_ = false; } }
        af_mob_session_t *old = nullptr;
        { std::lock_guard<std::mutex> l(sess_mu_); old = sess_; sess_ = nullptr; audio_port_ = 0; want_audio_down_ = false; want_audio_up_ = false; }
        if (old) { af_mob_session_stop(old, (reason && reason[0]) ? reason : "close"); af_mob_session_destroy(old); }
        SyncAudioPipelines(false, false);
        AfarTsfnSet old_t;
        { std::lock_guard<std::mutex> l(tsfn_mu_); old_t = tsfns_; tsfns_ = AfarTsfnSet{}; }
        old_t.ReleaseAll();
        { std::lock_guard<std::mutex> l(dec_mu_); cached_csd_.clear(); decoder_.Release(); }
    }

    bool Suspend() {
        bool ok = false;
        { std::lock_guard<std::mutex> l(sess_mu_); ok = sess_ && af_mob_session_suspend(sess_) == AF_MOB_OK; }
        SyncAudioPipelines(false, false);
        return ok;
    }
    bool Resume() {
        bool ok = false, dn = false, up = false;
        { std::lock_guard<std::mutex> l(sess_mu_); ok = sess_ && af_mob_session_resume(sess_) == AF_MOB_OK; dn = ok && want_audio_down_ && audio_port_ > 0; up = ok && want_audio_up_ && audio_port_ > 0; }
        if (ok) SyncAudioPipelines(dn, up);
        return ok;
    }
    bool SetInputMode(int32_t m) { std::lock_guard<std::mutex> l(sess_mu_); if (!sess_ || m < 0 || m > 2) return false; af_mob_set_input_mode(sess_, static_cast<af_mob_input_mode_et>(m)); return true; }
    bool SetAudio(bool dn, bool up) {
        uint16_t ap = 0;
        { std::lock_guard<std::mutex> l(sess_mu_); if (!sess_) return false; want_audio_down_ = dn; want_audio_up_ = up; ap = audio_port_; af_mob_set_audio(sess_, dn, up); }
        SyncAudioPipelines(dn && ap > 0, up && ap > 0);
        return true;
    }
    bool PushMouseAbs(float nx, float ny) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && af_mob_push_mouse_abs(sess_, nx, ny) == AF_MOB_OK; }
    bool PushMouseBtn(uint8_t b, bool d, float nx, float ny) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && af_mob_push_mouse_btn(sess_, b, d, nx, ny) == AF_MOB_OK; }
    bool PushMouseRelWheel(int32_t dx, int32_t dy, int32_t wx, int32_t wy) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && af_mob_push_mouse_rel_wheel(sess_, dx, dy, wx, wy) == AF_MOB_OK; }
    bool PushKey(uint16_t h, bool d) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && af_mob_push_key(sess_, h, d) == AF_MOB_OK; }
    bool PushTouch(uint8_t c, uint8_t p, float nx, float ny) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && af_mob_push_touch(sess_, c, p, nx, ny) == AF_MOB_OK; }
    bool PushText(const std::string &s) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && !s.empty() && af_mob_push_text(sess_, s.data(), static_cast<uint32_t>(s.size())) == AF_MOB_OK; }
    bool PushClipboard(const std::string &s) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && af_mob_push_clipboard(sess_, s.data(), static_cast<uint32_t>(s.size())) == AF_MOB_OK; }
    bool PushMicOpus(const uint8_t *o, uint32_t n, uint16_t sm) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && o && n > 0 && af_mob_push_mic_opus(sess_, o, n, sm) == AF_MOB_OK; }
    bool ReqIdr() { std::lock_guard<std::mutex> l(sess_mu_); if (!sess_) return false; af_mob_req_idr(sess_); return true; }
    bool ReleaseAll() { std::lock_guard<std::mutex> l(sess_mu_); if (!sess_) return false; af_mob_release_all(sess_); return true; }
    bool FeedRelay(uint8_t ch, const uint8_t *d, size_t n) { std::lock_guard<std::mutex> l(sess_mu_); return sess_ && d && n > 0 && af_mob_feed_relay_datagram(sess_, ch, d, static_cast<uint32_t>(n)) == AF_MOB_OK; }
    bool GetMetrics(af_mob_metrics_st *out, bool *ad, bool *au) {
        std::lock_guard<std::mutex> l(sess_mu_);
        if (!sess_ || !out) return false;
        af_mob_get_metrics(sess_, out);
        if (ad) *ad = audio_player_.IsRunning();
        if (au) *au = mic_capturer_.IsRunning();
        return true;
    }

    bool GestureSetMode(int32_t m, double now) { if (m < 0 || m > 2) return false; std::lock_guard<std::mutex> l(gesture_mu_); if (!gesture_inited_) return false; af_mob_gesture_set_mode(&gesture_, static_cast<af_mob_gesture_mode_t>(m), now); return true; }
    bool GestureSetHostOs(bool mac) { std::lock_guard<std::mutex> l(gesture_mu_); if (!gesture_inited_) return false; af_mob_gesture_set_host_os(&gesture_, mac); return true; }
    bool GestureSetViewport(float w, float h) { std::lock_guard<std::mutex> l(gesture_mu_); if (!gesture_inited_) return false; af_mob_gesture_set_viewport_pt(&gesture_, w, h); return true; }
    bool GesturePointer(int kind, int32_t pid, float x, float y, float nx, float ny, double now) {
        std::lock_guard<std::mutex> l(gesture_mu_); if (!gesture_inited_) return false;
        if (kind == 0) af_mob_gesture_pointer_down(&gesture_, pid, x, y, nx, ny, now);
        else if (kind == 1) af_mob_gesture_pointer_move(&gesture_, pid, x, y, nx, ny, now);
        else af_mob_gesture_pointer_up(&gesture_, pid, x, y, nx, ny, now);
        return true;
    }
    bool GestureCancel(int32_t pid, double now, bool all) {
        std::lock_guard<std::mutex> l(gesture_mu_); if (!gesture_inited_) return false;
        if (all) af_mob_gesture_cancel_all(&gesture_, now); else af_mob_gesture_pointer_cancel(&gesture_, pid, now);
        return true;
    }
    bool GestureTick(double now) { std::lock_guard<std::mutex> l(gesture_mu_); return gesture_inited_ && af_mob_gesture_tick(&gesture_, now); }

private:
    void SyncAudioPipelines(bool dn, bool up) {
        std::lock_guard<std::mutex> l(audio_mu_);
        if (dn) { if (!audio_player_.IsRunning()) (void)audio_player_.Start(); } else audio_player_.Stop();
        if (up) { if (!mic_capturer_.IsRunning()) (void)mic_capturer_.Start(&CbOnMicEncoded, this); } else mic_capturer_.Stop();
    }
    static void CbOnMicEncoded(void *u, const uint8_t *o, uint32_t n, uint16_t sm) { if (u) (void)static_cast<OhosAfarMobEngine *>(u)->PushMicOpus(o, n, sm); }
    static void GCbMouseAbs(void *u, float nx, float ny) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s) return;
        (void)s->PushMouseAbs(nx, ny);
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_cursor_moved, new CursorEv{nx, ny});
    }
    static void GCbMouseBtn(void *u, uint8_t b, bool d, float nx, float ny) { if (u) (void)static_cast<OhosAfarMobEngine *>(u)->PushMouseBtn(b, d, nx, ny); }
    static void GCbMouseRelWheel(void *u, int32_t dx, int32_t dy, int32_t wx, int32_t wy) { if (u) (void)static_cast<OhosAfarMobEngine *>(u)->PushMouseRelWheel(dx, dy, wx, wy); }
    static void GCbTouch(void *u, uint8_t c, uint8_t p, float nx, float ny) { if (u) (void)static_cast<OhosAfarMobEngine *>(u)->PushTouch(c, p, nx, ny); }
    static void GCbKeyChord(void *u, const uint16_t *h, uint32_t n) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s || !h || n == 0) return;
        for (uint32_t i = 0; i < n; ++i) (void)s->PushKey(h[i], true);
        for (uint32_t i = n; i > 0; --i) (void)s->PushKey(h[i - 1u], false);
    }
    static void GCbHoldRing(void *u, af_mob_hold_ring_phase_t p, float x, float y, float pr) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s) return;
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_hold_ring, new HoldRingEv{static_cast<int32_t>(p), x, y, pr});
    }
    static void GCbHaptic(void *u, af_mob_haptic_style_t st) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s) return;
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_haptic, new HapticEv{static_cast<int32_t>(st)});
    }

    static void CbOnVideoConfig(void *u, const af_dp_vid_config_t *cfg, uint32_t) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s || !cfg) return;
        const bool is_hevc = (cfg->vps != nullptr && cfg->vps_len > 0);
        std::vector<uint8_t> csd;
        csd.reserve(static_cast<size_t>(cfg->vps_len) + cfg->sps_len + cfg->pps_len + 16u);
        AppendAnnexB(csd, cfg->vps, cfg->vps_len); AppendAnnexB(csd, cfg->sps, cfg->sps_len); AppendAnnexB(csd, cfg->pps, cfg->pps_len);
        if (csd.empty()) return;
        bool upd = false; uint16_t nw = cfg->width, nh = cfg->height;
        {
            std::lock_guard<std::mutex> l(s->dec_mu_);
            if (nw > 0 && nh > 0 && (s->video_width_ != nw || s->video_height_ != nh)) upd = true;
            s->video_is_hevc_ = is_hevc; s->cached_csd_ = std::move(csd);
            if (nw > 0) s->video_width_ = nw; if (nh > 0) s->video_height_ = nh;
            if (s->surface_id_ != 0 && s->video_width_ > 0 && s->video_height_ > 0) {
                if (!s->decoder_.IsReadyFor(s->surface_id_, s->video_width_, s->video_height_, s->video_is_hevc_)) {
                    (void)s->decoder_.Init(s->surface_id_, s->video_width_, s->video_height_, s->video_is_hevc_, s->cached_csd_.data(), s->cached_csd_.size());
                } else {
                    (void)s->decoder_.DecodeAnnexB(s->cached_csd_.data(), s->cached_csd_.size(), 0, AVCODEC_BUFFER_FLAGS_CODEC_DATA);
                }
            }
        }
        if (upd && nw > 0 && nh > 0) { std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_video_size, new VideoSizeEv{nw, nh}); }
    }

    static void CbOnVideoSizeChanged(void *u, uint16_t w, uint16_t h) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s || w == 0 || h == 0) return;
        {
            std::lock_guard<std::mutex> l(s->dec_mu_);
            s->video_width_ = w; s->video_height_ = h;
            if (s->surface_id_ != 0 && !s->cached_csd_.empty() &&
                !s->decoder_.IsReadyFor(s->surface_id_, w, h, s->video_is_hevc_)) {
                (void)s->decoder_.Init(s->surface_id_, w, h, s->video_is_hevc_, s->cached_csd_.data(), s->cached_csd_.size());
            }
        }
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_video_size, new VideoSizeEv{w, h});
    }

    static void CbOnVideoFrame(void *u, uint32_t, uint32_t flags, uint64_t pts, const uint8_t *hvcc, uint32_t len) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s || !hvcc || len == 0) return;
        if ((flags & AF_VFLAG_CONFIG) != 0u) return;
        bool need_idr = false;
        {
            std::lock_guard<std::mutex> l(s->dec_mu_);
            if (s->surface_id_ == 0) return;
            const bool is_key = (flags & AF_VFLAG_KEYFRAME) != 0u;
            if (!s->decoder_.IsRunning()) {
                if (s->video_width_ <= 0 || s->video_height_ <= 0 || s->cached_csd_.empty() ||
                    !s->decoder_.Init(s->surface_id_, s->video_width_, s->video_height_, s->video_is_hevc_, s->cached_csd_.data(), s->cached_csd_.size())) return;
                if (!is_key) { need_idr = true; }
            }
            if (!need_idr) {
                const size_t csd_prefix = (is_key && !s->cached_csd_.empty()) ? s->cached_csd_.size() : 0u;
                const size_t need = csd_prefix + static_cast<size_t>(len) + 64u;
                if (need > kMaxAnnexBFrameBytes) return;
                if (s->annexb_scratch_.size() < need) s->annexb_scratch_.resize(need);
                if (csd_prefix > 0u) std::memcpy(s->annexb_scratch_.data(), s->cached_csd_.data(), csd_prefix);
                uint32_t out_len = 0;
                if (af_mob_hvcc_to_annexb(hvcc, len, s->annexb_scratch_.data() + csd_prefix,
                                          static_cast<uint32_t>(s->annexb_scratch_.size() - csd_prefix), &out_len) != AF_MOB_OK || out_len == 0) return;
                if (!s->decoder_.DecodeAnnexB(s->annexb_scratch_.data(), csd_prefix + out_len, static_cast<int64_t>(pts),
                                              is_key ? AVCODEC_BUFFER_FLAGS_SYNC_FRAME : AVCODEC_BUFFER_FLAGS_NONE) && !s->decoder_.IsRunning()) {
                    need_idr = true;
                }
            }
        }
        if (need_idr) (void)s->ReqIdr();
    }

    static void CbOnAudioOpus(void *u, const af_dp_aud_data_hdr_t *hdr, const uint8_t *opus, uint32_t len, bool is_plc) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s) return;
        bool sil = is_plc || (hdr && (hdr->flags & AF_AUD_FLAG_SILENCE) != 0u);
        s->audio_player_.FeedOpus(opus, len, hdr ? hdr->capture_us : 0u, hdr ? hdr->sample_count : 960u, sil);
    }
    static void CbOnFirstFrame(void *u) {
        CbOnState(u, AF_MOB_ST_STREAMING, 0, "first_frame");
    }
    static void CbOnState(void *u, af_mob_state_et st, int32_t err, const char *r) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s) return;
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_state, new StateEv{static_cast<int32_t>(st), err, r ? r : ""});
    }
    static void CbOnMetrics(void *u, const af_mob_metrics_st *m) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s || !m) return;
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_metrics, new MetricsEv{*m, s->audio_player_.IsRunning(), s->mic_capturer_.IsRunning()});
    }
    static void CbOnSecInput(void *u, bool active) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s) return;
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_sec_input, new SecInputEv{active});
    }
    static void CbOnRelayTx(void *u, uint8_t ch, uint8_t flags, const uint8_t *d, uint16_t len) {
        auto *s = static_cast<OhosAfarMobEngine *>(u); if (!s || !d || len == 0) return;
        std::lock_guard<std::mutex> l(s->tsfn_mu_); DispatchTsfn(s->tsfns_.on_relay_tx, new RelayTxEv{ch, flags, std::vector<uint8_t>(d, d + len)});
    }

    std::mutex sess_mu_; af_mob_session_t *sess_ = nullptr; uint16_t audio_port_ = 0; bool want_audio_down_ = false, want_audio_up_ = false;
    std::mutex audio_mu_; OhosOpusAudioPlayer audio_player_; OhosOpusMicCapturer mic_capturer_;
    std::mutex gesture_mu_; af_mob_gesture_t gesture_{}; bool gesture_inited_ = false;
    std::mutex dec_mu_; OhosVideoDecoderSession decoder_; uint64_t surface_id_ = 0;
    int32_t video_width_ = 0, video_height_ = 0; bool video_is_hevc_ = true;
    std::vector<uint8_t> cached_csd_, annexb_scratch_;
    std::mutex tsfn_mu_; AfarTsfnSet tsfns_;
};

std::mutex g_h264_mu;
OhosVideoDecoderSession g_h264_session;
OhosAfarMobEngine g_afar_engine;

bool ExtractUint8BufferMut(napi_env env, napi_value val, uint8_t **out_ptr, size_t *out_len) {
    bool is_t = false, is_ab = false;
    if (napi_is_typedarray(env, val, &is_t) == napi_ok && is_t) {
        napi_typedarray_type type; size_t len = 0, off = 0; void *data = nullptr; napi_value ab = nullptr;
        if (napi_get_typedarray_info(env, val, &type, &len, &data, &ab, &off) == napi_ok && type == napi_uint8_array && data) {
            *out_ptr = static_cast<uint8_t *>(data); *out_len = len; return true;
        }
    }
    if (napi_is_arraybuffer(env, val, &is_ab) == napi_ok && is_ab) {
        void *data = nullptr; size_t len = 0;
        if (napi_get_arraybuffer_info(env, val, &data, &len) == napi_ok && data) {
            *out_ptr = static_cast<uint8_t *>(data); *out_len = len; return true;
        }
    }
    return false;
}
bool ExtractUint8Buffer(napi_env env, napi_value val, const uint8_t **p, size_t *n) { uint8_t *m = nullptr; if (!ExtractUint8BufferMut(env, val, &m, n)) return false; *p = m; return true; }
bool ExtractString(napi_env env, napi_value val, std::string &out) {
    size_t len = 0; if (napi_get_value_string_utf8(env, val, nullptr, 0, &len) != napi_ok) return false;
    out.assign(len, '\0'); if (len > 0) napi_get_value_string_utf8(env, val, out.data(), len + 1, &len);
    return true;
}
bool ParseSurfaceId(napi_env env, napi_value val, uint64_t *out) {
    std::string s; if (!ExtractString(env, val, s) || s.empty()) return false;
    char *ep = nullptr; uint64_t id = std::strtoull(s.c_str(), &ep, 10);
    if (ep == s.c_str() || id == 0) return false;
    *out = id; return true;
}
bool GetProp(napi_env env, napi_value obj, const char *k, napi_value *out) {
    bool has = false; napi_valuetype t = napi_undefined;
    return napi_has_named_property(env, obj, k, &has) == napi_ok && has &&
           napi_get_named_property(env, obj, k, out) == napi_ok &&
           napi_typeof(env, *out, &t) == napi_ok && t != napi_undefined && t != napi_null;
}
int32_t GetIntProp(napi_env env, napi_value obj, const char *k, int32_t fb) { napi_value v = nullptr; int32_t o = fb; return (GetProp(env, obj, k, &v) && napi_get_value_int32(env, v, &o) == napi_ok) ? o : fb; }
bool GetBoolProp(napi_env env, napi_value obj, const char *k, bool fb) { napi_value v = nullptr; bool o = fb; return (GetProp(env, obj, k, &v) && napi_get_value_bool(env, v, &o) == napi_ok) ? o : fb; }
napi_threadsafe_function CreateTsfn(napi_env env, napi_value obj, const char *k, const char *rn, napi_threadsafe_function_call_js cb) {
    napi_value fn = nullptr, name = nullptr; napi_valuetype t = napi_undefined; napi_threadsafe_function tsfn = nullptr;
    if (!GetProp(env, obj, k, &fn) || napi_typeof(env, fn, &t) != napi_ok || t != napi_function) return nullptr;
    napi_create_string_utf8(env, rn, NAPI_AUTO_LENGTH, &name);
    return napi_create_threadsafe_function(env, fn, nullptr, name, 64, 1, nullptr, nullptr, nullptr, cb, &tsfn) == napi_ok ? tsfn : nullptr;
}
napi_value MakeBool(napi_env env, bool v) { napi_value o = nullptr; napi_get_boolean(env, v, &o); return o; }
napi_value MakeUndef(napi_env env) { napi_value o = nullptr; napi_get_undefined(env, &o); return o; }
napi_value MakeOpResult(napi_env env, bool ok, int32_t code, const char *err) {
    napi_value o = nullptr, vc = nullptr; napi_create_object(env, &o); napi_create_int32(env, code, &vc);
    napi_set_named_property(env, o, "ok", MakeBool(env, ok)); napi_set_named_property(env, o, "code", vc);
    if (err && err[0]) { napi_value ve = nullptr; napi_create_string_utf8(env, err, NAPI_AUTO_LENGTH, &ve); napi_set_named_property(env, o, "error", ve); }
    return o;
}

napi_value NapiInit(napi_env env, napi_callback_info info) {
    size_t argc = 5; napi_value a[5]{}; uint64_t sid = 0; int32_t w = 0, h = 0;
    const uint8_t *sps = nullptr, *pps = nullptr; size_t sn = 0, pn = 0;
    if (napi_get_cb_info(env, info, &argc, a, nullptr, nullptr) != napi_ok || argc < 5 || !ParseSurfaceId(env, a[0], &sid) ||
        napi_get_value_int32(env, a[1], &w) != napi_ok || napi_get_value_int32(env, a[2], &h) != napi_ok ||
        !ExtractUint8Buffer(env, a[3], &sps, &sn) || !ExtractUint8Buffer(env, a[4], &pps, &pn)) return MakeBool(env, false);
    std::vector<uint8_t> csd;
    if (sn > 0 && pn > 0) { AppendAnnexB(csd, sps, sn); AppendAnnexB(csd, pps, pn); }
    std::lock_guard<std::mutex> l(g_h264_mu);
    return MakeBool(env, g_h264_session.Init(sid, w, h, false, csd.empty() ? nullptr : csd.data(), csd.size()));
}
napi_value NapiDecodeFrame(napi_env env, napi_callback_info info) {
    size_t argc = 3; napi_value a[3]{}; const uint8_t *n = nullptr; size_t len = 0; int64_t pts = 0;
    if (napi_get_cb_info(env, info, &argc, a, nullptr, nullptr) != napi_ok || argc < 3 ||
        !ExtractUint8Buffer(env, a[0], &n, &len) || napi_get_value_int64(env, a[1], &pts) != napi_ok) return MakeBool(env, false);
    std::lock_guard<std::mutex> l(g_h264_mu);
    return MakeBool(env, g_h264_session.DecodeAvcNalu(n, len, pts));
}
napi_value NapiFlush(napi_env env, napi_callback_info) { std::lock_guard<std::mutex> l(g_h264_mu); g_h264_session.Flush(); return MakeUndef(env); }
napi_value NapiRelease(napi_env env, napi_callback_info) { std::lock_guard<std::mutex> l(g_h264_mu); g_h264_session.Release(); return MakeUndef(env); }

napi_value NapiAfarBindSurface(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value a[1]{}; uint64_t sid = 0;
    return MakeBool(env, napi_get_cb_info(env, info, &argc, a, nullptr, nullptr) == napi_ok && argc >= 1 && ParseSurfaceId(env, a[0], &sid) && g_afar_engine.BindSurface(sid));
}
napi_value NapiAfarUnbindSurface(napi_env env, napi_callback_info) { g_afar_engine.UnbindSurface(); return MakeUndef(env); }

napi_value NapiAfarOpen(napi_env env, napi_callback_info info) {
    size_t argc = 2; napi_value a[2]{};
    if (napi_get_cb_info(env, info, &argc, a, nullptr, nullptr) != napi_ok || argc < 1) return MakeOpResult(env, false, AF_MOB_ERR_ARG, "AF_MOB_ERR_ARG: missing ticket");
    af_mob_ticket_st ticket{};
    napi_value v_sid = nullptr; std::string sid;
    if (!GetProp(env, a[0], "sessionId", &v_sid) || !ExtractString(env, v_sid, sid) || sid.size() != 16u) return MakeOpResult(env, false, AF_MOB_ERR_ARG, "AF_MOB_ERR_ARG: invalid sessionId");
    std::memcpy(ticket.session_hex, sid.data(), 16u); ticket.session_hex[16] = '\0';

    napi_value v_key = nullptr; uint8_t *kp = nullptr; size_t kl = 0;
    if (!GetProp(env, a[0], "masterKey", &v_key) || !ExtractUint8BufferMut(env, v_key, &kp, &kl) || kl != 32u) return MakeOpResult(env, false, AF_MOB_ERR_ARG, "AF_MOB_ERR_ARG: invalid masterKey");
    std::memcpy(ticket.master_key, kp, 32u);
    struct KeyWipeGuard {
        uint8_t *tp, *jp; size_t tl, jl;
        ~KeyWipeGuard() { if (tp && tl) af_mob_wipe(tp, tl); if (jp && jl) af_mob_wipe(jp, jl); }
    } key_wipe_guard{ticket.master_key, kp, sizeof(ticket.master_key), kl};

    ticket.hybrid_relay = GetBoolProp(env, a[0], "hybridRelay", false);
    std::vector<std::string> hosts; napi_value vh = nullptr; bool is_arr = false;
    if (GetProp(env, a[0], "hostAddrs", &vh) && napi_is_array(env, vh, &is_arr) == napi_ok && is_arr) {
        uint32_t n = 0; napi_get_array_length(env, vh, &n);
        for (uint32_t i = 0; i < std::min<uint32_t>(n, 8u); ++i) {
            napi_value el = nullptr; std::string s;
            if (napi_get_element(env, vh, i, &el) == napi_ok && ExtractString(env, el, s) && !s.empty()) hosts.push_back(std::move(s));
        }
    }
    for (size_t i = 0; i < hosts.size() && i < 8u; ++i) ticket.host_addrs[i] = hosts[i].c_str();
    ticket.host_addr_cnt = static_cast<uint32_t>(hosts.size());
    if (!ticket.hybrid_relay && ticket.host_addr_cnt == 0) return MakeOpResult(env, false, AF_MOB_ERR_ARG, "AF_MOB_ERR_ARG: empty hostAddrs");

    int32_t vp = GetIntProp(env, a[0], "videoPort", 0), ip = GetIntProp(env, a[0], "inputPort", 0), ap = GetIntProp(env, a[0], "audioPort", 0);
    if (vp < 0 || vp > 65535 || ip < 0 || ip > 65535 || ap < 0 || ap > 65535) return MakeOpResult(env, false, AF_MOB_ERR_ARG, "AF_MOB_ERR_ARG: UDP port out of range 0..65535");
    if (!ticket.hybrid_relay && (vp == 0 || ip == 0)) return MakeOpResult(env, false, AF_MOB_ERR_ARG, "AF_MOB_ERR_ARG: invalid UDP ports");
    int32_t iw = GetIntProp(env, a[0], "initWidth", 1920), ih = GetIntProp(env, a[0], "initHeight", 1080), ifps = GetIntProp(env, a[0], "initFps", 60);
    if (iw < 1 || iw > 65535 || ih < 1 || ih > 65535 || ifps < 1 || ifps > 65535) return MakeOpResult(env, false, AF_MOB_ERR_ARG, "AF_MOB_ERR_ARG: init width/height/fps out of range 1..65535");
    ticket.video_port = static_cast<uint16_t>(vp); ticket.input_port = static_cast<uint16_t>(ip); ticket.audio_port = static_cast<uint16_t>(ap);
    ticket.init_width = static_cast<uint16_t>(iw); ticket.init_height = static_cast<uint16_t>(ih); ticket.init_fps = static_cast<uint16_t>(ifps);
    ticket.chroma444 = GetBoolProp(env, a[0], "chroma444", false);
    ticket.audio_down = GetBoolProp(env, a[0], "audioDown", true); ticket.audio_up = GetBoolProp(env, a[0], "audioUp", false);
    int32_t im = GetIntProp(env, a[0], "inputMode", AF_MOB_IN_HUMAN_EXCLUSIVE);
    ticket.input_mode = static_cast<af_mob_input_mode_et>((im >= 0 && im <= 2) ? im : AF_MOB_IN_HUMAN_EXCLUSIVE);
    bool is_mac = GetBoolProp(env, a[0], "isMacHost", true);
    int32_t tm = GetIntProp(env, a[0], "touchMode", is_mac ? 0 : 1);
    if (tm < 0 || tm > 2) tm = 0;

    AfarTsfnSet tsfns{}; napi_valuetype ct = napi_undefined;
    if (argc >= 2 && a[1] && napi_typeof(env, a[1], &ct) == napi_ok && ct == napi_object) {
        tsfns.on_state = CreateTsfn(env, a[1], "onState", "afar_state", CallJsOnState);
        tsfns.on_metrics = CreateTsfn(env, a[1], "onMetrics", "afar_metrics", CallJsOnMetrics);
        tsfns.on_video_size = CreateTsfn(env, a[1], "onVideoSizeChanged", "afar_vsize", CallJsOnVideoSize);
        tsfns.on_sec_input = CreateTsfn(env, a[1], "onSecInput", "afar_sec_in", CallJsOnSecInput);
        tsfns.on_relay_tx = CreateTsfn(env, a[1], "onRelayTx", "afar_relay_tx", CallJsOnRelayTx);
        tsfns.on_hold_ring = CreateTsfn(env, a[1], "onHoldRing", "afar_hold_ring", CallJsOnHoldRing);
        tsfns.on_haptic = CreateTsfn(env, a[1], "onHaptic", "afar_haptic", CallJsOnHaptic);
        tsfns.on_cursor_moved = CreateTsfn(env, a[1], "onCursorMoved", "afar_cursor", CallJsOnCursorMoved);
    }
    int rc = g_afar_engine.Open(ticket, is_mac, static_cast<af_mob_gesture_mode_t>(tm), std::move(tsfns));
    return rc == AF_MOB_OK ? MakeOpResult(env, true, AF_MOB_OK, nullptr) : MakeOpResult(env, false, rc, "af_mob_session_start failed");
}

napi_value NapiAfarClose(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value a[1]{}; std::string r = "user_close";
    if (napi_get_cb_info(env, info, &argc, a, nullptr, nullptr) == napi_ok && argc >= 1) (void)ExtractString(env, a[0], r);
    g_afar_engine.Close(r.c_str()); return MakeUndef(env);
}
napi_value NapiAfarSuspend(napi_env env, napi_callback_info) { return MakeBool(env, g_afar_engine.Suspend()); }
napi_value NapiAfarResume(napi_env env, napi_callback_info) { return MakeBool(env, g_afar_engine.Resume()); }
napi_value NapiAfarReqIdr(napi_env env, napi_callback_info) { return MakeBool(env, g_afar_engine.ReqIdr()); }
napi_value NapiAfarReleaseAll(napi_env env, napi_callback_info) { return MakeBool(env, g_afar_engine.ReleaseAll()); }

napi_value NapiAfarSetInputMode(napi_env env, napi_callback_info info) {
    size_t n = 1; napi_value a[1]{}; int32_t m = 0;
    return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 1 && napi_get_value_int32(env, a[0], &m) == napi_ok && g_afar_engine.SetInputMode(m));
}
napi_value NapiAfarSetAudio(napi_env env, napi_callback_info info) {
    size_t n = 2; napi_value a[2]{}; bool dn = true, up = false;
    return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 2 && napi_get_value_bool(env, a[0], &dn) == napi_ok && napi_get_value_bool(env, a[1], &up) == napi_ok && g_afar_engine.SetAudio(dn, up));
}
napi_value NapiAfarPushMouseAbs(napi_env env, napi_callback_info info) {
    size_t n = 2; napi_value a[2]{}; double x = 0, y = 0;
    return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 2 && napi_get_value_double(env, a[0], &x) == napi_ok && napi_get_value_double(env, a[1], &y) == napi_ok && g_afar_engine.PushMouseAbs(static_cast<float>(x), static_cast<float>(y)));
}
napi_value NapiAfarPushMouseBtn(napi_env env, napi_callback_info info) {
    size_t n = 4; napi_value a[4]{}; int32_t btn = 0; bool d = false; double x = 0, y = 0;
    if (napi_get_cb_info(env, info, &n, a, nullptr, nullptr) != napi_ok || n < 4 || napi_get_value_int32(env, a[0], &btn) != napi_ok ||
        napi_get_value_bool(env, a[1], &d) != napi_ok || napi_get_value_double(env, a[2], &x) != napi_ok || napi_get_value_double(env, a[3], &y) != napi_ok || btn < 0 || btn > 255) return MakeBool(env, false);
    return MakeBool(env, g_afar_engine.PushMouseBtn(static_cast<uint8_t>(btn), d, static_cast<float>(x), static_cast<float>(y)));
}
napi_value NapiAfarPushMouseRelWheel(napi_env env, napi_callback_info info) {
    size_t n = 4; napi_value a[4]{}; int32_t dx = 0, dy = 0, wx = 0, wy = 0;
    return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 4 && napi_get_value_int32(env, a[0], &dx) == napi_ok &&
                         napi_get_value_int32(env, a[1], &dy) == napi_ok && napi_get_value_int32(env, a[2], &wx) == napi_ok && napi_get_value_int32(env, a[3], &wy) == napi_ok &&
                         g_afar_engine.PushMouseRelWheel(dx, dy, wx, wy));
}
napi_value NapiAfarPushKey(napi_env env, napi_callback_info info) {
    size_t n = 2; napi_value a[2]{}; int32_t hid = 0; bool d = false;
    if (napi_get_cb_info(env, info, &n, a, nullptr, nullptr) != napi_ok || n < 2 || napi_get_value_int32(env, a[0], &hid) != napi_ok ||
        napi_get_value_bool(env, a[1], &d) != napi_ok || hid < 0 || hid > 65535) return MakeBool(env, false);
    return MakeBool(env, g_afar_engine.PushKey(static_cast<uint16_t>(hid), d));
}
napi_value NapiAfarPushTouch(napi_env env, napi_callback_info info) {
    size_t n = 4; napi_value a[4]{}; int32_t cid = 0, ph = 0; double x = 0, y = 0;
    if (napi_get_cb_info(env, info, &n, a, nullptr, nullptr) != napi_ok || n < 4 || napi_get_value_int32(env, a[0], &cid) != napi_ok ||
        napi_get_value_int32(env, a[1], &ph) != napi_ok || napi_get_value_double(env, a[2], &x) != napi_ok || napi_get_value_double(env, a[3], &y) != napi_ok ||
        cid < 0 || cid > 9 || ph < 0 || ph > 3) return MakeBool(env, false);
    return MakeBool(env, g_afar_engine.PushTouch(static_cast<uint8_t>(cid), static_cast<uint8_t>(ph), static_cast<float>(x), static_cast<float>(y)));
}
napi_value NapiAfarPushText(napi_env env, napi_callback_info info) { size_t n = 1; napi_value a[1]{}; std::string s; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 1 && ExtractString(env, a[0], s) && g_afar_engine.PushText(s)); }
napi_value NapiAfarPushClipboard(napi_env env, napi_callback_info info) { size_t n = 1; napi_value a[1]{}; std::string s; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 1 && ExtractString(env, a[0], s) && g_afar_engine.PushClipboard(s)); }
napi_value NapiAfarPushMicOpus(napi_env env, napi_callback_info info) {
    size_t n = 2; napi_value a[2]{}; const uint8_t *o = nullptr; size_t len = 0; int32_t sm = 960;
    return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 2 && ExtractUint8Buffer(env, a[0], &o, &len) &&
                         napi_get_value_int32(env, a[1], &sm) == napi_ok && len > 0 && sm >= 120 && sm <= 2880 &&
                         g_afar_engine.PushMicOpus(o, static_cast<uint32_t>(len), static_cast<uint16_t>(sm)));
}
napi_value NapiAfarFeedRelay(napi_env env, napi_callback_info info) {
    size_t n = 2; napi_value a[2]{}; int32_t ch = 0; const uint8_t *b = nullptr; size_t len = 0;
    if (napi_get_cb_info(env, info, &n, a, nullptr, nullptr) != napi_ok || n < 2 || napi_get_value_int32(env, a[0], &ch) != napi_ok ||
        !ExtractUint8Buffer(env, a[1], &b, &len) || ch < static_cast<int32_t>(AF_MOB_RELAY_CH_VIDEO) || ch > static_cast<int32_t>(AF_MOB_RELAY_CH_AUDIO)) return MakeBool(env, false);
    return MakeBool(env, g_afar_engine.FeedRelay(static_cast<uint8_t>(ch), b, len));
}
napi_value NapiAfarGetMetrics(napi_env env, napi_callback_info) {
    af_mob_metrics_st m{}; bool ad = false, au = false;
    if (!g_afar_engine.GetMetrics(&m, &ad, &au)) { napi_value nul = nullptr; napi_get_null(env, &nul); return nul; }
    return CreateMetricsObject(env, m, ad, au);
}

napi_value NapiGestureSetMode(napi_env env, napi_callback_info info) { size_t n = 2; napi_value a[2]{}; int32_t m = 0; double t = 0; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 2 && napi_get_value_int32(env, a[0], &m) == napi_ok && napi_get_value_double(env, a[1], &t) == napi_ok && g_afar_engine.GestureSetMode(m, t)); }
napi_value NapiGestureSetHostOs(napi_env env, napi_callback_info info) { size_t n = 1; napi_value a[1]{}; bool mac = true; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 1 && napi_get_value_bool(env, a[0], &mac) == napi_ok && g_afar_engine.GestureSetHostOs(mac)); }
napi_value NapiGestureSetViewport(napi_env env, napi_callback_info info) { size_t n = 2; napi_value a[2]{}; double w = 0, h = 0; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 2 && napi_get_value_double(env, a[0], &w) == napi_ok && napi_get_value_double(env, a[1], &h) == napi_ok && g_afar_engine.GestureSetViewport(static_cast<float>(w), static_cast<float>(h))); }
napi_value NapiGesturePtr(napi_env env, napi_callback_info info, int k) {
    size_t n = 6; napi_value a[6]{}; int32_t pid = 0; double x = 0, y = 0, nx = 0, ny = 0, t = 0;
    return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 6 && napi_get_value_int32(env, a[0], &pid) == napi_ok &&
                         napi_get_value_double(env, a[1], &x) == napi_ok && napi_get_value_double(env, a[2], &y) == napi_ok &&
                         napi_get_value_double(env, a[3], &nx) == napi_ok && napi_get_value_double(env, a[4], &ny) == napi_ok &&
                         napi_get_value_double(env, a[5], &t) == napi_ok && g_afar_engine.GesturePointer(k, pid, static_cast<float>(x), static_cast<float>(y), static_cast<float>(nx), static_cast<float>(ny), t));
}
napi_value NapiGesturePointerDown(napi_env env, napi_callback_info info) { return NapiGesturePtr(env, info, 0); }
napi_value NapiGesturePointerMove(napi_env env, napi_callback_info info) { return NapiGesturePtr(env, info, 1); }
napi_value NapiGesturePointerUp(napi_env env, napi_callback_info info) { return NapiGesturePtr(env, info, 2); }
napi_value NapiGesturePointerCancel(napi_env env, napi_callback_info info) { size_t n = 2; napi_value a[2]{}; int32_t p = 0; double t = 0; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 2 && napi_get_value_int32(env, a[0], &p) == napi_ok && napi_get_value_double(env, a[1], &t) == napi_ok && g_afar_engine.GestureCancel(p, t, false)); }
napi_value NapiGestureCancelAll(napi_env env, napi_callback_info info) { size_t n = 1; napi_value a[1]{}; double t = 0; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 1 && napi_get_value_double(env, a[0], &t) == napi_ok && g_afar_engine.GestureCancel(0, t, true)); }
napi_value NapiGestureTick(napi_env env, napi_callback_info info) { size_t n = 1; napi_value a[1]{}; double t = 0; return MakeBool(env, napi_get_cb_info(env, info, &n, a, nullptr, nullptr) == napi_ok && n >= 1 && napi_get_value_double(env, a[0], &t) == napi_ok && g_afar_engine.GestureTick(t)); }

napi_value RegisterModule(napi_env env, napi_value exports) {
    napi_property_descriptor d[] = {
        {"init", nullptr, NapiInit, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"decodeFrame", nullptr, NapiDecodeFrame, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"flush", nullptr, NapiFlush, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"release", nullptr, NapiRelease, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarBindSurface", nullptr, NapiAfarBindSurface, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarUnbindSurface", nullptr, NapiAfarUnbindSurface, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarOpen", nullptr, NapiAfarOpen, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarClose", nullptr, NapiAfarClose, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarSuspend", nullptr, NapiAfarSuspend, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarResume", nullptr, NapiAfarResume, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarSetInputMode", nullptr, NapiAfarSetInputMode, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarSetAudio", nullptr, NapiAfarSetAudio, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushMouseAbs", nullptr, NapiAfarPushMouseAbs, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushMouseBtn", nullptr, NapiAfarPushMouseBtn, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushMouseRelWheel", nullptr, NapiAfarPushMouseRelWheel, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushKey", nullptr, NapiAfarPushKey, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushTouch", nullptr, NapiAfarPushTouch, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushText", nullptr, NapiAfarPushText, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushClipboard", nullptr, NapiAfarPushClipboard, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarPushMicOpus", nullptr, NapiAfarPushMicOpus, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarReqIdr", nullptr, NapiAfarReqIdr, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarReleaseAll", nullptr, NapiAfarReleaseAll, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarFeedRelay", nullptr, NapiAfarFeedRelay, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGetMetrics", nullptr, NapiAfarGetMetrics, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGestureSetMode", nullptr, NapiGestureSetMode, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGestureSetHostOs", nullptr, NapiGestureSetHostOs, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGestureSetViewport", nullptr, NapiGestureSetViewport, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGesturePointerDown", nullptr, NapiGesturePointerDown, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGesturePointerMove", nullptr, NapiGesturePointerMove, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGesturePointerUp", nullptr, NapiGesturePointerUp, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGesturePointerCancel", nullptr, NapiGesturePointerCancel, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGestureCancelAll", nullptr, NapiGestureCancelAll, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"afarGestureTick", nullptr, NapiGestureTick, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof(d) / sizeof(d[0]), d);
    return exports;
}

napi_module g_h264_module = {1, 0, nullptr, RegisterModule, "h264_ohos_napi", nullptr, {0}};

}  // namespace

extern "C" __attribute__((constructor)) void RegisterBotFlowH264NapiModule(void) {
    napi_module_register(&g_h264_module);
}
