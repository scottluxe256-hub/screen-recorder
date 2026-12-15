#include <media/NdkMediaMuxer.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaCodec.h>
#include <android/log.h>
#include <unistd.h>
#include <mutex>
#include <condition_variable>
#include <algorithm>
#include <cstdint>

#define LOG_TAG "VPU_Muxer"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

class MediaMuxerPipe {
public:
    MediaMuxerPipe(int fd, int orientationDegrees)
        : outputFd_(fd) {
        muxer_ = AMediaMuxer_new(outputFd_, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        if (!muxer_) {
            LOGE("Gagal membuat AMediaMuxer dari fd=%d", outputFd_);
            return;
        }
        if (orientationDegrees != 0) {
            AMediaMuxer_setOrientationHint(muxer_, orientationDegrees);
        }
    }

    ~MediaMuxerPipe() {
        stopAndRelease();
    }

    bool isValid() const {
        return muxer_ != nullptr;
    }

    void registerVideoTrack(AMediaFormat* format) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!muxer_ || videoTrackIdx_ >= 0) return;

        videoTrackIdx_ = AMediaMuxer_addTrack(muxer_, format);
        LOGI("Video track terdaftar: idx=%zd", videoTrackIdx_);
        tryStartLocked();
    }

    void registerAudioTrack(AMediaFormat* format) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!muxer_ || audioTrackIdx_ >= 0) return;

        hasAudio_ = true;
        audioTrackIdx_ = AMediaMuxer_addTrack(muxer_, format);
        LOGI("Audio track FDK-AAC terdaftar: idx=%zd", audioTrackIdx_);
        tryStartLocked();
    }

    void disableAudioTrack() {
        std::lock_guard<std::mutex> lock(stateMutex_);
        hasAudio_ = false;
        tryStartLocked();
    }

    void writeVideoSample(const uint8_t* data, size_t size, int64_t rawPtsUs, uint32_t flags) {
        if (size == 0 || (flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) return;
        if (!waitUntilStarted()) return;

        int64_t normPts = normalizeVideoPts(rawPtsUs);
        AMediaCodecBufferInfo info{};
        info.offset = 0;
        info.size = static_cast<int32_t>(size);
        info.presentationTimeUs = normPts;
        info.flags = flags;

        std::lock_guard<std::mutex> writeLock(writeMutex_);
        if (started_ && !aborted_ && videoTrackIdx_ >= 0) {
            AMediaMuxer_writeSampleData(muxer_, static_cast<size_t>(videoTrackIdx_), data, &info);
        }
    }

    void writeAudioSample(const uint8_t* data, size_t size, int64_t rawPtsUs, uint32_t flags) {
        if (!hasAudio_ || size == 0 || (flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) return;
        if (!waitUntilStarted()) return;

        int64_t normPts = normalizeAudioPts(rawPtsUs);
        AMediaCodecBufferInfo info{};
        info.offset = 0;
        info.size = static_cast<int32_t>(size);
        info.presentationTimeUs = normPts;
        info.flags = flags;

        std::lock_guard<std::mutex> writeLock(writeMutex_);
        if (started_ && !aborted_ && audioTrackIdx_ >= 0) {
            AMediaMuxer_writeSampleData(muxer_, static_cast<size_t>(audioTrackIdx_), data, &info);
        }
    }

    void stopAndRelease() {
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            aborted_ = true;
            startCv_.notify_all();
        }

        std::lock_guard<std::mutex> writeLock(writeMutex_);
        if (muxer_) {
            if (started_) {
                media_status_t status = AMediaMuxer_stop(muxer_);
                LOGI("AMediaMuxer_stop status=%d", status);
                started_ = false;
            }
            AMediaMuxer_delete(muxer_);
            muxer_ = nullptr;
        }
        if (outputFd_ >= 0) {
            close(outputFd_);
            outputFd_ = -1;
        }
    }

private:
    void tryStartLocked() {
        bool audioReady = !hasAudio_ || (audioTrackIdx_ >= 0);
        if (videoTrackIdx_ >= 0 && audioReady && !started_ && !aborted_) {
            media_status_t status = AMediaMuxer_start(muxer_);
            if (status == AMEDIA_OK) {
                started_ = true;
                LOGI("AMediaMuxer STARTED (CFR Video + Audio)");
                startCv_.notify_all();
            } else {
                LOGE("AMediaMuxer_start gagal: %d", status);
            }
        }
    }

    bool waitUntilStarted() {
        std::unique_lock<std::mutex> lock(stateMutex_);
        startCv_.wait(lock, [this]() { return started_ || aborted_; });
        return started_ && !aborted_;
    }

    int64_t normalizeVideoPts(int64_t rawPtsUs) {
        std::lock_guard<std::mutex> lock(ptsMutex_);
        if (basePtsUs_ < 0) {
            basePtsUs_ = rawPtsUs;
        }
        int64_t pts = std::max<int64_t>(0, rawPtsUs - basePtsUs_);
        if (pts <= lastVideoPtsUs_) {
            pts = lastVideoPtsUs_ + 16667;
        }
        lastVideoPtsUs_ = pts;
        return pts;
    }

    int64_t normalizeAudioPts(int64_t rawPtsUs) {
        std::lock_guard<std::mutex> lock(ptsMutex_);
        if (basePtsUs_ < 0) {
            basePtsUs_ = rawPtsUs;
        }
        int64_t pts = std::max<int64_t>(0, rawPtsUs - basePtsUs_);
        if (pts <= lastAudioPtsUs_) {
            pts = lastAudioPtsUs_ + 1;
        }
        lastAudioPtsUs_ = pts;
        return pts;
    }

    int outputFd_ = -1;
    bool hasAudio_ = true;
    AMediaMuxer* muxer_ = nullptr;
    ssize_t videoTrackIdx_ = -1;
    ssize_t audioTrackIdx_ = -1;

    std::mutex stateMutex_;
    std::mutex writeMutex_;
    std::mutex ptsMutex_;
    std::condition_variable startCv_;

    bool started_ = false;
    bool aborted_ = false;
    int64_t basePtsUs_ = -1;
    int64_t lastVideoPtsUs_ = -1;
    int64_t lastAudioPtsUs_ = -1;
};
