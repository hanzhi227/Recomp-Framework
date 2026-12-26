// The barriers between accesses of one resource in one compute pass. d3d11.relaxedBarriers leaves out only
// kBarrierTypeWaWWriteOnly, so that bit may stand only between two accesses that write and do not read.
#include "dxmt_deptrack.hpp"
#include <cstdio>

int main() {
    using namespace dxmt;
    enum { READ = -1, READ_WRITE = 1, WRITE = 2 };
    const struct { int access; unsigned barrier; const char *what; } steps[] = {
        { WRITE, 0, "first write" },
        { WRITE, kBarrierTypeWaWWriteOnly, "write after write" },
        { READ_WRITE, kBarrierTypeWaW, "read-write after write" },
        { WRITE, kBarrierTypeWaW, "write after read-write" },
        { READ, kBarrierTypeRW, "read after write" },
        { WRITE, kBarrierTypeRW, "write after read" },
        { WRITE, kBarrierTypeWaWWriteOnly, "write after write again" },
    };
    GenericAccessTracker resource;
    int failures = 0;
    for (auto &step : steps) {
        FenceSet waits;
        EncoderBarrierState state;
        if (step.access == READ)
            resource.accessShared(100, waits, state);
        else
            resource.accessExclusive(100, waits, state, (unsigned)step.access);
        bool good = state.barrierSet == step.barrier;
        failures += !good;
        fprintf(stderr, "%-6s %s: barrier %d\n", good ? "ok" : "FAILED", step.what, (int)state.barrierSet);
    }
    return failures != 0;
}
