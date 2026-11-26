#ifndef __MEM_CACHE_MATRIX_RMW_HH__
#define __MEM_CACHE_MATRIX_RMW_HH__

#include <cstdint>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/statistics.hh"
#include "mem/cache/cache_blk.hh"
#include "mem/packet.hh"

namespace gem5::matrix
{

/** A POU-protected masked write, including RMW reuse, invalidates snoops. */
inline bool
isProtectedStoreSnoop(const PacketPtr pkt)
{
    return pkt->cmd == MemCmd::WriteReq && pkt->req->hasXsMetadata() &&
           pkt->req->getXsMetadata().matrixStoreProtected;
}

/** Only the original data target, never a Cache-generated coherence packet. */
inline bool
isRmwCRead(const PacketPtr pkt)
{
    if (pkt->cmd != MemCmd::ReadReq || pkt->fromCache() ||
        !pkt->req->hasXsMetadata()) {
        return false;
    }
    const auto metadata = pkt->req->getXsMetadata();
    return metadata.matrixTask() && metadata.matrixModify() &&
           metadata.matrixRmwAcquire;
}

/** Bounded hints on real blocks. Cache coherence remains the permission owner. */
class RmwController : public statistics::Group
{
  public:
    enum class Revoke { Probe, Upstream, Invalidate, Store };

    RmwController(statistics::Group *parent, bool retention,
                  unsigned sets, unsigned max_ways);

    void access(PacketPtr pkt, CacheBlk *blk);
    bool service(PacketPtr pkt, CacheBlk *blk, bool temporary);
    bool victimEligible(CacheBlk *blk);
    void revoke(CacheBlk *blk, Revoke reason);
    void startStore(CacheBlk *blk, int port, uint64_t id);
    void finishStore(int port, uint64_t id);
    bool retained(const CacheBlk *blk) const;

  private:
    struct Entry
    {
        Addr tag;
        bool secure;
        uint64_t generation;
        Tick since;
    };
    const bool enableRetention;
    const unsigned maxWays;
    uint64_t nextGeneration = 0;
    std::vector<unsigned> perSet;
    std::unordered_map<const CacheBlk *, Entry> blocks;
    // Only active store handoffs, removed at final response delivery.
    std::set<std::pair<int, uint64_t>> stores;

    statistics::Scalar acquireHits;
    statistics::Scalar acquireUpgrades;
    statistics::Scalar acquireMisses;
    statistics::Scalar services;
    statistics::Scalar admissions;
    statistics::Scalar repeated;
    statistics::Scalar denied;
    statistics::Scalar temporaryDenied;
    statistics::Scalar occupancy;
    statistics::Scalar occupancyMax;
    statistics::Scalar maxWaysPerSet;
    statistics::Scalar victimExcluded;
    statistics::Scalar probeRevoked;
    statistics::Scalar upstreamRevoked;
    statistics::Scalar invalidated;
    statistics::Scalar residenceTicks;
    statistics::Scalar storeHandoffs;
    statistics::Scalar storeCompleted;
    statistics::Scalar storeReacquires;
};

} // namespace gem5::matrix

#endif // __MEM_CACHE_MATRIX_RMW_HH__
