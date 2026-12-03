#ifndef __CPU_O3_VECTOR_MERGE_HH__
#define __CPU_O3_VECTOR_MERGE_HH__

#include <array>
#include <cassert>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

namespace gem5::o3
{

// One entry per data uop, retained across native cache/forwarding retries.
// Load/store pools are independent. No data-path or memory latency is modeled
// here: complete() supplies the merge-result deadline after native completion.
template<class Item>
class VectorMergeQueue
{
    using ReadyMap = std::multimap<uint64_t, uint64_t>;
    struct Entry
    {
        bool load;
        Item item;
        bool completed = false;
        typename ReadyMap::iterator ready{};
        unsigned slot = 0;
    };

    const unsigned capacity;
    const unsigned oldestReserve;
    std::array<unsigned, 2> used{};
    std::array<ReadyMap, 2> ready;
    std::unordered_map<uint64_t, Entry> entries;
    const unsigned returnBanks;
    std::deque<unsigned> freeLoads;
    std::vector<bool> releaseMask;
    std::vector<unsigned> selectedReturns;
    unsigned pendingReturns = 0;

    void releaseSlot(const Entry &entry)
    {
        if (returnBanks && entry.load) {
            releaseMask[entry.slot] = true;
            ++pendingReturns;
        }
    }

    static unsigned pool(bool load) { return load ? 0 : 1; }

  public:
    explicit VectorMergeQueue(unsigned entries_per_pool,
                              unsigned oldest_reserve = 1,
                              unsigned load_return_banks = 0)
        : capacity(entries_per_pool),
          oldestReserve(capacity ? oldest_reserve : 0),
          returnBanks(load_return_banks),
          releaseMask(returnBanks ? capacity : 0)
    {
        assert(!capacity || (oldestReserve > 0 && oldestReserve <= capacity));
        clear();
    }

    unsigned freeCount(bool load) const
    {
        return load && returnBanks ? freeLoads.size() : capacity - occupancy(load);
    }

    void advanceReturns()
    {
        if (!pendingReturns)
            return;
        for (unsigned slot : selectedReturns) {
            freeLoads.push_back(slot);
            --pendingReturns;
        }
        selectedReturns.clear();
        for (unsigned bank = 0; bank < returnBanks; ++bank) {
            for (unsigned slot = bank; slot < capacity; slot += returnBanks) {
                if (releaseMask[slot]) {
                    releaseMask[slot] = false;
                    selectedReturns.push_back(slot);
                    break;
                }
            }
        }
    }

    bool
    admit(uint64_t sequence, bool load, const Item &item,
          bool is_lsq_head)
    {
        const auto old = entries.find(sequence);
        if (old != entries.end()) {
            assert(old->second.load == load);
            return true;
        }
        // Leave configured headroom inside the existing capacity. An actual
        // LSQ head can use it to break a younger replay/older retirement cycle.
        if (freeCount(load) <= (is_lsq_head ? 0 : oldestReserve))
            return false;
        auto owner = entries.emplace(sequence, Entry{load, item}).first;
        if (load && returnBanks) {
            owner->second.slot = freeLoads.front();
            freeLoads.pop_front();
        }
        ++used[pool(load)];
        return true;
    }

    bool contains(uint64_t sequence) const { return entries.count(sequence); }
    unsigned occupancy(bool load) const { return used[pool(load)]; }
    bool empty() const { return entries.empty() && !pendingReturns; }

    bool
    complete(uint64_t sequence, uint64_t result_tick)
    {
        auto found = entries.find(sequence);
        assert(found != entries.end());
        auto &entry = found->second;
        if (entry.completed)
            return false;
        entry.completed = true;
        entry.ready = ready[pool(entry.load)].emplace(result_tick, sequence);
        return true;
    }

    std::optional<Item>
    popReady(bool load, uint64_t now)
    {
        auto &queue = ready[pool(load)];
        if (queue.empty() || queue.begin()->first > now)
            return std::nullopt;
        const auto sequence = queue.begin()->second;
        const auto found = entries.find(sequence);
        assert(found != entries.end());
        Item item = found->second.item;
        releaseSlot(found->second);
        entries.erase(found);
        queue.erase(queue.begin());
        assert(used[pool(load)] != 0);
        --used[pool(load)];
        return item;
    }

    template<class Predicate>
    unsigned
    removeIf(Predicate predicate)
    {
        unsigned removed = 0;
        for (auto it = entries.begin(); it != entries.end();) {
            auto &entry = it->second;
            if (!predicate(entry.item)) {
                ++it;
                continue;
            }
            if (entry.completed)
                ready[pool(entry.load)].erase(entry.ready);
            --used[pool(entry.load)];
            releaseSlot(entry);
            it = entries.erase(it);
            ++removed;
        }
        return removed;
    }

    void
    clear()
    {
        entries.clear();
        for (auto &queue : ready)
            queue.clear();
        used.fill(0);
        freeLoads.clear();
        for (unsigned slot = 0; slot < releaseMask.size(); ++slot) {
            releaseMask[slot] = false;
            freeLoads.push_back(slot);
        }
        pendingReturns = 0;
        selectedReturns.clear();
    }
};

} // namespace gem5::o3

#endif
