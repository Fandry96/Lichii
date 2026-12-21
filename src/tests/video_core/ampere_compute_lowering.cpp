// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};

struct U128 {
    u64 lo{};
    u64 hi{};

    static U128 FromU64(u64 v) { return {v, 0}; }
    static U128 FromS64(s64 v) { return {static_cast<u64>(v), v < 0 ? ~u64{0} : 0}; }

    U128 Shl(u32 shift) const {
        if (shift == 0) return *this;
        if (shift >= 128) return {0, 0};
        if (shift >= 64) return {0, lo << (shift - 64)};
        return {lo << shift, (hi << shift) | (lo >> (64 - shift))};
    }

    U128 Add(const U128& rhs) const {
        const u64 new_lo = lo + rhs.lo;
        const u64 carry = new_lo < lo ? 1ULL : 0ULL;
        return {new_lo, hi + rhs.hi + carry};
    }
};

struct ReferenceResult {
    u32 rd{};
    bool carry{};
};

ReferenceResult ReferenceLeaHi(u32 ra, u32 rb, u32 rc, u32 shift, bool sign_extend_a, bool extended,
                               bool carry_in, bool high_is_zero) {
    U128 base_val = (high_is_zero && sign_extend_a)
                        ? U128::FromS64(static_cast<s64>(static_cast<s32>(ra)))
                        : U128::FromU64((u64{high_is_zero ? 0U : rc} << 32) | u64{ra});
    const U128 shifted = base_val.Shl(shift);
    const u32 hi_word = static_cast<u32>(shifted.lo >> 32);
    const U128 sum = U128::FromU64(hi_word)
                         .Add(U128::FromU64(rb))
                         .Add(U128::FromU64(extended && carry_in ? 1ULL : 0ULL));
    return {static_cast<u32>(sum.lo), (sum.lo >> 32) != 0 || sum.hi != 0};
}

struct MaxwellEvaluator {
    std::array<u32, 256> regs{};
    std::array<bool, 8> preds{true, false, true, false, true, false, true, true};
    std::array<std::array<u32, 1024>, 18> cbufs{};
    bool cc_carry{};

    MaxwellEvaluator() {
        for (u32 i = 0; i < 255; ++i) regs[i] = 0x10000000U + i;
    }

    u32 Read(u32 reg) const { return reg == 255 ? 0U : regs[reg]; }

    void Write(u32 reg, u32 value) {
        if (reg != 255) regs[reg] = value;
    }

    bool Pred(u32 guard) const { return preds[guard & 7] != ((guard & 8) != 0); }

    void Run(const std::vector<u64>& code) {
        for (const u64 word : code) {
            const auto bits = [&](u32 bit, u32 count) -> u32 {
                return static_cast<u32>((word >> bit) & ((u64{1} << count) - 1));
            };
            if (!Pred(bits(16, 4))) continue;
            const u32 dest = bits(0, 8), a = bits(8, 8), b = bits(20, 8);
            if ((word >> 56) == 0x01) {
                Write(dest, bits(20, 32));
            } else if ((word >> 48) == 0x4c98) {
                const u32 offset = bits(20, 14);
                const u32 bank = bits(34, 5);
                REQUIRE(bank < cbufs.size());
                REQUIRE(offset < cbufs[bank].size());
                Write(dest, cbufs[bank][offset]);
            } else if ((word >> 48) == 0x5c98) {
                Write(dest, Read(b));
            } else if ((word >> 48) == 0x38e8) {
                const u32 mask = bits(20, 7);
                u32 packed = 0;
                for (u32 i = 0; i < 7; ++i) packed |= u32{preds[i]} << i;
                Write(dest, (Read(a) & ~mask) | (packed & mask));
            } else if ((word >> 48) == 0x38f0) {
                const u32 value = Read(a), mask = bits(20, 7);
                for (u32 i = 0; i < 7; ++i) {
                    if (mask & (1U << i)) preds[i] = ((value >> i) & 1U) != 0;
                }
            } else if ((word >> 48) == 0x5ca0) {
                Write(dest, Pred(bits(39, 4)) ? Read(a) : Read(b));
            } else if (((word >> 48) & 0xfffe) == 0x3828) {
                const u32 shift = bits(20, 19);
                const bool is_signed = bits(48, 1) != 0;
                const u32 va = Read(a);
                u32 res = 0;
                if (shift >= 32) {
                    res = is_signed && static_cast<s32>(va) < 0 ? 0xffffffffU : 0U;
                } else {
                    res = is_signed ? static_cast<u32>(static_cast<s32>(va) >> shift) : (va >> shift);
                }
                Write(dest, res);
            } else if ((word >> 48) == 0x36f8) {
                const u32 shift = bits(20, 19);
                const u32 c = bits(39, 8);
                const u32 max_s = bits(37, 2) == 0 ? 32U : 63U;
                const u32 safe = bits(50, 1) ? (shift & (max_s - 1)) : std::min(shift, max_s);
                const u64 packed = (u64{Read(c)} << 32) | u64{Read(a)};
                Write(dest, static_cast<u32>((packed << safe) >> 32));
            } else if (((word >> 48) & 0xfffc) == 0x5c10) {
                const bool x = bits(43, 1) != 0;
                const bool cc = bits(47, 1) != 0;
                const bool neg_b = bits(48, 1) != 0;
                const bool neg_a = bits(49, 1) != 0;
                REQUIRE_FALSE((x && cc));
                const u32 va = neg_a ? (0U - Read(a)) : Read(a);
                const u32 vb = neg_b ? (0U - Read(b)) : Read(b);
                const u64 sum = u64{va} + u64{vb} + u64{x && cc_carry ? 1U : 0U};
                Write(dest, static_cast<u32>(sum));
                if (cc) cc_carry = (sum >> 32) != 0;
            } else if ((word & 0xfff0000000000000ULL) == 0x5b60000000000000ULL) {
                const u32 cmp_op = bits(49, 3);
                const bool is_signed = bits(48, 1) != 0;
                REQUIRE((cmp_op == 1 || cmp_op == 5 || cmp_op == 6));
                REQUIRE(bits(45, 2) == 0);
                const u32 va = Read(a), vb = Read(b);
                const bool cmp = cmp_op == 1 ? (is_signed ? static_cast<s32>(va) < static_cast<s32>(vb) : va < vb)
                               : cmp_op == 5 ? (va != vb)
                                             : (is_signed ? static_cast<s32>(va) >= static_cast<s32>(vb) : va >= vb);
                const bool bop = Pred(bits(39, 4));
                const u32 out_a = bits(3, 3), out_b = bits(0, 3);
                if (out_a != 7) preds[out_a] = cmp && bop;
                if (out_b != 7) preds[out_b] = (!cmp) && bop;
            } else if ((word >> 52) == 0xe30) {
                return;
            } else {
                INFO("Unexpected Maxwell opcode in evaluator");
                REQUIRE(false);
            }
        }
        INFO("Program exited without EXIT");
        REQUIRE(false);
    }
};

