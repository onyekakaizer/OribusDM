/* OribusDM - PS4 download manager
 * chunk_plan.hpp - byte-range partitioning for the multi-connection engine.
 *
 * Kept header-only and console-independent so the arithmetic that splits a file
 * across kMaxConnections connections can be unit tested on a workstation: every
 * byte must be covered exactly once, with the remainder folded into the final
 * chunk.
 */
#ifndef ORIBUS_CHUNK_PLAN_HPP
#define ORIBUS_CHUNK_PLAN_HPP

#include <cstdint>

#include "oribus.hpp"

namespace oribus {

struct ChunkPlan
{
    int count = 1;
    bool ranged = false;
    uint64_t start[kMaxConnections] = {};
    uint64_t end[kMaxConnections] = {};
    uint64_t total = 0;
};

// Split [0, total) into up to kMaxConnections contiguous ranges.
// - total == 0 (unknown length / chunked): one open-ended chunk [0, UINT64_MAX)
// - !ranged_supported or total < kMinRangedSize: one chunk covering the file
// - otherwise: `connections` chunks, remainder added to the last one
inline ChunkPlan plan_chunks(uint64_t total, bool ranged_supported, int connections = kMaxConnections)
{
    ChunkPlan plan;
    plan.total = total;

    if (connections < 1)
        connections = 1;
    if (connections > kMaxConnections)
        connections = kMaxConnections;

    const bool use_ranges = ranged_supported && total >= kMinRangedSize && total > 0;

    if (!use_ranges)
    {
        plan.count = 1;
        plan.ranged = false;
        plan.start[0] = 0;
        plan.end[0] = total > 0 ? total - 1 : UINT64_MAX;
        return plan;
    }

    plan.count = connections;
    plan.ranged = true;

    const uint64_t base = total / static_cast<uint64_t>(connections);
    uint64_t offset = 0;

    for (int i = 0; i < plan.count; ++i)
    {
        const bool last = (i == plan.count - 1);
        const uint64_t size = last ? (total - offset) : base;
        plan.start[i] = offset;
        plan.end[i] = offset + size - 1;
        offset += size;
    }

    return plan;
}

} // namespace oribus

#endif // ORIBUS_CHUNK_PLAN_HPP
