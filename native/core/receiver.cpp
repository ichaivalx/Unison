#include "unison/receiver.h"
#include "unison/protocol.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <random>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace unison {

int64_t monotonicUs() {
#ifdef _WIN32
    static const int64_t frequency = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<int64_t>(static_cast<double>(now.QuadPart) * 1e6 / frequency);
#else
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * int64_t{1'000'000} + ts.tv_nsec / 1000;
#endif
}

namespace {
#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
void closeSocket(Socket s) { if (s != kInvalidSocket) closesocket(s); }
#else
using Socket = int;
constexpr Socket kInvalidSocket = -1;
void closeSocket(Socket s) { if (s != kInvalidSocket) close(s); }
#endif
constexpr int64_t kPacketUs = int64_t{kFramesPerPacket} * 1'000'000 / kSampleRate;

// 带限插值核：Kaiser 窗 sinc 原型（β=6，截止为源采样率的 0.46），半宽 24 个源帧，每帧 256 个相位，
// 相位之间线性插值。核对称、以读取时刻为中心，不引入固定延迟；降采样时按输出/源采样率比例展宽，截止随之降到输出奈奎斯特以下。
constexpr int kKernelHalfWidth = 24;
constexpr int kKernelPhases = 256;
using KernelTable = std::array<float, kKernelHalfWidth * kKernelPhases + 2>;
const KernelTable kKernel = [] {
    constexpr double pi = 3.14159265358979323846, cutoff = 0.46, beta = 6.0;
    auto bessel = [](double x) {
        double sum = 1, term = 1;
        for (int k = 1; term > 1e-12 * sum; ++k) { term *= (x / (2 * k)) * (x / (2 * k)); sum += term; }
        return sum;
    };
    KernelTable table{};
    for (int i = 0; i < kKernelHalfWidth * kKernelPhases; ++i) {
        double u = static_cast<double>(i) / kKernelPhases;
        double x = pi * 2 * cutoff * u;
        double r = u / kKernelHalfWidth;
        table[i] = static_cast<float>((i == 0 ? 1.0 : std::sin(x) / x) * bessel(beta * std::sqrt(1 - r * r)) / bessel(beta));
    }
    return table;
}();

Socket udpSocket(uint16_t port) {
    Socket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kInvalidSocket) return s;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        closeSocket(s);
        return kInvalidSocket;
    }
#ifdef _WIN32
    u_long nonblocking = 1;
    ioctlsocket(s, FIONBIO, &nonblocking);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    return s;
}