constexpr std::array<u32, 7> BoundaryValues{
    0x00000000U, 0x00000001U, 0x7fffffffU, 0x80000000U, 0xfffffffeU, 0xffffffffU, 0x12345678U,
};

TEST_CASE("Ampere Ocarina high effective address negates the register base",
          "[video_core][ampere]") {
    const Instruction capture{{0x01017211, 0x80000000, 0x078ff0ff, 0x000fca00}};
    for (const u32 guard : {1U, 7U, 9U}) {
        auto instruction = capture;
        instruction.words[0] = (instruction.words[0] & ~0xf000U) | (guard << 12);
        const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 3);
        CHECK(lowered.instructions[0] == (0x38280000002001faULL | (u64{guard} << 16)));
        CHECK(lowered.instructions[1] == (0x5c1100000000fa01ULL | (u64{guard} << 16)));
    }
    for (const u32 bit : {62U, 74U, 81U}) {
        auto invalid = capture;
        invalid.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
}

TEST_CASE("Ampere array reduction reserves three coordinate registers", "[ampere][za_reduction]") {
    const Instruction reduction{{(244U << 24) | 0x759fU, (4U << 29) | 0x8400U, 0x0010e000, 0}};
    CHECK_FALSE(LowerToMaxwell(std::array{reduction, Exit}));
}

TEST_CASE("Ampere surface reductions preserve every U32 and S32 atomic operation",
          "[video_core][ampere]") {
    for (u32 op = 0; op < 8; ++op) {
        for (const u32 dimension : {1U, 3U, 4U, 5U}) {
            for (const u32 guard : {1U, 7U, 9U}) {
                const Instruction instruction{{0x0400059fU | (guard << 12),
                    0x00008400U | (dimension << 29), 0x0010e000U | (op << 23), 0}};
                const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
                INFO(lowered.error);
                REQUIRE(lowered);
                REQUIRE(lowered.required_texture_buffer == 0);
                CHECK(lowered.instructions[0] == (0xeb48000000000400ULL | (u64{guard} << 16) |
                    (u64{op} << 24) | (u64{dimension} << 33) | (0x84ULL << 36)));
                // S32 exists for ADD, MIN and MAX.
                auto signed_word = instruction;
                signed_word.words[2] |= 1U << 9;
                const auto signed_lowered = LowerToMaxwell(std::array{signed_word, Exit});
                REQUIRE(static_cast<bool>(signed_lowered) == (op <= 2));
                if (signed_lowered) {
                    CHECK(signed_lowered.instructions[0] ==
                          (lowered.instructions[0] | (1ULL << 20)));
                }
                for (u32 size = 2; size < 8; ++size) {
                    auto invalid = instruction;
                    invalid.words[2] |= size << 9;
                    CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
                }
            }
        }
    }
}

TEST_CASE("Ampere LEA.HI with a constant base and no carry lowers", "[video_core][ampere]") {
    // LEA.HI R1, R17, c[0][0x0], RZ, 0x1e from Pokemon Pokopia's compute shaders.
    const std::array<Instruction, 2> code{{{{0x11017a11, 0x00c00000, 0x078ff0ff, 0x000fe400}}, Exit}};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const auto& out = lowered.instructions;
    // R250 = R17 >> 2 (32 - 0x1e, unsigned), then R1 = R250 + the constant.
    REQUIRE(std::find(out.begin(), out.end(), 0x38280000002711faULL) != out.end());
    REQUIRE(std::find(out.begin(), out.end(), 0x5c1000000fb7fa01ULL) != out.end());
}

