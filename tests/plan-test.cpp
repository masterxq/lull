// SPDX-License-Identifier: GPL-2.0-or-later
// The grid of the windows over simulated days: what is granted, when registrations run, how many wakeups that
// makes, and that nobody waits longer than granted, also when ticks are missed.
#include "../src/plan.h"

#include <QList>

#include <cstdio>
#include <cstdlib>

static int failures = 0;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            std::printf("FAILED line %d: %s\n", __LINE__, #condition); \
            ++failures; \
        } \
    } while (false)

struct App {
    quint64 requestedS;
    uint minS;
    bool largeOnly = false;
    uint ticks = 0;
    qint64 lastRun = 0;
    qint64 longestGap = 0;
    int runs = 0;
};

// runs the grid over the ticks, skipping the wakeups for which missed(tick) says so; returns the number of wakeups
template<typename Missed>
static int simulate(const Plan::Grid &grid, QList<App> &apps, qint64 start, qint64 ticks, Missed missed)
{
    for (App &app : apps) {
        app.ticks = Plan::granted(grid, app.requestedS, app.minS, app.largeOnly, 0);
        app.lastRun = start;
        app.longestGap = 0;
        app.runs = 0;
    }
    int wakeups = 0;
    qint64 tick = start;
    while (true) {
        qint64 next = 0;
        for (const App &app : apps) {
            const qint64 due = Plan::nextDue(app.ticks, app.lastRun, tick);
            next = !next || (due && due < next) ? due : next;
        }
        if (!next || next > start + ticks) {
            break;
        }
        // a missed wakeup: the system wakes a few ticks later for something else and catches up
        tick = next;
        while (missed(tick)) {
            tick += 3;
        }
        ++wakeups;
        for (App &app : apps) {
            if (Plan::due(app.ticks, app.lastRun, tick)) {
                app.longestGap = std::max(app.longestGap, tick - app.lastRun);
                app.lastRun = tick;
                ++app.runs;
            }
        }
    }
    return wakeups;
}

int main()
{
    const Plan::Grid grid; // 60 s, large every 15 min
    // rounding down to the grid, never below what the application may have
    CHECK(Plan::granted(grid, 85, 60, false, 0) == 1);
    CHECK(Plan::granted(grid, 60, 60, false, 0) == 1);
    CHECK(Plan::granted(grid, 30, 60, false, 0) == 1);
    CHECK(Plan::granted(grid, 200, 60, false, 0) == 3);
    CHECK(Plan::granted(grid, 320, 60, false, 0) == 5);
    CHECK(Plan::granted(grid, 899, 60, false, 0) == 5);
    CHECK(Plan::granted(grid, 900, 60, false, 0) == 15);
    CHECK(Plan::granted(grid, 1200, 60, false, 0) == 15);
    CHECK(Plan::granted(grid, 2000, 60, false, 0) == 30);
    CHECK(Plan::granted(grid, 60, 900, false, 0) == 15);
    CHECK(Plan::granted(grid, 60, 120, false, 0) == 3);
    CHECK(Plan::granted(grid, 60, 60, true, 0) == 15);
    CHECK(Plan::granted(grid, 0, 60, false, 0) == 0);
    CHECK(Plan::granted(grid, 60, 0, false, 0) == 0);
    // stretching goes up the divisors and ends at the large window
    CHECK(Plan::granted(grid, 60, 60, false, 1) == 3);
    CHECK(Plan::granted(grid, 60, 60, false, 2) == 5);
    CHECK(Plan::granted(grid, 60, 60, false, 3) == 15);
    CHECK(Plan::granted(grid, 60, 60, false, 9) == 15);
    CHECK(Plan::granted(grid, 1800, 60, false, 5) == 30);

    const qint64 start = grid.tickOf(1800000000000LL);
    const qint64 day = 24 * 60;
    // three applications over a day: every wakeup of the slower ones is one of the fastest
    QList<App> apps{{60, 60}, {300, 60}, {900, 60}};
    int wakeups = simulate(grid, apps, start, day, [](qint64) { return false; });
    CHECK(wakeups == day);
    CHECK(apps[0].runs == day && apps[1].runs == day / 5 && apps[2].runs == day / 15);
    for (const App &app : apps) {
        CHECK(app.longestGap <= app.ticks);
    }
    // without the fast one: 5 and 15 minutes meet, one wakeup per 5 minutes
    apps = {{300, 60}, {900, 60}, {3600, 60}};
    wakeups = simulate(grid, apps, start, day, [](qint64) { return false; });
    CHECK(wakeups == day / 5);
    CHECK(apps[2].runs == 24);
    // only applications of the large window: one wakeup per 15 minutes
    apps = {{900, 900}, {1000, 900}, {60, 900, true}};
    wakeups = simulate(grid, apps, start, day, [](qint64) { return false; });
    CHECK(wakeups == day / 15);
    // every seventh wakeup comes 3 ticks late: runs are caught up, later ones stay on the grid
    apps = {{60, 60}, {300, 60}, {900, 60}};
    int n = 0;
    wakeups = simulate(grid, apps, start, day, [&n](qint64) { return ++n % 7 == 0; });
    for (const App &app : apps) {
        CHECK(app.longestGap <= app.ticks + 3);
        CHECK(app.lastRun > start + day - 2 * app.ticks);
    }
    // another grid: 10 s ticks, large every 6
    const Plan::Grid small{10, 6};
    CHECK(Plan::granted(small, 25, 10, false, 0) == 2);
    CHECK(Plan::granted(small, 25, 10, false, 1) == 3);
    CHECK(Plan::granted(small, 25, 10, false, 2) == 6);
    CHECK(Plan::granted(small, 100, 10, false, 0) == 6);
    CHECK(Plan::granted(small, 130, 10, false, 0) == 12);

    std::printf(failures ? "%d checks failed\n" : "plan: all checks passed\n", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
