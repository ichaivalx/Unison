#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace unison {

int64_t monotonicUs();

class Receiver {
public:
    Receiver();
    ~Receiver();
    bool start(const std::string& sourceIp = "");
    void stop();
    uint64_t receiverId() const;
    void setOffsetUs(int64_t us);
    void setOffsetMs(float ms);
    // 音箱保活：没有有效信号满 seconds 秒后播放一次几秒的听不见的低频脉冲，防止音箱自动关机；0 为关。
    // 每次开始接收后为关。
    void setKeepAwakeIntervalSec(int seconds);
    // 强制需要输出（校准期间）；每次开始接收后为关。
    void setForceOutput(bool on);
    // 是否需要输出：有待播或刚播完的非全零音频、保活脉冲或强制输出。全零的音频包不算。
    bool needsOutput();
    // 新的输出流：清空读取位置、同步状态与输出延迟。
    void resetOutputTiming();
    // 同一出声设备上的新一轮输出：只清空读取位置与同步状态，保留已测的输出延迟。
    void resumeOutput();
    void addXruns(uint32_t count);
    // firstFrameUs 是本次输出第一帧实际发声的本机单调时刻；measureLatency 为假时它是按历史延迟推算的，
    // 不计入输出延迟。
    void render(float* stereo, int frames, int deviceRate, int64_t firstFrameUs,
                bool realTimestamp, bool measureLatency = true);
    std::string statsJson();

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace unison