TEST_CASE("Ampere LEA.HI carry-out lowers across cbuf, register, immediate, uniform, and aliased forms",
          "[video_core][ampere]") {
    // 1) Pokemon Pokopia 0xa11 cbuf carry-out: LEA.HI P0, R1, R17, c[3][0x0], RZ, 0x1e (and .X).
    {
        Instruction cbuf_carry{{0x11017a11, 0x00c00000, 0x078ff0ff, 0x000fe400}};
        cbuf_carry.words[2] &= ~(7U << 17); // P0 carry-out
        const auto lowered = LowerToMaxwell(std::array{cbuf_carry, Exit});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));

        Instruction cbuf_ext = cbuf_carry;
        cbuf_ext.words[2] = (cbuf_ext.words[2] & ~(0xfU << 23)) | (1U << 10) | (2U << 23); // .X, P2
        const auto lowered_ext = LowerToMaxwell(std::array{cbuf_ext, Exit});
        INFO(lowered_ext.error);
        REQUIRE(static_cast<bool>(lowered_ext));

        for (const u32 hi_bits : BoundaryValues) {
            for (const u32 rb : BoundaryValues) {
                for (const bool cin : {false, true}) {
                    const u32 ra = hi_bits << 2; // with shift=0x1e and Rc=RZ: hi_word = ra >> 2
                    const u32 expected_hi = ra >> 2;
                    {
                        MaxwellEvaluator eval;
                        eval.regs[17] = ra;
                        eval.cbufs[3][0] = rb;
                        eval.preds[0] = cin;
                        eval.Run(lowered.instructions);
                        const auto ref = ReferenceLeaHi(ra, rb, 0, 0x1e, false, false, false, true);
                        CHECK(eval.regs[1] == ref.rd);
                        CHECK(eval.preds[0] == ref.carry);
                        CHECK(ref.rd == expected_hi + rb);
                    }
                    {
                        MaxwellEvaluator eval;
                        eval.regs[17] = ra;
                        eval.cbufs[3][0] = rb;
                        eval.preds[2] = cin;
                        eval.Run(lowered_ext.instructions);
                        const auto ref = ReferenceLeaHi(ra, rb, 0, 0x1e, false, true, cin, true);
                        CAPTURE(expected_hi, rb, cin);
                        CHECK(eval.regs[1] == ref.rd);
                        CHECK(eval.preds[0] == ref.carry);
                    }
                }
            }
        }
    }

    // 2) 0x211 register & 0x811 immediate carry-out (with Rc != RZ, .S32, .X, and negated-Rb rejection).
    {
        // LEA.HI P1, R1, R2, R3, R4, 0x0 (so hi_word = R4) and .X with P2 / !P2
        const Instruction reg_carry{{0x02017211, 0x00000003, 0x07830004, 0x000fe400}};
        const auto lowered = LowerToMaxwell(std::array{reg_carry, Exit});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));

        Instruction reg_ext = reg_carry;
        reg_ext.words[2] = (reg_ext.words[2] & ~(0xfU << 23)) | (1U << 10) | (2U << 23); // .X, P2
        const auto lowered_ext = LowerToMaxwell(std::array{reg_ext, Exit});
        INFO(lowered_ext.error);
        REQUIRE(static_cast<bool>(lowered_ext));

        // Sign-extended Ra with Rc=RZ: LEA.HI P1, R1, R2, R3, RZ, 0x10 and shift=0
        const Instruction sext_carry{{0x02017211, 0x00000003, 0x078382ff, 0x000fe400}};
        const auto lowered_sext = LowerToMaxwell(std::array{sext_carry, Exit});
        INFO(lowered_sext.error);
        REQUIRE(static_cast<bool>(lowered_sext));

        const Instruction sext_zero_shift{{0x02017211, 0x00000003, 0x078302ff, 0x000fe400}};
        const auto lowered_sext_zero = LowerToMaxwell(std::array{sext_zero_shift, Exit});
        INFO(lowered_sext_zero.error);
        REQUIRE(static_cast<bool>(lowered_sext_zero));
        REQUIRE_FALSE(lowered_sext_zero.instructions.empty());
        CHECK(((lowered_sext_zero.instructions[0] >> 48) & 0xffffULL) == 0x3829ULL);
        CHECK(((lowered_sext_zero.instructions[0] >> 20) & 0x7ffffULL) == 31U);

        // carry_out == 7 (PT) with signed shift=0 also clamps SHR.S32 to 31 (both Rb != RZ and Rb == RZ).
        const Instruction sext_zero_shift_pt{{0x02017211, 0x00000003, 0x078f02ff, 0x000fe400}};
        const auto lowered_sext_zero_pt = LowerToMaxwell(std::array{sext_zero_shift_pt, Exit});
        INFO(lowered_sext_zero_pt.error);
        REQUIRE(static_cast<bool>(lowered_sext_zero_pt));
        REQUIRE_FALSE(lowered_sext_zero_pt.instructions.empty());
        CHECK(((lowered_sext_zero_pt.instructions[0] >> 48) & 0xffffULL) == 0x3829ULL);
        CHECK(((lowered_sext_zero_pt.instructions[0] >> 20) & 0x7ffffULL) == 31U);

        const Instruction sext_zero_shift_pt_rz{{0x02017811, 0x00000000, 0x078f02ff, 0x000fe400}};
        const auto lowered_sext_zero_pt_rz = LowerToMaxwell(std::array{sext_zero_shift_pt_rz, Exit});
        INFO(lowered_sext_zero_pt_rz.error);
        REQUIRE(static_cast<bool>(lowered_sext_zero_pt_rz));
        REQUIRE_FALSE(lowered_sext_zero_pt_rz.instructions.empty());
        CHECK(((lowered_sext_zero_pt_rz.instructions[0] >> 48) & 0xffffULL) == 0x3829ULL);
        CHECK(((lowered_sext_zero_pt_rz.instructions[0] >> 20) & 0x7ffffULL) == 31U);

        // Rc != RZ with non-zero shift (shift=4) and carry_out != 7: LEA.HI P1, R1, R2, R3, R4, 0x4
        const Instruction reg_shifted{{0x02017211, 0x00000003, 0x07832004, 0x000fe400}};
        const auto lowered_shifted = LowerToMaxwell(std::array{reg_shifted, Exit});
        INFO(lowered_shifted.error);
        REQUIRE(static_cast<bool>(lowered_shifted));

        for (const u32 rc : BoundaryValues) {
            for (const u32 rb : BoundaryValues) {
                for (const bool cin : {false, true}) {
                    MaxwellEvaluator eval;
                    eval.regs[2] = 0x13579bdfU;
                    eval.regs[3] = rb;
                    eval.regs[4] = rc;
                    eval.preds[2] = cin;
                    eval.Run(lowered_ext.instructions);
                    const auto ref = ReferenceLeaHi(0x13579bdfU, rb, rc, 0, false, true, cin, false);
                    CAPTURE(rc, rb, cin);
                    CHECK(eval.regs[1] == ref.rd);
                    CHECK(eval.preds[1] == ref.carry);

                    MaxwellEvaluator eval_plain;
                    eval_plain.regs[2] = 0x13579bdfU;
                    eval_plain.regs[3] = rb;
                    eval_plain.regs[4] = rc;
                    eval_plain.Run(lowered.instructions);
                    const auto ref_plain = ReferenceLeaHi(0x13579bdfU, rb, rc, 0, false, false, false, false);
                    CHECK(eval_plain.regs[1] == ref_plain.rd);
                    CHECK(eval_plain.preds[1] == ref_plain.carry);

                    MaxwellEvaluator eval_sext;
                    eval_sext.regs[2] = rc;
                    eval_sext.regs[3] = rb;
                    eval_sext.Run(lowered_sext.instructions);
                    const auto ref_sext = ReferenceLeaHi(rc, rb, 0, 0x10, true, false, false, true);
                    CHECK(eval_sext.regs[1] == ref_sext.rd);
                    CHECK(eval_sext.preds[1] == ref_sext.carry);

                    MaxwellEvaluator eval_sext_zero;
                    eval_sext_zero.regs[2] = rc;
                    eval_sext_zero.regs[3] = rb;
                    eval_sext_zero.Run(lowered_sext_zero.instructions);
                    const auto ref_sext_zero = ReferenceLeaHi(rc, rb, 0, 0, true, false, false, true);
                    CHECK(eval_sext_zero.regs[1] == ref_sext_zero.rd);
                    CHECK(eval_sext_zero.preds[1] == ref_sext_zero.carry);

                    MaxwellEvaluator eval_sext_zero_pt;
                    eval_sext_zero_pt.regs[2] = rc;
                    eval_sext_zero_pt.regs[3] = rb;
                    eval_sext_zero_pt.Run(lowered_sext_zero_pt.instructions);
                    CHECK(eval_sext_zero_pt.regs[1] == ref_sext_zero.rd);

                    MaxwellEvaluator eval_sext_zero_pt_rz;
                    eval_sext_zero_pt_rz.regs[2] = rc;
                    eval_sext_zero_pt_rz.Run(lowered_sext_zero_pt_rz.instructions);
                    CHECK(eval_sext_zero_pt_rz.regs[1] == (static_cast<s32>(rc) < 0 ? 0xffffffffU : 0U));

                    MaxwellEvaluator eval_shifted;
                    eval_shifted.regs[2] = 0x87654321U;
                    eval_shifted.regs[3] = rb;
                    eval_shifted.regs[4] = rc;
                    eval_shifted.Run(lowered_shifted.instructions);
                    const auto ref_shifted = ReferenceLeaHi(0x87654321U, rb, rc, 4, false, false, false, false);
                    CHECK(eval_shifted.regs[1] == ref_shifted.rd);
                    CHECK(eval_shifted.preds[1] == ref_shifted.carry);
                }
            }
        }

        // Negated Rb (bit 63) + carry_out != 7 must remain rejected cleanly.
        Instruction neg_b_carry = reg_carry;
        neg_b_carry.words[1] |= 0x80000000U;
        CHECK_FALSE(LowerToMaxwell(std::array{neg_b_carry, Exit}));

        // 0x811 immediate carry-out across explicit boundary pairs: (0xFFFFFFFF + 1), (0xFFFFFFFF + 0 + cin=1), (0 + 0).
        struct ImmCase {
            u32 hi;
            u32 imm;
            bool extended;
            bool cin;
        };
        const std::array<ImmCase, 5> imm_cases{{
            {0xffffffffU, 1U, false, false},
            {0xffffffffU, 0U, true, true},
            {0xffffffffU, 0U, true, false},
            {0x00000000U, 0U, false, false},
            {0xffffffffU, 0xffffffffU, true, true},
        }};
        for (const auto& c : imm_cases) {
            const u32 neg_cin = (c.extended && !c.cin) ? (1U << 26) : 0U;
            const u32 words2 = neg_cin | (0x7U << 23) | (u32{c.extended} << 10) | (2U << 17) | (1U << 16) | 3U;
            const Instruction imm_carry{{0x02017811, c.imm, words2, 0x000fe400}};
            const auto lowered_imm = LowerToMaxwell(std::array{imm_carry, Exit});
            INFO(lowered_imm.error);
            REQUIRE(static_cast<bool>(lowered_imm));
            MaxwellEvaluator eval;
            eval.regs[2] = 0x11111111U;
            eval.regs[3] = c.hi; // Rc=R3, shift=0 -> hi_word = c.hi
            eval.Run(lowered_imm.instructions);
            const auto ref = ReferenceLeaHi(0x11111111U, c.imm, c.hi, 0, false, c.extended, c.cin, false);
            CHECK(eval.regs[1] == ref.rd);
            CHECK(eval.preds[2] == ref.carry);
        }

        // 0xc11 uniform Rb carry-out with Rd=RZ (dest == 255) and non-RZ Rd + non-zero URb + .X carry-in.
        {
            const u32 words2 = (0x2U << 23) | (1U << 10) | (4U << 17) | (1U << 16) | 3U;
            const Instruction ur_carry{{0x02ff7c11U, 5U, words2, 0x000fe400U}};
            const auto lowered_ur = LowerToMaxwell(std::array{ur_carry, Exit});
            INFO(lowered_ur.error);
            REQUIRE(static_cast<bool>(lowered_ur));
            for (const bool cin : {false, true}) {
                MaxwellEvaluator eval;
                eval.regs[3] = 0xffffffffU;
                eval.regs[221] = 0U; // UR5
                eval.preds[2] = cin;
                eval.Run(lowered_ur.instructions);
                const auto ref = ReferenceLeaHi(0, 0, 0xffffffffU, 0, false, true, cin, false);
                CHECK(eval.preds[4] == ref.carry);
            }

            const u32 words2_shifted = (0x2U << 23) | (1U << 10) | (4U << 11) | (4U << 17) | (1U << 16) | 3U;
            const Instruction ur_writeback{{0x02017c11U, 5U, words2_shifted, 0x000fe400U}};
            const auto lowered_ur_wb = LowerToMaxwell(std::array{ur_writeback, Exit});
            INFO(lowered_ur_wb.error);
            REQUIRE(static_cast<bool>(lowered_ur_wb));
            for (const u32 urb : {1U, 0x12345678U, 0xffffffffU}) {
                for (const bool cin : {false, true}) {
                    MaxwellEvaluator eval;
                    eval.regs[2] = 0x87654321U;
                    eval.regs[3] = 0xf0000000U;
                    eval.regs[221] = urb; // UR5
                    eval.preds[2] = cin;
                    eval.Run(lowered_ur_wb.instructions);
                    const auto ref = ReferenceLeaHi(0x87654321U, urb, 0xf0000000U, 4, false, true, cin, false);
                    CHECK(eval.regs[1] == ref.rd);
                    CHECK(eval.preds[4] == ref.carry);
                }
            }
        }
    }

    // 3) Guard-aliased predicate carry-out (@P0 / @!P0 LEA.HI P0, ...) and rewritten_uniform (0x291 / 0x891).
    {
        for (const u32 guard : {0U, 8U}) {
            for (const bool extended : {false, true}) {
                // Guard = P0 or !P0, carry_out = P0, carry_in = P0 (when extended), Rc = R4, shift = 0
                const u32 w2 = (0U << 23) | (u32{extended} << 10) | (0U << 17) | (1U << 16) | 4U;
                const Instruction aliased{{0x02010211U | (guard << 12), 0x00000003U, w2, 0x000fe400U}};
                const auto lowered = LowerToMaxwell(std::array{aliased, Exit});
                INFO(lowered.error);
                REQUIRE(static_cast<bool>(lowered));

                for (const bool init_p0 : {false, true}) {
                    for (const u32 rc : {0U, 0xffffffffU}) {
                        for (const u32 rb : {0U, 1U, 0xffffffffU}) {
                            MaxwellEvaluator eval;
                            eval.regs[1] = 0xdeadbeefU;
                            eval.regs[3] = rb;
                            eval.regs[4] = rc;
                            eval.preds[0] = init_p0;
                            eval.Run(lowered.instructions);
                            const bool active = init_p0 != ((guard & 8U) != 0);
                            if (active) {
                                const auto ref = ReferenceLeaHi(0, rb, rc, 0, false, extended, init_p0, false);
                                CHECK(eval.regs[1] == ref.rd);
                                CHECK(eval.preds[0] == ref.carry);
                            } else {
                                CHECK(eval.regs[1] == 0xdeadbeefU);
                                CHECK(eval.preds[0] == init_p0);
                            }
                        }
                    }
                }
            }
        }

        // Uniform 0x291 (ULEA.HI) and 0x891 (ULEA.HI immediate), including .X with uniform carry-in UPn == carry_out,
        // negated !UPn (bit 90 = 1), and carry_in != carry_out.
        for (const u32 up : {0U, 2U, 6U}) {
            const u32 mask = 1U << (6 - up);
            const u32 w2 = (up << 23) | (1U << 10) | (up << 17) | (1U << 16) | 6U; // Rc=UR6, .HI, .X, UP(up) in & out
            const Instruction ureg{{0x05047291U, 7U, w2, 0x000fe400U}};
            const auto lowered_ureg = LowerToMaxwell(std::array{ureg, Exit});
            INFO(lowered_ureg.error);
            REQUIRE(static_cast<bool>(lowered_ureg));

            const Instruction uimm{{0x05047891U, 0xffffffffU, w2 & ~(1U << 10), 0x000fe400U}};
            const auto lowered_uimm = LowerToMaxwell(std::array{uimm, Exit});
            INFO(lowered_uimm.error);
            REQUIRE(static_cast<bool>(lowered_uimm));

            const Instruction uimm_ext{{0x05047891U, 0xffffffffU, w2, 0x000fe400U}};
            const auto lowered_uimm_ext = LowerToMaxwell(std::array{uimm_ext, Exit});
            INFO(lowered_uimm_ext.error);
            REQUIRE(static_cast<bool>(lowered_uimm_ext));

            for (const u32 ur6 : {0U, 0xffffffffU}) {
                for (const u32 ur7 : {0U, 1U, 0xffffffffU}) {
                    for (const u32 packed : {0x12340000U, 0x1234007fU, 0x12340055U}) {
                        MaxwellEvaluator eval;
                        eval.regs[220] = 0xdeadbeefU; // UR4
                        eval.regs[222] = ur6;         // UR6
                        eval.regs[223] = ur7;         // UR7
                        eval.regs[239] = packed;
                        const auto before_preds = eval.preds;
                        eval.Run(lowered_ureg.instructions);
                        const bool cin = (packed & mask) != 0;
                        const auto ref = ReferenceLeaHi(0, ur7, ur6, 0, false, true, cin, false);
                        CHECK(eval.regs[220] == ref.rd);
                        CHECK(eval.regs[239] == ((packed & ~mask) | (ref.carry ? mask : 0U)));
                        CHECK(eval.preds == before_preds);

                        MaxwellEvaluator eval_imm;
                        eval_imm.regs[220] = 0xdeadbeefU;
                        eval_imm.regs[222] = ur6;
                        eval_imm.regs[239] = packed;
                        eval_imm.Run(lowered_uimm.instructions);
                        const auto ref_imm = ReferenceLeaHi(0, 0xffffffffU, ur6, 0, false, false, false, false);
                        CHECK(eval_imm.regs[220] == ref_imm.rd);
                        CHECK(eval_imm.regs[239] == ((packed & ~mask) | (ref_imm.carry ? mask : 0U)));
                        CHECK(eval_imm.preds == before_preds);

                        MaxwellEvaluator eval_imm_ext;
                        eval_imm_ext.regs[220] = 0xdeadbeefU;
                        eval_imm_ext.regs[222] = ur6;
                        eval_imm_ext.regs[239] = packed;
                        eval_imm_ext.Run(lowered_uimm_ext.instructions);
                        const auto ref_imm_ext = ReferenceLeaHi(0, 0xffffffffU, ur6, 0, false, true, cin, false);
                        CHECK(eval_imm_ext.regs[220] == ref_imm_ext.rd);
                        CHECK(eval_imm_ext.regs[239] == ((packed & ~mask) | (ref_imm_ext.carry ? mask : 0U)));
                        CHECK(eval_imm_ext.preds == before_preds);
                    }
                }
            }
        }

        // Uniform .X with negated !UPn (bit 90 = 1) and carry_in != carry_out (0x291 and 0x891).
        for (const auto& [cin_up, cout_up] : std::array<std::pair<u32, u32>, 2>{{{0U, 2U}, {5U, 1U}}}) {
            const u32 cin_mask = 1U << (6 - cin_up);
            const u32 cout_mask = 1U << (6 - cout_up);
            const u32 w2 = (1U << 26) | (cin_up << 23) | (1U << 10) | (cout_up << 17) | (1U << 16) | 6U;
            const Instruction ureg_neg{{0x05047291U, 7U, w2, 0x000fe400U}};
            const auto lowered_ureg_neg = LowerToMaxwell(std::array{ureg_neg, Exit});
            INFO(lowered_ureg_neg.error);
            REQUIRE(static_cast<bool>(lowered_ureg_neg));

            const Instruction uimm_neg{{0x05047891U, 0x00000001U, w2, 0x000fe400U}};
            const auto lowered_uimm_neg = LowerToMaxwell(std::array{uimm_neg, Exit});
            INFO(lowered_uimm_neg.error);
            REQUIRE(static_cast<bool>(lowered_uimm_neg));

            for (const u32 ur6 : {0U, 0xfffffffeU, 0xffffffffU}) {
                for (const u32 ur7 : {0U, 1U}) {
                    for (const u32 packed : {0x12340000U, 0x1234007fU, 0x12340055U}) {
                        const bool cin = (packed & cin_mask) == 0; // negated !UP(cin_up)
                        MaxwellEvaluator eval;
                        eval.regs[220] = 0xdeadbeefU;
                        eval.regs[222] = ur6;
                        eval.regs[223] = ur7;
                        eval.regs[239] = packed;
                        const auto before_preds = eval.preds;
                        eval.Run(lowered_ureg_neg.instructions);
                        const auto ref = ReferenceLeaHi(0, ur7, ur6, 0, false, true, cin, false);
                        CHECK(eval.regs[220] == ref.rd);
                        CHECK(eval.regs[239] == ((packed & ~cout_mask) | (ref.carry ? cout_mask : 0U)));
                        CHECK(eval.preds == before_preds);

                        MaxwellEvaluator eval_imm;
                        eval_imm.regs[220] = 0xdeadbeefU;
                        eval_imm.regs[222] = ur6;
                        eval_imm.regs[239] = packed;
                        eval_imm.Run(lowered_uimm_neg.instructions);
                        const auto ref_imm = ReferenceLeaHi(0, 1U, ur6, 0, false, true, cin, false);
                        CHECK(eval_imm.regs[220] == ref_imm.rd);
                        CHECK(eval_imm.regs[239] == ((packed & ~cout_mask) | (ref_imm.carry ? cout_mask : 0U)));
                        CHECK(eval_imm.preds == before_preds);
                    }
                }
            }
        }

        // Uniform .X with carry-out PT (7) and carry-in UP2 must read UP2 (not ordinary P2) and leave R239 and P2/P4 unchanged.
        {
            const u32 w2 = (2U << 23) | (1U << 10) | (7U << 17) | (1U << 16) | 6U; // Rc=UR6, .HI, .X, UP2 in, PT out
            const Instruction ureg_pt{{0x05047291U, 7U, w2, 0x000fe400U}};
            const auto lowered_pt = LowerToMaxwell(std::array{ureg_pt, Exit});
            INFO(lowered_pt.error);
            REQUIRE(static_cast<bool>(lowered_pt));

            MaxwellEvaluator eval_up2_set;
            eval_up2_set.regs[220] = 0xdeadbeefU; // UR4
            eval_up2_set.regs[222] = 0xffffffffU; // UR6
            eval_up2_set.regs[223] = 0U;          // UR7
            eval_up2_set.regs[239] = 0x12340010U; // UP2 (bit 4) set
            eval_up2_set.preds[2] = false;
            eval_up2_set.preds[4] = false;
            const auto preds_up2_set = eval_up2_set.preds;
            eval_up2_set.Run(lowered_pt.instructions);
            CHECK(eval_up2_set.regs[220] == 0U);
            CHECK(eval_up2_set.regs[239] == 0x12340010U);
            CHECK(eval_up2_set.preds == preds_up2_set);

            MaxwellEvaluator eval_p2_decoy;
            eval_p2_decoy.regs[220] = 0xdeadbeefU; // UR4
            eval_p2_decoy.regs[222] = 0xffffffffU; // UR6
            eval_p2_decoy.regs[223] = 0U;          // UR7
            eval_p2_decoy.regs[239] = 0x12340000U; // UP2 clear
            eval_p2_decoy.preds[2] = true;         // Ordinary P2 decoy set
            eval_p2_decoy.preds[4] = false;
            const auto preds_p2_decoy = eval_p2_decoy.preds;
            eval_p2_decoy.Run(lowered_pt.instructions);
            CHECK(eval_p2_decoy.regs[220] == 0xffffffffU);
            CHECK(eval_p2_decoy.regs[239] == 0x12340000U);
            CHECK(eval_p2_decoy.preds == preds_p2_decoy);
        }
    }
}