uint64_t readLe(const uint8_t* p, int bytes) {
    uint64_t value = 0;
    for (int i = 0; i < bytes; ++i) value |= uint64_t{p[i]} << (i * 8);
    return value;
}
void writeLe(std::vector<uint8_t>& out, uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
std::vector<uint8_t> message(MsgType type) {
    std::vector<uint8_t> out;
    writeLe(out, kMagic, 4);
    out.push_back(kVersion);
    out.push_back(static_cast<uint8_t>(type));
    writeLe(out, 0, 2);
    return out;
}
void sendMessage(Socket s, const sockaddr_in& address, const std::vector<uint8_t>& data) {
    sendto(s, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0,
           reinterpret_cast<const sockaddr*>(&address), sizeof(address));
}
bool sameAddress(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

// 最后一个非全零音频包的播放期限过去后仍需要输出的时间。
constexpr int64_t kIdleHoldUs = 1'000'000;

// 音箱保活脉冲：开启时，上次有效信号（超过脉冲幅度的节目，或一次播完的脉冲）之后满一个间隔即到期；到期后从
// 真正渲染出来起按已生成帧数播放 4 秒约 −14 dBFS 的 20 Hz 正弦：0.5 秒升余弦淡入、3 秒满幅、0.5 秒升余弦淡出。
// 幅度要够上音箱认作"有内容"的门槛（实测一款音箱对 20 Hz 在 −25 到 −20 dBFS 之间），否则输出结束后音箱
// 会停在出底噪的状态；淡变要慢，否则这个幅度下能听到爆音。节目超过该幅度即按同样的淡出收尾并重新计时。
// 到期时刻按单调时钟保存，与振荡器状态分开：停流、恢复、输出重建、换源都不改动它。
// 只叠加到节目上、不改动节目，增量限制在剩余余量内，淡出期间也不新增削波。
struct KeepAwake {
    static constexpr double kHz = 20, kAmplitude = 0.2, kPulseSeconds = 4, kFadeInSeconds = 0.5, kFadeOutSeconds = 0.5;
    int64_t intervalUs = 0;
    int64_t dueUs = 0;
    bool haveSignal = false;
    int64_t lastSignalUs = 0;
    bool pulsing = false;
    int64_t pulseFrames = 0;
    double phase = 0;
    // 淡变进度 0..1，按升余弦换算成增益
    double ramp = 0;

    void setInterval(int64_t us, int64_t now) {
        const int64_t previous = intervalUs;
        intervalUs = std::max<int64_t>(0, us);
        if (intervalUs == 0) {
            pulsing = false;
            return;
        }
        if (intervalUs == previous) return;
        // 从上次有效信号起算（关闭期间也在记录），已过则立即到期；从未有过有效信号时立即到期。
        dueUs = haveSignal ? lastSignalUs + intervalUs : now;
    }
    void signal(int64_t now) {
        haveSignal = true;
        lastSignalUs = now;
        dueUs = now + intervalUs;
    }
    bool due(int64_t now) const { return intervalUs > 0 && now >= dueUs; }
    bool sounding() const { return pulsing || ramp > 0; }
    // 振荡器从静音重新开始；未播完的脉冲作废，到期时刻不变，仍到期时重新完整播放。
    void resetOscillator() {
        pulsing = false;
        pulseFrames = 0;
        phase = ramp = 0;
    }

    void mix(float* stereo, int frames, int deviceRate, int64_t now) {
        bool program = false;
        for (int i = 0; i < frames * 2 && !program; ++i) program = std::abs(stereo[i]) > kAmplitude;
        if (program) signal(now);
        if (!pulsing && ramp == 0 && !due(now)) return;
        constexpr double pi = 3.14159265358979323846, twoPi = 2 * pi;
        const double rise = 1 / (kFadeInSeconds * deviceRate), fall = 1 / (kFadeOutSeconds * deviceRate);
        const double advance = twoPi * kHz / deviceRate;
        const auto total = static_cast<int64_t>(std::llround(kPulseSeconds * deviceRate));
        const auto fadeOut = static_cast<int64_t>(std::llround(kFadeOutSeconds * deviceRate));
        for (int i = 0; i < frames; ++i) {
            float& left = stereo[i * 2];
            float& right = stereo[i * 2 + 1];
            const double peak = std::max(std::abs(left), std::abs(right));
            if (peak > kAmplitude) pulsing = false;
            else if (!pulsing && ramp == 0 && due(now)) {
                pulsing = true;
                pulseFrames = 0;
                phase = 0;
            }
            const double target = pulsing && pulseFrames < total - fadeOut ? 1 : 0;
            ramp = ramp < target ? std::min(target, ramp + rise) : std::max(target, ramp - fall);
            if (ramp > 0) {
                const double gain = 0.5 - 0.5 * std::cos(pi * ramp);
                const double limit = std::max(0.0, 1 - peak);
                const auto delta = static_cast<float>(std::clamp(gain * kAmplitude * std::sin(phase), -limit, limit));
                left += delta;
                right += delta;
                phase += advance;
                if (phase >= twoPi) phase -= twoPi;
            }
            if (pulsing && ++pulseFrames >= total && ramp == 0) {
                pulsing = false;
                signal(now);
            }
        }
    }
};
}  // namespace

struct Receiver::State {
    struct Packet {
        uint32_t seq;
        std::array<float, kFramesPerPacket * kChannels> pcm;
    };
    struct ClockSample { double rtt; double offset; };
    using PacketMap = std::map<std::pair<int64_t, uint32_t>, Packet>;
    struct Statistics {
        bool running, selected, clockReady, realTimestamp, hasOutputLatency, rendering;
        in_addr sourceIp;
        double clockOffset, minRtt, bufferMs, errorUs, correction, userOffsetUs, outputLatencyUs;
        uint64_t lost, late, relocations, xruns;
        uint64_t latePacketsPerSecond;
        double lateAvgMs, lateMaxMs;
        size_t queuedPackets;
    };

    std::mutex mutex;
    std::atomic<bool> running{false};
    std::atomic<uint64_t> xruns{0};
    std::thread worker;
    Socket dataSocket = kInvalidSocket;
    Socket beaconSocket = kInvalidSocket;
    sockaddr_in source{};
    bool selected = false;
    bool fixedSource = false;
    bool clockReady = false;
    std::deque<ClockSample> clockSamples;
    std::map<uint32_t, int64_t> pings;
    PacketMap packets;
    uint64_t receiverId = [] {
        static const uint64_t id = [] { std::random_device random; return ((uint64_t(random()) << 32) | random()) & 0x7fffffffffffffffULL; }();
        return id;
    }();
    uint32_t pingId = 0;
    int64_t selectedAt = 0;
    int64_t lastSeen = 0;
    int64_t lastSubscribe = 0;
    int64_t lastPing = 0;
    double clockOffset = 0;
    double minRtt = 0;
    double userOffsetUs = 0;
    double readTime = 0;
    int64_t lastRenderAtUs = 0;
    bool reading = false;
    bool haveAudio = false;
    int64_t firstAudioTime = 0;
    double lossBaseTime = 0;
    uint32_t lossBaseSeq = 0, accountedSeq = 0;
    bool accounted = false;
    bool haveSequence = false;
    uint32_t highestSequence = 0;
    double errorUs = 0;
    double integral = 0;
    double correction = 0;
    double bufferMs = 0;
    uint64_t lost = 0;
    uint64_t late = 0;
    uint64_t latePacketsPerSecond = 0;
    double lateAvgMs = 0, lateMaxMs = 0;
    int64_t lateWindowStartUs = 0;
    uint64_t lateWindowCount = 0;
    double lateWindowSumUs = 0, lateWindowMaxUs = 0;
    uint64_t relocations = 0;
    bool realTimestamp = false;
    bool hasOutputLatency = false;
    double outputLatencyUs = 0;
    double kernelScale = 1;
    // 已收到的非全零音频包中最晚的播放期限，收包时按当时的时钟差与偏移换算到本机时钟，之后不随它们变化。
    // 全零的包不算：没有内容的输出会让部分蓝牙音箱停在出底噪的状态。
    bool haveLatestPlay = false;
    int64_t latestDeadlineUs = 0;
    bool forceOutput = false;
    KeepAwake keepAwake;
#ifdef _WIN32
    bool winsock = false;
#endif

    void resetStream() {
        PacketMap retired;
        {
            std::lock_guard<std::mutex> lock(mutex);
            packets.swap(retired);
            clockReady = false;
            reading = haveAudio = false;
            lastRenderAtUs = 0;
            clockOffset = minRtt = errorUs = integral = correction = bufferMs = 0;
            accounted = false;
            haveSequence = false;
            haveLatestPlay = false;
            latePacketsPerSecond = 0;
            lateAvgMs = lateMaxMs = 0;
        }
        lateWindowStartUs = monotonicUs();
        lateWindowCount = 0;
        lateWindowSumUs = lateWindowMaxUs = 0;
        clockSamples.clear();
        pings.clear();
    }

    void reclaimPackets() {
        PacketMap retired;
        {
            std::lock_guard<std::mutex> lock(mutex);
            // 锁内只摘取节点，锁外释放；回调只读包，不负责回收。
            const int64_t now = monotonicUs();
            if (lastRenderAtUs && now - lastRenderAtUs < 100'000) {
                if (!reading) return;
                // 以读取时刻所在的包为基准，按帧坐标保留插值核左半部分可能向前触及的包，更早的回收。
                auto keep = packets.upper_bound({static_cast<int64_t>(std::floor(readTime)), UINT32_MAX});
                for (int reachPackets = static_cast<int>(kKernelHalfWidth / kernelScale) / kFramesPerPacket + 1;
                     reachPackets >= 0 && keep != packets.begin(); --reachPackets)
                    --keep;
                while (packets.begin() != keep) retired.insert(packets.extract(packets.begin()));
            } else if (clockReady) {
                const double due = now + clockOffset - userOffsetUs;
                // 没有输出回调时仍按本机时钟回收，队列只覆盖尚未到期的目标延迟。
                while (!packets.empty() && packets.begin()->first.first + kPacketUs <= due)
                    retired.insert(packets.extract(packets.begin()));
                reading = false; accounted = false; realTimestamp = false;
                errorUs = integral = correction = 0;
                haveAudio = !packets.empty();
                if (haveAudio) {
                    firstAudioTime = packets.begin()->first.first;
                    lossBaseTime = static_cast<double>(firstAudioTime);
                    lossBaseSeq = packets.begin()->second.seq;
                }
                bufferMs = packets.empty() ? 0 : std::max(0.0, (packets.rbegin()->first.first + kPacketUs - due) / 1000.0);
            }
        }
    }

    Statistics snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        const bool rendering = lastRenderAtUs != 0 && monotonicUs() - lastRenderAtUs < 100'000;
        return {running.load(), selected, clockReady, realTimestamp, hasOutputLatency, rendering, source.sin_addr,
                clockOffset, minRtt, bufferMs, errorUs, correction, userOffsetUs, outputLatencyUs,
                lost, late, relocations, xruns.load(), latePacketsPerSecond, lateAvgMs, lateMaxMs, packets.size()};
    }

    void publishLateStatistics(int64_t now) {
        if (now - lateWindowStartUs < 1'000'000) return;
        double avgMs = lateWindowCount ? lateWindowSumUs / lateWindowCount / 1000.0 : 0;
        double maxMs = lateWindowCount ? lateWindowMaxUs / 1000.0 : 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            latePacketsPerSecond = lateWindowCount;
            lateAvgMs = avgMs;
            lateMaxMs = maxMs;
        }
        lateWindowStartUs = now;
        lateWindowCount = 0;
        lateWindowSumUs = lateWindowMaxUs = 0;
    }

    void selectSource(const sockaddr_in& address, int64_t now) {
        resetStream();
        std::lock_guard<std::mutex> lock(mutex);
        source = address;
        selected = true;
        selectedAt = lastSeen = now;
        lastSubscribe = lastPing = 0;
    }

    void receive(const uint8_t* data, int size, const sockaddr_in& from, bool beacon, int64_t now) {
        if (size < kHeaderSize || readLe(data, 4) != kMagic || data[4] != kVersion) return;
        auto type = static_cast<MsgType>(data[5]);
        const uint8_t* p = data + kHeaderSize;
        int bytes = size - kHeaderSize;
        if (beacon) {
            if (type != MsgType::Beacon || bytes < 4 || bytes != 4 + readLe(p + 2, 2)) return;
            sockaddr_in advertised = from;
            advertised.sin_port = htons(static_cast<uint16_t>(readLe(p, 2)));
            if (!selected && !fixedSource) selectSource(advertised, now);
            return;
        }
        if (!selected || !sameAddress(source, from)) return;
        if (type == MsgType::Pong && bytes == 28) {
            uint32_t id = static_cast<uint32_t>(readLe(p, 4));
            int64_t t1 = static_cast<int64_t>(readLe(p + 4, 8));
            int64_t t2 = static_cast<int64_t>(readLe(p + 12, 8));
            int64_t t3 = static_cast<int64_t>(readLe(p + 20, 8));
            auto pending = pings.find(id);
            if (pending == pings.end() || pending->second != t1) return;
            pings.erase(pending);
            double rtt = static_cast<double>((now - t1) - (t3 - t2));
            if (rtt < 0 || t3 < t2) return;
            lastSeen = now;
            clockSamples.push_back({rtt, ((t2 - t1) + (t3 - now)) * 0.5});
            if (clockSamples.size() > 40) clockSamples.pop_front();
            std::vector<ClockSample> sorted(clockSamples.begin(), clockSamples.end());
            std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a.rtt < b.rtt; });
            size_t count = std::max<size_t>(1, sorted.size() / 4);
            double mean = 0;
            for (size_t i = 0; i < count; ++i) mean += sorted[i].offset;
            mean /= count;
            std::lock_guard<std::mutex> lock(mutex);
            minRtt = sorted.front().rtt;
            clockOffset = clockReady ? clockOffset + 0.12 * (mean - clockOffset) : mean;
            clockReady = true;
        } else if (type == MsgType::Audio) {
            if (bytes != kAudioFieldsSize + kFramesPerPacket * kChannels * 2 ||
                readLe(p + 12, 4) != kSampleRate || p[16] != kChannels ||
                p[17] != kSampleFormatS16 || readLe(p + 18, 2) != kFramesPerPacket) return;
            uint32_t seq = static_cast<uint32_t>(readLe(p, 4));
            int64_t playTime = static_cast<int64_t>(readLe(p + 4, 8));
            lastSeen = now;
            {
                std::lock_guard<std::mutex> lock(mutex);
                // 未同步时无法判断播放期限，也尚不能输出；不积压无法排期的音频。
                if (!clockReady) return;
            }
            auto key = std::make_pair(playTime, seq);
            Packet packet{};
            packet.seq = seq;
            bool content = false;
            for (size_t i = 0; i < packet.pcm.size(); ++i) {
                auto value = static_cast<int16_t>(readLe(p + kAudioFieldsSize + 2 * i, 2));
                content = content || value != 0;
                packet.pcm[i] = static_cast<float>(value) / 32768.0f;
            }
            // 提前分配 map 节点，转移到共享缓冲时不再分配内存。
            PacketMap prepared;
            prepared.emplace(key, std::move(packet));
            auto node = prepared.extract(prepared.begin());
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!haveSequence || static_cast<int32_t>(seq - highestSequence) > 0) { highestSequence = seq; haveSequence = true; }
                if (content) {
                    const auto deadline = static_cast<int64_t>(std::llround(playTime + kPacketUs - clockOffset + userOffsetUs));
                    if (!haveLatestPlay || deadline > latestDeadlineUs) { latestDeadlineUs = deadline; haveLatestPlay = true; }
                }
                if (reading && playTime + kPacketUs <= readTime) {
                    ++late;
                    // 收包减去本机应播时刻；仅错过输出队列写入期限时可能为负。
                    double delayUs = now + clockOffset - userOffsetUs - playTime;
                    lateWindowMaxUs = lateWindowCount ? std::max(lateWindowMaxUs, delayUs) : delayUs;
                    lateWindowSumUs += delayUs;
                    ++lateWindowCount;
                } else if (packets.find(key) == packets.end()) {
                    packets.insert(std::move(node));
                    if (!haveAudio) {
                        firstAudioTime = playTime;
                        lossBaseTime = static_cast<double>(playTime);
                        lossBaseSeq = seq;
                        haveAudio = true;
                    }
                }
            }
        } else if (type == MsgType::Bye && bytes == 0) {
            if (fixedSource) selectSource(source, now);
            else {
                resetStream();
                std::lock_guard<std::mutex> lock(mutex);
                selected = false;
            }
        }
    }

    void networkLoop() {
        std::array<uint8_t, 65536> buffer{};
        while (running.load()) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(dataSocket, &readable);
            FD_SET(beaconSocket, &readable);
            timeval wait{0, 20'000};
            int result = select(static_cast<int>(std::max(dataSocket, beaconSocket) + 1), &readable,
                                nullptr, nullptr, &wait);
            if (result > 0) {
                for (Socket s : {beaconSocket, dataSocket}) {
                    if (!FD_ISSET(s, &readable)) continue;
                    // 一次读完已到达的数据，避免排队带来额外延迟。
                    for (;;) {
                        sockaddr_in from{};
#ifdef _WIN32
                        int fromSize = sizeof(from);
#else
                        socklen_t fromSize = sizeof(from);
#endif
                        int bytes = static_cast<int>(recvfrom(s, reinterpret_cast<char*>(buffer.data()),
                            static_cast<int>(buffer.size()), 0, reinterpret_cast<sockaddr*>(&from), &fromSize));
                        if (bytes < 0) break;
                        int64_t now = monotonicUs();
                        receive(buffer.data(), bytes, from, s == beaconSocket, now);
                    }
                }
            }
            reclaimPackets();
            int64_t now = monotonicUs();
            publishLateStatistics(now);
            if (selected && now - lastSeen > kSubscribeTimeoutUs) {
                if (fixedSource) selectSource(source, now);
                else {
                    resetStream();
                    std::lock_guard<std::mutex> lock(mutex);
                    selected = false;
                }
            }
            if (!selected) continue;
            if (now - lastSubscribe >= 1'000'000) {
                auto out = message(MsgType::Subscribe);
                writeLe(out, receiverId, 8);
#ifdef _WIN32
                std::string name = "Unison Windows";
#else
                std::string name = "Unison Android";
#endif
                writeLe(out, name.size(), 2);
                out.insert(out.end(), name.begin(), name.end());
                sendMessage(dataSocket, source, out);
                lastSubscribe = now;
            }
            int64_t interval = now - selectedAt < 2'000'000 ? 100'000 : 500'000;
            if (now - lastPing >= interval) {
                auto out = message(MsgType::Ping);
                writeLe(out, ++pingId, 4);
                writeLe(out, static_cast<uint64_t>(now), 8);
                pings[pingId] = now;
                sendMessage(dataSocket, source, out);
                lastPing = now;
            }
            for (auto it = pings.begin(); it != pings.end();) {
                if (now - it->second > kSubscribeTimeoutUs) it = pings.erase(it);
                else ++it;
            }
        }
        if (selected) sendMessage(dataSocket, source, message(MsgType::Bye));
    }

    // 按相邻 seq 的时标连接，吸收采集时钟校准引起的包边界变化。
    static bool continuous(PacketMap::const_iterator from, PacketMap::const_iterator to) {
        return to->second.seq == from->second.seq + 1 && to->first.first > from->first.first;
    }

    // 以 packet 内帧坐标 position 为中心做带限插值；抽头沿相邻 seq 跨包，缺失、不连续或缓冲边缘的帧按 0 计。
    void interpolate(PacketMap::const_iterator packet, double position, float& left, float& right) const {
        const double reach = kKernelHalfWidth / kernelScale;
        const int first = static_cast<int>(std::floor(position - reach)) + 1;
        const int last = static_cast<int>(std::ceil(position + reach)) - 1;
        auto segment = packet;
        int base = 0;
        while (first < base && segment != packets.begin() && continuous(std::prev(segment), segment)) {
            --segment;
            base -= kFramesPerPacket;
        }
        bool present = true;
        double sumLeft = 0, sumRight = 0, total = 0;
        for (int frame = first; frame <= last; ++frame) {
            double phase = std::abs(frame - position) * kernelScale * kKernelPhases;
            int index = static_cast<int>(phase);
            double weight = kKernel[index] + (kKernel[index + 1] - kKernel[index]) * (phase - index);
            total += weight;
            if (frame < base || !present) continue;
            if (frame - base == kFramesPerPacket) {
                auto next = std::next(segment);
                present = next != packets.end() && continuous(segment, next);
                if (!present) continue;
                segment = next;
                base += kFramesPerPacket;
            }
            const float* pcm = segment->second.pcm.data() + (frame - base) * kChannels;
            sumLeft += weight * pcm[0];
            sumRight += weight * pcm[1];
        }
        left = static_cast<float>(sumLeft / total);
        right = static_cast<float>(sumRight / total);
    }

    // 以包时间轴取样；缺失部分自然变为静音，不等待重传。
    void sample(double time, float& left, float& right) {
        auto it = packets.upper_bound({static_cast<int64_t>(std::floor(time)), UINT32_MAX});
        if (it != packets.begin()) {
            --it;
            auto next = std::next(it);
            double packetDuration = next != packets.end() && continuous(it, next)
                ? static_cast<double>(next->first.first - it->first.first) : kPacketUs;
            double position = (time - it->first.first) * kFramesPerPacket / packetDuration;
            int frame = static_cast<int>(std::floor(position + 1e-5));
            if (frame >= 0 && frame < kFramesPerPacket) {
                interpolate(it, position, left, right);
                if (!accounted || it->first.first > lossBaseTime ||
                    static_cast<int32_t>(it->second.seq - accountedSeq) > 0) {
                    accounted = true;
                    accountedSeq = lossBaseSeq = it->second.seq;
                    lossBaseTime = static_cast<double>(it->first.first);
                }
                return;
            }
        }
        left = right = 0;
        if (time >= firstAudioTime) {
            int64_t slot = static_cast<int64_t>(std::floor((time - lossBaseTime) / kPacketUs));
            if (slot >= 1) {
                uint32_t missingSeq = lossBaseSeq + static_cast<uint32_t>(slot);
                // 只统计后续包证实的序号缺口；音源静默时不无限虚构丢包。
                if (!haveSequence) return;
                if (static_cast<int32_t>(missingSeq - (highestSequence - 1)) > 0) missingSeq = highestSequence - 1;
                if (!accounted) { accounted = true; accountedSeq = missingSeq - 1; }
                int32_t gap = static_cast<int32_t>(missingSeq - accountedSeq);
                if (gap > 0) {
                    lost += static_cast<uint32_t>(gap);
                    accountedSeq = missingSeq;
                }
            }
        }
    }
};

