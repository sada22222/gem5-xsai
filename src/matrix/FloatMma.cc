/*
 * Copyright (c) 2026
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "matrix/FloatMma.hh"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>

#include "base/bitfield.hh"

namespace gem5::matrix
{

namespace
{

struct FloatTerm
{
    uint32_t significand;
    int exponent;
    bool negative;
    bool nan;
    bool infinity;
};

struct FloatFormat
{
    unsigned expBits;
    unsigned fracBits;
    bool finiteOnly;
};

FloatTerm
unpack(uint32_t bits, FloatFormat format)
{
    const unsigned frac_bits = format.fracBits;
    const unsigned max_exp = (1U << format.expBits) - 1;
    const unsigned frac_mask = (1U << frac_bits) - 1;
    const unsigned encoded_exp = (bits >> frac_bits) & max_exp;
    const unsigned fraction = bits & frac_mask;
    const bool special = encoded_exp == max_exp;
    const int bias = max_exp / 2;
    return {fraction | ((encoded_exp != 0) << frac_bits),
            static_cast<int>(std::max(1U, encoded_exp)) - bias,
            bool(bits & (1U << (frac_bits + format.expBits))),
            special && (format.finiteOnly ? fraction == frac_mask :
                                            fraction != 0),
            special && !format.finiteOnly && fraction == 0};
}

std::vector<FloatTerm>
unpackInputs(const MatrixTensor &tensor, FloatFormat format)
{
    std::vector<FloatTerm> values;
    values.reserve(tensor.elements.size());
    for (uint32_t bits : tensor.elements) {
        values.push_back(unpack(bits, format));
    }
    return values;
}

// One FReducePE beat takes 32 bytes from A and B. Align positive
// significands to the largest exponent, truncate, then add their signs.
// The normalized FP32 result feeds the next beat through the C register.
uint32_t
reduceBeat(const FloatTerm *a, const FloatTerm *b, unsigned b_stride,
           unsigned lanes, unsigned product_shift, uint32_t acc)
{
    std::array<FloatTerm, MmaReduceBytes + 1> terms;
    terms[0] = unpack(acc, {8, 23, false});
    int max_exp = terms[0].exponent;
    bool nan = terms[0].nan;
    bool pos_inf = terms[0].infinity && !terms[0].negative;
    bool neg_inf = terms[0].infinity && terms[0].negative;

    for (unsigned i = 0; i < lanes; ++i) {
        const auto &lhs = a[i];
        const auto &rhs = b[i * b_stride];
        auto &product = terms[i + 1];
        product.significand = (lhs.significand * rhs.significand)
                              << product_shift;
        product.exponent = lhs.exponent + rhs.exponent;
        product.negative = lhs.negative != rhs.negative;
        if (product.significand) {
            max_exp = std::max(max_exp, product.exponent);
        }
        nan |= lhs.nan || rhs.nan ||
               (lhs.infinity && rhs.significand == 0) ||
               (rhs.infinity && lhs.significand == 0);
        if (lhs.infinity || rhs.infinity) {
            pos_inf |= !product.negative;
            neg_inf |= product.negative;
        }
    }
    if (nan || (pos_inf && neg_inf)) {
        return 0x7fc00000;
    }
    if (pos_inf || neg_inf) {
        return neg_inf ? 0xff800000 : 0x7f800000;
    }

    int64_t sum = 0;
    for (unsigned i = 0; i <= lanes; ++i) {
        const auto &term = terms[i];
        if (term.significand) {
            const unsigned shift = std::min(31, max_exp - term.exponent);
            const int64_t value = term.significand >> shift;
            sum += term.negative ? -value : value;
        }
    }
    if (!sum) {
        return 0;
    }
    const uint32_t sign = sum < 0 ? 0x80000000 : 0;
    const uint32_t magnitude = sum < 0 ? -sum : sum;
    const int lead = findMsbSet(magnitude);
    const int exponent = max_exp + lead - 23;
    if (exponent > 127) {
        return sign | 0x7f800000;
    }
    if (exponent < -149) {
        return sign;
    }
    const uint32_t sig = lead > 23 ? magnitude >> (lead - 23) :
                                     magnitude << (23 - lead);
    if (exponent < -126) {
        return sign | (sig >> (-126 - exponent));
    }
    return sign | (uint32_t(exponent + 127) << 23) | (sig & 0x7fffff);
}

} // anonymous namespace

void
computeFloatMma(const MatrixTensor &a, const MatrixTensor &b,
                const MatrixTensor &c, MatrixTensor &result)
{
    assert(a.elemType == b.elemType && c.elemType == MatrixElemType::Fp32);
    const bool bf16 = a.elemType == MatrixElemType::Bf16;
    const bool e4m3 = a.elemType == MatrixElemType::Fp8E4M3;
    assert(bf16 || e4m3 || a.elemType == MatrixElemType::Fp8E5M2);
    const auto format = bf16 ? FloatFormat{8, 7, false} :
                        e4m3 ? FloatFormat{4, 3, true} :
                               FloatFormat{5, 2, false};
    const unsigned lanes = MmaReduceBytes / elemBytes(a.elemType);
    const unsigned product_shift = 23 - 2 * format.fracBits;
    const auto lhs = unpackInputs(a, format);
    const auto rhs = unpackInputs(b, format);
    assert(a.cols == b.rows && a.cols % lanes == 0);
    for (unsigned m = 0; m < a.rows; ++m) {
        for (unsigned n = 0; n < b.cols; ++n) {
            const auto idx = size_t(m) * c.cols + n;
            uint32_t acc = c.elements[idx];
            for (unsigned k = 0; k < a.cols; k += lanes) {
                acc = reduceBeat(&lhs[m * a.cols + k], &rhs[k * b.cols + n],
                                 b.cols, lanes, product_shift, acc);
            }
            result.elements[idx] = acc;
        }
    }
}

} // namespace gem5::matrix
