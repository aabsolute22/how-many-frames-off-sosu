#include "../src/progress.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>

using namespace progress;

#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

int main() {
    {
        Level l;
        for (int i = 0; i < 41; ++i) CHECK(!finishRun(l, 68, 73, 25, 0));
        CHECK(walls(l, 25).size() == 1 && walls(l, 25)[0].tries == 41);
        auto a = finishRun(l, 68, 74, 25, 7);
        CHECK(a && a->from == 68 && a->to == 74 && a->held == 73 && a->tries == 41 && a->time == 7);
        CHECK(describe(*a) == "73% held you for 41 tries" && range(a->from, a->to) == "68-74%");
        CHECK(!finishRun(l, 68, 75, 25, 0));
        CHECK(l.earned.size() == 1 && walls(l, 25).empty());
    }
    {
        Level l;
        for (int i = 0; i < 24; ++i) finishRun(l, 10, 20, 25, 0);
        CHECK(!finishRun(l, 10, 21, 25, 0));
    }
    {
        Level l;
        for (int i = 0; i < 30; ++i) finishRun(l, 68, 73, 25, 0);
        for (int i = 0; i < 60; ++i) finishRun(l, 60, 70, 25, 0);
        auto a = finishRun(l, 60, 80, 25, 0);
        CHECK(a && a->from == 60 && a->held == 70 && a->tries == 60);
        CHECK(l.starts[68].best == 80 && l.earned.size() == 1);
        for (int i = 0; i < 30; ++i) finishRun(l, 70, 76, 25, 0);
        CHECK(!finishRun(l, 70, 77, 25, 0));
        CHECK(finishRun(l, 70, 81, 25, 0));
    }
    {
        Level l;
        for (int i = 0; i < 30; ++i) finishRun(l, 68, 73, 25, 0);
        for (int i = 0; i < 30; ++i) finishRun(l, 0, 73, 100, 0);
        CHECK(l.starts[68].tries == 30);
        auto a = finishRun(l, 0, 74, 25, 0);
        CHECK(a && a->from == 0 && a->to == 74);
    }
    {
        Level l;
        seed(l, 57);
        for (int i = 0; i < 40; ++i) CHECK(!finishRun(l, 0, 40, 25, 0));
        auto a = finishRun(l, 0, 58, 25, 0);
        CHECK(a && a->held == 57 && a->tries == 40);
        seed(l, 50);
        CHECK(l.starts[0].best == 58);
        seed(l, 70);
        CHECK(l.starts[0].best == 70 && l.starts[0].tries == 0);
    }
    {
        Level l;
        auto a = finishRun(l, 0, 100, 25, 0);
        CHECK(a && a->beaten() && describe(*a) == "no wall could hold you");
        CHECK(!finishRun(l, 0, 100, 25, 0));
        for (int i = 0; i < 99; ++i) finishRun(l, 0, 5, 25, 0);
        CHECK(walls(l, 25).empty());
        Level done;
        seed(done, 100);
        CHECK(!finishRun(done, 0, 100, 25, 0));
    }
    {
        Level l;
        CHECK(!finishRun(l, 68, 60, 25, 0) && l.starts[68].best == 68);
        CHECK(!finishRun(l, -5, 400, 25, 0) || l.starts[0].best == 100);
    }
    std::mt19937 rng(1);
    for (int round = 0; round < 300; ++round) {
        Level l;
        std::map<int, int> bestTo;
        for (int i = 0; i < 400; ++i) {
            int from = rng() % 10 * 10, to = std::min<int>(100, from + rng() % 40);
            auto before = l.starts;
            auto a = finishRun(l, from, to, 25, i);
            CHECK(l.starts.contains(from) && l.starts[from].best >= to);
            for (auto& [s, v] : before) CHECK(l.starts[s].best >= v.best);
            if (a && !a->beaten()) CHECK(a->tries >= 25 && a->to > a->held);
        }
    }
    std::puts("all good");
}
