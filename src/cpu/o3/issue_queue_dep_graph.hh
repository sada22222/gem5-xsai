#ifndef __CPU_O3_ISSUE_QUEUE_DEP_GRAPH_HH__
#define __CPU_O3_ISSUE_QUEUE_DEP_GRAPH_HH__

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace gem5::o3::detail
{

template <typename InstPtr>
std::size_t
eraseDependencyEdges(std::vector<std::pair<uint8_t, InstPtr>> &edges,
                     uint8_t src_idx, const InstPtr &consumer)
{
    const auto old_size = edges.size();
    edges.erase(std::remove_if(edges.begin(), edges.end(),
                               [src_idx, &consumer](const auto &edge) {
                                   return edge.first == src_idx &&
                                          edge.second == consumer;
                               }),
                edges.end());
    return old_size - edges.size();
}

inline bool
shouldRetryOldVdElimination(bool source_already_ready, bool scheduled,
                            bool issued)
{
    return source_already_ready && !scheduled && !issued;
}

} // namespace gem5::o3::detail

#endif // __CPU_O3_ISSUE_QUEUE_DEP_GRAPH_HH__
