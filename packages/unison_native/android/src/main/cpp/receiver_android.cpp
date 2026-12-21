#include "unison/receiver.h"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <jni.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <time.h>

// 临时：真机验证停流与恢复时序，验证后删除
#define UNISON_TRACE(...) __android_log_print(ANDROID_LOG_INFO, "UnisonOutput", __VA_ARGS__)

namespace {
// 开流初期等待系统提供实测时间戳的最长时间；期间输出静音而不按推算位置渲染，避免高延迟输出开流爆音。
constexpr int64_t kTimestampWaitUs = 1'000'000;

class AndroidReceiver {
public:
    unison::Receiver receiver;

    bool start(const std::string& host) {
        std::lock_guard<std::mutex> lock(lifecycle);
        if (active.load()) { if (host == sourceHost) return true; stopLocked(); }
        sourceHost = host;
        if (!receiver.start(host)) return false;
        rebuild.store(false);
        haveMeasuredLatency.store(false);
        active.store(true);
        if (!openStream()) {
            active.store(false);
            receiver.stop();
            return false;
        }
        // 输出流的生命周期操作只在此线程进行。
        manager = std::thread([this] {
            while (active.load()) {
                if (rebuild.exchange(false)) closeStream();
                const bool failed = !stream && !openStream();
                if (stream) manage();
                std::unique_lock<std::mutex> guard(waitMutex);
                wake.wait_for(guard, std::chrono::milliseconds(failed ? 500 : 10), [this] {
                    return !active.load() || rebuild.load();
                });
            }
            closeStream();
        });
        return true;
    }

    void stop() {
        std::lock_guard<std::mutex> lock(lifecycle);
        stopLocked();
    }

    void routeChanged() {
        rebuild.store(true);
        wake.notify_all();
    }

    std::string stats() {
        bool open = outputOpen.load();
        int sharing = outputSharing.load(), performance = outputPerformance.load(), usage = outputUsage.load();
        std::string sharingName = sharing == AAUDIO_SHARING_MODE_SHARED ? "SHARED" :
            sharing == AAUDIO_SHARING_MODE_EXCLUSIVE ? "EXCLUSIVE" : std::to_string(sharing);
        std::string performanceName = performance == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? "LOW_LATENCY" :
            performance == AAUDIO_PERFORMANCE_MODE_NONE ? "NONE" :
            performance == AAUDIO_PERFORMANCE_MODE_POWER_SAVING ? "POWER_SAVING" : std::to_string(performance);
        std::string usageName = usage == AAUDIO_USAGE_ASSISTANT ? "ASSISTANT" :
            usage == AAUDIO_USAGE_MEDIA ? "MEDIA" : std::to_string(usage);
        std::string json = receiver.statsJson();
        json.pop_back();
        return json + ",\"outputOpen\":" + (open ? "true" : "false") +
            ",\"outputRate\":" + std::to_string(outputRate.load()) +
            ",\"outputDeviceId\":" + std::to_string(outputDeviceId.load()) +
            ",\"outputFramesWritten\":" + std::to_string(outputFramesWritten.load()) +
            ",\"outputSharingMode\":\"" + (open ? sharingName : "-") + "\"" +
            ",\"outputPerformanceMode\":\"" + (open ? performanceName : "-") + "\"" +
            ",\"outputUsage\":\"" + (open ? usageName : "-") + "\"}";
    }

private:
    // 每轮输出用一条新流：空闲时备好一条已打开、未启动的流，核心需要输出时启动；不再需要时停流，让系统输出
    // （如蓝牙 A2DP）挂起，停稳后关掉并备好下一条。同一条流停后再启动时，系统按旧位置累计的时间戳帧位置
    // 会多算停流时缓冲里的帧，之后的时间戳要么被拒、要么偏早，所以不复用。迟滞由核心负责。
    // 这一轮还没有实测输出延迟时不停，否则音源无法为这台设备排程，下一轮也只能静音等待。过渡状态中不发命令。
    void manage() {
        aaudio_stream_state_t state = AAUDIO_STREAM_STATE_UNINITIALIZED;
        // 未启动或停流期间没有回调，系统断开流时不会触发 error 回调，这里发现后重建；查询出错同样说明流已不可用。
        if (AAudioStream_waitForStateChange(stream, AAUDIO_STREAM_STATE_UNKNOWN, &state, 0) != AAUDIO_OK ||
            state == AAUDIO_STREAM_STATE_DISCONNECTED) {
            closeStream();
            return;
        }
        updateXruns();
        const bool needed = receiver.needsOutput();
        if (needed && !traceNeeded) UNISON_TRACE("need t=%lld", static_cast<long long>(unison::monotonicUs()));  // 临时
        traceNeeded = needed;  // 临时
        if (state == AAUDIO_STREAM_STATE_OPEN) {
            if (needed) startRun();
            return;
        }
        if (state == AAUDIO_STREAM_STATE_STOPPED) {
            closeStream();
            return;
        }
        if (state != AAUDIO_STREAM_STATE_STARTED) return;
        // 启动后出声设备与本轮开始时不同：放弃已测延迟，换新流冷启动
        if (verifyDevice) {
            UNISON_TRACE("started t=%lld", static_cast<long long>(unison::monotonicUs()));  // 临时
            verifyDevice = false;
            if (AAudioStream_getDeviceId(stream) != runDeviceId) {
                haveMeasuredLatency.store(false);
                closeStream();
                return;
            }
        }
        int64_t frame = 0, timeNs = 0;
        auto result = AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &frame, &timeNs);
        {
            std::lock_guard<std::mutex> guard(timestampMutex);
            // 新流真正发声前的时间戳停在第 0 帧、时刻约为当下，不是实测
            stampValid = result == AAUDIO_OK && frame > 0;
            stampFrame = frame;
            stampTimeNs = timeNs;
            if (stampValid && traceStampRun != run) {  // 临时
                traceStampRun = run;
                UNISON_TRACE("timestamp t=%lld run=%llu stampUs=%lld frame=%lld", static_cast<long long>(unison::monotonicUs()),
                    static_cast<unsigned long long>(run), static_cast<long long>(timeNs / 1000), static_cast<long long>(frame));
            }
        }
        updateOutputStats();
        if (!needed && haveMeasuredLatency.load()) {
            UNISON_TRACE("stop t=%lld", static_cast<long long>(unison::monotonicUs()));  // 临时
            if (AAudioStream_requestStop(stream) != AAUDIO_OK) closeStream();
        }
    }