TEST_CASE("Ampere LEA with a constant base and no carry out lowers to ISCADD", "[video_core][ampere]") {
    // LEA R0, R0, c[0][0x2e0]-style constant, 0x8 from Pokemon Pokopia's album compute shaders.
    const std::array<Instruction, 2> code{{{{0x00007a11, 0x01002e00, 0x078e40ff, 0x000fe200}}, Exit}};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    // ISCADD R0, R0, R251, 8 with the constant loaded into R251, and no carry compare.
    const auto& out = lowered.instructions;
    REQUIRE(std::find(out.begin(), out.end(), 0x5c1804000fb70000ULL) != out.end());
    REQUIRE(std::none_of(out.begin(), out.end(), [](u64 i) { return (i >> 48) == 0x5b60; }));
}

TEST_CASE("Ampere SHF.L.U32.HI immediate without .W lowers to a clamping SHL", "[video_core][ampere]") {
    // SHF.L.U32.HI R16, RZ, R14, 0xff from Pokemon Pokopia's photo compute shaders.
    const std::array<Instruction, 2> code{{{{0xff107419, 0x000000ff, 0x0001060e, 0x080fe400}}, Exit}};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    // SHL R16, R250, R14 without .W (bit 39), so a shift of 32 or more gives zero.
    const auto& out = lowered.instructions;
    REQUIRE(std::find(out.begin(), out.end(), 0x5c48000000e7fa10ULL) != out.end());
}

