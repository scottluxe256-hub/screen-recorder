#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <android/native_window.h>
#include <android/log.h>
#include <sys/resource.h>
#include <thread>
#include <atomic>
#include <memory>
#include <vector>
#include <mutex>
#include <cstring>

#include "aacenc_lib.h"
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

class RecorderEngine {
public:
    int prepareVideo(int fd, int encW, int encH, int orientationDegrees, bool rotate90,
                     int fps, int videoBitrate) {
        muxer_ = std::make_unique<MediaMuxerPipe>(fd, orientationDegrees);
        if (!muxer_->isValid()) {
            return -1;
        }

        videoCodec_ = AMediaCodec_createCodecByName("OMX.sprd.h265.encoder");
        if (!videoCodec_) {
            videoCodec_ = AMediaCodec_createEncoderByType("video/hevc");
        }
        if (!videoCodec_) {
            ENG_LOGE("Gagal membuat encoder video/hevc");
            return -1;
        }

        AMediaFormat* vFmt = AMediaFormat_new();
        AMediaFormat_setString(vFmt, AMEDIAFORMAT_KEY_MIME, "video/hevc");
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_WIDTH, encW);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_HEIGHT, encH);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_BIT_RATE, videoBitrate);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
        AMediaFormat_setInt32(vFmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormatSurface);
        AMediaFormat_setInt32(vFmt, "bitrate-mode", kBitrateModeVBR);
        AMediaFormat_setInt32(vFmt, "profile", kHevcProfileMain);
        AMediaFormat_setInt32(vFmt, "level", kHevcMainTierLvl51);
        AMediaFormat_setInt32(vFmt, "operating-rate", fps);
        AMediaFormat_setInt32(vFmt, "priority", 0);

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

        renderer_ = std::make_unique<GlRenderer>();
        int texId = renderer_->init(encoderWindow, encW, encH, rotate90, fps);
        if (texId < 0) {
            return -1;
        }

        if (AMediaCodec_start(videoCodec_) != AMEDIA_OK) {
            ENG_LOGE("Gagal start videoCodec");
            return -1;
        }

        running_.store(true);
        videoDrainThread_ = std::thread(&RecorderEngine::drainVideoLoop, this);
        return texId;
    }

    bool configureAudio(bool enable, int sampleRate, int channelCount, int audioBitrate) {
        std::lock_guard<std::mutex> lock(aacMutex_);
        if (!muxer_) return false;

        if (!enable) {
            hasAudio_ = false;
            muxer_->disableAudioTrack();
            return true;
        }

        if (aacEncOpen(&aacEnc_, 0, static_cast<UINT>(channelCount)) != AACENC_OK) {
            ENG_LOGE("aacEncOpen gagal");
            hasAudio_ = false;
            muxer_->disableAudioTrack();
            return false;
        }

        CHANNEL_MODE chMode = (channelCount == 1) ? MODE_1 : MODE_2;
        bool ok = true;
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_AOT, 2) == AACENC_OK); // AAC-LC
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_SAMPLERATE, static_cast<UINT>(sampleRate)) == AACENC_OK);
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_CHANNELMODE, chMode) == AACENC_OK);
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_CHANNELORDER, 1) == AACENC_OK);
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_BITRATEMODE, 0) == AACENC_OK);
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_BITRATE, static_cast<UINT>(audioBitrate)) == AACENC_OK);
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_TRANSMUX, TT_MP4_RAW) == AACENC_OK);
        ok &= (aacEncoder_SetParam(aacEnc_, AACENC_AFTERBURNER, 1) == AACENC_OK);

        if (!ok || aacEncEncode(aacEnc_, nullptr, nullptr, nullptr, nullptr) != AACENC_OK) {
            ENG_LOGE("Konfigurasi FDK-AAC gagal");
            aacEncClose(&aacEnc_);
            aacEnc_ = nullptr;
            hasAudio_ = false;
            muxer_->disableAudioTrack();
            return false;
        }

        AACENC_InfoStruct encInfo{};
        if (aacEncInfo(aacEnc_, &encInfo) != AACENC_OK) {
            ENG_LOGE("aacEncInfo gagal");
            aacEncClose(&aacEnc_);
            aacEnc_ = nullptr;
            hasAudio_ = false;
            muxer_->disableAudioTrack();
            return false;
        }

        sampleRate_ = sampleRate;
        channelCount_ = channelCount;
        aacFrameLength_ = static_cast<int>(encInfo.frameLength);
        aacOutBuf_.resize(std::max<size_t>(encInfo.maxOutBufBytes, 8192));
        pcmAccumulator_.clear();
        firstAudioPtsUs_ = -1;
        totalEncodedSamples_ = 0;

        AMediaFormat* aFmt = AMediaFormat_new();
        AMediaFormat_setString(aFmt, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
        AMediaFormat_setInt32(aFmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, sampleRate);
        AMediaFormat_setInt32(aFmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, channelCount);
        AMediaFormat_setInt32(aFmt, AMEDIAFORMAT_KEY_BIT_RATE, audioBitrate);
        AMediaFormat_setInt32(aFmt, "aac-profile", 2);
        AMediaFormat_setBuffer(aFmt, "csd-0", encInfo.confBuf, encInfo.confSize);

        muxer_->registerAudioTrack(aFmt);
        AMediaFormat_delete(aFmt);

        hasAudio_ = true;
        ENG_LOGI("FDK-AAC LC aktif: %d Hz, %d ch, %d bps", sampleRate, channelCount, audioBitrate);
        return true;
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

    void pushAudioPcm(const uint8_t* pcmData, size_t lengthBytes, int64_t ptsUs) {
        if (!running_.load() || !pcmData || lengthBytes < 2) return;

        std::lock_guard<std::mutex> lock(aacMutex_);
        if (!hasAudio_ || !aacEnc_) return;

        if (firstAudioPtsUs_ < 0) {
            firstAudioPtsUs_ = ptsUs;
        }

        const size_t numNewSamples = lengthBytes / sizeof(int16_t);
        const auto* samples = reinterpret_cast<const int16_t*>(pcmData);
        pcmAccumulator_.insert(pcmAccumulator_.end(), samples, samples + numNewSamples);

        const size_t samplesPerFrame =
            static_cast<size_t>(aacFrameLength_) * static_cast<size_t>(channelCount_);

        size_t readOffset = 0;
        while (pcmAccumulator_.size() - readOffset >= samplesPerFrame) {
            void* inBuffer[] = { pcmAccumulator_.data() + readOffset };
            INT inBufferIds[] = { IN_AUDIO_DATA };
            INT inBufferSize[] = { static_cast<INT>(samplesPerFrame * sizeof(int16_t)) };
            INT inBufferElSize[] = { sizeof(int16_t) };

            AACENC_BufDesc inBufDesc{};
            inBufDesc.numBufs = 1;
            inBufDesc.bufs = inBuffer;
            inBufDesc.bufferIdentifiers = inBufferIds;
            inBufDesc.bufSizes = inBufferSize;
            inBufDesc.bufElSizes = inBufferElSize;

            void* outBuffer[] = { aacOutBuf_.data() };
            INT outBufferIds[] = { OUT_BITSTREAM_DATA };
            INT outBufferSize[] = { static_cast<INT>(aacOutBuf_.size()) };
            INT outBufferElSize[] = { sizeof(UCHAR) };

            AACENC_BufDesc outBufDesc{};
            outBufDesc.numBufs = 1;
            outBufDesc.bufs = outBuffer;
            outBufDesc.bufferIdentifiers = outBufferIds;
            outBufDesc.bufSizes = outBufferSize;
            outBufDesc.bufElSizes = outBufferElSize;

            AACENC_InArgs inArgs{};
            inArgs.numInSamples = static_cast<INT>(samplesPerFrame);
            inArgs.numAncBytes = 0;

            AACENC_OutArgs outArgs{};
            AACENC_ERROR err = aacEncEncode(aacEnc_, &inBufDesc, &outBufDesc, &inArgs, &outArgs);
            if (err == AACENC_OK && outArgs.numOutBytes > 0 && muxer_) {
                int64_t framePtsUs =
                    firstAudioPtsUs_ + (totalEncodedSamples_ * 1000000LL) / sampleRate_;
                muxer_->writeAudioSample(
                    aacOutBuf_.data(),
                    static_cast<size_t>(outArgs.numOutBytes),
                    framePtsUs,
                    0
                );
            }

            totalEncodedSamples_ += aacFrameLength_;
            readOffset += samplesPerFrame;
        }

        if (readOffset > 0) {
            pcmAccumulator_.erase(pcmAccumulator_.begin(),
                                  pcmAccumulator_.begin() + static_cast<ptrdiff_t>(readOffset));
        }
    }

    void stop() {
        if (!running_.exchange(false)) return;

        if (videoCodec_) {
            AMediaCodec_signalEndOfInputStream(videoCodec_);
        }

        if (videoDrainThread_.joinable()) {
            videoDrainThread_.join();
        }

        {
            std::lock_guard<std::mutex> lock(aacMutex_);
            if (aacEnc_) {
                AACENC_InArgs inArgs{};
                inArgs.numInSamples = -1;
                AACENC_OutArgs outArgs{};

                void* outBuffer[] = { aacOutBuf_.data() };
                INT outBufferIds[] = { OUT_BITSTREAM_DATA };
                INT outBufferSize[] = { static_cast<INT>(aacOutBuf_.size()) };
                INT outBufferElSize[] = { sizeof(UCHAR) };

                AACENC_BufDesc outBufDesc{};
                outBufDesc.numBufs = 1;
                outBufDesc.bufs = outBuffer;
                outBufDesc.bufferIdentifiers = outBufferIds;
                outBufDesc.bufSizes = outBufferSize;
                outBufDesc.bufElSizes = outBufferElSize;

                while (aacEncEncode(aacEnc_, nullptr, &outBufDesc, &inArgs, &outArgs) == AACENC_OK) {
                    if (outArgs.numOutBytes > 0 && muxer_) {
                        int64_t framePtsUs =
                            firstAudioPtsUs_ + (totalEncodedSamples_ * 1000000LL) / sampleRate_;
                        muxer_->writeAudioSample(
                            aacOutBuf_.data(),
                            static_cast<size_t>(outArgs.numOutBytes),
                            framePtsUs,
                            0
                        );
                        totalEncodedSamples_ += aacFrameLength_;
                    } else {
                        break;
                    }
                }
                aacEncClose(&aacEnc_);
                aacEnc_ = nullptr;
            }
            hasAudio_ = false;
        }

        if (renderer_) {
            renderer_->release();
            renderer_.reset();
        }

        if (videoCodec_) {
            AMediaCodec_stop(videoCodec_);
            AMediaCodec_delete(videoCodec_);
            videoCodec_ = nullptr;
        }

        if (muxer_) {
            muxer_->stopAndRelease();
            muxer_.reset();
        }
    }

private:
    void drainVideoLoop() {
        setpriority(PRIO_PROCESS, 0, -8);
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

    std::unique_ptr<MediaMuxerPipe> muxer_;
    std::unique_ptr<GlRenderer> renderer_;
    AMediaCodec* videoCodec_ = nullptr;

    std::mutex aacMutex_;
    HANDLE_AACENCODER aacEnc_ = nullptr;
    bool hasAudio_ = false;
    int sampleRate_ = 48000;
    int channelCount_ = 2;
    int aacFrameLength_ = 1024;
    int64_t firstAudioPtsUs_ = -1;
    int64_t totalEncodedSamples_ = 0;
    std::vector<int16_t> pcmAccumulator_;
    std::vector<UCHAR> aacOutBuf_;

    std::thread videoDrainThread_;
    std::atomic<bool> running_{false};
};

std::unique_ptr<RecorderEngine> gEngine;
} // namespace

extern "C" {

JNIEXPORT jint JNICALL
Java_com_ishaq_recorder_NativeBridge_nativePrepareVideo(
        JNIEnv* env, jclass clazz,
        jint fd, jint encW, jint encH, jint orientationDegrees, jboolean rotate90,
        jint fps, jint videoBitrate) {
    (void)env;
    (void)clazz;
    if (gEngine) {
        gEngine->stop();
        gEngine.reset();
    }
    gEngine = std::make_unique<RecorderEngine>();
    int texId = gEngine->prepareVideo(
        fd, encW, encH, orientationDegrees, rotate90 == JNI_TRUE, fps, videoBitrate);
    if (texId < 0) {
        gEngine.reset();
    }
    return texId;
}

JNIEXPORT jboolean JNICALL
Java_com_ishaq_recorder_NativeBridge_nativeConfigureAudio(
        JNIEnv* env, jclass clazz,
        jboolean enable, jint sampleRate, jint channelCount, jint audioBitrate) {
    (void)env;
    (void)clazz;
    if (!gEngine) return JNI_FALSE;
    return gEngine->configureAudio(enable == JNI_TRUE, sampleRate, channelCount, audioBitrate)
               ? JNI_TRUE : JNI_FALSE;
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
