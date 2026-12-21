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
    // 输出静音时混入听不见的低频信号，防止音箱自动关机；每次开始接收后为关。
    void setKeepAwake(bool on);
    void resetOutputTiming();
    void addXruns(uint32_t count);
    // firstFrameUs 是本次输出第一帧实际发声的本机单调时刻。
    void render(float* stereo, int frames, int deviceRate, int64_t firstFrameUs,
                bool realTimestamp);
    std::string statsJson();

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace unison