    // 启动备好的流，开始一轮输出。同一出声设备此前测过输出延迟时，本轮从首次回调起按该延迟推算发声时刻，
    // 不再静音等待，见到本轮实测时间戳后改用实测；否则清空已测延迟，静音等待实测时间戳。
    void startRun() {
        runDeviceId = AAudioStream_getDeviceId(stream);
        const bool warm = haveMeasuredLatency.load() && runDeviceId == latencyDeviceId;
        if (!warm) {
            haveMeasuredLatency.store(false);
            latencyDeviceId = runDeviceId;
        }
        {
            std::lock_guard<std::mutex> lock(timestampMutex);
            stampValid = false;
            ++run;
            warmRun = warm;
            warmLatencyUs = measuredLatencyUs.load();
        }
        if (warm) receiver.resumeOutput();
        else receiver.resetOutputTiming();
        runStartedAtUs.store(unison::monotonicUs());
        UNISON_TRACE("resume t=%lld warm=%d latencyUs=%.0f", static_cast<long long>(runStartedAtUs.load()),  // 临时
            warm ? 1 : 0, measuredLatencyUs.load());
        verifyDevice = true;
        if (AAudioStream_requestStart(stream) != AAUDIO_OK) closeStream();
    }

    std::string sourceHost;
    void stopLocked() {
        active.store(false); wake.notify_all();
        if (manager.joinable()) manager.join();
        outputDeviceId.store(0);
        receiver.stop();
    }
    std::mutex lifecycle, timestampMutex, waitMutex;
    std::condition_variable wake;
    std::thread manager;
    std::atomic<bool> active{false}, rebuild{false}, outputOpen{false};
    std::atomic<int> outputRate{0};
    std::atomic<int> outputDeviceId{0}, outputSharing{0}, outputPerformance{0}, outputUsage{0};
    std::atomic<int64_t> outputFramesWritten{0};
    // 本轮启动的时刻
    std::atomic<int64_t> runStartedAtUs{0};
    int streamXruns = 0;
    AAudioStream* stream = nullptr;
    // 仅管理线程使用：本轮启动时的出声设备、是否待核对，已测输出延迟所属的出声设备
    int runDeviceId = 0, latencyDeviceId = 0;
    bool verifyDevice = false;
    // 以下由 timestampMutex 保护：最近的实测时间戳及其是否有效，本轮的序号、是否可按历史延迟推算及该延迟
    bool stampValid = false;
    int64_t stampFrame = 0, stampTimeNs = 0;
    uint64_t run = 0;
    bool warmRun = false;
    double warmLatencyUs = 0;
    // 按实测时间戳平滑的输出延迟，跨轮保留；开始接收或换出声设备时清空
    std::atomic<bool> haveMeasuredLatency{false};
    std::atomic<double> measuredLatencyUs{0};
    // 仅回调使用：推算锚点所属的轮次，及锚点的写入帧位置与其发声时刻
    uint64_t anchorRun = 0;
    int64_t anchorFrames = 0, anchorUs = 0;
    // 临时：验证日志的状态
    bool traceNeeded = false;
    uint64_t traceStampRun = 0, traceCallbackRun = 0, traceAudioRun = 0, traceAnchorRun = 0;

