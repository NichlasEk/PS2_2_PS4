#pragma once
#include <atomic>

struct GradiusCheatMenuState {
    std::atomic<bool> open{false};
    std::atomic<int> cursor{0};      // 0 = NO HITS, 1 = INF LIVES, 2 = CLOSE
    std::atomic<bool> noHits{false};
    std::atomic<bool> infLives{false};
};

extern GradiusCheatMenuState g_cheatMenu;
