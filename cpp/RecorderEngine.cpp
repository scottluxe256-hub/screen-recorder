#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <android/native_window.h>
#include <android/log.h>
#include <thread>
#include <atomic>
#include <memory>
#include <cstring>

// Sertakan unit kompilasi internal dalam satu terjemahan bersih
#include "MediaMuxerPipe.cpp"
#include "GlRenderer.cpp"

#define ENG_TAG "VPU_Engine"
#define ENG_LOGI(...) __android_log_print(ANDROID_LOG_INFO, ENG_TAG, __VA_ARGS__)
#define ENG_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, ENG_TAG, __VA_ARGS__)

namespace {
constexpr int32_t kColorFormatSurface = 0x7F000789;
constexpr int32_t kBitrateModeVBR     = 1;
constexpr int32_t kHevcProfileMain    = 0x01;
constexpr int32_t kHevcMainTierLvl51  = 0x10000;
constexpr int32_t kAacObjectLC        = 2;

class RecorderEngine {
public:
    int prepare(int fd, int canvasW, int canvasH, int gameW, int gameH,
                int fps, int videoBitrate, int sampleRate, int channelCount, int audioBitrate) {
        muxer_ = std::make_unique<MediaMuxerPipe>(fd);
        if (!muxer_->isValid()) {
            return -1;
        }

        // 1. Konfigurasi Hardware VPU H.265 (Unisoc OMX.sprd.h265.encoder)
        videoCodec_ = AMediaCodec_createCodecByName("OMX.sprd.h265.encoder");
        if (!videoCodec_) {
            ENG_LOGI("Fallback ke encoder video/hevc default");
            videoCodec_ = AMediaCodec_createEncoderByType("video/hevc");
        }
        if (!videoCodec_) {
            ENG_LOGE("Gagal membuat encoder video/hevc");
            return -1;
        }

        AMediaFormat* vFmt = AMediaFormat_new();
        AMediaFormat_setString(vFmt, AMEDIAFORMAT_KEY_MIME, "video/hevc");
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_WIDTH, canvasW);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_HEIGHT, canvasH);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_BIT_RATE, videoBitrate);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormatSurface);
        AMediaFormat_setInt32(vFmt, "bitrate-mode", kBitrateModeVBR);
        AMediaFormat_setInt32(vFmt, "profile", kHevcProfileMain);
        AMediaFormat_setInt32(vFmt, "level", kHevcMainTierLvl51);

        media_status_t status = AMediaCodec_configure(
            videoCodec_, vFmt, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(vFmt);

        if (status != AMEDIA_OK) {
            ENG_LOGE("AMediaCodec_configure video gagal: %d", status);
            return -1;
        }

        ANativeWindow* encoderWindow = nullptr;
        status = AMediaCodec_createInputSurface(videoCodec_, &encoderWindow);
        if (status != AMEDIA_OK || !encoderWindow) {
            ENG_LOGE("AMediaCodec_createInputSurface gagal: %d", status);
            return -1;
        }

        // 2. Konfigurasi Encoder Audio AAC-LC (48kHz Stereo)
        audioCodec_ = AMediaCodec_createEncoderByType("audio/mp4a-latm");
        if (!audioCodec_) {
            ENG_LOGE("Gagal membuat encoder audio/mp4a-latm");
            ANativeWindow_release(encoderWindow);
            return -1;
        }

        AMediaFormat* aFmt = AMediaFormat_new();
        AMediaFormat_setString(aFmt, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
        AMediaFormat_setInt32(aFmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, sampleRate);
        AMediaFormat_setInt32(aFmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, channelCount);
        AMediaFormat_setInt32(aFmt, AMEDIAFORMAT_KEY_BIT_RATE, audioBitrate);
        AMediaFormat_setInt32(aFmt, "aac-profile", kAacObjectLC);
        AMediaFormat_setInt32(aFmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 16384);

        status = AMediaCodec_configure(
            audioCodec_, aFmt, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(aFmt);

        if (status != AMEDIA_OK) {
            ENG_LOGE("AMediaCodec_configure audio gagal: %d", status);
            ANativeWindow_release(encoderWindow);
            return -1;
        }

        // 3. Inisialisasi Zero-Copy GL Renderer
        renderer_ = std::make_unique<GlRenderer>();
        int texId = renderer_->init(encoderWindow, canvasW, canvasH, gameW, gameH);
        if (texId < 0) {
            return -1;
        }

        // 4. Jalankan kedua codec dan thread penarik bitstream
        if (AMediaCodec_start(videoCodec_) != AMEDIA_OK ||
            AMediaCodec_start(audioCodec_) != AMEDIA_OK) {
            ENG_LOGE("Gagal start AMediaCodec");
            return -1;
        }

        running_.store(true);
        videoDrainThread_ = std::thread(&RecorderEngine::drainVideoLoop, this);
        audioDrainThread_ = std::thread(&RecorderEngine::drainAudioLoop, this);

        ENG_LOGI("RecorderEngine SIAP (VPU H.265 %d bps VBR + AAC %d bps)",
                 videoBitrate, audioBitrate);
        return texId;
    }

    void attachSurfaceTexture(JNIEnv* env, jobject jSurfaceTexture) {
        if (renderer_) {
            renderer_->attachSurfaceTexture(env, jSurfaceTexture);
        }
    }

    void onFrameAvailable() {
        if (running_.load() && renderer_) {
            renderer_->notifyFrameAvailable();
        }
    }

    void pushAudioPcm(const uint8_t* pcmData, size_t length, int64_t ptsUs) {
        if (!running_.load() || !audioCodec_ || !pcmData || length == 0) return;

        size_t offset = 0;
        while (offset < length && running_.load()) {
            ssize_t idx = AMediaCodec_dequeueInputBuffer(audioCodec_, 10000);
            if (idx < 0) continue;

            size_t bufCap = 0;
            uint8_t* dst = AMediaCodec_getInputBuffer(audioCodec_, static_cast<size_t>(idx), &bufCap);
            if (!dst) continue;

            size_t chunk = (length - offset < bufCap) ? (length - offset) : bufCap;
            std::memcpy(dst, pcmData + offset, chunk);
            AMediaCodec_queueInputBuffer(
                audioCodec_, static_cast<size_t>(idx), 0, chunk,
                static_cast<uint64_t>(ptsUs), 0);
            offset += chunk;
        }
    }

    void stop() {
        if (!running_.exchange(false)) return;
        ENG_LOGI("Menghentikan RecorderEngine...");

        if (videoCodec_) {
            AMediaCodec_signalEndOfInputStream(videoCodec_);
        }

        if (audioCodec_) {
            ssize_t idx = AMediaCodec_dequeueInputBuffer(audioCodec_, 20000);
            if (idx >= 0) {
                AMediaCodec_queueInputBuffer(
                    audioCodec_, static_cast<size_t>(idx), 0, 0, 0,
                    AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            }
        }

        if (videoDrainThread_.joinable()) videoDrainThread_.join();
        if (audioDrainThread_.joinable()) audioDrainThread_.join();

        if (renderer_) {
            renderer_->release();
            renderer_.reset();
        }

        if (videoCodec_) {
            AMediaCodec_stop(videoCodec_);
            AMediaCodec_delete(videoCodec_);
            videoCodec_ = nullptr;
        }

        if (audioCodec_) {
            AMediaCodec_stop(audioCodec_);
            AMediaCodec_delete(audioCodec_);
            audioCodec_ = nullptr;
        }

        if (muxer_) {
            muxer_->stopAndRelease();
            muxer_.reset();
        }

        ENG_LOGI("RecorderEngine berhenti bersih dan file MP4 tersimpan");
    }

private:
    void drainVideoLoop() {
        AMediaCodecBufferInfo info{};
        while (true) {
            ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(videoCodec_, &info, 10000);
            if (outIdx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                if (!running_.load()) break;
                continue;
            } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* fmt = AMediaCodec_getOutputFormat(videoCodec_);
                muxer_->registerVideoTrack(fmt);
                AMediaFormat_delete(fmt);
            } else if (outIdx >= 0) {
                size_t bufSize = 0;
                uint8_t* data = AMediaCodec_getOutputBuffer(
                    videoCodec_, static_cast<size_t>(outIdx), &bufSize);
                if (data && info.size > 0) {
                    muxer_->writeVideoSample(
                        data + info.offset,
                        static_cast<size_t>(info.size),
                        info.presentationTimeUs,
                        info.flags);
                }
                bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
                AMediaCodec_releaseOutputBuffer(videoCodec_, static_cast<size_t>(outIdx), false);
                if (eos) break;
            }
        }
    }

    void drainAudioLoop() {
        AMediaCodecBufferInfo info{};
        while (true) {
            ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(audioCodec_, &info, 10000);
            if (outIdx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                if (!running_.load()) break;
                continue;
            } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* fmt = AMediaCodec_getOutputFormat(audioCodec_);
                muxer_->registerAudioTrack(fmt);
                AMediaFormat_delete(fmt);
            } else if (outIdx >= 0) {
                size_t bufSize = 0;
                uint8_t* data = AMediaCodec_getOutputBuffer(
                    audioCodec_, static_cast<size_t>(outIdx), &bufSize);
                if (data && info.size > 0) {
                    muxer_->writeAudioSample(
                        data + info.offset,
                        static_cast<size_t>(info.size),
                        info.presentationTimeUs,
                        info.flags);
                }
                bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
                AMediaCodec_releaseOutputBuffer(audioCodec_, static_cast<size_t>(outIdx), false);
                if (eos) break;
            }
        }
    }

    std::unique_ptr<MediaMuxerPipe> muxer_;
    std::unique_ptr<GlRenderer> renderer_;
    AMediaCodec* videoCodec_ = nullptr;
    AMediaCodec* audioCodec_ = nullptr;

    std::thread videoDrainThread_;
    std::thread audioDrainThread_;
    std::atomic<bool> running_{false};
};