    static aaudio_data_callback_result_t audioCallback(AAudioStream* stream, void* user,
                                                       void* audio, int32_t frames) {
        auto& self = *static_cast<AndroidReceiver*>(user);
        int rate = AAudioStream_getSampleRate(stream);
        int64_t written = AAudioStream_getFramesWritten(stream);
        int64_t now = unison::monotonicUs();
        int64_t firstFrameUs;
        bool real, warm;
        int64_t stampFrame, stampTimeNs;
        uint64_t run;
        double warmLatencyUs;
        {
            std::lock_guard<std::mutex> lock(self.timestampMutex);
            real = self.stampValid && now - self.stampTimeNs / 1000 < 100'000;
            stampFrame = self.stampFrame;
            stampTimeNs = self.stampTimeNs;
            run = self.run;
            warm = self.warmRun;
            warmLatencyUs = self.warmLatencyUs;
        }
        if (self.traceCallbackRun != run) {  // 临时
            self.traceCallbackRun = run;
            UNISON_TRACE("callback t=%lld run=%llu written=%lld real=%d warm=%d", static_cast<long long>(now),
                static_cast<unsigned long long>(run), static_cast<long long>(written), real ? 1 : 0, warm ? 1 : 0);
        }
        bool measured = true;
        if (real) {
            firstFrameUs = stampTimeNs / 1000 + static_cast<int64_t>((written - stampFrame) * 1e6 / rate);
            if (warm && self.anchorRun == run && self.traceAnchorRun != run) {  // 临时：按历史延迟推算与首个实测之差
                self.traceAnchorRun = run;
                const int64_t predicted = self.anchorUs + static_cast<int64_t>((written - self.anchorFrames) * 1e6 / rate);
                UNISON_TRACE("anchor t=%lld run=%llu errorUs=%lld", static_cast<long long>(now),
                    static_cast<unsigned long long>(run), static_cast<long long>(firstFrameUs - predicted));
            }
            self.anchorRun = run;
            self.anchorFrames = written;
            self.anchorUs = firstFrameUs;
            const double latency = static_cast<double>(firstFrameUs - now);
            const double duration = static_cast<double>(frames) / rate;
            const double previous = self.measuredLatencyUs.load();
            self.measuredLatencyUs.store(self.haveMeasuredLatency.load()
                ? previous + duration / (0.25 + duration) * (latency - previous) : latency);
            self.haveMeasuredLatency.store(true);
        } else if (self.anchorRun == run || warm) {
            // 本轮暂时没有实测值：从最近的锚点按写入帧数推算，不计入输出延迟。可按历史延迟推算的轮次，首次回调
            // 以历史输出延迟建立锚点；本轮见过实测值后锚点随实测更新。
            if (self.anchorRun != run) {
                self.anchorRun = run;
                self.anchorFrames = written;
                self.anchorUs = now + static_cast<int64_t>(warmLatencyUs);
            }
            firstFrameUs = self.anchorUs + static_cast<int64_t>((written - self.anchorFrames) * 1e6 / rate);
            measured = false;
        } else if (now - self.runStartedAtUs.load() < kTimestampWaitUs) {
            std::fill_n(static_cast<float*>(audio), static_cast<size_t>(frames) * 2, 0.0f);
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        } else {
            int64_t queued = std::max<int64_t>(0, written - AAudioStream_getFramesRead(stream));
            queued = std::max<int64_t>(queued, AAudioStream_getBufferSizeInFrames(stream));
            firstFrameUs = now + static_cast<int64_t>(queued * 1e6 / rate);
        }
        self.receiver.render(static_cast<float*>(audio), frames, rate, firstFrameUs, real, measured);
        if (self.traceAudioRun != run) {  // 临时
            const float* samples = static_cast<const float*>(audio);
            for (int32_t i = 0; i < frames * 2; ++i) {
                if (samples[i] == 0) continue;
                self.traceAudioRun = run;
                UNISON_TRACE("audio t=%lld run=%llu firstFrameUs=%lld offsetFrames=%d real=%d", static_cast<long long>(now),
                    static_cast<unsigned long long>(run), static_cast<long long>(firstFrameUs), i / 2, real ? 1 : 0);
                break;
            }
        }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    static void errorCallback(AAudioStream*, void* user, aaudio_result_t) {
        static_cast<AndroidReceiver*>(user)->routeChanged();
    }

    // 打开一条流备用，不启动；打不开时出声设备记为未知。
    bool openStream() {
        verifyDevice = false;
        AAudioStreamBuilder* builder = nullptr;
        if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) { outputDeviceId.store(0); return false; }
        AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setChannelCount(builder, 2);
        // 音源按 UID 排除本 App 的重放。
        AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
        AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
        AAudioStreamBuilder_setSpatializationBehavior(builder, AAUDIO_SPATIALIZATION_BEHAVIOR_NEVER);
        AAudioStreamBuilder_setDataCallback(builder, audioCallback, this);
        AAudioStreamBuilder_setErrorCallback(builder, errorCallback, this);
        auto result = AAudioStreamBuilder_openStream(builder, &stream);
        AAudioStreamBuilder_delete(builder);
        if (result != AAUDIO_OK) { stream = nullptr; outputDeviceId.store(0); return false; }
        if (AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_FLOAT ||
            AAudioStream_getChannelCount(stream) != 2) {
            closeStream();
            outputDeviceId.store(0);
            return false;
        }
        AAudioStream_setBufferSizeInFrames(stream, AAudioStream_getFramesPerBurst(stream) * 4);
        outputRate.store(AAudioStream_getSampleRate(stream));
        streamXruns = 0;
        updateOutputStats();
        outputOpen.store(true);
        return true;
    }