Receiver::Receiver() : state_(std::make_unique<State>()) {}
Receiver::~Receiver() { stop(); }

bool Receiver::start(const std::string& sourceIp) {
    auto& s = *state_;
    if (s.running.load()) return true;
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    s.winsock = true;
#endif
    s.dataSocket = udpSocket(0);
    s.beaconSocket = udpSocket(kBeaconPort);
    if (s.dataSocket == kInvalidSocket || s.beaconSocket == kInvalidSocket) {
        stop();
        return false;
    }
    s.resetStream();
    s.fixedSource = !sourceIp.empty();
    s.xruns.store(0);
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.selected = false;
        s.lost = s.late = s.relocations = 0;
        s.realTimestamp = false;
        s.hasOutputLatency = false;
        s.outputLatencyUs = 0;
        s.haveLatestPlay = false;
        s.forceOutput = false;
        s.keepAwake = KeepAwake{};
    }
    if (s.fixedSource) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(kSourcePort);
        if (inet_pton(AF_INET, sourceIp.c_str(), &address.sin_addr) != 1) {
            stop();
            return false;
        }
        s.selectSource(address, monotonicUs());
    }
    s.running.store(true);
    s.worker = std::thread([&s] { s.networkLoop(); });
    return true;
}

void Receiver::stop() {
    auto& s = *state_;
    s.running.store(false);
    if (s.worker.joinable()) s.worker.join();
    closeSocket(s.dataSocket);
    closeSocket(s.beaconSocket);
    s.dataSocket = s.beaconSocket = kInvalidSocket;
#ifdef _WIN32
    if (s.winsock) WSACleanup();
    s.winsock = false;
#endif
    s.resetStream();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.selected = false;
}

