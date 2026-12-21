#include "unison/receiver.h"
#include "unison/protocol.h"
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <chrono>
#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#endif
int main() {
#ifdef _WIN32
    WSADATA data{}; if (WSAStartup(MAKEWORD(2, 2), &data)) return 5;
#endif
    unison::Receiver receiver;
    const uint64_t id = receiver.receiverId();
    if (!receiver.start("127.0.0.1")) return 1;
    auto socketFd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(unison::kSourcePort); address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(socketFd, reinterpret_cast<sockaddr*>(&address), sizeof(address))) return 2;
    sockaddr_in peer{};
    auto subscribedId = [&]() -> uint64_t {
        const auto deadline = unison::monotonicUs() + 3'000'000;
        while (unison::monotonicUs() < deadline) {
            fd_set readable; FD_ZERO(&readable); FD_SET(socketFd, &readable); timeval wait{0, 100000};
            if (select(static_cast<int>(socketFd + 1), &readable, nullptr, nullptr, &wait) <= 0) continue;
            std::array<unsigned char, 2048> bytes{};
            #ifdef _WIN32
            int peerSize = sizeof(peer);
#else
            socklen_t peerSize = sizeof(peer);
#endif
            int n = static_cast<int>(recvfrom(socketFd, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
                reinterpret_cast<sockaddr*>(&peer), &peerSize));
            if (n >= 18 && bytes[5] == static_cast<unsigned char>(unison::MsgType::Subscribe)) {
                uint64_t value = 0; for (int i = 0; i < 8; ++i) value |= uint64_t(bytes[8 + i]) << (8 * i); return value;
            }
        }
        throw std::runtime_error("SUBSCRIBE timeout");
    };
    if (subscribedId() != id) return 3;
    receiver.stop();
    if (receiver.receiverId() != id || !receiver.start("127.0.0.1") || subscribedId() != id) return 4;
    auto put = [](unsigned char* out, uint64_t value, int n) { for (int i = 0; i < n; ++i) out[i] = static_cast<unsigned char>(value >> (8 * i)); };
    auto send = [&](const auto& bytes) { sendto(socketFd, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
        reinterpret_cast<sockaddr*>(&peer), sizeof(peer)); };
    // 使用真实 PING/PONG 建立时钟，再制造一个序号缺口及随后的音源静默。
    std::array<unsigned char, 2048> ping{};
#ifdef _WIN32
    int peerSize = sizeof(peer);
#else
    socklen_t peerSize = sizeof(peer);