    // 出声设备保留到下一条流打开，轮次之间不向上报告空的出声端。
    void closeStream() {
        outputOpen.store(false);
        if (stream) {
            updateXruns();
            AAudioStream_requestStop(stream);
            AAudioStream_close(stream);
            stream = nullptr;
        }
        outputFramesWritten.store(0);
        std::lock_guard<std::mutex> lock(timestampMutex);
        stampValid = false;
    }

    void updateXruns() {
        int count = AAudioStream_getXRunCount(stream);
        if (count > streamXruns) receiver.addXruns(static_cast<uint32_t>(count - streamXruns));
        if (count >= 0) streamXruns = count;
    }

    void updateOutputStats() {
        outputDeviceId.store(AAudioStream_getDeviceId(stream));
        outputSharing.store(AAudioStream_getSharingMode(stream));
        outputPerformance.store(AAudioStream_getPerformanceMode(stream));
        outputUsage.store(AAudioStream_getUsage(stream));
        outputFramesWritten.store(AAudioStream_getFramesWritten(stream));
    }
};

AndroidReceiver engine;
}  // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_start(JNIEnv* env, jobject, jstring host) {
    const char* text = env->GetStringUTFChars(host, nullptr);
    bool started = engine.start(text);
    env->ReleaseStringUTFChars(host, text);
    return started ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_stop(JNIEnv*, jobject) { engine.stop(); }
extern "C" JNIEXPORT void JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_setOffsetUs(JNIEnv*, jobject, jlong us) {
    engine.receiver.setOffsetUs(us);
}
extern "C" JNIEXPORT void JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_setKeepAwakeIntervalSec(JNIEnv*, jobject, jint seconds) {
    engine.receiver.setKeepAwakeIntervalSec(seconds);
}
extern "C" JNIEXPORT void JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_setForceOutput(JNIEnv*, jobject, jboolean on) {
    engine.receiver.setForceOutput(on == JNI_TRUE);
}
extern "C" JNIEXPORT jstring JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_statsJson(JNIEnv* env, jobject) {
    return env->NewStringUTF(engine.stats().c_str());
}
extern "C" JNIEXPORT void JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_routeChanged(JNIEnv*, jobject) { engine.routeChanged(); }
extern "C" JNIEXPORT jlong JNICALL
Java_io_github_ichaivalx_unison_ReceiverEngine_receiverId(JNIEnv*, jobject) { return static_cast<jlong>(engine.receiver.receiverId()); }

extern "C" __attribute__((visibility("default"))) int64_t unison_monotonic_us() { return unison::monotonicUs(); }