TEST_CASE("Ampere SHF.L.U32.HI shifts a high word from a constant", "[video_core][ampere]") {
    // SHF.L.U32.HI R1, RZ, R6, c[4][0x4] from a Final Fantasy VII Rebirth compute shader.
    const Instruction capture{{0xff017619, 0x01000100, 0x00010606, 0x000fc800}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    // R250 = c[4][0x4], then SHL R1, R250, R6 without .W, so a shift of 32 or more gives zero.
    CHECK(lowered.instructions[0] == 0x4c980790001700faULL);
    CHECK(lowered.instructions[1] == 0x5c4800000067fa01ULL);

    auto wrapped = capture;
    wrapped.words[2] |= 1U << 11;
    const auto wrapped_lowered = LowerToMaxwell(std::array{wrapped, Exit});
    REQUIRE(wrapped_lowered);
    CHECK(wrapped_lowered.instructions[1] == 0x5c4800800067fa01ULL);

    // A low word, |c|, -c, another type, a right shift, the low result and a bindless constant.
    for (const u32 bit : {24U, 62U, 63U, 73U, 76U, 80U, 91U}) {
        auto invalid = capture;
        invalid.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
}

TEST_CASE("Ampere LEA.HI negates a constant base", "[video_core][ampere]") {
    // LEA.HI R5, R0, -c[4][0x34], RZ, 0x8 from a Final Fantasy VII Rebirth compute shader.
    const Instruction capture{{0x00057a11, 0x81000d00, 0x078f40ff, 0x020fc800}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    // R250 = R0 >> 24, then IADD R5, R250, -R251 with the constant in R251.
    const auto& out = lowered.instructions;
    CHECK(std::ranges::count(out, 0x38280000018700faULL) == 1);
    CHECK(std::ranges::count(out, 0x5c1100000fb7fa05ULL) == 1);

    auto positive = capture;
    positive.words[1] &= ~(1U << 31);
    const auto positive_lowered = LowerToMaxwell(std::array{positive, Exit});
    REQUIRE(positive_lowered);
    CHECK(std::ranges::count(positive_lowered.instructions, 0x5c1000000fb7fa05ULL) == 1);

    // |c|, the carry form and a carry out.
    for (const u32 bit : {62U, 74U, 81U}) {
        auto invalid = capture;
        invalid.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
}

TEST_CASE("Ampere gathers with the handle in a register take AOFFI offsets",
          "[video_core][ampere]") {
    // TLD4.B.R.AOFFI R8 (R10), R30 (x, y), R32 (handle, offsets), 2D, RGBA from a Final Fantasy
    // VII Rebirth compute shader.
    const Instruction capture{{0x1e087364, 0x38000020, 0x041e1f0a, 0x00014200}};
    const auto move = [](u32 target, u32 source) {
        return 0x5c98078000070000ULL | target | (u64{source} << 20);
    };
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    const std::vector<u64> expected{
        move(250, 30), move(251, 31), move(246, 32), move(247, 33), 0xdefa0017af67fafaULL,
        move(8, 250),  move(9, 251),  move(10, 252), move(11, 253),
    };
    REQUIRE(lowered.instructions.size() == expected.size() + 1);
    CHECK(std::equal(expected.begin(), expected.end(), lowered.instructions.begin()));

    // Without offsets R33 is not read and the gather has none.
    auto plain = capture;
    plain.words[2] &= ~(1U << 12);
    const auto plain_lowered = LowerToMaxwell(std::array{plain, Exit});
    REQUIRE(plain_lowered);
    CHECK(std::ranges::count(plain_lowered.instructions, move(247, 33)) == 0);
    CHECK(std::ranges::count(plain_lowered.instructions, 0xdefa0007af67fafaULL) == 1);

    // Per-tap offsets, a depth compare and F16 results.
    for (const u32 bit : {77U, 78U, 79U}) {
        auto invalid = capture;
        invalid.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
}

TEST_CASE("Ampere BMSK clamps both shifts when the destination aliases either input",
          "[video_core][ampere]") {
    struct Mask {
        u32 guard, dest, start, width;
        Instruction instruction;
    };
    for (const auto& [guard, dest, start, width, mask] : {
             // ELDEN RING's light list compute program, then two from Devil May Cry 5.
             Mask{3, 16, 18, 25, {{0x1210321b, 0x19, 0, 0x000fc800}}},
             Mask{7, 52, 7, 52, {{0x0734721b, 0x34, 0, 0x000fc800}}},
             Mask{7, 13, 14, 13, {{0x0e0d721b, 0x0d, 0, 0x000fc800}}},
             Mask{9, 23, 23, 68, {{0x1717921b, 0x44, 0, 0x000fc800}}},
         }) {
        const auto lowered = LowerToMaxwell(std::array{mask, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 5);
        const u64 predicate = u64{guard} << 16;
        CHECK(lowered.instructions[0] == (0x010ffffffff0f0faULL | predicate));
        CHECK(lowered.instructions[1] ==
              (0x5c4800000000fafaULL | predicate | (u64{width} << 20)));
        CHECK(lowered.instructions[2] == (0x044ffffffff0fafaULL | predicate));
        CHECK(lowered.instructions[3] ==
              (0x5c4800000000fa00ULL | predicate | (u64{start} << 20) | dest));
    }
    // Wrap mode (bit 75), an unknown source bit and RZ as the destination.
    for (const auto invalid : {Instruction{{0x1514721b, 20, 0x800, 0}},
                               Instruction{{0x1514721b, 0x114, 0, 0}},
                               Instruction{{0x15ff721b, 20, 0, 0}}}) {
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
}

TEST_CASE("Ampere guarded UIADD3 lowers to a guarded IADD32I or IADD", "[video_core][ampere]") {
    // @!UP0 UIADD3 UR6, UR14, 0x1c, URZ from Pokemon Pokopia's photo compute shaders.
    // @UP0 UIADD3 UR6, UR6, UR7, URZ from the same shaders (UR second source).
    struct Case { u32 guarded, plain, guard; };
    // @!UP1 UIADD3 UR6, UR9, UR8, UR6 (a third source: two guarded adds).
    struct Words { u32 b, w2, w3; };
    const auto words = [](u32 guarded) {
        return guarded == 0x0e068890 ? Words{0x1c, 0x0fffe03f, 0x000fcc00}
             : guarded == 0x06060290 ? Words{0x7, 0x0fffe03f, 0x000fc800}
                                     : Words{0x8, 0x0fffe006, 0x000fc800};
    };
    for (const Case c : {Case{0x0e068890, 0x0e067890, 0xe}, Case{0x06060290, 0x06067290, 0x6},
                         Case{0x09069290, 0x09067290, 0xd}}) {
        const Words w = words(c.guarded);
        const std::array<Instruction, 2> guarded{{{{c.guarded, w.b, w.w2, w.w3}}, Exit}};
        const std::array<Instruction, 2> plain{{{{c.plain, w.b, w.w2, w.w3}}, Exit}};
        const auto lowered = LowerToMaxwell(guarded);
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        const auto reference = LowerToMaxwell(plain);
        REQUIRE(static_cast<bool>(reference));
        // The same add as the unguarded one, predicated on P6 (negated for @!UP0) where UP0 is swapped in.
        // Every add of the unguarded lowering appears again, predicated on the swapped-in guard.
        const auto& out = lowered.instructions;
        for (const u64 add : reference.instructions) {
            if ((add >> 52) == 0xe30) continue; // EXIT
            const u64 guarded_add = (add & ~(u64{0xf} << 16)) | (u64{c.guard} << 16);
            REQUIRE(std::find(out.begin(), out.end(), guarded_add) != out.end());
        }
    }
}

TEST_CASE("Ampere DEPBAR.LE preserves shared visibility for SB0 wait lists", "[video_core][ampere]") {
    // DEPBAR.LE SB5, 0x1 and DEPBAR.LE SB0, 0x0, {3,2,1} (Pokemon Pokopia's photo compute shaders).
    for (const u32 word : {0x0000d040U, 0x0000800eU, 0x00008000U, 0x00008fffU, 0x0000ffffU}) {
        const std::array<Instruction, 2> code{{{{0x0000791a, word, 0, 0x000fce00}}, Exit}};
        const auto lowered = LowerToMaxwell(code);
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        REQUIRE(lowered.instructions.size() == 1);
        REQUIRE(lowered.instructions.back() == 0xe30000000007000fULL);
        const Instruction copy{{0x02067fae, 0, 0x0f901c08, 0}};
        const auto copying = LowerToMaxwell(std::array{copy, code[0], Exit});
        INFO(copying.error);
        REQUIRE(copying);
        const bool shared_wait = (word & 0x7000U) == 0;
        REQUIRE(std::count(copying.instructions.begin(), copying.instructions.end(),
                           0xef98000000070000ULL) == (shared_wait ? 1 : 0));
        REQUIRE(copying.source_instruction_offsets[2] - copying.source_instruction_offsets[1] ==
                (shared_wait ? 1U : 0U));
        if (shared_wait) {
            REQUIRE(copying.instructions[copying.source_instruction_offsets[1]] ==
                    0xef98000000070000ULL);
        }
        REQUIRE(copying.instructions.back() == 0xe30000000007000fULL);
    }
}

TEST_CASE("Ampere SHF.R.U32.W.HI wraps the count before shifting the high word in place",
          "[video_core][ampere]") {
    constexpr std::array<Instruction, 2> logged{{
        {{0xff0c7819, 8, 0x00011e0c, 0x008fc800}},
        {{0xff0d7819, 8, 0x00011e0d, 0x008fc800}},
    }};
    for (auto shift : logged) {
        const u32 reg = shift.Bits(16, 8);
        for (const u32 count : {8U, 0U, 31U, 32U, 33U, 0xffffffffU}) {
            shift.words[1] = count;
            const auto lowered = LowerToMaxwell(std::array{shift, Exit});
            INFO(lowered.error);
            REQUIRE(lowered);
            REQUIRE(lowered.instructions.size() == 2);
            CHECK(lowered.instructions[0] ==
                  (0x3828000000070000ULL | (u64{count % 32} << 20) | (u64{reg} << 8) | reg));
        }
    }

    const Instruction guarded{{0xff039819, 33, 0x00011e0d, 0}};
    const auto lowered = LowerToMaxwell(std::array{guarded, Exit});
    REQUIRE(lowered);
    CHECK(lowered.instructions.front() == 0x3828000000190d03ULL);

    const Instruction clamp{{0xff0c7819, 32, 0x0001160c, 0}};
    const auto clamped = LowerToMaxwell(std::array{clamp, Exit});
    REQUIRE(clamped);
    CHECK(clamped.instructions.front() == 0x3828000002070c0cULL);
    for (const u32 bit : {31U, 74U, 76U, 80U, 81U}) {
        auto other = logged[0];
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet SHF.R.32.W.HI shifts the high word by the count modulo 32",
          "[video_core][ampere]") {
    constexpr std::array<Instruction, 7> logged{{
        {{0xff007819, 0x00000008, 0x00011c09, 0x000fc800}},
        {{0xff007819, 0x00000008, 0x00011c06, 0x000fc800}},
        {{0xff067819, 0x0000000c, 0x00011e06, 0x000fe400}},
        {{0xff007819, 0x00000006, 0x00011e08, 0x020fc800}},
        {{0xff067819, 0x00000010, 0x00011e09, 0x000fe400}},
        {{0xff007819, 0x00000006, 0x00011e06, 0x020fc800}},
        {{0xff107819, 0x00000002, 0x00011e00, 0x004fc800}},
    }};
    for (const auto& capture : logged) {
        const u64 is_signed = capture.Bits(73, 1) ^ 1;
        const u32 high = capture.Bits(64, 8);
        const auto lowered = LowerToMaxwell(std::array{capture, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 2);
        CHECK(lowered.instructions[0] ==
              (0x3828000000070000ULL | (is_signed << 48) | (u64{capture.words[1]} << 20) |
               (u64{high} << 8) | capture.Bits(16, 8)));
        for (const bool in_place : {false, true}) {
            auto shift = capture;
            const u32 dest = in_place ? high : 1U;
            shift.words[0] = (shift.words[0] & ~0xff0000U) | (dest << 16);
            for (const u32 count : {0U, 31U, 32U, 33U}) {
                shift.words[1] = count;
                const auto wrapped = LowerToMaxwell(std::array{shift, Exit});
                INFO(wrapped.error);
                REQUIRE(wrapped);
                REQUIRE(wrapped.instructions.size() == 2);
                CHECK(wrapped.instructions[0] ==
                      (0x3828000000070000ULL | (is_signed << 48) | (u64{count % 32} << 20) |
                       (u64{high} << 8) | dest));
            }
        }
    }
    for (const u32 bit : {24U, 74U, 76U, 80U}) {
        auto other = logged[0];
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet SHF.L.U32.W shifts the low word by the count modulo 32",
          "[video_core][ampere]") {
    constexpr Instruction capture{{0x02007819, 0x00000010, 0x00000eff, 0x001fc800}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 2);
    CHECK(lowered.instructions[0] == 0x3848000001070200ULL);
    for (const bool in_place : {false, true}) {
        auto shift = capture;
        const u32 dest = in_place ? 2U : 0U;
        shift.words[0] = (shift.words[0] & ~0xff0000U) | (dest << 16);
        for (const u32 count : {0U, 31U, 32U, 33U}) {
            shift.words[1] = count;
            const auto wrapped = LowerToMaxwell(std::array{shift, Exit});
            INFO(wrapped.error);
            REQUIRE(wrapped);
            REQUIRE(wrapped.instructions.size() == 2);
            CHECK(wrapped.instructions[0] ==
                  (0x3848000000070200ULL | (u64{count % 32} << 20) | dest));
        }
    }
    for (const u32 bit : {64U, 73U, 76U, 80U}) {
        auto other = capture;
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet array depth gather reads the reference after y in Rb",
          "[video_core][ampere]") {
    constexpr std::array<Instruction, 2> logged{{
        {{0x24187b63, 0xb0802822, 0x041e4f1a, 0x000f4200}},
        {{0x341c7b63, 0xb0802814, 0x041e4f1e, 0x000f4200}},
    }};
    const auto mov = [](u32 target, u32 source) {
        return 0x5c98078000070000ULL | (u64{source} << 20) | target;
    };
    for (const auto& capture : logged) {
        const u32 a = capture.Bits(24, 8), b = capture.Bits(32, 8);
        const u32 dest = capture.Bits(16, 8), second = capture.Bits(64, 8);
        const auto lowered = LowerToMaxwell(std::array{capture, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        CHECK(lowered.required_texture_buffer == 2);
        const std::vector<u64> expected{
            mov(250, a), mov(251, a + 1), mov(252, b), mov(246, b + 1),
            0xc8000000000700faULL | (u64{250} << 8) | (u64{246} << 20) | (u64{3} << 28) |
                (u64{15} << 31) | (u64{0x28} << 36) | (u64{1} << 49) | (u64{1} << 50) |
                (u64{7} << 51),
            mov(dest, 250), mov(dest + 1, 251), mov(second, 252), mov(second + 1, 253),
        };
        REQUIRE(lowered.instructions.size() == expected.size() + 1);
        CHECK(std::equal(expected.begin(), expected.end(), lowered.instructions.begin()));
    }
    auto past_limit = logged[0];
    past_limit.words[1] = (past_limit.words[1] & ~0xffU) | 245U;
    CHECK_FALSE(LowerToMaxwell(std::array{past_limit, Exit}));
    for (const u32 bit : {76U, 79U, 80U}) {
        auto other = logged[0];
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet SURED.STRONG.SYS lowers as the GPU-scope reduction",
          "[video_core][ampere]") {
    constexpr Instruction capture{{0x0600759f, 0x60804a00, 0x01114000, 0x004fe200}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 2);
    CHECK(lowered.required_texture_buffer == 2);
    CHECK(lowered.instructions[0] == 0xeb4804a602070600ULL);
    auto gpu_scope = capture;
    gpu_scope.words[2] = 0x0110e000;
    const auto gpu = LowerToMaxwell(std::array{gpu_scope, Exit});
    REQUIRE(gpu);
    CHECK(gpu.instructions[0] == lowered.instructions[0]);
    for (const u32 order : {0U, 4U, 5U, 11U}) {
        auto other = capture;
        other.words[2] = (other.words[2] & ~(15U << 13)) | (order << 13);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet I2F.F64.U64 writes a register pair", "[video_core][ampere]") {
    constexpr Instruction capture{{0x000e7312, 0x0000000e, 0x00301800, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 2);
    // Maxwell I2F: destination format 3 (F64) at 8, source format 3 (64-bit) at 10.
    CHECK(lowered.instructions[0] == 0x5cb8000000e70f0eULL);
    auto other = capture;
    other.words[0] = 0x00107312;
    other.words[2] |= 0x400U;
    const auto signed_pair = LowerToMaxwell(std::array{other, Exit});
    REQUIRE(signed_pair);
    CHECK(signed_pair.instructions[0] == 0x5cb8000000e72f10ULL);
    auto f32 = capture;
    f32.words[2] = 0x00301000;
    const auto single = LowerToMaxwell(std::array{f32, Exit});
    REQUIRE(single);
    CHECK(single.instructions[0] == 0x5cb8000000e70e0eULL);
    for (const u32 dest : {15U, 246U, 255U}) {
        auto unaligned = capture;
        unaligned.words[0] = (unaligned.words[0] & ~0xff0000U) | (dest << 16);
        CHECK_FALSE(LowerToMaxwell(std::array{unaligned, Exit}));
    }
    auto f16 = capture;
    f16.words[2] = 0x00300800;
    CHECK_FALSE(LowerToMaxwell(std::array{f16, Exit}));
}

TEST_CASE("Ampere guarded USHF.R.U32.HI lowers to a guarded SHR", "[video_core][ampere]") {
    // @UP0 USHF.R.U32.HI UR7, URZ, 0x2, UR6 from Pokemon Pokopia's photo compute shaders.
    const std::array<Instruction, 2> guarded{{{{0x3f070899, 0x2, 0x08011606, 0x000fcc00}}, Exit}};
    const std::array<Instruction, 2> plain{{{{0x3f077899, 0x2, 0x08011606, 0x000fcc00}}, Exit}};
    const auto lowered = LowerToMaxwell(guarded);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const auto reference = LowerToMaxwell(plain);
    REQUIRE(static_cast<bool>(reference));
    const u64 shift = reference.instructions.front();
    const u64 guarded_shift = (shift & ~(u64{0xf} << 16)) | (u64{6} << 16);
    const auto& out = lowered.instructions;
    REQUIRE(std::find(out.begin(), out.end(), guarded_shift) != out.end());
}
} // namespace
