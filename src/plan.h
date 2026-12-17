// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QtGlobal>

#include <algorithm>

// The time grid of the windows, without any I/O.
//
// Time is counted in ticks of tickS seconds since the epoch. Every largeEvery-th tick is a large window. A
// registration runs every `granted` ticks at the ticks that are a multiple of it, so that registrations with
// different intervals meet: short intervals are divisors of largeEvery, long ones multiples of it.
namespace Plan
{
struct Grid {
    uint tickS = 60;
    uint largeEvery = 15;

    qint64 tickOf(qint64 ms) const { return ms / (qint64(tickS) * 1000); }
    qint64 timeOf(qint64 tick) const { return tick * qint64(tickS) * 1000; }
    uint largeS() const { return tickS * largeEvery; }
    bool isLarge(qint64 tick) const { return tick % largeEvery == 0; }
};

// largest divisor of largeEvery that is at most ticks (at least 1)
inline uint divisorBelow(const Grid &grid, uint ticks)
{
    for (uint d = std::min(ticks, grid.largeEvery); d > 1; --d) {
        if (grid.largeEvery % d == 0) {
            return d;
        }
    }
    return 1;
}

// smallest divisor of largeEvery that is at least ticks
inline uint divisorAbove(const Grid &grid, uint ticks)
{
    for (uint d = std::max(ticks, 1u); d < grid.largeEvery; ++d) {
        if (grid.largeEvery % d == 0) {
            return d;
        }
    }
    return grid.largeEvery;
}

// Interval in ticks a registration gets, 0 for no regular runs.
//   requestedS: longest time between two runs the application accepts, 0 for none
//   minS:       shortest interval it may have, 0 if it may not run regularly
//   largeOnly:  only in large windows
//   stretch:    steps the interval was stretched by because runs took longer than their time
// The interval is rounded down to the grid (never longer than requested), but not below minS; stretching goes up
// the divisors of largeEvery and ends at the large window.
inline uint granted(const Grid &grid, quint64 requestedS, uint minS, bool largeOnly, uint stretch)
{
    if (!requestedS || !minS) {
        return 0;
    }
    const quint64 wantS = std::max<quint64>(requestedS, minS);
    const quint64 wantTicks = std::max<quint64>(wantS / grid.tickS, 1);
    if (largeOnly || wantTicks >= grid.largeEvery) {
        const quint64 windows = std::max<quint64>(wantTicks / grid.largeEvery, 1);
        return uint(std::min<quint64>(windows * grid.largeEvery, 0x7fffffff));
    }
    uint ticks = divisorBelow(grid, uint(wantTicks));
    const uint floorTicks = divisorAbove(grid, (minS + grid.tickS - 1) / grid.tickS);
    ticks = std::max(ticks, floorTicks);
    for (uint i = 0; i < stretch && ticks < grid.largeEvery; ++i) {
        ticks = divisorAbove(grid, ticks + 1);
    }
    return ticks;
}

// A registration with interval `ticks` whose last run covered the tick lastRun is due at `tick`: its place on the
// grid, or overdue because a tick was missed.
inline bool due(uint ticks, qint64 lastRun, qint64 tick)
{
    if (!ticks || lastRun >= tick) {
        return false;
    }
    return tick % ticks == 0 || tick - lastRun >= ticks;
}

// first tick after `tick` at which it is due
inline qint64 nextDue(uint ticks, qint64 lastRun, qint64 tick)
{
    if (!ticks) {
        return 0;
    }
    const qint64 from = std::max(tick, lastRun);
    return (from / ticks + 1) * ticks;
}
}
