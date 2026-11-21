#include "ready_gate.h"

#include <atomic>
#include <thread>
#include <vector>

#include "check.h"

namespace {

void test_startup_first() {
    int runs = 0;
    sml::ReadyGate gate([&] { ++runs; });
    SML_CHECK(!gate.mark_startup_finished());
    SML_CHECK(gate.startup_finished() && !gate.fired() && runs == 0);
    SML_CHECK(gate.mark_window_seen());
    SML_CHECK(gate.fired() && runs == 1);
    // Further windows do nothing.
    SML_CHECK(!gate.mark_window_seen());
    SML_CHECK(runs == 1);
}

void test_window_first() {
    int runs = 0;
    sml::ReadyGate gate([&] { ++runs; });
    SML_CHECK(!gate.mark_window_seen());
    SML_CHECK(!gate.mark_window_seen());
    SML_CHECK(runs == 0 && !gate.startup_finished());
    SML_CHECK(gate.mark_startup_finished());
    SML_CHECK(runs == 1);
}

void test_race() {
    for (int round = 0; round < 200; ++round) {
        std::atomic<int> runs{0};
        std::atomic<int> triggered{0};
        sml::ReadyGate gate([&] { ++runs; });
        std::atomic<bool> go{false};
        std::vector<std::thread> threads;
        threads.emplace_back([&] {
            while (!go) {
            }
            triggered += gate.mark_startup_finished() ? 1 : 0;
        });
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&] {
                while (!go) {
                }
                triggered += gate.mark_window_seen() ? 1 : 0;
            });
        }
        go = true;
        for (auto& t : threads) {
            t.join();
        }
        SML_CHECK(runs == 1);
        SML_CHECK(triggered == 1);
    }
}

} // namespace

int main() {
    test_startup_first();
    test_window_first();
    test_race();
    return sml::test::finish();
}
