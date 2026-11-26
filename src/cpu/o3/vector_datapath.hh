#ifndef __CPU_O3_VECTOR_DATAPATH_HH__
#define __CPU_O3_VECTOR_DATAPATH_HH__
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <initializer_list>

namespace gem5::o3
{
// Preserve source identity rather than compacting around removed operands.
// Unary/VI data is target vs2; preservation/store data is target vs3.
inline int
vectorReadSlot(uint32_t encoding, int source, int old, int mask, bool memory, bool store)
{
    if (source == mask)
        return -1;
    if (source == old)
        return 2;
    if (memory) {
        if (store && source == 1)
            return ((encoding >> 26) & 3) ? 1 : 2;
        return source < 3 ? source : -1;
    }
    const unsigned f3 = (encoding >> 12) & 7;
    const unsigned f6 = encoding >> 26;
    if (f6 == 0x17) {
        if (f3 == 3)
            return -1;  // immediate broadcast
        if ((f3 == 0 || f3 == 4 || f3 == 5) && source == 1)
            return -1;  // broadcast's vs2 is not a real data input
    }
    if (old == 1)
        return source == 0 ? 1 : -1;
    return source < 3 ? source : -1;
}

inline bool
vectorNeedsRf(bool explicit_forward, uint64_t now, uint64_t expires)
{
    return !explicit_forward || now > expires;
}
class VectorDatapath
{
  public:
    struct Request
    {
        uint64_t owner = 0;
        unsigned tid = 0;
        int unit = -1;
        unsigned reads = 0;
        int wb = -1;
        uint64_t tick = 0;
    };
    struct Slot
    {
        uint64_t owner = 0;
        unsigned tid = 0;
        uint64_t tick = 0;
        bool consumed = false;
    };
    static constexpr unsigned Window = 128;
    static constexpr unsigned MaxRequests = 32;
    static constexpr unsigned VlRead = 1U << 3;
    static int readGroup(int u)
    {
        if (u == 0 || u == 1)
            return 0;
        if (u >= 2 && u <= 4)
            return 1;
        if (u == 7 || u == 8)
            return u - 5;
        return -1;
    }
    static int writePort(int u)
    {
        constexpr int p[] = {0, 0, 1, 2, 3, 2, 3, 4, 5};
        return u >= 0 && u < 9 ? p[u] : -1;
    }
    static unsigned priority(int u, bool vl = false)
    {
        if (vl && u == 4) return 2;
        return u == 1 || u == 3 || u == 4 ? 1 : 0;
    }

  private:
    std::array<std::array<Slot, Window>, 6> writes{};
    std::array<Request, MaxRequests> planned{};
    std::array<unsigned, MaxRequests> blocked{};
    std::array<unsigned, MaxRequests> readConflicts{};
    unsigned count = 0;
    uint64_t now = 0;
    bool writeEnabled = false;

  public:
    void begin(uint64_t cycle)
    {
        now = cycle;
        for (auto &p : writes)
            for (auto &s : p)
                if (s.owner && s.tick < now)
                    s = {};
    }
    void plan(const std::array<Request, MaxRequests> &input, unsigned n, bool rd, bool wr,
              bool vl = false)
    {
        assert(n <= MaxRequests);
        count = n;
        planned = input;
        writeEnabled = wr;
        blocked.fill(0);
        readConflicts.fill(0);
        // This is a model-mode choice, independent of unrelated requests.
        // The enabled VL model distinguishes the divider's third RF rank.
        std::sort(planned.begin(), planned.begin() + count, [vl](const auto &a, const auto &b) {
            return priority(a.unit, vl) != priority(b.unit, vl) ?
                priority(a.unit, vl) < priority(b.unit, vl) : a.owner < b.owner;
        });
        std::array<unsigned, 4> reads{};
        for (unsigned i = 0; i < count; ++i) {
            const auto &r = planned[i];
            int g = readGroup(r.unit);
            if (rd && g >= 0 && (reads[g] & r.reads)) {
                blocked[i] |= 1;
                readConflicts[i] = reads[g] & r.reads;
            }
            if (wr && r.wb >= 0) {
                assert(r.wb < 6 && r.tick >= now && r.tick - now < Window);
                const auto &s = writes[r.wb][r.tick % Window];
                if (s.owner && s.tick == r.tick && s.owner != r.owner)
                    blocked[i] |= 2;
                for (unsigned j = 0; j < i; ++j)
                    if (!blocked[j] && planned[j].wb == r.wb && planned[j].tick == r.tick)
                        blocked[i] |= 2;
            }
            if (!blocked[i] && rd && g >= 0)
                reads[g] |= r.reads;
        }
    }
    void plan(std::initializer_list<Request> input, bool rd, bool wr, bool vl = false)
    {
        assert(input.size() <= MaxRequests);
        std::array<Request, MaxRequests> data{};
        std::copy(input.begin(), input.end(), data.begin());
        plan(data, input.size(), rd, wr, vl);
    }
    unsigned reason(uint64_t owner) const
    {
        for (unsigned i = 0; i < count; ++i)
            if (planned[i].owner == owner)
                return blocked[i];
        return 0;
    }
    bool allowed(uint64_t owner) const { return reason(owner) == 0; }
    unsigned readConflict(uint64_t owner) const
    {
        for (unsigned i = 0; i < count; ++i)
            if (planned[i].owner == owner) return readConflicts[i];
        return 0;
    }
    bool commit(uint64_t owner)
    {
        for (unsigned i = 0; i < count; ++i) {
            const auto &r = planned[i];
            if (r.owner != owner)
                continue;
            if (blocked[i])
                return false;
            if (!writeEnabled || r.wb < 0)
                return true;
            auto &s = writes[r.wb][r.tick % Window];
            if (s.owner && s.tick == r.tick && s.owner != owner)
                return false;
            s = {owner, r.tid, r.tick, false};
            return true;
        }
        return true;
    }
    bool writeAvailable(uint64_t owner, unsigned port, uint64_t tick) const
    {
        assert(port < writes.size());
        const auto &slot = writes[port][tick % Window];
        return !slot.owner || slot.tick != tick ||
               (slot.owner == owner && !slot.consumed);
    }
    bool takeWrite(uint64_t owner, unsigned tid, unsigned port, uint64_t tick)
    {
        if (!writeAvailable(owner, port, tick))
            return false;
        auto &s = writes[port][tick % Window];
        s = {owner, tid, tick, true};
        return true;
    }
    template<class P>
    unsigned eraseIf(P pred)
    {
        unsigned n = 0;
        for (auto &p : writes)
            for (auto &s : p)
                if (s.owner && !s.consumed && pred(s)) {
                    s = {};
                    ++n;
                }
        return n;
    }
    bool cancel(uint64_t owner)
    {
        return eraseIf([owner](const auto &s) { return s.owner == owner; }) != 0;
    }
    bool complete(uint64_t owner)
    {
        for (auto &p : writes)
            for (auto &s : p)
                if (s.owner == owner && !s.consumed) {
                    s = {};
                    return true;
                }
        return false;
    }
    unsigned outstanding() const
    {
        unsigned n = 0;
        for (const auto &p : writes)
            for (const auto &s : p)
                n += s.owner && !s.consumed;
        return n;
    }
};
}
#endif