uint64_t Receiver::receiverId() const { return state_->receiverId; }

void Receiver::setOffsetUs(int64_t us) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->userOffsetUs = static_cast<double>(us);
}

void Receiver::setOffsetMs(float ms) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->userOffsetUs = ms * 1000.0;
}

void Receiver::setKeepAwakeIntervalSec(int seconds) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->keepAwake.setInterval(int64_t{seconds} * 1'000'000, monotonicUs());
}

void Receiver::setForceOutput(bool on) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->forceOutput = on;
}

bool Receiver::needsOutput() {
    auto& s = *state_;
    std::lock_guard<std::mutex> lock(s.mutex);
    const int64_t now = monotonicUs();
    if (s.forceOutput) return true;
    // 渲染时为插值保留的旧包不算，按最晚的本机播放期限判断。
    if (s.clockReady && s.haveLatestPlay && now < s.latestDeadlineUs + kIdleHoldUs) return true;
    return s.keepAwake.due(now) || s.keepAwake.sounding();
}

void Receiver::resetOutputTiming() {
    auto& s = *state_;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.reading) ++s.relocations;
    s.reading = false;
    s.lastRenderAtUs = 0;
    s.errorUs = s.integral = s.correction = 0;
    s.hasOutputLatency = false;
    s.outputLatencyUs = 0;
    s.keepAwake.resetOscillator();
}

