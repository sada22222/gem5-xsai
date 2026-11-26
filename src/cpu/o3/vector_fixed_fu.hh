#ifndef __CPU_O3_VECTOR_FIXED_FU_HH__
#define __CPU_O3_VECTOR_FIXED_FU_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <initializer_list>

#include "arch/riscv/vector_timing.hh"

namespace gem5::o3 {

inline unsigned
vectorFixedFuMask(RiscvISA::VectorTimingFU fu)
{
    using F = RiscvISA::VectorTimingFU;
    switch (fu) {
      case F::IntAlu: case F::FpMul: return (1U << 0) | (1U << 2);
      case F::IntMul: case F::Permute: return 1U << 0;
      case F::FpAlu: return (1U << 1) | (1U << 3);
      case F::FpConvert: case F::Misc: case F::FpExp:
      case F::KeepVl: return 1U << 1;
      default: return 0;
    }
}

// Four fixed target VFEX launch slots. Per-cycle matching never changes IQ
// routing, operand readiness or result latency. Outstanding records identify
// native scheduling-pipeline owners only; they do not occupy future cycles.
class VectorFixedFuAllocator
{
  public:
    struct Request
    {
        uint64_t owner = 0;
        RiscvISA::VectorTimingFU fu = RiscvISA::VectorTimingFU::None;
        unsigned tid = 0;
        unsigned allowedUnits = 0xf;
    };
    struct Grant
    {
        uint64_t owner = 0;
        unsigned tid = 0;
        int unit = -1;
        uint64_t epoch = 0;
    };
    static constexpr unsigned MaxRequests = 4;
    // Native retained four IQs, three issue stages, plus consumer boundary.
    static constexpr unsigned MaxOutstanding = 16;

  private:
    std::array<Request, MaxRequests> requests{};
    unsigned requestCount = 0;
    std::array<int, 4> assignments{{-1,-1,-1,-1}};
    std::array<Grant, MaxOutstanding> grants{};

    bool assign(unsigned index, unsigned& visited)
    {
        const unsigned mask = vectorFixedFuMask(requests[index].fu) &
                              requests[index].allowedUnits;
        // Prefer a free eligible slot before disturbing an older assignment.
        for (unsigned u = 0; u < 4; ++u) {
            if ((mask & (1U << u)) && assignments[u] == -1) {
                assignments[u] = index;
                return true;
            }
        }
        for (unsigned u = 0; u < 4; ++u) {
            if (!(mask & (1U << u)) || (visited & (1U << u))) continue;
            visited |= 1U << u;
            const unsigned older = assignments[u];
            if (assign(older, visited)) {
                assignments[u] = index;
                return true;
            }
        }
        return false;
    }

  public:
    void plan(const std::array<Request, MaxRequests>& input, unsigned count)
    {
        assert(count <= MaxRequests);
        requests = input;
        requestCount = count;
        std::sort(requests.begin(), requests.begin() + count,
                  [](const auto& a, const auto& b) { return a.owner < b.owner; });
        assignments.fill(-1);
        for (unsigned i = 0; i < count; ++i) {
            unsigned visited = 0;
            assign(i, visited);
        }
    }
    void plan(std::initializer_list<Request> input)
    {
        assert(input.size() <= MaxRequests);
        std::array<Request, MaxRequests> data{};
        std::copy(input.begin(), input.end(), data.begin());
        plan(data, input.size());
    }
    unsigned planned() const
    {
        unsigned n = 0;
        for (int a : assignments) n += a >= 0;
        return n;
    }
    int unit(uint64_t owner) const
    {
        for (unsigned u = 0; u < assignments.size(); ++u)
            if (assignments[u] >= 0 &&
                requests[assignments[u]].owner == owner) return u;
        return -1;
    }
    bool commit(uint64_t owner, uint64_t epoch)
    {
        const int u = unit(owner);
        if (u < 0) return false;
        for (const auto& g : grants) if (g.owner == owner) return false;
        unsigned tid = 0;
        for (unsigned i = 0; i < requestCount; ++i)
            if (requests[i].owner == owner) tid = requests[i].tid;
        for (auto& g : grants) {
            if (g.unit >= 0) continue;
            g = {owner, tid, u, epoch};
            return true;
        }
        return false;
    }
    int consume(uint64_t owner)
    {
        for (auto& g : grants) {
            if (g.unit < 0 || g.owner != owner) continue;
            const int u = g.unit;
            g = {};
            return u;
        }
        return -1;
    }
    bool cancel(uint64_t owner) { return consume(owner) >= 0; }
    template<class Predicate>
    unsigned eraseIf(Predicate pred)
    {
        unsigned n = 0;
        for (auto& g : grants) {
            if (g.unit < 0 || !pred(g)) continue;
            g = {};
            ++n;
        }
        return n;
    }
    unsigned outstanding() const
    {
        unsigned n = 0;
        for (const auto& g : grants) n += g.unit >= 0;
        return n;
    }
};
} // namespace gem5::o3
#endif
