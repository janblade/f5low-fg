// The time the host's input latency line adds for our generator (src/host_latency.h). No GPU.
#include "../src/host_latency.h"
#include <cmath>
#include <cstdio>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); ++fails; } } while (0)
static bool Near(double a, double b) { return std::fabs(a - b) < 1e-6; }

int main()
{
    constexpr long long f = 1000000; // ticks = us
    hostlatency::PresentToGeneration p;
    CHECK(p.Get(1, f) == -1.0);

    // taken 40 ms after Present, the GPU was done at 6 ms: the wait for the presenter counts
    p.Note(1000000, 1040000, 1006000, f);
    CHECK(Near(p.Get(1040000, f), 40.0));
    CHECK(Near(p.Get(1540000, f), 40.0)); // 500 ms old: still counts
    CHECK(p.Get(1540001, f) == -1.0);     // older: none

    // taken at once, the GPU done later: it cannot start before
    hostlatency::PresentToGeneration q;
    q.Note(1000000, 1000100, 1020000, f);
    CHECK(Near(q.Get(1020000, f), 20.0));
    q.Note(1021000, 1021000, 1033000, f); // 12 ms: smoothed by 1/8
    CHECK(Near(q.Get(1033000, f), 19.0));

    // after a pause the average starts again
    q.Note(3000000, 3005000, 3001000, f);
    CHECK(Near(q.Get(3005000, f), 5.0));

    // bad stamps change nothing
    q.Note(3100000, 3050000, 3050000, f);
    q.Note(0, 3050000, 3050000, f);
    q.Note(3000000, 3050000, 3050000, 0);
    CHECK(Near(q.Get(3005000, f), 5.0));
    CHECK(q.Get(3005000, 0) == -1.0);

    printf("host_latency_test: %s\n", fails ? "FAILED" : "PASS");
    return fails ? 1 : 0;
}
