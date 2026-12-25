// HarmonyOS NEXT AVCodecKit H.264 low-latency hardware decoder N-API bridge.
// Binds Flutter SurfaceTexture (NativeWindow via surfaceId) to OH_VideoDecoder
// (`OH_AVCODEC_MIMETYPE_VIDEO_AVC`) with `OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY=1`
// and renders decoded frames directly to Surface without CPU pixel copies.

#include <napi/native_api.h>
#include <hilog/log.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_averrors.h>
#include <multimedia/player_framework/native_avformat.h>
#include <native_window/external_window.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0xBF01
#define LOG_TAG "BotFlowH264Napi"

namespace {

constexpr int kMaxConsecutiveErrors = 3;
constexpr int kInputWaitTimeoutMs = 50;
constexpr uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};

struct InputSlot {
    uint32_t index = 0;
    OH_AVBuffer *buffer = nullptr;
};

class OhosH264Session {
public:
    OhosH264Session() = default;
    ~OhosH264Session() { Release(); }

    bool Init(uint64_t surface_id, int32_t width, int32_t height,
              const uint8_t *sps, size_t sps_len,
              const uint8_t *pps, size_t pps_len) {
        Release();

        if (width <= 0 || height <= 0 || surface_id == 0) {
            OH_LOG_ERROR(LOG_APP, "Invalid init params: w=%{public}d h=%{public}d", width, height);
            return false;
        }

        if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(surface_id, &window_) != 0 ||
            window_ == nullptr) {
            OH_LOG_ERROR(LOG_APP, "Failed to obtain NativeWindow from surfaceId");
            Release();
            return false;
        }

        decoder_ = OH_VideoDecoder_CreateByMime(OH_AVCODEC_MIMETYPE_VIDEO_AVC);
        if (decoder_ == nullptr) {
            OH_LOG_ERROR(LOG_APP, "OH_VideoDecoder_CreateByMime(AVC) returned null");
            Release();
            return false;
        }

        OH_AVCodecCallback cb{};
        cb.onError = &OhosH264Session::OnCodecError;
        cb.onStreamChanged = &OhosH264Session::OnStreamChanged;
        cb.onNeedInputBuffer = &OhosH264Session::OnNeedInputBuffer;
        cb.onNewOutputBuffer = &OhosH264Session::OnNewOutputBuffer;

        if (OH_VideoDecoder_RegisterCallback(decoder_, cb, this) != AV_ERR_OK) {
            OH_LOG_ERROR(LOG_APP, "OH_VideoDecoder_RegisterCallback failed");
            Release();
            return false;
        }