void Receiver::resumeOutput() {
    auto& s = *state_;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.reading = false;
    s.lastRenderAtUs = 0;
    s.errorUs = s.integral = s.correction = 0;
}

void Receiver::addXruns(uint32_t count) { state_->xruns.fetch_add(count); }

void Receiver::render(float* stereo, int frames, int deviceRate, int64_t firstFrameUs, bool realTimestamp,
                      bool measureLatency) {
    auto& s = *state_;
    std::fill(stereo, stereo + frames * 2, 0.0f);
    std::lock_guard<std::mutex> lock(s.mutex);
    const int64_t now = monotonicUs();
    s.lastRenderAtUs = now;
    s.realTimestamp = realTimestamp;
    const double duration = static_cast<double>(frames) / deviceRate;
    const double latency = static_cast<double>(firstFrameUs - now);
    if (measureLatency && !s.hasOutputLatency) {
        s.outputLatencyUs = latency;
        s.hasOutputLatency = true;
    } else if (measureLatency) {
        const double alpha = duration / (0.25 + duration);
        s.outputLatencyUs += alpha * (latency - s.outputLatencyUs);
    }
    if (!s.running.load()) return;
    if (s.clockReady && s.haveAudio) {
        double desired = firstFrameUs + s.clockOffset - s.userOffsetUs;
        if (!s.reading) {
            s.readTime = desired;
            s.reading = true;
            s.errorUs = s.integral = s.correction = 0;
        } else {
            double alpha = duration / (0.25 + duration);
            s.errorUs += alpha * ((desired - s.readTime) - s.errorUs);
            if (std::abs(s.errorUs) > 20'000) {
                s.readTime = desired;
                s.errorUs = s.integral = s.correction = 0;
                ++s.relocations;
            } else {
                s.integral = std::clamp(s.integral + s.errorUs * 1e-6 * duration, -0.08, 0.08);
                s.correction = std::clamp(0.18 * s.errorUs * 1e-6 + 0.025 * s.integral, -0.003, 0.003);
            }
        }
        s.kernelScale = std::min(1.0, static_cast<double>(deviceRate) / kSampleRate);
        double step = 1e6 / deviceRate * (1.0 + s.correction);
        for (int i = 0; i < frames; ++i) {
            s.sample(s.readTime, stereo[i * 2], stereo[i * 2 + 1]);
            s.readTime += step;
        }
        s.bufferMs = s.packets.empty() ? 0 : std::max(0.0, (s.packets.rbegin()->first.first + kPacketUs - s.readTime) / 1000.0);
    }
    // 无时钟、无音频、音源静默或丢包时同样生效。
    s.keepAwake.mix(stereo, frames, deviceRate, now);
}

