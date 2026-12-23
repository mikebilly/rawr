#pragma once

#include <time.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace rawrcam::camera {

// Rawr 17U fork (Dec 23, crash audit of the lens6 log): when each capture session last went idle (onReady: no request
// left in flight), per session generation; onActive forgets it. stopRepeating returns at once while frames are still
// in flight: a camera closing while another still delivered frames crashed the 17U's provider (its shared scene
// segmentation engine is rebuilt by the close; the streaming camera's job then ran on a null handle). All 30 clean
// teardowns had every paused camera idle within 22 ms of the first close; the 3 crashes had the lens in use (83-149 ms
// frames) still busy 79+ ms into it.
class SessionIdle {
   public:
    static int64_t nowMs() {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
    }
    static void ready(uint64_t generation) {
        {
            std::lock_guard<std::mutex> g(state().mutex);
            state().readyAtMs[generation] = nowMs();
        }
        state().changed.notify_all();
    }
    // onClosed: idle for good. Audit 9: closed sessions are forgotten once 64 more have closed (an entry per session
    // ever opened otherwise); a live session's entry is never dropped.
    static void closed(uint64_t generation) {
        {
            std::lock_guard<std::mutex> g(state().mutex);
            state().readyAtMs[generation] = nowMs();
            auto& order = state().closedOrder;
            order.push_back(generation);
            while (order.size() > 64) {
                state().readyAtMs.erase(order.front());
                order.pop_front();
            }
        }
        state().changed.notify_all();
    }
    static void active(uint64_t generation) {
        std::lock_guard<std::mutex> g(state().mutex);
        state().readyAtMs.erase(generation);
    }
    // Waits until every generation has gone idle, then until marginMs after the last of them went idle.
    // Returns false on timeout (some session still busy). Never call it holding a lock a camera callback takes.
    static bool waitAll(const std::vector<uint64_t>& generations, std::chrono::milliseconds timeout,
                        int64_t marginMs) {
        std::unique_lock<std::mutex> lock(state().mutex);
        const auto allReady = [&] {
            for (const auto generation : generations)
                if (generation != 0 && !state().readyAtMs.count(generation)) return false;
            return true;
        };
        const bool ready = state().changed.wait_for(lock, timeout, allReady);
        int64_t last = 0;
        for (const auto generation : generations)
            if (const auto it = state().readyAtMs.find(generation); it != state().readyAtMs.end())
                last = std::max(last, it->second);
        lock.unlock();
        const int64_t left = last + marginMs - nowMs();
        if (ready && left > 0) std::this_thread::sleep_for(std::chrono::milliseconds(left));
        return ready;
    }

   private:
    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        std::unordered_map<uint64_t, int64_t> readyAtMs;
        std::deque<uint64_t> closedOrder;
    };
    static State& state() {
        static State s;
        return s;
    }
};

}  // namespace rawrcam::camera