        OH_AVFormat *fmt = OH_AVFormat_Create();
        if (fmt == nullptr) {
            Release();
            return false;
        }

        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_WIDTH, width);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_HEIGHT, height);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_NV12);
        // Mandatory low-latency interactive remote-desktop decode flag.
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY, 1);

        int32_t cfg_ret = OH_VideoDecoder_Configure(decoder_, fmt);
        OH_AVFormat_Destroy(fmt);
        if (cfg_ret != AV_ERR_OK) {
            OH_LOG_ERROR(LOG_APP, "OH_VideoDecoder_Configure failed: %{public}d", cfg_ret);
            Release();
            return false;
        }

        if (OH_VideoDecoder_SetSurface(decoder_, window_) != AV_ERR_OK) {
            OH_LOG_ERROR(LOG_APP, "OH_VideoDecoder_SetSurface failed");
            Release();
            return false;
        }

        if (OH_VideoDecoder_Prepare(decoder_) != AV_ERR_OK) {
            OH_LOG_ERROR(LOG_APP, "OH_VideoDecoder_Prepare failed");
            Release();
            return false;
        }

        running_.store(true);
        hw_failed_.store(false);
        consecutive_errors_.store(0);

        if (OH_VideoDecoder_Start(decoder_) != AV_ERR_OK) {
            OH_LOG_ERROR(LOG_APP, "OH_VideoDecoder_Start failed");
            Release();
            return false;
        }

        // Prime hardware decoder with Annex-B SPS/PPS codec configuration data.
        if (sps != nullptr && sps_len > 0 && pps != nullptr && pps_len > 0) {
            std::vector<uint8_t> csd;
            AppendAnnexB(csd, sps, sps_len);
            AppendAnnexB(csd, pps, pps_len);
            if (!PushBuffer(csd.data(), csd.size(), 0, AVCODEC_BUFFER_FLAGS_CODEC_DATA)) {
                OH_LOG_ERROR(LOG_APP, "Failed to push initial SPS/PPS codec data");
                Release();
                return false;
            }
        }

        return true;
    }

    bool DecodeFrame(const uint8_t *nalu, size_t len, int64_t pts_us, int64_t /*seq*/) {
        if (!running_.load() || hw_failed_.load() || decoder_ == nullptr) {
            return false;
        }
        if (nalu == nullptr || len == 0) {
            NoteError();
            return false;
        }

        std::vector<uint8_t> framed;
        const uint8_t *payload = nalu;
        size_t payload_len = len;
        if (!HasAnnexBStartCode(nalu, len)) {
            AppendAnnexB(framed, nalu, len);
            payload = framed.data();
            payload_len = framed.size();
        }

        uint32_t flags = AVCODEC_BUFFER_FLAGS_NONE;
        if (IsIdrNalu(payload, payload_len)) {
            flags = AVCODEC_BUFFER_FLAGS_SYNC_FRAME;
        }

        if (!PushBuffer(payload, payload_len, pts_us, flags)) {
            NoteError();
            return false;
        }
        consecutive_errors_.store(0);
        return true;
    }

    void Flush() {
        if (!running_.load() || decoder_ == nullptr) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(queue_mu_);
            input_queue_.clear();
        }
        if (OH_VideoDecoder_Flush(decoder_) == AV_ERR_OK) {
            (void)OH_VideoDecoder_Start(decoder_);
            consecutive_errors_.store(0);
        } else {
            NoteError();
        }
    }

    void Release() {
        running_.store(false);
        {
            std::lock_guard<std::mutex> lock(queue_mu_);
            input_queue_.clear();
        }
        queue_cv_.notify_all();

        if (decoder_ != nullptr) {
            (void)OH_VideoDecoder_Stop(decoder_);
            (void)OH_VideoDecoder_Destroy(decoder_);
            decoder_ = nullptr;
        }
        if (window_ != nullptr) {
            OH_NativeWindow_DestroyNativeWindow(window_);
            window_ = nullptr;
        }
        hw_failed_.store(false);
        consecutive_errors_.store(0);
    }