std::unique_ptr<RecorderEngine> gEngine;
} // namespace

extern "C" {

JNIEXPORT jint JNICALL
Java_com_ishaq_recorder_NativeBridge_nativePrepare(
        JNIEnv* env, jclass clazz,
        jint fd, jint canvasW, jint canvasH, jint gameW, jint gameH,
        jint fps, jint videoBitrate, jint sampleRate, jint channelCount, jint audioBitrate) {
    (void)env;
    (void)clazz;
    if (gEngine) {
        gEngine->stop();
        gEngine.reset();
    }
    gEngine = std::make_unique<RecorderEngine>();
    int texId = gEngine->prepare(fd, canvasW, canvasH, gameW, gameH,
                                 fps, videoBitrate, sampleRate, channelCount, audioBitrate);
    if (texId < 0) {
        gEngine.reset();
    }
    return texId;
}

JNIEXPORT void JNICALL
Java_com_ishaq_recorder_NativeBridge_nativeAttachSurfaceTexture(
        JNIEnv* env, jclass clazz, jobject surfaceTexture) {
    (void)clazz;
    if (gEngine) {
        gEngine->attachSurfaceTexture(env, surfaceTexture);
    }
}

JNIEXPORT void JNICALL
Java_com_ishaq_recorder_NativeBridge_nativeOnFrameAvailable(
        JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    if (gEngine) {
        gEngine->onFrameAvailable();
    }
}

JNIEXPORT void JNICALL
Java_com_ishaq_recorder_NativeBridge_nativePushAudio(
        JNIEnv* env, jclass clazz, jobject directBuffer, jint length, jlong ptsUs) {
    (void)clazz;
    if (!gEngine || !directBuffer || length <= 0) return;
    auto* ptr = static_cast<uint8_t*>(env->GetDirectBufferAddress(directBuffer));
    if (ptr) {
        gEngine->pushAudioPcm(ptr, static_cast<size_t>(length), ptsUs);
    }
}

JNIEXPORT void JNICALL
Java_com_ishaq_recorder_NativeBridge_nativeStop(
        JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    if (gEngine) {
        gEngine->stop();
        gEngine.reset();
    }
}

} // extern "C"
