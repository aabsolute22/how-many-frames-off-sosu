#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace progress {

struct Start {
    int best = 0;
    int tries = 0;
};

struct Achievement {
    int from = 0;
    int to = 0;
    int held = 0;
    int tries = 0;
    std::int64_t time = 0;

    bool beaten() const { return from == 0 && to == 100; }
};

struct Wall {
    int from = 0;
    int at = 0;
    int tries = 0;
};

struct Level {
    std::string name;
    std::map<int, Start> starts;
    std::vector<Achievement> earned;
};

inline void seed(Level& level, int normalPercent) {
    normalPercent = std::clamp(normalPercent, 0, 100);
    auto it = level.starts.find(0);
    if (it == level.starts.end()) {
        if (normalPercent > 0) level.starts[0] = {normalPercent, 0};
    } else if (normalPercent > it->second.best) {
        it->second = {normalPercent, 0};
    }
}

inline std::optional<Achievement> finishRun(Level& level, int from, int to, int minTries, std::int64_t now) {
    from = std::clamp(from, 0, 100);
    to = std::clamp(to, from, 100);

    if (!level.starts.contains(from)) {
        int covered = from;
        for (auto const& [start, s] : level.starts)
            if (start < from) covered = std::max(covered, s.best);
        if (covered > from) level.starts[from] = {covered, 0};
    }

    auto own = level.starts.find(from);
    bool known = own != level.starts.end();
    bool wasBeaten = false;
    if (auto zero = level.starts.find(0); zero != level.starts.end()) wasBeaten = zero->second.best >= 100;

    std::optional<Wall> broken;
    for (auto& [start, s] : level.starts) {
        if (start < from || start > to) continue;
        if (to > s.best) {
            if (!broken || s.tries > broken->tries) broken = Wall{start, s.best, s.tries};
            s = {to, 1};
        } else if (start == from) {
            ++s.tries;
        }
    }
    if (!known) level.starts[from] = {to, 1};

    bool beaten = from == 0 && to == 100 && !wasBeaten;
    bool enough = broken && broken->tries >= std::max(1, minTries);
    if (!beaten && !enough) return std::nullopt;

    Achievement a{from, to, broken ? broken->at : 0, broken ? broken->tries : 0, now};
    level.earned.push_back(a);
    return a;
}

inline std::vector<Wall> walls(Level const& level, int minTries) {
    std::vector<Wall> out;
    for (auto const& [start, s] : level.starts)
        if (s.best < 100 && s.tries >= std::max(1, minTries)) out.push_back({start, s.best, s.tries});
    std::stable_sort(out.begin(), out.end(), [](Wall const& a, Wall const& b) { return a.tries > b.tries; });
    return out;
}

inline char const* rank(Achievement const& a) {
    if (a.beaten()) return "Level beaten";
    if (a.tries >= 1000) return "Touch grass";
    if (a.tries >= 500) return "Obsessed";
    if (a.tries >= 100) return "Stubborn";
    return "Wall broken";
}

inline std::string range(int from, int to) {
    return std::to_string(from) + "-" + std::to_string(to) + "%";
}

inline std::string describe(Achievement const& a) {
    if (a.tries <= 0) return "no wall could hold you";
    return std::to_string(a.held) + "% held you for " + std::to_string(a.tries) + (a.tries == 1 ? " try" : " tries");
}

}
