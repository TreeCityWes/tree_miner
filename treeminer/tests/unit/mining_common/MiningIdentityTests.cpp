#include "MiningCommon.h"

#include <atomic>
#include <cassert>
#include <limits>
#include <string>
#include <thread>
#include <vector>

// No device or sleeps needed. A reporting sidecar or an unrelated stream
// must never mask a missing worker, including one skipped at startup.
static bool checkMiningHealth()
{
    using namespace std::chrono;
    const auto now = steady_clock::now();
    if (miningHealth(now).ready()) return false;
    const int first = gpuStreamKey(0, 0), second = gpuStreamKey(2, 1);
    expectedGpuStreams = {first, second};
    gpuInfo gpu{};
    gpu.recentHashrate = 100;
    globalGpuInfos[first] = {gpu, now};
    globalGpuInfos[gpuStreamKey(1, 1)] = {gpu, now};
    auto health = miningHealth(now);
    if (health.ready() || health.expected != 2 || health.missing != 1 ||
        health.fresh.size() != 1 || health.stale != 0) return false;

    globalGpuInfos[second] = {gpu, now - seconds(120)};
    if (!miningHealth(now).ready()) return false;
    health = miningHealth(now + milliseconds(1));
    if (health.ready() || health.stale != 1 || health.missing || health.fresh.size() != 1)
        return false;

    globalGpuInfos[second] = {gpu, now};
    for (float rate : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN()}) {
        globalGpuInfos[second].first.recentHashrate = rate;
        health = miningHealth(now);
        if (health.ready() || health.stalled != 1 ||
            health.fresh.at(second).first.recentHashrate != 0) return false;
    }
    globalGpuInfos[second] = {gpu, now};
    if (!miningHealth(now).ready()) return false;
    running = false;
    if (miningHealth(now).ready()) return false;
    running = true;
    globalFatalDurabilityFailure = true;
    if (miningHealth(now).ready()) return false;
    globalFatalDurabilityFailure = false;
    globalGpuInfos.clear();
    expectedGpuStreams.clear();
    return true;
}

int main()
{
    if (!checkMiningHealth()) return 1;
    const std::string addressA = "0x" + std::string(4096, 'a');
    const std::string addressB = "0x" + std::string(4096, 'b');
    const std::string prefixA(2048, 'c'), prefixB(2048, 'd');
    const std::string patternA(1024, 'e'), patternB(1024, 'f');

    setMiningUserAddress(addressA);
    setSelfMiningPrefix(prefixA);
    setTestBlockPattern(patternA);

    std::atomic<bool> stop{false};
    std::atomic<bool> valid{true};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                const auto snapshot = miningIdentitySnapshot();
                if ((snapshot->userAddress != addressA && snapshot->userAddress != addressB) ||
                    (snapshot->selfMiningPrefix != prefixA && snapshot->selfMiningPrefix != prefixB) ||
                    (snapshot->testBlockPattern != patternA && snapshot->testBlockPattern != patternB)) {
                    valid.store(false, std::memory_order_relaxed);
                }
            }
        });
    }

    for (int i = 0; i < 10000; ++i) {
        const bool alternate = (i % 2) != 0;
        setMiningUserAddress(alternate ? addressB : addressA);
        setSelfMiningPrefix(alternate ? prefixB : prefixA);
        setTestBlockPattern(alternate ? patternB : patternA);
    }
    stop.store(true, std::memory_order_relaxed);
    for (auto& reader : readers) reader.join();

    assert(valid.load());
    const auto finalSnapshot = miningIdentitySnapshot();
    assert(finalSnapshot->userAddress == addressB);
    assert(finalSnapshot->selfMiningPrefix == prefixB);
    assert(finalSnapshot->testBlockPattern == patternB);
}
