#ifndef __CPU_O3_VECTOR_VLSU_FRONT_HH__
#define __CPU_O3_VECTOR_VLSU_FRONT_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace gem5::o3
{
inline bool
vectorVlsuLoadBlocked(unsigned free, unsigned watermark, bool ordered,
                      bool actual_head)
{
    return (free <= watermark || ordered) && !actual_head;
}

// Keep blocked native memory in its original bounded scheduler ready set,
// while allowing unrelated compute and other memory ports to execute now.
template<class Item, class Eligible>
std::optional<Item>
takeLastEligibleVlsuCandidate(std::vector<Item> &items, Eligible eligible)
{
    for (size_t i = items.size(); i > 0;) {
        const size_t index = --i;
        if (!eligible(items[index])) continue;
        Item item = items[index];
        if (index == items.size() - 1) items.pop_back();
        else items.erase(items.begin() + index);
        return item;
    }
    return std::nullopt;
}

// Actual native-start budget includes scalar and replay traffic already
// produced by the original IQ paths. First frontend outputs use spare slots.
class VectorVlsuNativeBudget
{
    const std::array<unsigned, 2> limits;
    std::array<unsigned, 2> used{};
    std::vector<bool> loadUsed;
    std::array<std::vector<bool>, 2> frontUsed;
    std::optional<uint64_t> tick;
  public:
    VectorVlsuNativeBudget(unsigned loads, unsigned stores, unsigned lanes)
        : limits{loads, stores}, loadUsed(loads, false)
    {
        assert(loads && stores && lanes);
        for (auto &side : frontUsed) side.resize(lanes, false);
    }
    void begin(uint64_t now)
    {
        if (tick && *tick == now) return;
        tick = now; used.fill(0);
        std::fill(loadUsed.begin(), loadUsed.end(), false);
        for (auto &side : frontUsed) std::fill(side.begin(), side.end(), false);
    }
    bool canTake(bool load, unsigned pipe, std::optional<unsigned> lane) const
    {
        const unsigned p = load ? 0 : 1;
        if (used[p] >= limits[p]) return false;
        if (load && (pipe >= loadUsed.size() || loadUsed[pipe])) return false;
        return !lane || (*lane < frontUsed[p].size() && !frontUsed[p][*lane]);
    }
    bool take(bool load, unsigned pipe, std::optional<unsigned> lane)
    {
        if (!canTake(load, pipe, lane)) return false;
        ++used[load ? 0 : 1];
        if (load) loadUsed[pipe] = true;
        if (lane) frontUsed[load ? 0 : 1][*lane] = true;
        return true;
    }
};

// First-admission/split storage, shared by every native IQ. Scheduling flight
// occupies storage. Native replay bypasses this resource after its first take.
// All scans are bounded by configured frontend depth or ingress lane count.
template<class Item>
class VectorVlsuFront
{
  public:
    struct Entry
    {
        uint64_t sequence;
        unsigned tid;
        bool load;
        Item item;
        unsigned lane;
        std::optional<uint64_t> ready;
        uint64_t generation;
        unsigned splitStage = 0;
    };

  private:
    const std::array<unsigned, 2> capacity;
    const unsigned width;
    const unsigned oldestReserve;
    std::array<unsigned, 2> used{};
    std::array<std::vector<unsigned>, 2> laneUsed;
    std::vector<bool> granted;
    std::optional<uint64_t> grantTick;
    uint64_t nextGeneration = 0;
    std::unordered_map<uint64_t, Entry> entries;
    static unsigned pool(bool load) { return load ? 0 : 1; }

    std::optional<unsigned>
    availableLane(bool load, uint64_t now) const
    {
        const unsigned p = pool(load);
        std::optional<unsigned> best;
        for (unsigned lane = 0; lane < width; ++lane) {
            // Divide a non-multiple depth without inventing extra slots.
            const unsigned limit = capacity[p] / width +
                                   (lane < capacity[p] % width);
            if ((grantTick && *grantTick == now && granted[lane]) ||
                laneUsed[p][lane] >= limit)
                continue;
            if (!best || laneUsed[p][lane] < laneUsed[p][*best])
                best = lane;
        }
        return best;
    }

  public:
    VectorVlsuFront(unsigned loads, unsigned stores, unsigned lanes,
                    unsigned oldest_reserve)
        : capacity{loads, stores}, width(lanes), oldestReserve(oldest_reserve),
          granted(lanes, false)
    {
        assert(width && oldestReserve && oldestReserve <= loads && oldestReserve <= stores);
        for (auto &side : laneUsed)
            side.resize(width, 0);
    }

    bool contains(uint64_t sequence) const { return entries.count(sequence); }
    bool empty() const { return entries.empty(); }
    unsigned occupancy(bool load) const { return used[pool(load)]; }

    bool
    canReserve(uint64_t sequence, bool load, uint64_t now, bool head) const
    {
        if (contains(sequence)) return true;
        const unsigned p = pool(load);
        const unsigned limit = head ? capacity[p] : capacity[p] - oldestReserve;
        return used[p] < limit && availableLane(load, now).has_value();
    }

    bool
    reserveSlot(uint64_t sequence, unsigned tid, bool load, const Item &item,
                uint64_t now, bool head)
    {
        if (contains(sequence)) return true;
        if (!canReserve(sequence, load, now, head)) return false;
        const auto lane = availableLane(load, now).value();
        if (!grantTick || *grantTick != now) {
            grantTick = now;
            std::fill(granted.begin(), granted.end(), false);
        }
        granted[lane] = true;
        ++used[pool(load)];
        ++laneUsed[pool(load)][lane];
        entries.emplace(sequence, Entry{sequence, tid, load, item, lane, {}, ++nextGeneration});
        return true;
    }

    bool
    reserve(uint64_t sequence, unsigned tid, bool load, const Item &item,
            uint64_t now, bool head)
    {
        return reserveSlot(sequence, tid, load, item, now, head);
    }

    uint64_t generation(uint64_t sequence) const
    { return entries.at(sequence).generation; }
    unsigned lane(uint64_t sequence) const { return entries.at(sequence).lane; }

    bool
    arrive(uint64_t sequence, uint64_t deadline, uint64_t generation = 0)
    {
        auto found = entries.find(sequence);
        if (found == entries.end() || found->second.ready ||
            (generation && found->second.generation != generation)) return false;
        found->second.ready = deadline;
        return true;
    }

    bool
    erase(uint64_t sequence)
    {
        const auto found = entries.find(sequence);
        if (found == entries.end()) return false;
        const auto &e = found->second;
        --used[pool(e.load)];
        --laneUsed[pool(e.load)][e.lane];
        entries.erase(found);
        return true;
    }

    template<class InputReady, class Allocate>
    void advanceLoadStages(uint64_t now, uint64_t next, uint64_t native,
                           InputReady inputReady, Allocate allocate)
    {
        for (unsigned lane = 0; lane < width; ++lane) {
            Entry *s0 = nullptr;
            Entry *s1 = nullptr;
            for (auto &[sn, e] : entries) {
                if (!e.load || e.lane != lane || !e.ready || *e.ready > now)
                    continue;
                if (e.splitStage == 1 && (!s1 || sn < s1->sequence))
                    s1 = &e;
                if (e.splitStage == 0 && inputReady(e.item) &&
                    (!s0 || sn < s0->sequence))
                    s0 = &e;
            }
            if (s1) {
                if (!allocate(s1->item))
                    continue;
                s1->splitStage = 2;
                s1->ready = native;
            }
            if (s0) {
                s0->splitStage = 1;
                s0->ready = next;
            }
        }
    }

    template<class Eligible>
    std::optional<Item>
    takeReady(bool load, uint64_t now, Eligible eligible, bool afterSplit = false)
    {
        auto best = entries.end();
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            const auto &e = it->second;
            if (e.load != load || (afterSplit && e.splitStage != 2) ||
                !e.ready || *e.ready > now || !eligible(e.item))
                continue;
            if (best == entries.end() || e.sequence < best->second.sequence)
                best = it;
        }
        if (best == entries.end()) return std::nullopt;
        const Item item = best->second.item;
        erase(best->first);
        return item;
    }

    template<class Predicate>
    unsigned
    removeIf(Predicate predicate)
    {
        unsigned removed = 0;
        for (auto it = entries.begin(); it != entries.end();) {
            const auto &e = it->second;
            if (!predicate(e)) { ++it; continue; }
            --used[pool(e.load)];
            --laneUsed[pool(e.load)][e.lane];
            it = entries.erase(it);
            ++removed;
        }
        return removed;
    }

    void
    clear()
    {
        entries.clear(); used.fill(0); grantTick.reset();
        std::fill(granted.begin(), granted.end(), false);
        for (auto &side : laneUsed) std::fill(side.begin(), side.end(), 0);
    }
};
} // namespace gem5::o3
#endif