private:
    static bool HasAnnexBStartCode(const uint8_t *data, size_t len) {
        if (len >= 4 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x01) {
            return true;
        }
        if (len >= 3 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01) {
            return true;
        }
        return false;
    }

    static void AppendAnnexB(std::vector<uint8_t> &dst, const uint8_t *data, size_t len) {
        if (!HasAnnexBStartCode(data, len)) {
            dst.insert(dst.end(), kAnnexBStartCode, kAnnexBStartCode + sizeof(kAnnexBStartCode));
        }
        dst.insert(dst.end(), data, data + len);
    }

    static bool IsIdrNalu(const uint8_t *data, size_t len) {
        size_t off = 0;
        if (len >= 4 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x01) {
            off = 4;
        } else if (len >= 3 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01) {
            off = 3;
        }
        if (off >= len) {
            return false;
        }
        uint8_t nalu_type = data[off] & 0x1F;
        return nalu_type == 5;
    }

    bool PushBuffer(const uint8_t *data, size_t len, int64_t pts_us, uint32_t flags) {
        InputSlot slot{};
        {
            std::unique_lock<std::mutex> lock(queue_mu_);
            bool ready = queue_cv_.wait_for(
                lock, std::chrono::milliseconds(kInputWaitTimeoutMs),
                [this]() { return !input_queue_.empty() || !running_.load() || hw_failed_.load(); });
            if (!ready || !running_.load() || hw_failed_.load() || input_queue_.empty()) {
                return false;
            }
            slot = input_queue_.front();
            input_queue_.pop_front();
        }

        auto requeue_slot = [this, &slot]() {
            if (slot.buffer == nullptr || !running_.load()) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(queue_mu_);
                input_queue_.push_front(slot);
            }
            queue_cv_.notify_one();
        };

        if (slot.buffer == nullptr) {
            return false;
        }
        uint8_t *dst = OH_AVBuffer_GetAddr(slot.buffer);
        int32_t capacity = OH_AVBuffer_GetCapacity(slot.buffer);
        if (dst == nullptr || capacity <= 0 || len > static_cast<size_t>(capacity)) {
            OH_LOG_ERROR(LOG_APP, "Input AVBuffer too small: len=%{public}zu cap=%{public}d",
                         len, capacity);
            requeue_slot();
            return false;
        }

        std::memcpy(dst, data, len);

        OH_AVCodecBufferAttr attr{};
        attr.pts = pts_us;
        attr.size = static_cast<int32_t>(len);
        attr.offset = 0;
        attr.flags = flags;
        if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK) {
            requeue_slot();
            return false;
        }
        return OH_VideoDecoder_PushInputBuffer(decoder_, slot.index) == AV_ERR_OK;
    }

    void NoteError() {
        int errs = consecutive_errors_.fetch_add(1) + 1;
        if (errs >= kMaxConsecutiveErrors) {
            hw_failed_.store(true);
            queue_cv_.notify_all();
        }
    }

    static void OnCodecError(OH_AVCodec * /*codec*/, int32_t error_code, void *user_data) {
        auto *self = static_cast<OhosH264Session *>(user_data);
        OH_LOG_ERROR(LOG_APP, "AVCodec async error: %{public}d", error_code);
        if (self != nullptr) {
            self->NoteError();
        }
    }

    static void OnStreamChanged(OH_AVCodec * /*codec*/, OH_AVFormat * /*format*/, void * /*user_data*/) {
        // SurfaceTexture automatically adapts to output stream geometry changes.
    }

    static void OnNeedInputBuffer(OH_AVCodec * /*codec*/, uint32_t index,
                                  OH_AVBuffer *buffer, void *user_data) {
        auto *self = static_cast<OhosH264Session *>(user_data);
        if (self == nullptr || !self->running_.load()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(self->queue_mu_);
            self->input_queue_.push_back(InputSlot{index, buffer});
        }
        self->queue_cv_.notify_one();
    }

    static void OnNewOutputBuffer(OH_AVCodec *codec, uint32_t index,
                                  OH_AVBuffer * /*buffer*/, void *user_data) {
        auto *self = static_cast<OhosH264Session *>(user_data);
        if (codec == nullptr) {
            return;
        }
        if (self != nullptr && self->running_.load()) {
            (void)OH_VideoDecoder_RenderOutputBuffer(codec, index);
        } else {
            (void)OH_VideoDecoder_FreeOutputBuffer(codec, index);
        }
    }

    OHNativeWindow *window_ = nullptr;
    OH_AVCodec *decoder_ = nullptr;
    std::mutex queue_mu_;
    std::condition_variable queue_cv_;
    std::deque<InputSlot> input_queue_;
    std::atomic<bool> running_{false};
    std::atomic<bool> hw_failed_{false};
    std::atomic<int> consecutive_errors_{0};
};

std::mutex g_session_mu;
OhosH264Session g_session;