#endif
    auto synchronizeClock = [&]() {
      const auto receiverAddress = peer;
      const auto clockDeadline = unison::monotonicUs() + 3'000'000;
      while (receiver.statsJson().find("\"clockReady\":true") == std::string::npos) {
        if (unison::monotonicUs() > clockDeadline) throw std::runtime_error("Clock timeout");
        fd_set readable; FD_ZERO(&readable); FD_SET(socketFd, &readable); timeval wait{0, 100000};
        if (select(static_cast<int>(socketFd + 1), &readable, nullptr, nullptr, &wait) <= 0) continue;
        int n = static_cast<int>(recvfrom(socketFd, reinterpret_cast<char*>(ping.data()), static_cast<int>(ping.size()), 0,
            reinterpret_cast<sockaddr*>(&peer), &peerSize));
        if (n < 20 || ping[5] != 3 || peer.sin_port != receiverAddress.sin_port) continue;
        std::array<unsigned char, 36> pong{}; put(pong.data(), unison::kMagic, 4); pong[4] = 1; pong[5] = 4;
        std::copy(ping.begin() + 8, ping.begin() + 20, pong.begin() + 8);
        put(pong.data() + 20, unison::monotonicUs(), 8); put(pong.data() + 28, unison::monotonicUs(), 8); send(pong);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      peer = receiverAddress;
    };
    synchronizeClock();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const int64_t play = unison::monotonicUs() + 1'000'000;
    std::array<unsigned char, 988> audio{}; put(audio.data(), unison::kMagic, 4); audio[4] = 1; audio[5] = 5;
    put(audio.data() + 20, 48000, 4); audio[24] = 2; audio[25] = 1; put(audio.data() + 26, 240, 2);
    put(audio.data() + 8, 100, 4); put(audio.data() + 12, play, 8); send(audio);
    put(audio.data() + 8, 102, 4); put(audio.data() + 12, play + 10000, 8); send(audio);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::array<float, 480> output{};
    for (int i = 0; i < 220; ++i) receiver.render(output.data(), 240, 48000, play + i * 5000LL, true);
    if (receiver.statsJson().find("\"lostPackets\":1,") == std::string::npos) { std::cerr << receiver.statsJson(); return 6; }
    receiver.stop();
    auto drain = [&]() {
        for (;;) {
            fd_set readable; FD_ZERO(&readable); FD_SET(socketFd, &readable); timeval wait{0, 0};
            if (select(static_cast<int>(socketFd + 1), &readable, nullptr, nullptr, &wait) <= 0) break;
            recvfrom(socketFd, reinterpret_cast<char*>(ping.data()), static_cast<int>(ping.size()), 0, nullptr, nullptr);
        }
    };
    auto stat = [&](const char* name) {
        const auto text = receiver.statsJson();
        const auto at = text.find(std::string("\"") + name + "\":") + std::strlen(name) + 3;
        return std::stod(text.substr(at));
    };
    auto queued = [&]() { return static_cast<unsigned long>(stat("queuedPackets")); };
    // 带限插值：高频幅度在分数位置与速率校正下保持平坦，低频相位与读取时刻对齐、不引入固定延迟。
    drain();
    if (!receiver.start("127.0.0.1") || subscribedId() != id) return 11;
    synchronizeClock();
    {
        constexpr double pi = 3.14159265358979323846, amplitude = 0.5;
        constexpr int packets = 840, toneSwitch = 38400;  // 前 0.8 秒左 1kHz/右 20kHz，之后左 15kHz/右 18kHz
        const int64_t start = unison::monotonicUs() + 10'000'000;
        auto tone = [&](int frame, int channel) {
            double hz = frame < toneSwitch ? (channel ? 20000 : 1000) : (channel ? 18000 : 15000);
            return amplitude * std::sin(2 * pi * hz * frame / 48000);
        };
        for (int n = 0; n < packets; ++n) {
            put(audio.data() + 8, 5000 + n, 4); put(audio.data() + 12, start + n * 5000LL, 8);
            for (int i = 0; i < 480; ++i)
                put(audio.data() + 28 + 2 * i, static_cast<uint16_t>(static_cast<int16_t>(std::lround(tone(n * 240 + i / 2, i % 2) * 32767))), 2);
            send(audio);
            if (n % 16 == 15) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        for (auto deadline = unison::monotonicUs() + 2'000'000; queued() != packets;)
            if (unison::monotonicUs() > deadline) { std::cerr << "Tone packets missing: " << receiver.statsJson(); return 12; }
        const double clockOffset = stat("clockOffsetUs");
        auto db = [](double value) { return 20 * std::log10(value); };
        // 固定读取节奏、分数帧起点：输出帧 i 的读取时刻为 first + 时钟偏移 + i/48000 秒。
        std::vector<float> fixed(100 * 480);
        const int64_t first = start + 100'007;
        for (int b = 0; b < 100; ++b)
            receiver.render(fixed.data() + b * 480, 240, 48000, first + b * 5000LL, true);
        double sinSum = 0, cosSum = 0, power20k = 0;
        for (int i = 0; i < 100 * 240; ++i) {
            double theta = 2 * pi * 1000 * (first + clockOffset + i * 1e6 / 48000 - start) / 1e6;
            sinSum += fixed[i * 2] * std::sin(theta);
            cosSum += fixed[i * 2] * std::cos(theta);
            power20k += fixed[i * 2 + 1] * fixed[i * 2 + 1];
        }
        const double shiftUs = std::atan2(cosSum, sinSum) / (2 * pi * 1000) * 1e6;
        const double gain20k = db(std::sqrt(2 * power20k / (100 * 240)) / amplitude);
        // 时标持续快 0.3%，速率校正逐渐生效，读取位置扫过各个分数相位。
        receiver.resetOutputTiming();
        std::vector<float> drifting(600 * 480);
        for (int b = 0; b < 600; ++b)
            receiver.render(drifting.data() + b * 480, 240, 48000, start + 1'000'013 + static_cast<int64_t>(b * 5000 * 1.003), true);
        const double speedPpm = stat("speedPpm");
        double power15k = 0, power18k = 0;
        const int from = 2 * 240, count = 600 * 240 - from;
        for (int i = from; i < 600 * 240; ++i) {
            power15k += drifting[i * 2] * drifting[i * 2];
            power18k += drifting[i * 2 + 1] * drifting[i * 2 + 1];
        }
        const double gain15k = db(std::sqrt(2 * power15k / count) / amplitude);
        const double gain18k = db(std::sqrt(2 * power18k / count) / amplitude);
        std::cout << "interpolation: 1kHz shift=" << shiftUs << "us, 20kHz=" << gain20k << "dB, 15kHz=" << gain15k
                  << "dB, 18kHz=" << gain18k << "dB, speedPpm=" << speedPpm << "\n";
        if (std::abs(shiftUs) > 0.5 || std::abs(gain20k) > 1 || std::abs(gain15k) > 0.2 || std::abs(gain18k) > 0.2 ||
            speedPpm < 1000) { std::cerr << receiver.statsJson(); return 13; }
    }
    receiver.stop();
    // 新连接从未启动输出，之后模拟输出开始又中断；真实时间推进时队列必须受播放期限约束。
    drain();
    if (!receiver.start("127.0.0.1") || subscribedId() != id) return 8;
    synchronizeClock();
    receiver.setOffsetUs(25000);
    size_t largest = 0;
    for (int phase = 0; phase < 2; ++phase) {
        if (phase) receiver.render(output.data(), 240, 48000, unison::monotonicUs() + 20000, true);
        for (int i = 0; i < 200; ++i) {
            put(audio.data() + 8, 2000 + phase * 200 + i, 4);
            put(audio.data() + 12, unison::monotonicUs() + 200000, 8); send(audio);
            largest = std::max(largest, static_cast<size_t>(queued()));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    if (largest > 80) { std::cerr << "Unbounded queue: " << receiver.statsJson(); return 9; }
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    if (queued() != 0) { std::cerr << "Expired audio remains: " << receiver.statsJson(); return 10; }
    receiver.stop();
    auto waitUntil = [](auto condition, int64_t timeoutUs) {
        for (const auto deadline = unison::monotonicUs() + timeoutUs; unison::monotonicUs() < deadline;) {
            if (condition()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return condition();
    };
    auto needs = [&] { return receiver.needsOutput(); };
    // 需要输出：非全零的包立即需要，其本机播放期限过去满 1 秒后不再需要；PING/PONG 与全零的包不算，
    // 全零的包也不延长已有需求。只有一个采样非零的包同样算。
    drain();
    if (!receiver.start("127.0.0.1") || subscribedId() != id) return 30;
    synchronizeClock();
    receiver.setOffsetUs(0);
    if (needs()) { std::cerr << "Output needed before audio\n"; return 31; }
    std::array<unsigned char, 988> silent = audio;
    std::fill(silent.begin() + 28, silent.end(), 0);
    put(silent.data() + 8, 2990, 4); put(silent.data() + 12, unison::monotonicUs() + 50'000, 8); send(silent);
    if (waitUntil(needs, 200'000)) { std::cerr << "Zero packet needed output\n"; return 35; }
    for (int round = 0; round < 2; ++round) {
        const int64_t lastPlay = unison::monotonicUs() + 50'000;
        for (int i = 0; i < 480; ++i) put(audio.data() + 28 + 2 * i, round ? 1000 : 0, 2);
        if (!round) put(audio.data() + 28 + 2 * 479, static_cast<uint16_t>(int16_t{-1}), 2);
        put(audio.data() + 8, 3000 + round, 4); put(audio.data() + 12, lastPlay, 8); send(audio);
        if (round) { put(silent.data() + 8, 3010, 4); put(silent.data() + 12, lastPlay + 2'000'000, 8); send(silent); }
        if (!waitUntil(needs, 200'000)) { std::cerr << "Audio did not need output\n"; return 32; }
        std::this_thread::sleep_for(std::chrono::microseconds(std::max<int64_t>(0, lastPlay + 505'000 - unison::monotonicUs())));
        if (!needs()) { std::cerr << "Output released within 1s after deadline\n"; return 33; }
        if (!waitUntil([&] { return !needs(); }, 800'000)) { std::cerr << "Output still needed after deadline\n"; return 34; }
    }
    receiver.stop();
    // 输出延迟：未渲染时为 null；即使未收到音频，首次 render 直接采用样本，后续按 EMA 平滑；resetOutputTiming 与 start 清空。
    drain();
    if (!receiver.start("127.0.0.1")) return 14;
    if (receiver.statsJson().find("\"outputLatencyUs\":null") == std::string::npos) {
        std::cerr << "Expected null outputLatencyUs after start: " << receiver.statsJson();
        return 15;
    }
    receiver.render(output.data(), 240, 48000, unison::monotonicUs() + 100'000, true);
    const double firstLatency = stat("outputLatencyUs");
    if (std::abs(firstLatency - 100'000) > 15'000) {
        std::cerr << "Unexpected initial outputLatencyUs=" << firstLatency << " json=" << receiver.statsJson();
        return 16;
    }
    for (int i = 0; i < 20; ++i) receiver.render(output.data(), 240, 48000, unison::monotonicUs() + 300'000, true);
    const double smoothedLatency = stat("outputLatencyUs");
    if (!(smoothedLatency > firstLatency + 30'000 && smoothedLatency < 280'000)) {
        std::cerr << "Unexpected smoothed outputLatencyUs=" << smoothedLatency << " json=" << receiver.statsJson();
        return 17;
    }
    // 恢复入口保留已测输出延迟；按历史延迟推算的渲染不计入
    receiver.resumeOutput();
    if (stat("outputLatencyUs") != smoothedLatency || receiver.statsJson().find("\"outputRendering\":false") == std::string::npos) {
        std::cerr << "resumeOutput changed outputLatencyUs or rendering: " << receiver.statsJson();
        return 36;
    }
    receiver.render(output.data(), 240, 48000, unison::monotonicUs() + 900'000, false, false);
    if (stat("outputLatencyUs") != smoothedLatency || receiver.statsJson().find("\"outputRendering\":true") == std::string::npos) {
        std::cerr << "Estimated render changed outputLatencyUs or not rendering: " << receiver.statsJson();
        return 37;
    }
    receiver.resetOutputTiming();
    if (receiver.statsJson().find("\"outputLatencyUs\":null") == std::string::npos) {
        std::cerr << "Expected null outputLatencyUs after resetOutputTiming: " << receiver.statsJson();
        return 18;
    }
    receiver.stop();
    // 音箱保活脉冲：到期按真实时间，脉冲按渲染帧数计。
    auto rendered = [&](int rate, double seconds, int64_t firstFrameUs = 0, int offsetUs = 0) {
        const int frames = static_cast<int>(std::lround(seconds * rate));
        const int chunk = rate / 100;
        std::vector<float> out(frames * 2);
        for (int at = 0; at < frames; at += chunk) {
            const int64_t when = firstFrameUs ? firstFrameUs - offsetUs + static_cast<int64_t>(at * 1e6 / rate)
                                              : unison::monotonicUs() + 20'000;
            receiver.render(out.data() + at * 2, std::min(chunk, frames - at), rate, when, true);
        }
        return out;
    };
    auto peak = [](const std::vector<float>& samples, int rate = 1, double from = 0, double to = 1e9) {
        float value = 0;
        const size_t first = static_cast<size_t>(from * rate) * 2, last = std::min(samples.size(), static_cast<size_t>(to * rate) * 2);
        for (size_t i = first; i < last; ++i) value = std::max(value, std::abs(samples[i]));
        return value;
    };
    // 一次完整脉冲：20 Hz（按满幅段过零计）、幅度 0.2、左右相同，最后一个非零帧在 4 秒处；淡入淡出为 0.5 秒升余弦：
    // 0.1125 秒与 3.8875 秒处正弦在峰值，淡变进度均约 0.225，绝对值约 0.2 × (1 − cos 0.225π) / 2 ≈ 0.024（线性约 0.045）
    auto pulse = [&](const std::vector<float>& tone, int rate) {
        const int frames = static_cast<int>(tone.size() / 2);
        int firstCrossing = -1, lastCrossing = -1, crossings = 0, lastSound = -1;
        for (int i = 0; i < frames; ++i) {
            if (tone[i * 2] != tone[i * 2 + 1]) return false;
            if (tone[i * 2] != 0) lastSound = i;
            if (i > rate / 2 && i < rate * 5 / 2 && tone[(i - 1) * 2] < 0 && tone[i * 2] >= 0) {
                if (firstCrossing < 0) firstCrossing = i;
                lastCrossing = i;
                ++crossings;
            }
        }
        const double hz = crossings > 1 ? (crossings - 1) * static_cast<double>(rate) / (lastCrossing - firstCrossing) : 0;
        const float level = peak(tone);
        const double seconds = (lastSound + 1.0) / rate;
        auto at = [&](double time) { return std::abs(tone[static_cast<size_t>(std::lround(time * rate)) * 2]); };
        const float fadeIn = at(0.1125), fadeOut = at(3.8875);
        std::cout << "keep-awake pulse: " << rate << "Hz output, level=" << level << ", frequency=" << hz << "Hz, length=" << seconds
                  << "s, fade=" << fadeIn << "/" << fadeOut << "\n";
        return std::abs(level - 0.2f) <= 0.001f && std::abs(hz - 20) <= 0.1 && seconds > 3.99 && seconds <= 4.0 + 1.0 / rate &&
               std::abs(fadeIn - 0.024f) <= 0.001f && std::abs(fadeOut - 0.024f) <= 0.001f;
    };
    auto sleepMs = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    {
        // 接收运行但无时钟和音频。首次开启立即到期；一段没有回调的等待后仍完整播放，结束后不再需要输出，下一周期按间隔到期。
        for (int rate : {48000, 44100}) {
            drain();
            if (!receiver.start("127.0.0.1")) return 19;
            if (peak(rendered(rate, 1)) != 0 || needs()) { std::cerr << "Keep-awake while off at " << rate << "Hz\n"; return 20; }
            receiver.setKeepAwakeIntervalSec(1);
            if (!needs()) { std::cerr << "Keep-awake not due after enabling\n"; return 21; }
            sleepMs(300);
            if (!pulse(rendered(rate, 4.2), rate)) return 22;
            if (needs()) { std::cerr << "Output needed after pulse\n"; return 23; }
            sleepMs(1100);
            if (!needs() || !pulse(rendered(rate, 4.2), rate)) { std::cerr << "Second pulse missing at " << rate << "Hz\n"; return 24; }
            if (rate == 48000) receiver.stop();
        }
        // 恢复入口与 resetOutputTiming 不改到期时刻
        receiver.resumeOutput();
        receiver.resetOutputTiming();
        if (needs() || peak(rendered(44100, 0.2)) != 0) { std::cerr << "Keep-awake due moved by resume/reset\n"; return 25; }
        sleepMs(1100);
        if (!needs()) { std::cerr << "Keep-awake not due after resume/reset\n"; return 26; }
        // 播放中 resetOutputTiming：脉冲作废，仍到期，重新完整播放
        rendered(44100, 1);
        receiver.resetOutputTiming();
        if (!needs() || !pulse(rendered(44100, 4.2), 44100)) { std::cerr << "Pulse not restarted after resetOutputTiming\n"; return 27; }
        // 改间隔：从上次有效信号起算
        receiver.setKeepAwakeIntervalSec(3);
        sleepMs(1200);
        if (needs()) { std::cerr << "Longer interval due early\n"; return 28; }
        receiver.setKeepAwakeIntervalSec(1);
        if (!needs()) { std::cerr << "Shorter interval not due\n"; return 29; }
        // 播放中关闭：淡出后为零
        rendered(44100, 1);
        receiver.setKeepAwakeIntervalSec(0);
        rendered(44100, 0.51);
        if (peak(rendered(44100, 1)) != 0 || needs()) { std::cerr << "Keep-awake after off\n"; return 38; }
        // 重新开启从上次有效信号起算：上次已过一个间隔则立即到期；刚播完则不到期（如重连时先关后开）
        receiver.setKeepAwakeIntervalSec(1);
        if (!needs()) { std::cerr << "Keep-awake not due after re-enabling\n"; return 39; }
        if (!pulse(rendered(44100, 4.2), 44100)) return 46;
        receiver.setKeepAwakeIntervalSec(0);
        receiver.setKeepAwakeIntervalSec(1);
        if (needs()) { std::cerr << "Keep-awake due right after re-enabling\n"; return 47; }
        // 接收停止后恒为零
        receiver.stop();
        if (peak(rendered(44100, 3)) != 0) { std::cerr << "Keep-awake after stop\n"; return 40; }
    }
    {
        // 超过幅度的节目打断脉冲并推迟下一次；全零的包不打断，也不推迟。
        drain();
        if (!receiver.start("127.0.0.1") || subscribedId() != id) return 41;
        synchronizeClock();
        receiver.setOffsetUs(0);
        const int offset = static_cast<int>(std::lround(stat("clockOffsetUs")));
        uint32_t seq = 7000;
        // 各批的播放时刻接续上一批，空窗后序号不相邻，与音源一致
        auto sendRun = [&](int64_t& play, int count, int16_t value) {
            for (int i = 0; i < 480; ++i) put(audio.data() + 28 + 2 * i, static_cast<uint16_t>(value), 2);
            for (int n = 0; n < count; ++n) {
                put(audio.data() + 8, seq++, 4); put(audio.data() + 12, play, 8); send(audio);
                play += 5000;
                if (n % 16 == 15) sleepMs(2);
            }
            sleepMs(20);
        };
        receiver.setKeepAwakeIntervalSec(1);
        int64_t play = unison::monotonicUs() + 300'000;
        const int64_t start = play;
        sendRun(play, 120, 0);
        sendRun(play, 120, 8192);
        // 100 ms 无包 + 600 ms 全零包：脉冲在播且已淡入到满幅；随后 600 ms 节目（长于脉冲淡出）；之后无包
        const auto quiet = rendered(48000, 0.7, start - 100'000, offset);
        rendered(48000, 0.6, start + 600'000, offset);
        const auto after = rendered(48000, 0.3, start + 1'200'000, offset);
        if (std::abs(peak(quiet, 48000, 0.6, 0.68) - 0.2f) > 0.001f) { std::cerr << "Pulse missing over zero packets\n"; return 42; }
        if (peak(after, 48000, 0.01) != 0) { std::cerr << "Pulse not interrupted by program\n"; return 43; }
        sleepMs(600);
        seq += 2;
        play = std::max(play + 5'000, unison::monotonicUs() + 100'000);
        int64_t from = play;
        sendRun(play, 20, 0);
        if (peak(rendered(48000, 0.1, from, offset)) != 0) { std::cerr << "Pulse not postponed by program\n"; return 44; }
        sleepMs(500);
        seq += 2;
        play = std::max(play + 5'000, unison::monotonicUs() + 100'000);
        from = play;
        sendRun(play, 140, 0);
        if (std::abs(peak(rendered(48000, 0.7, from, offset), 48000, 0.6) - 0.2f) > 0.001f) {
            std::cerr << "Zero packets postponed the pulse\n";
            return 45;
        }
        receiver.stop();
    }
#ifdef _WIN32
    closesocket(socketFd);
    WSACleanup();
#else
    close(socketFd);
#endif
    std::cout << "receiverId matches SUBSCRIBE; no-output queue peak=" << largest << ", expired queue=0\n";
}
