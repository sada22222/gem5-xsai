#ifndef __CPU_O3_VECTOR_DIVIDE_QUEUE_HH__
#define __CPU_O3_VECTOR_DIVIDE_QUEUE_HH__

#include <array>
#include <cassert>
#include <cstdint>
#include <utility>

namespace gem5::o3 {

// One uncertain-latency execution owner and at most one preceding input
// holding entry. Reservations include the native IQ->FU scheduling pipeline.
// Integer divide and FP divide/sqrt share this same queue and busy state.
template<class Payload>
class VectorDivideQueue
{
  public:
    enum class Stage { Reserved, Buffered, Active, Cooling };
    struct Slot
    {
        uint64_t owner = 0;
        unsigned tid = 0;
        Payload payload{};
        Stage stage = Stage::Reserved;
        bool started = false;
        uint64_t release = 0;
    };

  private:
    std::array<Slot, 2> slots{};
    unsigned count = 0;
    unsigned capacity;

    void erase(unsigned index)
    {
        assert(index < count);
        for (unsigned i = index; i + 1 < count; ++i)
            slots[i] = std::move(slots[i + 1]);
        slots[--count] = {};
    }

  public:
    explicit VectorDivideQueue(unsigned capacity = 2) : capacity(capacity)
    { assert(capacity >= 1 && capacity <= slots.size()); }

    unsigned size() const { return count; }
    bool empty() const { return count == 0; }
    bool full() const { return count == capacity; }
    Slot* front() { return count ? &slots[0] : nullptr; }
    const Slot* front() const { return count ? &slots[0] : nullptr; }
    Slot* find(uint64_t owner)
    {
        for (unsigned i = 0; i < count; ++i)
            if (slots[i].owner == owner) return &slots[i];
        return nullptr;
    }
    bool reserve(uint64_t owner, unsigned tid, const Payload& payload)
    {
        if (find(owner)) return true;
        if (count == capacity) return false;
        slots[count++] = {owner, tid, payload, Stage::Reserved, false, 0};
        return true;
    }
    bool arrive(uint64_t owner)
    {
        auto* slot = find(owner);
        if (!slot || slot->stage != Stage::Reserved) return false;
        slot->stage = Stage::Buffered;
        return true;
    }
    bool runnable() const
    { return count && slots[0].stage == Stage::Buffered; }
    bool start(uint64_t owner)
    {
        if (!runnable() || slots[0].owner != owner) return false;
        slots[0].stage = Stage::Active;
        return true;
    }
    bool take(uint64_t owner)
    {
        if (!count || slots[0].owner != owner || slots[0].started ||
            slots[0].stage != Stage::Active) return false;
        slots[0].started = true;
        return true;
    }
    bool finish(uint64_t owner, uint64_t release)
    {
        if (!count || slots[0].owner != owner || !slots[0].started ||
            slots[0].stage != Stage::Active) return false;
        slots[0].stage = Stage::Cooling;
        slots[0].release = release;
        return true;
    }
    void advance(uint64_t now)
    {
        if (count && slots[0].stage == Stage::Cooling &&
            slots[0].release <= now) erase(0);
    }
    bool cancel(uint64_t owner)
    {
        for (unsigned i = 0; i < count; ++i) {
            if (slots[i].owner != owner) continue;
            erase(i);
            return true;
        }
        return false;
    }
    template<class Predicate>
    unsigned eraseIf(Predicate predicate)
    {
        unsigned removed = 0;
        for (unsigned i = 0; i < count;) {
            if (predicate(slots[i])) { erase(i); ++removed; }
            else ++i;
        }
        return removed;
    }
    bool executionBusy() const
    {
        // Promotion precedes actual FU take; only started owners occupy
        // execution. Cooling retains ownership until advance releases it.
        return count && slots[0].started &&
            (slots[0].stage == Stage::Active ||
             slots[0].stage == Stage::Cooling);
    }
    bool inputWaiting() const
    {
        for (unsigned i = 0; i < count; ++i)
            if (slots[i].stage == Stage::Buffered) return true;
        return false;
    }
};
struct VectorDividePruneCounts
{
    unsigned squashed = 0;
    unsigned canceled = 0;
};

// Squash wins when an owner carries both flags. Physical removal precedes
// any later callback, so one owner cannot contribute to both observations.
template<class Resource, class Squashed, class Canceled>
VectorDividePruneCounts
pruneVectorDivideResource(Resource& resource, Squashed squashed, Canceled canceled)
{
    VectorDividePruneCounts counts;
    counts.squashed = resource.eraseIf(squashed);
    counts.canceled = resource.eraseIf(canceled);
    return counts;
}

// Shared by Scheduler admission and the focused allocation-policy tests.
template<class Resources>
typename Resources::value_type*
selectVectorDivideResource(Resources& resources, uint64_t owner)
{
    for (auto& resource : resources)
        if (resource.find(owner)) return &resource;
    // Preserve FIFO ownership, but distribute new owners across idle units
    // before consuming another unit's input slot. Equal sizes keep order.
    typename Resources::value_type* best = nullptr;
    for (auto& resource : resources) {
        if (!resource.full() && (!best || resource.size() < best->size()))
            best = &resource;
    }
    return best;
}
} // namespace gem5::o3
#endif
