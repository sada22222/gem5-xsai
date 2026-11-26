#ifndef __ARCH_RISCV_VECTOR_TIMING_HH__
#define __ARCH_RISCV_VECTOR_TIMING_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>

namespace gem5::RiscvISA
{
// Target: XSAI ee268923b7175d79a9d0183a0181a684ccec9487,
// VecDecoder.scala and FuConfig.scala. Result cycles use FU-input -> result;
// the O3 opLat convention adds one exactly once. FU routing is unchanged.
enum class VectorTimingFU : uint8_t
{
    None, IntAlu, IntMul, Permute, Misc, FpAlu, FpMul, FpConvert,
    FpExp, IntDiv, FpDiv, FpSqrt, KeepVl
};

inline VectorTimingFU
classifyVectorTiming(uint32_t encoding)
{
    using F = VectorTimingFU;
    if ((encoding & 0x7f) != 0x57) return F::None;
    // VSETVLI x0,x0 reads the previous VL; VSETIVLI and VSETVL retain
    // their separate configuration paths. Bits20..30 are immediate vtype.
    if ((encoding & 0x800fffffU) == 0x7057U) return F::KeepVl;
    const unsigned f3 = (encoding >> 12) & 7;
    const unsigned f6 = encoding >> 26;
    if (f3 == 1 && f6 == 0x13) {
        switch ((encoding >> 15) & 31) {
          case 0: return F::FpSqrt;
          case 1: case 2: return F::FpExp;
          case 4: case 5: return F::FpConvert;
          case 16: return F::FpAlu;
          default: return F::None;
        }
    }
    switch ((f3 << 6) | f6) {
      case 0x000: // funct3=0, funct6=0x00
      case 0x001: // funct3=0, funct6=0x01
      case 0x002: // funct3=0, funct6=0x02
      case 0x004: // funct3=0, funct6=0x04
      case 0x005: // funct3=0, funct6=0x05
      case 0x006: // funct3=0, funct6=0x06
      case 0x007: // funct3=0, funct6=0x07
      case 0x009: // funct3=0, funct6=0x09
      case 0x00a: // funct3=0, funct6=0x0a
      case 0x00b: // funct3=0, funct6=0x0b
      case 0x010: // funct3=0, funct6=0x10
      case 0x011: // funct3=0, funct6=0x11
      case 0x012: // funct3=0, funct6=0x12
      case 0x013: // funct3=0, funct6=0x13
      case 0x014: // funct3=0, funct6=0x14
      case 0x015: // funct3=0, funct6=0x15
      case 0x017: // funct3=0, funct6=0x17
      case 0x018: // funct3=0, funct6=0x18
      case 0x019: // funct3=0, funct6=0x19
      case 0x01a: // funct3=0, funct6=0x1a
      case 0x01b: // funct3=0, funct6=0x1b
      case 0x01c: // funct3=0, funct6=0x1c
      case 0x01d: // funct3=0, funct6=0x1d
      case 0x020: // funct3=0, funct6=0x20
      case 0x021: // funct3=0, funct6=0x21
      case 0x022: // funct3=0, funct6=0x22
      case 0x023: // funct3=0, funct6=0x23
      case 0x025: // funct3=0, funct6=0x25
      case 0x028: // funct3=0, funct6=0x28
      case 0x029: // funct3=0, funct6=0x29
      case 0x02a: // funct3=0, funct6=0x2a
      case 0x02b: // funct3=0, funct6=0x2b
      case 0x02c: // funct3=0, funct6=0x2c
      case 0x02d: // funct3=0, funct6=0x2d
      case 0x02e: // funct3=0, funct6=0x2e
      case 0x02f: // funct3=0, funct6=0x2f
      case 0x035: // funct3=0, funct6=0x35
      case 0x088: // funct3=2, funct6=0x08
      case 0x089: // funct3=2, funct6=0x09
      case 0x08a: // funct3=2, funct6=0x0a
      case 0x08b: // funct3=2, funct6=0x0b
      case 0x092: // funct3=2, funct6=0x12
      case 0x098: // funct3=2, funct6=0x18
      case 0x099: // funct3=2, funct6=0x19
      case 0x09a: // funct3=2, funct6=0x1a
      case 0x09b: // funct3=2, funct6=0x1b
      case 0x09c: // funct3=2, funct6=0x1c
      case 0x09d: // funct3=2, funct6=0x1d
      case 0x09e: // funct3=2, funct6=0x1e
      case 0x09f: // funct3=2, funct6=0x1f
      case 0x0b0: // funct3=2, funct6=0x30
      case 0x0b1: // funct3=2, funct6=0x31
      case 0x0b2: // funct3=2, funct6=0x32
      case 0x0b3: // funct3=2, funct6=0x33
      case 0x0b4: // funct3=2, funct6=0x34
      case 0x0b5: // funct3=2, funct6=0x35
      case 0x0b6: // funct3=2, funct6=0x36
      case 0x0b7: // funct3=2, funct6=0x37
      case 0x0c0: // funct3=3, funct6=0x00
      case 0x0c3: // funct3=3, funct6=0x03
      case 0x0c9: // funct3=3, funct6=0x09
      case 0x0ca: // funct3=3, funct6=0x0a
      case 0x0cb: // funct3=3, funct6=0x0b
      case 0x0d0: // funct3=3, funct6=0x10
      case 0x0d1: // funct3=3, funct6=0x11
      case 0x0d4: // funct3=3, funct6=0x14
      case 0x0d5: // funct3=3, funct6=0x15
      case 0x0d7: // funct3=3, funct6=0x17
      case 0x0d8: // funct3=3, funct6=0x18
      case 0x0d9: // funct3=3, funct6=0x19
      case 0x0dc: // funct3=3, funct6=0x1c
      case 0x0dd: // funct3=3, funct6=0x1d
      case 0x0de: // funct3=3, funct6=0x1e
      case 0x0df: // funct3=3, funct6=0x1f
      case 0x0e0: // funct3=3, funct6=0x20
      case 0x0e1: // funct3=3, funct6=0x21
      case 0x0e5: // funct3=3, funct6=0x25
      case 0x0e8: // funct3=3, funct6=0x28
      case 0x0e9: // funct3=3, funct6=0x29
      case 0x0ea: // funct3=3, funct6=0x2a
      case 0x0eb: // funct3=3, funct6=0x2b
      case 0x0ec: // funct3=3, funct6=0x2c
      case 0x0ed: // funct3=3, funct6=0x2d
      case 0x0ee: // funct3=3, funct6=0x2e
      case 0x0ef: // funct3=3, funct6=0x2f
      case 0x0f5: // funct3=3, funct6=0x35
      case 0x100: // funct3=4, funct6=0x00
      case 0x101: // funct3=4, funct6=0x01
      case 0x102: // funct3=4, funct6=0x02
      case 0x103: // funct3=4, funct6=0x03
      case 0x104: // funct3=4, funct6=0x04
      case 0x105: // funct3=4, funct6=0x05
      case 0x106: // funct3=4, funct6=0x06
      case 0x107: // funct3=4, funct6=0x07
      case 0x109: // funct3=4, funct6=0x09
      case 0x10a: // funct3=4, funct6=0x0a
      case 0x10b: // funct3=4, funct6=0x0b
      case 0x110: // funct3=4, funct6=0x10
      case 0x111: // funct3=4, funct6=0x11
      case 0x112: // funct3=4, funct6=0x12
      case 0x113: // funct3=4, funct6=0x13
      case 0x114: // funct3=4, funct6=0x14
      case 0x115: // funct3=4, funct6=0x15
      case 0x117: // funct3=4, funct6=0x17
      case 0x118: // funct3=4, funct6=0x18
      case 0x119: // funct3=4, funct6=0x19
      case 0x11a: // funct3=4, funct6=0x1a
      case 0x11b: // funct3=4, funct6=0x1b
      case 0x11c: // funct3=4, funct6=0x1c
      case 0x11d: // funct3=4, funct6=0x1d
      case 0x11e: // funct3=4, funct6=0x1e
      case 0x11f: // funct3=4, funct6=0x1f
      case 0x120: // funct3=4, funct6=0x20
      case 0x121: // funct3=4, funct6=0x21
      case 0x122: // funct3=4, funct6=0x22
      case 0x123: // funct3=4, funct6=0x23
      case 0x125: // funct3=4, funct6=0x25
      case 0x128: // funct3=4, funct6=0x28
      case 0x129: // funct3=4, funct6=0x29
      case 0x12a: // funct3=4, funct6=0x2a
      case 0x12b: // funct3=4, funct6=0x2b
      case 0x12c: // funct3=4, funct6=0x2c
      case 0x12d: // funct3=4, funct6=0x2d
      case 0x12e: // funct3=4, funct6=0x2e
      case 0x12f: // funct3=4, funct6=0x2f
      case 0x135: // funct3=4, funct6=0x35
      case 0x188: // funct3=6, funct6=0x08
      case 0x189: // funct3=6, funct6=0x09
      case 0x18a: // funct3=6, funct6=0x0a
      case 0x18b: // funct3=6, funct6=0x0b
      case 0x190: // funct3=6, funct6=0x10
      case 0x1b0: // funct3=6, funct6=0x30
      case 0x1b1: // funct3=6, funct6=0x31
      case 0x1b2: // funct3=6, funct6=0x32
      case 0x1b3: // funct3=6, funct6=0x33
      case 0x1b4: // funct3=6, funct6=0x34
      case 0x1b5: // funct3=6, funct6=0x35
      case 0x1b6: // funct3=6, funct6=0x36
      case 0x1b7: // funct3=6, funct6=0x37
        return F::IntAlu;
      case 0x027: // funct3=0, funct6=0x27
      case 0x0a4: // funct3=2, funct6=0x24
      case 0x0a5: // funct3=2, funct6=0x25
      case 0x0a6: // funct3=2, funct6=0x26
      case 0x0a7: // funct3=2, funct6=0x27
      case 0x0a9: // funct3=2, funct6=0x29
      case 0x0ab: // funct3=2, funct6=0x2b
      case 0x0ad: // funct3=2, funct6=0x2d
      case 0x0af: // funct3=2, funct6=0x2f
      case 0x0b8: // funct3=2, funct6=0x38
      case 0x0ba: // funct3=2, funct6=0x3a
      case 0x0bb: // funct3=2, funct6=0x3b
      case 0x0bc: // funct3=2, funct6=0x3c
      case 0x0bd: // funct3=2, funct6=0x3d
      case 0x0bf: // funct3=2, funct6=0x3f
      case 0x127: // funct3=4, funct6=0x27
      case 0x1a4: // funct3=6, funct6=0x24
      case 0x1a5: // funct3=6, funct6=0x25
      case 0x1a6: // funct3=6, funct6=0x26
      case 0x1a7: // funct3=6, funct6=0x27
      case 0x1a9: // funct3=6, funct6=0x29
      case 0x1ab: // funct3=6, funct6=0x2b
      case 0x1ad: // funct3=6, funct6=0x2d
      case 0x1af: // funct3=6, funct6=0x2f
      case 0x1b8: // funct3=6, funct6=0x38
      case 0x1ba: // funct3=6, funct6=0x3a
      case 0x1bb: // funct3=6, funct6=0x3b
      case 0x1bc: // funct3=6, funct6=0x3c
      case 0x1bd: // funct3=6, funct6=0x3d
      case 0x1be: // funct3=6, funct6=0x3e
      case 0x1bf: // funct3=6, funct6=0x3f
        return F::IntMul;
      case 0x0a0: // funct3=2, funct6=0x20
      case 0x0a1: // funct3=2, funct6=0x21
      case 0x0a2: // funct3=2, funct6=0x22
      case 0x0a3: // funct3=2, funct6=0x23
      case 0x1a0: // funct3=6, funct6=0x20
      case 0x1a1: // funct3=6, funct6=0x21
      case 0x1a2: // funct3=6, funct6=0x22
      case 0x1a3: // funct3=6, funct6=0x23
        return F::IntDiv;
      case 0x00c: // funct3=0, funct6=0x0c
      case 0x00e: // funct3=0, funct6=0x0e
      case 0x097: // funct3=2, funct6=0x17
      case 0x0cc: // funct3=3, funct6=0x0c
      case 0x0ce: // funct3=3, funct6=0x0e
      case 0x0cf: // funct3=3, funct6=0x0f
      case 0x0e7: // funct3=3, funct6=0x27
      case 0x10c: // funct3=4, funct6=0x0c
      case 0x10e: // funct3=4, funct6=0x0e
      case 0x10f: // funct3=4, funct6=0x0f
      case 0x14e: // funct3=5, funct6=0x0e
      case 0x14f: // funct3=5, funct6=0x0f
      case 0x18e: // funct3=6, funct6=0x0e
      case 0x18f: // funct3=6, funct6=0x0f
        return F::Permute;
      case 0x030: // funct3=0, funct6=0x30
      case 0x031: // funct3=0, funct6=0x31
      case 0x080: // funct3=2, funct6=0x00
      case 0x081: // funct3=2, funct6=0x01
      case 0x082: // funct3=2, funct6=0x02
      case 0x083: // funct3=2, funct6=0x03
      case 0x084: // funct3=2, funct6=0x04
      case 0x085: // funct3=2, funct6=0x05
      case 0x086: // funct3=2, funct6=0x06
      case 0x087: // funct3=2, funct6=0x07
      case 0x090: // funct3=2, funct6=0x10
      case 0x094: // funct3=2, funct6=0x14
        return F::Misc;
      case 0x040: // funct3=1, funct6=0x00
      case 0x041: // funct3=1, funct6=0x01
      case 0x042: // funct3=1, funct6=0x02
      case 0x043: // funct3=1, funct6=0x03
      case 0x044: // funct3=1, funct6=0x04
      case 0x045: // funct3=1, funct6=0x05
      case 0x046: // funct3=1, funct6=0x06
      case 0x047: // funct3=1, funct6=0x07
      case 0x048: // funct3=1, funct6=0x08
      case 0x049: // funct3=1, funct6=0x09
      case 0x04a: // funct3=1, funct6=0x0a
      case 0x050: // funct3=1, funct6=0x10
      case 0x058: // funct3=1, funct6=0x18
      case 0x059: // funct3=1, funct6=0x19
      case 0x05b: // funct3=1, funct6=0x1b
      case 0x05c: // funct3=1, funct6=0x1c
      case 0x070: // funct3=1, funct6=0x30
      case 0x071: // funct3=1, funct6=0x31
      case 0x072: // funct3=1, funct6=0x32
      case 0x073: // funct3=1, funct6=0x33
      case 0x074: // funct3=1, funct6=0x34
      case 0x076: // funct3=1, funct6=0x36
      case 0x140: // funct3=5, funct6=0x00
      case 0x142: // funct3=5, funct6=0x02
      case 0x144: // funct3=5, funct6=0x04
      case 0x146: // funct3=5, funct6=0x06
      case 0x148: // funct3=5, funct6=0x08
      case 0x149: // funct3=5, funct6=0x09
      case 0x14a: // funct3=5, funct6=0x0a
      case 0x150: // funct3=5, funct6=0x10
      case 0x157: // funct3=5, funct6=0x17
      case 0x158: // funct3=5, funct6=0x18
      case 0x159: // funct3=5, funct6=0x19
      case 0x15b: // funct3=5, funct6=0x1b
      case 0x15c: // funct3=5, funct6=0x1c
      case 0x15d: // funct3=5, funct6=0x1d
      case 0x15f: // funct3=5, funct6=0x1f
      case 0x167: // funct3=5, funct6=0x27
      case 0x170: // funct3=5, funct6=0x30
      case 0x172: // funct3=5, funct6=0x32
      case 0x174: // funct3=5, funct6=0x34
      case 0x176: // funct3=5, funct6=0x36
        return F::FpAlu;
      case 0x064: // funct3=1, funct6=0x24
      case 0x068: // funct3=1, funct6=0x28
      case 0x069: // funct3=1, funct6=0x29
      case 0x06a: // funct3=1, funct6=0x2a
      case 0x06b: // funct3=1, funct6=0x2b
      case 0x06c: // funct3=1, funct6=0x2c
      case 0x06d: // funct3=1, funct6=0x2d
      case 0x06e: // funct3=1, funct6=0x2e
      case 0x06f: // funct3=1, funct6=0x2f
      case 0x078: // funct3=1, funct6=0x38
      case 0x07b: // funct3=1, funct6=0x3b
      case 0x07c: // funct3=1, funct6=0x3c
      case 0x07d: // funct3=1, funct6=0x3d
      case 0x07e: // funct3=1, funct6=0x3e
      case 0x07f: // funct3=1, funct6=0x3f
      case 0x164: // funct3=5, funct6=0x24
      case 0x168: // funct3=5, funct6=0x28
      case 0x169: // funct3=5, funct6=0x29
      case 0x16a: // funct3=5, funct6=0x2a
      case 0x16b: // funct3=5, funct6=0x2b
      case 0x16c: // funct3=5, funct6=0x2c
      case 0x16d: // funct3=5, funct6=0x2d
      case 0x16e: // funct3=5, funct6=0x2e
      case 0x16f: // funct3=5, funct6=0x2f
      case 0x178: // funct3=5, funct6=0x38
      case 0x17b: // funct3=5, funct6=0x3b
      case 0x17c: // funct3=5, funct6=0x3c
      case 0x17d: // funct3=5, funct6=0x3d
      case 0x17e: // funct3=5, funct6=0x3e
      case 0x17f: // funct3=5, funct6=0x3f
        return F::FpMul;
      case 0x060: // funct3=1, funct6=0x20
      case 0x160: // funct3=5, funct6=0x20
      case 0x161: // funct3=5, funct6=0x21
        return F::FpDiv;
      case 0x052: // funct3=1, funct6=0x12
        return F::FpConvert;
      default: return F::None;
    }
}

inline bool
vectorTimingVariable(VectorTimingFU fu)
{
    return fu == VectorTimingFU::IntDiv || fu == VectorTimingFU::FpDiv ||
           fu == VectorTimingFU::FpSqrt;
}

inline unsigned
vectorTimingDividendSource(VectorTimingFU fu)
{
    // Generated unary VectorFloatCvtFormat ctor: vs2, old-vd, VL[, mask].
    // Binary integer/FP division ctor: vs1/scalar, vs2, old-vd, VL[, mask].
    return fu == VectorTimingFU::FpSqrt ? 0 : 1;
}

inline unsigned
vectorFixedResultCycles(VectorTimingFU fu)
{
    using F = VectorTimingFU;
    switch (fu) {
      case F::IntAlu: case F::FpAlu: return 1;
      case F::IntMul: case F::Permute: case F::Misc:
      case F::FpConvert: return 2;
      case F::FpMul: return 3;
      case F::FpExp: return 6;
      default: return 0;
    }
}

inline unsigned
selectVectorTimingOpLatency(bool enabled, bool eligible, uint32_t encoding,
                            unsigned native)
{
    if (!enabled || !eligible) return native;
    const unsigned cycles = vectorFixedResultCycles(
        classifyVectorTiming(encoding));
    return cycles ? cycles + 1 : native;
}

inline uint64_t
vectorTimingMask(unsigned width)
{
    return width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
}

inline unsigned
vectorIntegerDivideLaneCycles(uint64_t a, uint64_t b, unsigned width,
                              bool is_signed, unsigned lane)
{
    const uint64_t mask = vectorTimingMask(width);
    a &= mask; b &= mask;
    if (is_signed && (a >> (width - 1))) a = (-a) & mask;
    if (is_signed && (b >> (width - 1))) b = (-b) & mask;
    // VectorIdiv's low eight bytes use I8DivNr4, the other physical
    // dividers use SRT16Divint. Include wrapper capture/output stages.
    if (width == 8 && lane < 8)
        return (!a || !b || a < b) ? 5 : 9;
    if (!a || !b || b == 1 || __builtin_clzll(a) > __builtin_clzll(b))
        return 6;
    // Frozen generated SRT16Divint's priority chain defaults to width-1
    // for zero, so zero dividends take the small-dividend early exit above.
    const unsigned az = __builtin_clzll(a) - (64 - width);
    const unsigned bz = __builtin_clzll(b) - (64 - width);
    if (bz < az) return 6;
    const unsigned delta = bz - az;
    return 7 + delta / 4 + (delta % 4 == 3);
}

// The generated divider waits for ALL physical subunits, including units
// whose quotient is not selected for this SEW. Model their bounded 128b
// operand slices, rather than skipping masked/tail or unselected subunits.
inline unsigned
vectorIntegerDivideResultCycles(const std::array<uint64_t, 2>& a,
                                const std::array<uint64_t, 2>& b,
                                unsigned sew, bool is_signed)
{
    unsigned result = 0;
    auto laneCycles = [&](unsigned offset, unsigned physical_width,
                          unsigned lane) {
        const uint64_t pmask = vectorTimingMask(physical_width);
        const uint64_t av = (a[offset / 64] >> (offset % 64)) & pmask;
        const uint64_t bv = (b[offset / 64] >> (offset % 64)) & pmask;
        // Unselected narrow units receive zero-extended wider-format data.
        const unsigned operand_width = std::min(sew, physical_width);
        unsigned cycles;
        if (physical_width == 8) {
            cycles = vectorIntegerDivideLaneCycles(av, bv, 8, is_signed, lane);
        } else {
            const uint64_t smask = vectorTimingMask(operand_width);
            uint64_t aa = av & smask, bb = bv & smask;
            if (is_signed && sew <= physical_width) {
                if (aa >> (sew - 1)) aa = (-aa) & smask;
                if (bb >> (sew - 1)) bb = (-bb) & smask;
            }
            cycles = vectorIntegerDivideLaneCycles(
                aa, bb, physical_width, false, 8);
        }
        result = std::max(result, cycles);
    };
    for (unsigned i = 0; i < 8; ++i) laneCycles(8 * i, 8, i);
    for (unsigned i = 0; i < 4; ++i)
        laneCycles(sew == 8 ? 64 + 8 * i : 16 * i, 16, 8 + i);
    for (unsigned i = 0; i < 2; ++i) {
        laneCycles(sew == 8 ? 96 + 8 * i :
                   sew == 16 ? 64 + 16 * i : 32 * i, 32, 12 + i);
        laneCycles(sew == 8 ? 112 + 8 * i :
                   sew == 16 ? 96 + 16 * i :
                   sew == 32 ? 64 + 32 * i : 64 * i, 64, 14 + i);
    }
    return result;
}

inline unsigned
vectorFloatDivideResultCycles(unsigned width)
{
    // Vector mode disables scalar early-finish and power-of-two bypasses.
    // PRE1 + PRE2 + (iter_num_needed + 1) + POST0 + POST1.
    return width == 16 ? 6 : width == 32 ? 8 : 13;
}

inline unsigned
vectorSqrtLaneCycles(uint64_t a, unsigned width)
{
    // Vector sqrt disables special-result shortcuts. 16/32 always use
    // PRE1; 64 uses PRE1 iff its input exponent is zero, including zero.
    if (width == 16) return 5;
    if (width == 32) return 8;
    return 14 + (((a >> 52) & 0x7ff) == 0);
}
} // namespace gem5::RiscvISA
#endif