bool ExtractUint8Buffer(napi_env env, napi_value val, const uint8_t **out_ptr, size_t *out_len) {
    bool is_typed = false;
    if (napi_is_typedarray(env, val, &is_typed) == napi_ok && is_typed) {
        napi_typedarray_type type;
        size_t len = 0;
        void *data = nullptr;
        napi_value ab = nullptr;
        size_t byte_offset = 0;
        if (napi_get_typedarray_info(env, val, &type, &len, &data, &ab, &byte_offset) == napi_ok &&
            type == napi_uint8_array && data != nullptr) {
            *out_ptr = static_cast<const uint8_t *>(data);
            *out_len = len;
            return true;
        }
    }
    bool is_ab = false;
    if (napi_is_arraybuffer(env, val, &is_ab) == napi_ok && is_ab) {
        void *data = nullptr;
        size_t len = 0;
        if (napi_get_arraybuffer_info(env, val, &data, &len) == napi_ok && data != nullptr) {
            *out_ptr = static_cast<const uint8_t *>(data);
            *out_len = len;
            return true;
        }
    }
    return false;
}

napi_value MakeBool(napi_env env, bool value) {
    napi_value out = nullptr;
    napi_get_boolean(env, value, &out);
    return out;
}

napi_value NapiInit(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {nullptr};
    if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 5) {
        return MakeBool(env, false);
    }

    size_t sid_len = 0;
    if (napi_get_value_string_utf8(env, args[0], nullptr, 0, &sid_len) != napi_ok || sid_len == 0) {
        return MakeBool(env, false);
    }
    std::string sid_str(sid_len, '\0');
    napi_get_value_string_utf8(env, args[0], sid_str.data(), sid_len + 1, &sid_len);
    char *endptr = nullptr;
    uint64_t surface_id = std::strtoull(sid_str.c_str(), &endptr, 10);
    if (endptr == sid_str.c_str() || surface_id == 0) {
        return MakeBool(env, false);
    }

    int32_t width = 0;
    int32_t height = 0;
    if (napi_get_value_int32(env, args[1], &width) != napi_ok ||
        napi_get_value_int32(env, args[2], &height) != napi_ok) {
        return MakeBool(env, false);
    }

    const uint8_t *sps = nullptr;
    size_t sps_len = 0;
    const uint8_t *pps = nullptr;
    size_t pps_len = 0;
    if (!ExtractUint8Buffer(env, args[3], &sps, &sps_len) ||
        !ExtractUint8Buffer(env, args[4], &pps, &pps_len)) {
        return MakeBool(env, false);
    }

    std::lock_guard<std::mutex> lock(g_session_mu);
    bool ok = g_session.Init(surface_id, width, height, sps, sps_len, pps, pps_len);
    return MakeBool(env, ok);
}

napi_value NapiDecodeFrame(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 3) {
        return MakeBool(env, false);
    }

    const uint8_t *nalu = nullptr;
    size_t nalu_len = 0;
    int64_t pts_us = 0;
    int64_t seq = 0;
    if (!ExtractUint8Buffer(env, args[0], &nalu, &nalu_len) ||
        napi_get_value_int64(env, args[1], &pts_us) != napi_ok ||
        napi_get_value_int64(env, args[2], &seq) != napi_ok) {
        return MakeBool(env, false);
    }

    std::lock_guard<std::mutex> lock(g_session_mu);
    bool ok = g_session.DecodeFrame(nalu, nalu_len, pts_us, seq);
    return MakeBool(env, ok);
}

napi_value NapiFlush(napi_env env, napi_callback_info /*info*/) {
    std::lock_guard<std::mutex> lock(g_session_mu);
    g_session.Flush();
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value NapiRelease(napi_env env, napi_callback_info /*info*/) {
    std::lock_guard<std::mutex> lock(g_session_mu);
    g_session.Release();
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value RegisterModule(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"init", nullptr, NapiInit, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"decodeFrame", nullptr, NapiDecodeFrame, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"flush", nullptr, NapiFlush, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"release", nullptr, NapiRelease, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    return exports;
}

napi_module g_h264_module = {
    1,
    0,
    nullptr,
    RegisterModule,
    "h264_ohos_napi",
    nullptr,
    {0},
};

}  // namespace

extern "C" __attribute__((constructor)) void RegisterBotFlowH264NapiModule(void) {
    napi_module_register(&g_h264_module);
}