std::string Receiver::statsJson() {
    auto s = state_->snapshot();
    char ip[INET_ADDRSTRLEN]{};
    if (s.selected) inet_ntop(AF_INET, &s.sourceIp, ip, sizeof(ip));
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(3)
        << "{\"running\":" << (s.running ? "true" : "false")
        << ",\"sourceHost\":\"" << ip << "\",\"clockReady\":" << (s.clockReady ? "true" : "false")
        << ",\"clockOffsetUs\":" << s.clockOffset
        << ",\"rttUs\":" << s.minRtt
        << ",\"bufferUs\":" << s.bufferMs * 1000
        << ",\"queuedPackets\":" << s.queuedPackets
        << ",\"lostPackets\":" << s.lost << ",\"latePackets\":" << s.late
        << ",\"latePacketsPerSecond\":" << s.latePacketsPerSecond
        << ",\"lateAvgMs\":" << s.lateAvgMs << ",\"lateMaxMs\":" << s.lateMaxMs
        << ",\"syncErrorUs\":" << s.errorUs
        << ",\"speedPpm\":" << s.correction * 1e6
        << ",\"relocations\":" << s.relocations
        << ",\"xruns\":" << s.xruns
        << ",\"offsetMs\":" << s.userOffsetUs / 1000
        << ",\"realTimestamp\":" << (s.realTimestamp ? "true" : "false")
        << ",\"outputRendering\":" << (s.rendering ? "true" : "false")
        << ",\"outputLatencyUs\":";
    if (s.hasOutputLatency) out << std::llround(s.outputLatencyUs);
    else out << "null";
    out << "}";
    return out.str();
}


}  // namespace unison
