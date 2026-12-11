// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;
namespace IR = Shader::IR;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};
constexpr Instruction LoggedF2I{{0x00067b05, 0x40c03400, 0x00212800, 0x000e2200}};
constexpr std::array<Instruction, 2> LoggedShifts{{
    {{0xff107419, 0x000000ff, 0x0001060e, 0x080fe400}},
    {{0xff0c7419, 0x000000ff, 0x0001060b, 0x080fe400}},
}};

u32 Address(u32 index) {
    return 0x50 + index * 8 + ((index + 1) / 3) * 8;
}

class LoggedEnvironment final : public Shader::Environment {
public:
    explicit LoggedEnvironment(std::span<const u64> code_) : code{code_} {
        stage = Shader::Stage::Compute;
    }

    u64 ReadInstruction(u32 address) override {
        for (u32 index = 0; index < code.size(); ++index) {
            if (Address(index) == address)
                return code[index];
        }
        FAIL("Read outside logged instruction fixture at " << address);
        return 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        FAIL("Unexpected constant buffer specialization");
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 4096; }
    std::array<u32, 3> WorkgroupSize() const override { return {32, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    bool HasNativeInstructions() const override { return true; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::span<const u64> code;
};

u32 EvaluateShift(IR::Value value) {
    value = value.Resolve();
    if (value.IsImmediate()) {
        if (value.Type() == IR::Type::F32) {
            return std::bit_cast<u32>(value.F32());
        }
        return value.Type() == IR::Type::U1 ? u32{value.U1()} : value.U32();
    }
    const auto& inst = *value.Inst();
    const auto arg = [&](size_t index) { return EvaluateShift(inst.Arg(index)); };
    switch (inst.GetOpcode()) {
    case IR::Opcode::Identity:
        return arg(0);
    case IR::Opcode::BitCastU32F32:
    case IR::Opcode::BitCastF32U32:
        return arg(0);
    case IR::Opcode::FPFma32:
        return std::bit_cast<u32>(std::fma(std::bit_cast<float>(arg(0)),
                                         std::bit_cast<float>(arg(1)),
                                         std::bit_cast<float>(arg(2))));
    case IR::Opcode::IAdd32:
        return arg(0) + arg(1);
    case IR::Opcode::INeg32:
        return 0U - arg(0);
    case IR::Opcode::BitwiseAnd32:
        return arg(0) & arg(1);
    case IR::Opcode::BitwiseOr32:
        return arg(0) | arg(1);
    case IR::Opcode::ULessThan:
        return arg(0) < arg(1);
    case IR::Opcode::SelectU32:
        return arg(0) ? arg(1) : arg(2);
    case IR::Opcode::ShiftLeftLogical32: {
        const u32 shift = arg(1);
        if (shift >= 32)
            throw std::domain_error("Unmasked out-of-range shift reaches the result");
        return arg(0) << shift;
    }
    default:
        throw std::logic_error(std::string{IR::NameOf(inst.GetOpcode())});
    }
}

void TranslateAndEmit(std::span<const u64> code, std::optional<u32> expected = std::nullopt) {
    LoggedEnvironment env{code};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
    Shader::ObjectPool<IR::Inst> inst_pool;
    Shader::ObjectPool<IR::Block> block_pool;
    auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                    Shader::HostTranslateInfo{});
    u32 stores = 0;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::WriteSharedU32)
                continue;
            ++stores;
            if (expected) {
                INFO(IR::DumpProgram(program));
                CHECK(EvaluateShift(inst.Arg(1)) == *expected);
            }
        }
    }
    REQUIRE(stores == 1);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010400;
    const auto spirv = Shader::Backend::SPIRV::EmitSPIRV(profile, program);
    REQUIRE(spirv.size() > 5);
    CHECK(spirv.front() == 0x07230203);
}

u64 Store(u32 source) {
    return 0xef58000000070000ULL | source | (255ULL << 8) | (4ULL << 48);
}

constexpr u64 LoadShared(u32 dest, u32 offset) {
    return 0xef48000000070000ULL | dest | (255ULL << 8) | (u64{offset} << 20) | (4ULL << 48);
}

constexpr u64 StoreShared(u32 src, u32 offset) {
    return 0xef58000000070000ULL | src | (255ULL << 8) | (u64{offset} << 20) | (4ULL << 48);
}

constexpr u64 MovImm(u32 dest, u32 value) {
    return 0x0100000000070000ULL | dest | (15ULL << 12) | (u64{value} << 20);
}

constexpr u64 R2pImm(u32 src, u32 mask) {
    return 0x38f0000000070000ULL | (u64{src} << 8) | (u64{mask} << 20);
}

constexpr u64 SelPred(u32 dest, u32 one_reg, u32 pred) {
    return 0x5ca0000000070000ULL | dest | (u64{one_reg} << 8) | (255ULL << 20) |
           (u64{pred} << 39);
}

void ExecuteSharedProgram(const IR::Program& program, std::array<u32, 8>& shared,
                          u32 expected_writes) {
    std::unordered_map<const IR::Inst*, u64> values;
    const auto read_value = [&](IR::Value value) -> u64 {
        value = value.Resolve();
        if (value.IsImmediate()) {
            switch (value.Type()) {
            case IR::Type::U1:
                return value.U1() ? 1ULL : 0ULL;
            case IR::Type::U32:
                return value.U32();
            case IR::Type::U64:
                return value.U64();
            default:
                throw std::logic_error("Unsupported immediate type in LEA.HI frontend test");
            }
        }
        return values.at(value.Inst());
    };
    const auto eval_inst = [&](const IR::Inst& inst) -> u64 {
        const auto a = [&](size_t index) -> u64 { return read_value(inst.Arg(index)); };
        switch (inst.GetOpcode()) {
        case IR::Opcode::UndefU1:
        case IR::Opcode::UndefU8:
        case IR::Opcode::UndefU16:
        case IR::Opcode::UndefU32:
        case IR::Opcode::UndefU64:
            return 0ULL;
        case IR::Opcode::Identity:
        case IR::Opcode::ConditionRef:
        case IR::Opcode::PackUint2x32:
        case IR::Opcode::UnpackUint2x32:
            return a(0);
        case IR::Opcode::LoadSharedU32: {
            const u32 offset = static_cast<u32>(a(0));
            REQUIRE((offset & 3U) == 0U);
            REQUIRE(offset / 4U < shared.size());
            return shared[offset / 4U];
        }
        case IR::Opcode::CompositeConstructU32x2:
            return static_cast<u32>(a(0)) | (a(1) << 32);
        case IR::Opcode::CompositeExtractU32x2:
            return static_cast<u32>(a(0) >> (a(1) * 32));
        case IR::Opcode::SelectU1:
        case IR::Opcode::SelectU32:
        case IR::Opcode::SelectU64:
            return a(0) != 0 ? a(1) : a(2);
        case IR::Opcode::IAdd32:
            return static_cast<u32>(a(0) + a(1));
        case IR::Opcode::ISub32:
            return static_cast<u32>(a(0) - a(1));
        case IR::Opcode::INeg32:
            return static_cast<u32>(0U - static_cast<u32>(a(0)));
        case IR::Opcode::UMin32:
            return std::min(static_cast<u32>(a(0)), static_cast<u32>(a(1)));
        case IR::Opcode::UMax32:
            return std::max(static_cast<u32>(a(0)), static_cast<u32>(a(1)));
        case IR::Opcode::GetCarryFromOp: {
            const IR::Inst* const op = inst.Arg(0).Inst();
            REQUIRE(op != nullptr);
            REQUIRE(op->GetOpcode() == IR::Opcode::IAdd32);
            const u64 sum = u64{static_cast<u32>(read_value(op->Arg(0)))} +
                            u64{static_cast<u32>(read_value(op->Arg(1)))};
            return (sum >> 32) != 0 ? 1ULL : 0ULL;
        }
        case IR::Opcode::GetZeroFromOp:
            return static_cast<u32>(a(0)) == 0U ? 1ULL : 0ULL;
        case IR::Opcode::GetSignFromOp:
            return (static_cast<u32>(a(0)) >> 31) != 0U ? 1ULL : 0ULL;
        case IR::Opcode::GetOverflowFromOp: {
            const IR::Inst* const op = inst.Arg(0).Inst();
            REQUIRE(op != nullptr);
            REQUIRE(op->GetOpcode() == IR::Opcode::IAdd32);
            const u32 lhs = static_cast<u32>(read_value(op->Arg(0)));
            const u32 rhs = static_cast<u32>(read_value(op->Arg(1)));
            const u32 res = lhs + rhs;
            return (((~(lhs ^ rhs)) & (lhs ^ res)) >> 31) != 0U ? 1ULL : 0ULL;
        }
        case IR::Opcode::BitwiseAnd32:
            return static_cast<u32>(a(0) & a(1));
        case IR::Opcode::BitwiseOr32:
            return static_cast<u32>(a(0) | a(1));
        case IR::Opcode::BitwiseXor32:
            return static_cast<u32>(a(0) ^ a(1));
        case IR::Opcode::BitwiseNot32:
            return static_cast<u32>(~static_cast<u32>(a(0)));
        case IR::Opcode::ShiftLeftLogical32: {
            const u32 shift = static_cast<u32>(a(1));
            return shift >= 32U ? 0ULL : static_cast<u32>(static_cast<u32>(a(0)) << shift);
        }
        case IR::Opcode::ShiftRightLogical32: {
            const u32 shift = static_cast<u32>(a(1));
            return shift >= 32U ? 0ULL : static_cast<u32>(static_cast<u32>(a(0)) >> shift);
        }
        case IR::Opcode::ShiftRightArithmetic32: {
            const u32 shift = static_cast<u32>(a(1));
            const s32 val = static_cast<s32>(static_cast<u32>(a(0)));
            return shift >= 32U ? (val < 0 ? 0xffffffffULL : 0ULL)
                                : static_cast<u32>(val >> shift);
        }
        case IR::Opcode::ShiftLeftLogical64:
            return a(0) << (static_cast<u32>(a(1)) & 63U);
        case IR::Opcode::ShiftRightLogical64:
            return a(0) >> (static_cast<u32>(a(1)) & 63U);
        case IR::Opcode::ShiftRightArithmetic64:
            return static_cast<u64>(static_cast<s64>(a(0)) >> (static_cast<u32>(a(1)) & 63U));
        case IR::Opcode::BitFieldUExtract: {
            const u32 offset = std::min(static_cast<u32>(a(1)), 32U);
            const u32 count = std::min(static_cast<u32>(a(2)), 32U - offset);
            return count == 0U ? 0ULL : (a(0) >> offset) & ((u64{1} << count) - 1ULL);
        }
        case IR::Opcode::BitFieldInsert: {
            const u32 offset = std::min(static_cast<u32>(a(2)), 32U);
            const u32 count = std::min(static_cast<u32>(a(3)), 32U - offset);
            const u64 mask = ((u64{1} << count) - 1ULL) << offset;
            return static_cast<u32>((a(0) & ~mask) | ((a(1) << offset) & mask));
        }
        case IR::Opcode::IEqual:
            return a(0) == a(1) ? 1ULL : 0ULL;
        case IR::Opcode::INotEqual:
            return a(0) != a(1) ? 1ULL : 0ULL;
        case IR::Opcode::ULessThan:
            return static_cast<u32>(a(0)) < static_cast<u32>(a(1)) ? 1ULL : 0ULL;
        case IR::Opcode::ULessThanEqual:
            return static_cast<u32>(a(0)) <= static_cast<u32>(a(1)) ? 1ULL : 0ULL;
        case IR::Opcode::UGreaterThan:
            return static_cast<u32>(a(0)) > static_cast<u32>(a(1)) ? 1ULL : 0ULL;
        case IR::Opcode::UGreaterThanEqual:
            return static_cast<u32>(a(0)) >= static_cast<u32>(a(1)) ? 1ULL : 0ULL;
        case IR::Opcode::SLessThan:
            return static_cast<s32>(static_cast<u32>(a(0))) <
                           static_cast<s32>(static_cast<u32>(a(1)))
                       ? 1ULL
                       : 0ULL;
        case IR::Opcode::SGreaterThanEqual:
            return static_cast<s32>(static_cast<u32>(a(0))) >=
                           static_cast<s32>(static_cast<u32>(a(1)))
                       ? 1ULL
                       : 0ULL;
        case IR::Opcode::LogicalAnd:
            return (a(0) != 0 && a(1) != 0) ? 1ULL : 0ULL;
        case IR::Opcode::LogicalOr:
            return (a(0) != 0 || a(1) != 0) ? 1ULL : 0ULL;
        case IR::Opcode::LogicalXor:
            return ((a(0) != 0) != (a(1) != 0)) ? 1ULL : 0ULL;
        case IR::Opcode::LogicalNot:
            return a(0) == 0 ? 1ULL : 0ULL;
        default:
            throw std::logic_error(std::string{IR::NameOf(inst.GetOpcode())});
        }
    };

    const IR::Block* prev_block = nullptr;
    u32 writes = 0;
    for (size_t i = 0; i < program.syntax_list.size(); ++i) {
        const auto& node = program.syntax_list[i];
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::Block: {
            const IR::Block* const block = node.data.block;
            std::vector<std::pair<const IR::Inst*, u64>> phi_updates;
            for (const IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() != IR::Opcode::Phi) {
                    continue;
                }
                bool matched = false;
                for (size_t k = 0; k < inst.NumArgs(); ++k) {
                    if (inst.PhiBlock(k) == prev_block) {
                        phi_updates.emplace_back(&inst, read_value(inst.Arg(k)));
                        matched = true;
                        break;
                    }
                }
                INFO(IR::DumpProgram(program));
                REQUIRE(matched);
            }
            for (const auto& [phi_inst, val] : phi_updates) {
                values[phi_inst] = val;
            }
            for (const IR::Inst& inst : block->Instructions()) {
                const auto op = inst.GetOpcode();
                if (op == IR::Opcode::Phi || op == IR::Opcode::Prologue ||
                    op == IR::Opcode::Epilogue || op == IR::Opcode::Void ||
                    op == IR::Opcode::Reference) {
                    continue;
                }
                if (op == IR::Opcode::WriteSharedU32) {
                    const u32 offset = static_cast<u32>(read_value(inst.Arg(0)));
                    const u32 word = static_cast<u32>(read_value(inst.Arg(1)));
                    REQUIRE((offset & 3U) == 0U);
                    REQUIRE(offset / 4U < shared.size());
                    shared[offset / 4U] = word;
                    ++writes;
                    continue;
                }
                values[&inst] = eval_inst(inst);
            }
            prev_block = block;
            break;
        }
        case IR::AbstractSyntaxNode::Type::If:
            if (read_value(node.data.if_node.cond) == 0) {
                size_t depth = 1;
                while (depth > 0 && ++i < program.syntax_list.size()) {
                    if (program.syntax_list[i].type == IR::AbstractSyntaxNode::Type::If) {
                        ++depth;
                    } else if (program.syntax_list[i].type ==
                               IR::AbstractSyntaxNode::Type::EndIf) {
                        --depth;
                    }
                }
            }
            break;
        case IR::AbstractSyntaxNode::Type::EndIf:
            break;
        case IR::AbstractSyntaxNode::Type::Return:
            REQUIRE(writes == expected_writes);
            return;
        default:
            FAIL("Unexpected control-flow node in LEA.HI frontend test");
            return;
        }
    }
    REQUIRE(writes == expected_writes);
}

void EmitAndCheckSpirv(IR::Program& program) {
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010400;
    const auto spirv = Shader::Backend::SPIRV::EmitSPIRV(profile, program);
    REQUIRE(spirv.size() > 5);
    CHECK(spirv.front() == 0x07230203);
}
} // namespace

TEST_CASE("Logged Pokopia absolute constant F2I retains U16 rounding and reaches SPIRV",
          "[video_core][ampere][logged_numeric]") {
    const auto lowered = LowerToMaxwell(std::array{LoggedF2I, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    const std::array<u64, 6> expected{
        0x4c98000000070000ULL | 252 | (15ULL << 39) | (0x34ULL << 20) | (3ULL << 34),
        0x0400000000070000ULL | 252 | (252ULL << 8) | (0x7fffffffULL << 20),
        0x5800000000070000ULL | 250 | (252ULL << 8) | (252ULL << 20) |
            (7ULL << 39) | (7ULL << 48),
        0x5c40000000070000ULL | 250 | (252ULL << 8) | (250ULL << 20) | (7ULL << 48),
        0x5cb0000000070000ULL | 6 | (1ULL << 8) | (2ULL << 10) | (250ULL << 20) |
            (1ULL << 44),
        0xe30000000007000fULL,
    };
    REQUIRE(lowered.instructions.size() == expected.size());
    CHECK(std::equal(expected.begin(), expected.end(), lowered.instructions.begin()));
    auto code = lowered.instructions;
    code.insert(code.end() - 1, Store(6));
    TranslateAndEmit(code);
}

TEST_CASE("Logged Pokopia F2I preserves guards and rejects unrelated modifiers",
          "[video_core][ampere][logged_numeric]") {
    for (const u32 guard : {0U, 6U, 7U, 8U, 14U}) {
        auto instruction = LoggedF2I;
        instruction.words[0] = (instruction.words[0] & ~0xf000U) | (guard << 12);
        const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
        REQUIRE(lowered);
        for (size_t index = 0; index + 1 < lowered.instructions.size(); ++index)
            CHECK(((lowered.instructions[index] >> 16) & 15) == guard);
    }
    for (const u32 source : {0x44c03400U, 0x40c03440U, 0x48c03400U, 0x50c03400U, 0x60c03400U}) {
        auto invalid = LoggedF2I;
        invalid.words[1] = source;
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
    for (const u32 bit : {0U, 8U, 30U, 31U}) {
        auto invalid = LoggedF2I;
        invalid.words[3] ^= 1U << bit;
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
    auto invalid = LoggedF2I;
    invalid.words[0] |= 1U << 24;
    CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    invalid = LoggedF2I;
    invalid.words[2] |= 1U << 27;
    CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    invalid.words = {0x00157b05, 0x00400440, 0x0021e100, 0x0001e400};
    CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
}

TEST_CASE("Logged Pokopia SHF clamps instead of wrapping through production translation",
          "[video_core][ampere][logged_numeric]") {
    for (const auto instruction : LoggedShifts) {
        for (const bool wrap : {false, true}) {
            auto variant = instruction;
            variant.words[2] |= u32{wrap} << 11;
            const auto lowered = LowerToMaxwell(std::array{variant, Exit});
            INFO(lowered.error);
            REQUIRE(lowered);
            REQUIRE(lowered.instructions.size() == 3);
            CHECK(lowered.instructions[0] ==
                  (0x0100000000070000ULL | 250 | (15ULL << 12) | (255ULL << 20)));
            CHECK(lowered.instructions[1] ==
                  (0x5c48000000070000ULL | instruction.Bits(16, 8) | (250ULL << 8) |
                   (u64{instruction.Bits(64, 8)} << 20) | (u64{wrap} << 39)));
            for (const u32 shift : {0U, 1U, 7U, 24U, 31U, 32U, 33U, 63U, 0xffffffffU}) {
                auto code = lowered.instructions;
                code.insert(code.begin(), 0x0100000000070000ULL | instruction.Bits(64, 8) |
                                              (15ULL << 12) | (u64{shift} << 20));
                code.insert(code.end() - 1, Store(instruction.Bits(16, 8)));
                const u32 effective = wrap ? shift & 31 : std::min(shift, 32U);
                const u32 expected = effective == 32 ? 0U : 255U << effective;
                CAPTURE(shift, wrap);
                TranslateAndEmit(code, expected);
            }
        }
    }
}

TEST_CASE("Logged Pokopia SHF register pressure identifies the register shift operand",
          "[video_core][ampere][logged_numeric]") {
    for (const u32 high : {216U, 217U, 240U, 246U, 254U}) {
        auto instruction = LoggedShifts[0];
        instruction.words[0] = (instruction.words[0] & ~0x00ff0000U) | (high << 16);
        instruction.words[2] = (instruction.words[2] & ~255U) | high;
        const auto pressure = Shader::Ampere::PrepareRegisterPressure(instruction, 216);
        REQUIRE(pressure.valid);
        CHECK(pressure.prefix.size() == 8);
        CHECK(pressure.suffix.size() == 8);
        CHECK(pressure.instruction.Bits(16, 8) < 216);
        CHECK(pressure.instruction.Bits(64, 8) == pressure.instruction.Bits(16, 8));
        CHECK(pressure.instruction.Bits(24, 8) == 255);
        CHECK(pressure.instruction.words[1] == 255);
        REQUIRE(LowerToMaxwell(std::array{pressure.instruction, Exit}));
    }
    for (const u32 bit : {8U, 12U, 17U, 27U}) {
        auto invalid = LoggedShifts[0];
        invalid.words[2] ^= 1U << bit;
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
    auto invalid = LoggedShifts[0];
    invalid.words[0] &= ~0xff000000U;
    CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
}

TEST_CASE("Logged Kirby FMUL preserves high guest registers across uniform mirrors",
          "[video_core][ampere][logged_numeric][kirby]") {
    using Shader::Ampere::NativeRegisterCopy;
    constexpr Instruction multiply{{0x5fdc7220, 0x00000052, 0x00410000, 0x000fe200}};
    const auto pressure = Shader::Ampere::PrepareRegisterPressure(multiply, 216);
    REQUIRE(pressure.valid);
    CHECK(pressure.instruction.words[0] == 0x5fd47220);
    CHECK(pressure.instruction.words[1] == multiply.words[1]);
    CHECK(pressure.instruction.words[2] == multiply.words[2]);
    CHECK(pressure.instruction.words[3] == multiply.words[3]);
    REQUIRE(pressure.prefix.size() == 8);
    REQUIRE(pressure.suffix.size() == 8);

    const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
    const auto lowered = LowerToMaxwell(std::array{uniform_marker, multiply, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 18);
    CHECK(std::equal(pressure.prefix.begin(), pressure.prefix.end(), lowered.instructions.begin()));
    CHECK(std::equal(pressure.suffix.begin(), pressure.suffix.end(), lowered.instructions.begin() + 9));
    CHECK(lowered.instructions[8] ==
          (0x5c68000000070000ULL | 212 | (95ULL << 8) | (82ULL << 20) | (1ULL << 44)));
    auto code = lowered.instructions;
    code.insert(code.begin(), 0x0100000000070000ULL | 82 | (15ULL << 12) | (0x40400000ULL << 20));
    code.insert(code.begin(), 0x0100000000070000ULL | 95 | (15ULL << 12) | (0x40000000ULL << 20));
    code.insert(code.end() - 1, NativeRegisterCopy(0, 0, 1, 220));
    code.insert(code.end() - 1, Store(0));
    TranslateAndEmit(code, 0x40c00000);

    for (const u32 field : {16U, 24U, 32U}) {
        for (const u32 high : {216U, 217U, 240U, 246U, 254U}) {
            auto instruction = multiply;
            const u32 word = field / 32, shift = field % 32;
            instruction.words[word] =
                (instruction.words[word] & ~(255U << shift)) | (high << shift);
            const auto remapped = Shader::Ampere::PrepareRegisterPressure(instruction, 216);
            REQUIRE(remapped.valid);
            CHECK(remapped.instruction.Bits(field, 8) < 216);
            CHECK(LowerToMaxwell(std::array{uniform_marker, instruction, Exit}));
        }
    }
}

TEST_CASE("Logged Ocarina uniform IMAD preserves high destinations across uniform mirrors",
          "[video_core][ampere][logged_numeric][ocarina]") {
    // Kakariko graveyard pixel shaders: IMAD R229 = R29 * UR10 + RZ (and R225 = R49 * UR10)
    // were rejected with "native register shadowing mode", so the draw was skipped.
    constexpr std::array multiplies{
        Instruction{{0x1de57c24, 0x0000000a, 0x0f8e02ff, 0x000fe200}},
        Instruction{{0x31e17c24, 0x0000000a, 0x0f8e02ff, 0x000fe200}},
    };
    const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
    for (const auto& multiply : multiplies) {
        const auto pressure = Shader::Ampere::PrepareRegisterPressure(multiply, 216);
        REQUIRE(pressure.valid);
        CHECK(pressure.instruction.Bits(16, 8) == 212 + multiply.Bits(16, 8) % 4);
        CHECK(pressure.instruction.Bits(24, 8) == multiply.Bits(24, 8));
        CHECK(pressure.instruction.words[1] == multiply.words[1]);
        CHECK(pressure.instruction.words[2] == multiply.words[2]);
        REQUIRE(pressure.prefix.size() == 8);
        REQUIRE(pressure.suffix.size() == 8);
        const auto lowered = LowerToMaxwell(std::array{uniform_marker, multiply, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        CHECK(std::equal(pressure.prefix.begin(), pressure.prefix.end(),
                         lowered.instructions.begin()));
    }
}

TEST_CASE("Logged Ocarina uniform SHF preserves high registers across uniform mirrors",
          "[video_core][ampere][logged_numeric][ocarina]") {
    using Shader::Ampere::NativeRegisterCopy;
    // Two mesh programs: @P2 SHF.L.W.U32 R200 = R200 << UR6 was rejected with "native register
    // shadowing mode", so the draw was skipped. Their high uniform registers put R200 inside
    // the uniform mirrors.
    constexpr Instruction shift{{0xc8c82c19, 0x00000006, 0x08000eff, 0x000fc800}};
    const auto pressure = Shader::Ampere::PrepareRegisterPressure(shift, 200);
    REQUIRE(pressure.valid);
    CHECK(pressure.instruction.words[0] == 0xc4c42c19);
    CHECK(pressure.instruction.words[1] == shift.words[1]);
    CHECK(pressure.instruction.words[2] == shift.words[2]);
    CHECK(pressure.instruction.words[3] == shift.words[3]);
    REQUIRE(pressure.prefix.size() == 8);
    REQUIRE(pressure.suffix.size() == 8);

    // MOV R0, UR42 moves the mirrors of UR28 and up down to R200.
    constexpr Instruction high_uniform{{0x00007c02, 0x0000002a, 0x08000f00, 0}};
    for (const u32 guard : {2U, 7U}) {
        auto guarded = shift;
        guarded.words[0] = (guarded.words[0] & ~0xf000U) | (guard << 12);
        const auto lowered = LowerToMaxwell(std::array{high_uniform, guarded, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 19);
        CHECK(std::equal(pressure.prefix.begin(), pressure.prefix.end(),
                         lowered.instructions.begin() + 1));
        CHECK(std::equal(pressure.suffix.begin(), pressure.suffix.end(),
                         lowered.instructions.begin() + 10));
        CHECK(lowered.instructions[9] ==
              (0x5bf8000000000000ULL | (u64{guard} << 16) | 196 | (255ULL << 8) | (222ULL << 20) |
               (196ULL << 39) | (1ULL << 50)));
        if (guard != 7)
            continue;
        for (const u32 amount : {0U, 3U, 31U, 35U}) {
            auto code = lowered.instructions;
            code.insert(code.begin(), NativeRegisterCopy(1, 200, 0, 0));
            code.insert(code.begin(),
                        0x0100000000070000ULL | (15ULL << 12) | (0x81234567ULL << 20));
            code.insert(code.begin(),
                        0x0100000000070000ULL | 222 | (15ULL << 12) | (u64{amount} << 20));
            code.insert(code.end() - 1, NativeRegisterCopy(0, 0, 1, 200));
            code.insert(code.end() - 1, Store(0));
            CAPTURE(amount);
            TranslateAndEmit(code, 0x81234567U << (amount & 31));
        }
    }
}

TEST_CASE("Logged Kirby global loads preserve high destinations across uniform mirrors",
          "[video_core][ampere][logged_numeric][kirby]") {
    constexpr std::array loads{
        Instruction{{0x46fa7381, 0x00003000, 0x001e8900, 0x00013400}},
        Instruction{{0x70ec7381, 0x00006c00, 0x001e8900, 0x00012800}},
        Instruction{{0x72ef7381, 0x00006c00, 0x001e8900, 0x00012800}},
    };
    for (const auto& load : loads) {
        const auto pressure = Shader::Ampere::PrepareRegisterPressure(load, 216);
        REQUIRE(pressure.valid);
        CHECK(pressure.instruction.Bits(16, 8) == 212 + load.Bits(16, 8) % 4);
        CHECK(pressure.instruction.Bits(24, 8) == load.Bits(24, 8));
        CHECK(pressure.instruction.words[1] == load.words[1]);
        CHECK(pressure.instruction.words[2] == load.words[2]);
        REQUIRE(pressure.prefix.size() == 8);
        REQUIRE(pressure.suffix.size() == 8);
        const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
        const auto lowered = LowerToMaxwell(std::array{uniform_marker, load, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 18);
        CHECK(std::equal(pressure.prefix.begin(), pressure.prefix.end(), lowered.instructions.begin()));
        CHECK(std::equal(pressure.suffix.begin(), pressure.suffix.end(), lowered.instructions.begin() + 9));
        CHECK(lowered.instructions[8] ==
              (0xeed0000000070000ULL | pressure.instruction.Bits(16, 8) |
               (u64{load.Bits(24, 8)} << 8) | (u64{load.Bits(40, 24)} << 20) |
               (1ULL << 45) | (4ULL << 48)));
    }
}

TEST_CASE("Captured Kirby high-register ALU and memory operands preserve encoding fields",
          "[video_core][ampere][logged_numeric][kirby]") {
    struct Fixture {
        Instruction instruction;
        std::vector<u32> fields;
    };
    const std::array fixtures{
        Fixture{{{0x8ee87221, 0x0000005a, 0x00010000, 0x000fe200}}, {16, 24, 32}},
        Fixture{{{0x21db7820, 0x42fe0000, 0x00410000, 0x000fc600}}, {16, 24}},
        Fixture{{{0xdb507421, 0x3f800000, 0x00010000, 0x042fe200}}, {16, 24}},
        Fixture{{{0xde4f7421, 0x3f800000, 0x00010000, 0x042fe200}}, {16, 24}},
        Fixture{{{0x00f97919, 0x00000000, 0x00002100, 0x000e2200}}, {16}},
        Fixture{{{0xe3bd7823, 0x3c8efa35, 0x000100b1, 0x000fe400}}, {16, 24, 64}},
        Fixture{{{0xdc00780b, 0x42fe0000, 0x03f5e000, 0x000fc800}}, {24}},
        Fixture{{{0xdce57223, 0x0000008f, 0x0001004e, 0x000fe200}}, {16, 24, 32, 64}},
        Fixture{{{0x21217208, 0x000000dc, 0x05000000, 0x000fe200}}, {16, 24, 32}},
        Fixture{{{0xfb2ec981, 0x00000006, 0x081ea900, 0x00012200}}, {16, 24}},
        Fixture{{{0xe3e37981, 0x0000000c, 0x081e8900, 0x000f2200}}, {16, 24}},
        Fixture{{{0xe4e47817, 0x00000001, 0x07800200, 0x000fe200}}, {16, 24}},
        Fixture{{{0xfa00920b, 0x000000ff, 0x03f1c000, 0x000fe400}}, {24, 32}},
        Fixture{{{0x00307245, 0x000000e4, 0x00201000, 0x000fe200}}, {16, 32}},
        Fixture{{{0x39007986, 0x000000fa, 0x0810a906, 0x0001e200}}, {24, 32}},
        Fixture{{{0x86000386, 0x000000fa, 0x0010a900, 0x0005e200}}, {24, 32}},
    };
    for (const auto& fixture : fixtures) {
        const auto& instruction = fixture.instruction;
        CAPTURE(instruction.words);
        const auto pressure = Shader::Ampere::PrepareRegisterPressure(instruction, 216);
        REQUIRE(pressure.valid);
        std::array<u32, 4> masks{};
        for (const u32 field : fixture.fields) {
            masks[field / 32] |= 255U << (field % 32);
            const u32 original = instruction.Bits(field, 8);
            if (original >= 216 && original != 255) {
                CHECK(pressure.instruction.Bits(field, 8) < 216);
            } else {
                CHECK(pressure.instruction.Bits(field, 8) == original);
            }
        }
        for (u32 word = 0; word < 4; ++word) {
            CHECK((pressure.instruction.words[word] & ~masks[word]) ==
                  (instruction.words[word] & ~masks[word]));
        }
        const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
        const auto lowered = LowerToMaxwell(std::array{uniform_marker, instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
    }
}

TEST_CASE("Captured Kirby shadowed floating arithmetic preserves values",
          "[video_core][ampere][logged_numeric][kirby]") {
    struct Fixture {
        Instruction instruction;
        std::vector<u32> sources;
        float expected;
    };
    const std::array fixtures{
        Fixture{{{0x8ee87221, 0x0000005a, 0x00010000, 0x000fe200}}, {142, 90}, 4.0f},
        Fixture{{{0x21db7820, 0x42fe0000, 0x00410000, 0x000fc600}}, {33}, 254.0f},
        Fixture{{{0xdb507421, 0x3f800000, 0x00010000, 0x042fe200}}, {219}, 3.0f},
        Fixture{{{0xdce57223, 0x0000008f, 0x0001004e, 0x000fe200}}, {220, 143, 78}, 6.0f},
        Fixture{{{0xe3bd7823, 0x3c8efa35, 0x000100b1, 0x000fe400}}, {227, 177},
                2.0f * std::bit_cast<float>(0x3c8efa35U) + 2.0f},
    };
    for (const auto& fixture : fixtures) {
        const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
        const auto lowered = LowerToMaxwell(std::array{uniform_marker, fixture.instruction, Exit});
        REQUIRE(lowered);
        std::vector<u64> code{0x0100000000070000ULL | (15ULL << 12) | (0x40000000ULL << 20)};
        for (const u32 source : fixture.sources) {
            code.push_back(Shader::Ampere::NativeRegisterCopy(source >= 216 ? 1 : 0, source, 0, 0));
        }
        code.insert(code.end(), lowered.instructions.begin(), lowered.instructions.end() - 1);
        const u32 destination = fixture.instruction.Bits(16, 8);
        code.push_back(Shader::Ampere::NativeRegisterCopy(0, 0, destination >= 216 ? 1 : 0,
                                                       destination));
        code.push_back(Store(0));
        code.push_back(lowered.instructions.back());
        TranslateAndEmit(code, std::bit_cast<u32>(fixture.expected));
    }
}

TEST_CASE("Logged Pokopia masked dependency barrier fences shared memory and rejects unknown modes",
          "[video_core][ampere][logged_numeric]") {
    constexpr Instruction wait{{0x0000791a, 0x0000800e, 0, 0x000fce00}};
    for (const u32 mask : {0x800eU, 0x8000U}) {
        auto supported = wait;
        supported.words[1] = mask;
        const auto ordered = LowerToMaxwell(std::array{supported, Exit});
        REQUIRE(ordered);
        REQUIRE(ordered.instructions.size() == 1);
        CHECK(ordered.instructions.back() == 0xe30000000007000fULL);
        const Instruction copy{{0x02067fae, 0, 0x0f901c08, 0}};
        const auto copying = LowerToMaxwell(std::array{copy, supported, Exit});
        REQUIRE(copying);
        CHECK(copying.instructions[copying.source_instruction_offsets[1]] ==
              0xef98000000070000ULL);
        CHECK(copying.source_instruction_offsets[2] == copying.source_instruction_offsets[1] + 1);
    }
    for (u32 bit = 15; bit < 32; ++bit) {
        auto invalid = wait;
        invalid.words[1] ^= 1U << bit;
        const auto rejected = LowerToMaxwell(std::array{invalid, Exit});
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error == "native dependency barrier mode");
        CHECK(rejected.instructions.empty());
        CHECK(rejected.error_offset == 0);
    }
    auto invalid = wait;
    invalid.words[2] = 1;
    const auto rejected = LowerToMaxwell(std::array{invalid, Exit});
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error == "native dependency barrier mode");
}

TEST_CASE("Ocarina mesh attribute stores read shadowed high registers",
          "[video_core][ampere][logged_numeric][oot]") {
    // Ocarina mesh 8159e91e0097876a at 0x83c0: ISBEWR.32.ATTR.SKEW.O [R197 + 0x780], R240. R240 is
    // UR22's mirror once the uniform bank is in use, so the data must come from the shadow bank.
    const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
    const Instruction store{{0xc5007927, 0x000780f0, 0x0000f800, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{uniform_marker, store, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    const auto begin = lowered.instructions.begin() + lowered.source_instruction_offsets[1];
    const auto end = lowered.instructions.begin() + lowered.source_instruction_offsets[2];
    const auto pseudo = std::find_if(begin, end, [](u64 word) { return (word >> 52) == 0xefc; });
    REQUIRE(pseudo != end);
    const u32 data = static_cast<u32>(*pseudo & 0xff);
    CHECK(data < 216);
    CHECK(std::find(begin, pseudo, Shader::Ampere::NativeRegisterCopy(0, data, 1, 240)) != pseudo);
}

TEST_CASE("Global atomics read their data from shadowed high registers",
          "[video_core][ampere][logged_numeric]") {
    // ATOMG.E.ADD.STRONG.GPU R4, [UR4], R240. R240 is UR22's mirror once the uniform bank is in
    // use, so the data word must come from the shadow bank.
    const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
    const Instruction atomic{{0xff0479a8, 0x000000f0, 0x081ee144, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{uniform_marker, atomic, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    const auto begin = lowered.instructions.begin() + lowered.source_instruction_offsets[1];
    const auto end = lowered.instructions.begin() + lowered.source_instruction_offsets[2];
    const auto native = std::find_if(begin, end, [](u64 word) { return (word >> 56) == 0xed; });
    REQUIRE(native != end);
    const u32 data = static_cast<u32>((*native >> 20) & 0xff);
    CHECK(data < 216);
    CHECK(std::find(begin, native, Shader::Ampere::NativeRegisterCopy(0, data, 1, 240)) != native);
}

TEST_CASE("Gradient texture fetches read their gradients from shadowed high registers",
          "[video_core][ampere][logged_numeric]") {
    // TXD.2D R4, R8, R240 with two channels. The four gradients R240-R243 alias UR22-UR25's
    // mirrors once the uniform bank is in use, so all four must come from the shadow bank.
    const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
    const Instruction gradient{{0x08047b6c, 0x200000f0, 0x001e03ff, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{uniform_marker, gradient, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    const auto begin = lowered.instructions.begin() + lowered.source_instruction_offsets[1];
    const auto end = lowered.instructions.begin() + lowered.source_instruction_offsets[2];
    const auto native = std::find_if(begin, end, [](u64 word) { return (word >> 56) == 0xde; });
    REQUIRE(native != end);
    const u32 gradients = static_cast<u32>((*native >> 20) & 0xff);
    CHECK(gradients < 216);
    for (u32 i = 0; i < 4; ++i)
        CHECK(std::find(begin, native,
                        Shader::Ampere::NativeRegisterCopy(0, gradients + i, 1, 240 + i)) != native);
}

TEST_CASE("Gradient texture fetch shadows keep the array layer register",
          "[video_core][ampere][logged_numeric]") {
    // TXD.ARRAY_2D R4, R210, R240: the coordinates are R210, R211 and the layer in R212. The
    // gradients' shadow must not borrow the R212-R215 quartet, or its copies overwrite the layer.
    const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
    const Instruction gradient{{0xd2047b6c, 0xa00000f0, 0x001e03ff, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{uniform_marker, gradient, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    const auto begin = lowered.instructions.begin() + lowered.source_instruction_offsets[1];
    const auto end = lowered.instructions.begin() + lowered.source_instruction_offsets[2];
    const auto native = std::find_if(begin, end, [](u64 word) { return (word >> 56) == 0xde; });
    REQUIRE(native != end);
    CHECK(((*native >> 8) & 0xff) == 210);
    const u32 gradients = static_cast<u32>((*native >> 20) & 0xff);
    CHECK((gradients + 4 <= 210 || gradients >= 213));
}

TEST_CASE("Logged Orbitals IMAD with a negated register addend",
          "[video_core][ampere][logged_numeric][orbitals]") {
    // IMAD R3 = R2 * R3 - R5 in a gameplay compute shader: bit 75 negates the addend. It was
    // rejected with "native integer register multiply mode", so its dispatches were skipped.
    constexpr Instruction logged{{0x02037224, 0x00000003, 0x078e0a05, 0x000fca00}};
    constexpr u32 a = 0x00012345, b = 0x00010003, c = 0x00001000;
    const auto run = [&](Instruction instruction, u32 expected) {
        const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        auto code = lowered.instructions;
        for (const auto& [reg, value] : {std::pair{2U, a}, std::pair{3U, b}, std::pair{5U, c}})
            code.insert(code.begin(), 0x0100000000070000ULL | reg | (15ULL << 12) | (u64{value} << 20));
        code.insert(code.end() - 1, Store(3));
        TranslateAndEmit(code, expected);
    };
    run(logged, a * b - c);
    auto positive = logged;
    positive.words[2] &= ~0x800U;
    run(positive, a * b + c);
    auto zero_addend = logged;
    zero_addend.words[2] |= 0xffU;
    run(zero_addend, a * b);
}

TEST_CASE("Ampere LEA.HI carry-out translates through Maxwell frontend and emits SPIR-V",
          "[video_core][ampere][logged_numeric]") {
    constexpr auto load_shared = LoadShared;
    constexpr auto store_shared = StoreShared;
    constexpr auto mov_imm = MovImm;
    constexpr auto r2p_imm = R2pImm;
    constexpr auto sel_pred = SelPred;
    const auto execute = ExecuteSharedProgram;
    const auto emit_spirv = EmitAndCheckSpirv;

    // 1) Register LEA.HI.X P1, R1, R2, R3, R4, 0x0, P2 consuming both Rd and carry P1.
    {
        const Instruction insn{{0x02017211U, 0x00000003U, 0x01030404U, 0x000fe400U}};
        const auto lowered = LowerToMaxwell(std::array{insn, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        std::vector<u64> code{
            load_shared(2, 0),  load_shared(3, 4),  load_shared(4, 8),
            load_shared(10, 12), r2p_imm(10, 0x04U),
        };
        code.insert(code.end(), lowered.instructions.begin(), lowered.instructions.end() - 1);
        code.push_back(mov_imm(20, 1));
        code.push_back(sel_pred(22, 20, 1));
        code.push_back(store_shared(1, 16));
        code.push_back(store_shared(22, 20));
        code.push_back(lowered.instructions.back());

        LoggedEnvironment env{code};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                         Shader::HostTranslateInfo{});
        for (const auto& [rc, rb, cin] : std::array<std::tuple<u32, u32, bool>, 5>{{
                 {0U, 0U, false},
                 {0xffffffffU, 1U, false},
                 {0xffffffffU, 0U, true},
                 {0xffffffffU, 0U, false},
                 {0xffffffffU, 0xffffffffU, true},
             }}) {
            std::array<u32, 8> shared{0x13579bdfU, rb, rc, cin ? 0x04U : 0U, 0U, 0U, 0U, 0U};
            execute(program, shared, 2);
            const u64 sum = u64{rc} + u64{rb} + u64{cin ? 1U : 0U};
            CAPTURE(rc, rb, cin);
            CHECK(shared[4] == static_cast<u32>(sum));
            CHECK(shared[5] == ((sum >> 32) != 0 ? 1U : 0U));
        }
        emit_spirv(program);
    }

    // 2) Uniform ULEA.HI.X UP2, UR4, UR5, UR7, UR6, 0x0, UP2 consuming UR4, R239, and guest P4.
    {
        constexpr u32 up = 2U;
        constexpr u32 mask = 1U << (6U - up); // P4
        const u32 w2 = (up << 23) | (1U << 10) | (up << 17) | (1U << 16) | 6U;
        const Instruction ureg{{0x05047291U, 7U, w2, 0x000fe400U}};
        const auto lowered = LowerToMaxwell(std::array{ureg, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        std::vector<u64> code{
            mov_imm(221, 0),      // UR5 (Ra)
            load_shared(222, 0),  // UR6
            load_shared(223, 4),  // UR7
            load_shared(239, 8),  // packed UP0..UP6
            load_shared(10, 12),  // initial guest P4 sentinel
            r2p_imm(10, mask),
        };
        code.insert(code.end(), lowered.instructions.begin(), lowered.instructions.end() - 1);
        code.push_back(mov_imm(20, 1));
        code.push_back(sel_pred(22, 20, 6U - up));
        code.push_back(store_shared(220, 16)); // UR4
        code.push_back(store_shared(239, 20)); // updated UP2 + preserved bits
        code.push_back(store_shared(22, 24));  // preserved guest P4
        code.push_back(lowered.instructions.back());

        LoggedEnvironment env{code};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                         Shader::HostTranslateInfo{});
        for (const auto& [ur6, ur7, packed, guest_p4] : std::array<std::tuple<u32, u32, u32, bool>, 5>{{
                 {0xffffffffU, 0U, 0x12340055U, false}, // UP2=1 -> rd=0, carry=1, P4 stays 0
                 {0xffffffffU, 0U, 0x12340045U, true},  // UP2=0 -> rd=0xffffffff, carry=0, P4 stays 1
                 {0x00000010U, 0x00000020U, 0x12340055U, true}, // UP2=1 -> rd=0x31, carry=0
                 {0xffffffffU, 1U, 0x12340045U, false},         // UP2=0 -> rd=0, carry=1
                 {0xffffffffU, 0xffffffffU, 0x12340055U, true}, // UP2=1 -> rd=0xffffffff, carry=1
             }}) {
            std::array<u32, 8> shared{ur6, ur7, packed, guest_p4 ? mask : 0U, 0U, 0U, 0U, 0U};
            execute(program, shared, 3);
            const bool cin = (packed & mask) != 0U;
            const u64 sum = u64{ur6} + u64{ur7} + u64{cin ? 1U : 0U};
            const bool carry = (sum >> 32) != 0;
            CAPTURE(ur6, ur7, packed, guest_p4);
            CHECK(shared[4] == static_cast<u32>(sum));
            CHECK(shared[5] == ((packed & ~mask) | (carry ? mask : 0U)));
            CHECK(shared[6] == (guest_p4 ? 1U : 0U));
        }
        emit_spirv(program);
    }

    // 3) Input/output guard alias: @P0 and @!P0 LEA.HI.X P0, R1, R2, R3, R4, 0x0, P0.
    for (const u32 guard : {0U, 8U}) {
        const u32 w2 = (0U << 23) | (1U << 10) | (0U << 17) | (1U << 16) | 4U;
        const Instruction aliased{{0x02010211U | (guard << 12), 0x00000003U, w2, 0x000fe400U}};
        const auto lowered = LowerToMaxwell(std::array{aliased, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        std::vector<u64> code{
            mov_imm(2, 0),      // Ra
            load_shared(1, 0),  // initial R1 sentinel
            load_shared(3, 4),  // Rb
            load_shared(4, 8),  // Rc
            load_shared(10, 12),
            r2p_imm(10, 0x01U), // initial P0
        };
        code.insert(code.end(), lowered.instructions.begin(), lowered.instructions.end() - 1);
        code.push_back(mov_imm(20, 1));
        code.push_back(sel_pred(22, 20, 0));
        code.push_back(store_shared(1, 16));  // R1
        code.push_back(store_shared(22, 20)); // P0
        code.push_back(lowered.instructions.back());

        LoggedEnvironment env{code};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                         Shader::HostTranslateInfo{});
        for (const bool init_p0 : {false, true}) {
            for (const auto& [rc, rb] : std::array<std::pair<u32, u32>, 4>{{
                     {0x00000010U, 0x00000020U}, // active @P0 clears P0 -> false while updating R1
                     {0xffffffffU, 0U},          // carry depends on P0 carry-in
                     {0xffffffffU, 1U},          // always carries when active
                     {0xffffffffU, 0xffffffffU},
                 }}) {
                constexpr u32 sentinel = 0xdeadbeefU;
                std::array<u32, 8> shared{sentinel, rb, rc, init_p0 ? 1U : 0U, 0U, 0U, 0U, 0U};
                execute(program, shared, 2);
                const bool active = init_p0 != ((guard & 8U) != 0U);
                CAPTURE(guard, init_p0, rc, rb);
                if (active) {
                    const u64 sum = u64{rc} + u64{rb} + u64{init_p0 ? 1U : 0U};
                    CHECK(shared[4] == static_cast<u32>(sum));
                    CHECK(shared[5] == ((sum >> 32) != 0 ? 1U : 0U));
                } else {
                    CHECK(shared[4] == sentinel);
                    CHECK(shared[5] == (init_p0 ? 1U : 0U));
                }
            }
        }
        emit_spirv(program);
    }

    // 4) 0xc11 uniform Rb carry-out with non-RZ destination write-back and non-zero URb.
    {
        const u32 w2 = (0x2U << 23) | (1U << 10) | (4U << 11) | (4U << 17) | (1U << 16) | 3U; // P2 in, P4 out, shift=4, Rc=R3
        const Instruction insn{{0x02017c11U, 5U, w2, 0x000fe400U}};
        const auto lowered = LowerToMaxwell(std::array{insn, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        std::vector<u64> code{
            load_shared(2, 0),   // Ra
            load_shared(3, 4),   // Rc
            load_shared(221, 8), // UR5 (non-zero URb)
            load_shared(10, 12),
            r2p_imm(10, 0x04U),  // P2 carry-in
        };
        code.insert(code.end(), lowered.instructions.begin(), lowered.instructions.end() - 1);
        code.push_back(mov_imm(20, 1));
        code.push_back(sel_pred(22, 20, 4));
        code.push_back(store_shared(1, 16));  // R1
        code.push_back(store_shared(22, 20)); // P4
        code.push_back(lowered.instructions.back());

        LoggedEnvironment env{code};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                         Shader::HostTranslateInfo{});
        for (const auto& [ra, rc, urb, cin] : std::array<std::tuple<u32, u32, u32, bool>, 5>{{
                 {0x87654321U, 0x0fedcba9U, 0x00000001U, false},
                 {0xf0000000U, 0x0fffffffU, 0x00000001U, false},
                 {0x00000000U, 0x0fffffffU, 0xffffffffU, true},
                 {0xf0000000U, 0x0fffffffU, 0x00000000U, true},
                 {0x12345678U, 0x80000000U, 0xffffffffU, true},
             }}) {
            std::array<u32, 8> shared{ra, rc, urb, cin ? 0x04U : 0U, 0U, 0U, 0U, 0U};
            execute(program, shared, 2);
            const u32 hi = (rc << 4) | (ra >> 28);
            const u64 sum = u64{hi} + u64{urb} + u64{cin ? 1U : 0U};
            CAPTURE(ra, rc, urb, cin);
            CHECK(shared[4] == static_cast<u32>(sum));
            CHECK(shared[5] == ((sum >> 32) != 0 ? 1U : 0U));
        }
        emit_spirv(program);
    }

    // 5) 0x211 Rc != RZ with non-zero shift and .S32 shift = 0 + carry_out != 7.
    {
        const Instruction reg_shifted{{0x02017211U, 0x00000003U, 0x07832004U, 0x000fe400U}};
        const auto lowered_shifted = LowerToMaxwell(std::array{reg_shifted, Exit});
        INFO(lowered_shifted.error);
        REQUIRE(lowered_shifted);
        std::vector<u64> code_shifted{load_shared(2, 0), load_shared(3, 4), load_shared(4, 8)};
        code_shifted.insert(code_shifted.end(), lowered_shifted.instructions.begin(),
                            lowered_shifted.instructions.end() - 1);
        code_shifted.push_back(mov_imm(20, 1));
        code_shifted.push_back(sel_pred(22, 20, 1));
        code_shifted.push_back(store_shared(1, 16));
        code_shifted.push_back(store_shared(22, 20));
        code_shifted.push_back(lowered_shifted.instructions.back());

        LoggedEnvironment env_shifted{code_shifted};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg_shifted{env_shifted, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        auto prog_shifted = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env_shifted,
                                                              cfg_shifted, Shader::HostTranslateInfo{});
        for (const auto& [ra, rb, rc] : std::array<std::tuple<u32, u32, u32>, 3>{{
                 {0x80000000U, 0x00000001U, 0x0fffffffU},
                 {0xffffffffU, 0x00000000U, 0xffffffffU},
                 {0x12345678U, 0xdeadbeefU, 0x00000001U},
             }}) {
            std::array<u32, 8> shared{ra, rb, rc, 0U, 0U, 0U, 0U, 0U};
            execute(prog_shifted, shared, 2);
            const u32 hi = (rc << 4) | (ra >> 28);
            const u64 sum = u64{hi} + u64{rb};
            CAPTURE(ra, rb, rc);
            CHECK(shared[4] == static_cast<u32>(sum));
            CHECK(shared[5] == ((sum >> 32) != 0 ? 1U : 0U));
        }
        emit_spirv(prog_shifted);

        const Instruction sext_zero{{0x02017211U, 0x00000003U, 0x078302ffU, 0x000fe400U}};
        const auto lowered_sext = LowerToMaxwell(std::array{sext_zero, Exit});
        INFO(lowered_sext.error);
        REQUIRE(lowered_sext);
        std::vector<u64> code_sext{load_shared(2, 0), load_shared(3, 4)};
        code_sext.insert(code_sext.end(), lowered_sext.instructions.begin(),
                         lowered_sext.instructions.end() - 1);
        code_sext.push_back(mov_imm(20, 1));
        code_sext.push_back(sel_pred(22, 20, 1));
        code_sext.push_back(store_shared(1, 16));
        code_sext.push_back(store_shared(22, 20));
        code_sext.push_back(lowered_sext.instructions.back());

        LoggedEnvironment env_sext{code_sext};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool_sext;
        Shader::Maxwell::Flow::CFG cfg_sext{env_sext, flow_pool_sext, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool_sext;
        Shader::ObjectPool<IR::Block> block_pool_sext;
        auto prog_sext = Shader::Maxwell::TranslateProgram(inst_pool_sext, block_pool_sext, env_sext,
                                                           cfg_sext, Shader::HostTranslateInfo{});
        for (const auto& [ra, rb] : std::array<std::pair<u32, u32>, 4>{{
                 {0x7fffffffU, 0xffffffffU},
                 {0x80000000U, 0x00000001U},
                 {0x80000000U, 0x00000000U},
                 {0xffffffffU, 0x00000005U},
             }}) {
            std::array<u32, 8> shared{ra, rb, 0U, 0U, 0U, 0U, 0U, 0U};
            execute(prog_sext, shared, 2);
            const u32 hi = static_cast<s32>(ra) < 0 ? 0xffffffffU : 0U;
            const u64 sum = u64{hi} + u64{rb};
            CAPTURE(ra, rb);
            CHECK(shared[4] == static_cast<u32>(sum));
            CHECK(shared[5] == ((sum >> 32) != 0 ? 1U : 0U));
        }
        emit_spirv(prog_sext);

        // Immediate Ra (MOV R2, 0x80000000 / 0x7fffffff) followed by LEA.HI.S32 shift=0 carry-out:
        // exercises SSA constant folding of signed SHR by 31 without INT32_MIN >> 32 UB.
        for (const u32 ra_imm : {0x80000000U, 0x7fffffffU}) {
            std::vector<u64> code_imm{mov_imm(2, ra_imm), load_shared(3, 4)};
            code_imm.insert(code_imm.end(), lowered_sext.instructions.begin(),
                            lowered_sext.instructions.end() - 1);
            code_imm.push_back(mov_imm(20, 1));
            code_imm.push_back(sel_pred(22, 20, 1));
            code_imm.push_back(store_shared(1, 16));
            code_imm.push_back(store_shared(22, 20));
            code_imm.push_back(lowered_sext.instructions.back());

            LoggedEnvironment env_imm{code_imm};
            Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool_imm;
            Shader::Maxwell::Flow::CFG cfg_imm{env_imm, flow_pool_imm,
                                               Shader::Maxwell::Location{0x50}};
            Shader::ObjectPool<IR::Inst> inst_pool_imm;
            Shader::ObjectPool<IR::Block> block_pool_imm;
            auto prog_imm = Shader::Maxwell::TranslateProgram(inst_pool_imm, block_pool_imm,
                                                              env_imm, cfg_imm,
                                                              Shader::HostTranslateInfo{});
            for (const u32 rb : {0x00000000U, 0x00000001U, 0xffffffffU}) {
                std::array<u32, 8> shared{0U, rb, 0U, 0U, 0U, 0U, 0U, 0U};
                execute(prog_imm, shared, 2);
                const u32 hi = static_cast<s32>(ra_imm) < 0 ? 0xffffffffU : 0U;
                const u64 sum = u64{hi} + u64{rb};
                CAPTURE(ra_imm, rb);
                CHECK(shared[4] == static_cast<u32>(sum));
                CHECK(shared[5] == ((sum >> 32) != 0 ? 1U : 0U));
            }
            emit_spirv(prog_imm);
        }

        // Fully constant-folded immediate Ra (0x80000000) and Rb (1).
        {
            std::vector<u64> code_const{mov_imm(2, 0x80000000U), mov_imm(3, 1U)};
            code_const.insert(code_const.end(), lowered_sext.instructions.begin(),
                              lowered_sext.instructions.end() - 1);
            code_const.push_back(mov_imm(20, 1));
            code_const.push_back(sel_pred(22, 20, 1));
            code_const.push_back(store_shared(1, 16));
            code_const.push_back(store_shared(22, 20));
            code_const.push_back(lowered_sext.instructions.back());

            LoggedEnvironment env_const{code_const};
            Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool_const;
            Shader::Maxwell::Flow::CFG cfg_const{env_const, flow_pool_const,
                                                 Shader::Maxwell::Location{0x50}};
            Shader::ObjectPool<IR::Inst> inst_pool_const;
            Shader::ObjectPool<IR::Block> block_pool_const;
            auto prog_const = Shader::Maxwell::TranslateProgram(inst_pool_const, block_pool_const,
                                                                env_const, cfg_const,
                                                                Shader::HostTranslateInfo{});
            std::array<u32, 8> shared{};
            execute(prog_const, shared, 2);
            CHECK(shared[4] == 0U);
            CHECK(shared[5] == 1U);
            emit_spirv(prog_const);
        }
    }

    // 6) 0x891 ULEA.HI.X with negated !UPn (bit 90 = 1) and carry_in (UP0) != carry_out (UP2).
    {
        constexpr u32 cin_up = 0U, cout_up = 2U;
        constexpr u32 cin_mask = 1U << (6U - cin_up);   // P6
        constexpr u32 cout_mask = 1U << (6U - cout_up); // P4
        const u32 w2 = (1U << 26) | (cin_up << 23) | (1U << 10) | (cout_up << 17) | (1U << 16) | 6U;
        const Instruction uimm_neg{{0x05047891U, 0x00000001U, w2, 0x000fe400U}};
        const auto lowered = LowerToMaxwell(std::array{uimm_neg, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        std::vector<u64> code{
            mov_imm(221, 0),     // UR5 (Ra)
            load_shared(222, 0), // UR6 (Rc)
            load_shared(239, 4), // packed UP0..UP6
            load_shared(10, 8),  // initial guest P4/P6 sentinels
            r2p_imm(10, cin_mask | cout_mask),
        };
        code.insert(code.end(), lowered.instructions.begin(), lowered.instructions.end() - 1);
        code.push_back(mov_imm(20, 1));
        code.push_back(sel_pred(22, 20, 6U - cout_up));
        code.push_back(sel_pred(23, 20, 6U - cin_up));
        code.push_back(store_shared(220, 16)); // UR4
        code.push_back(store_shared(239, 20)); // updated UP2 + preserved UP0
        code.push_back(store_shared(22, 24));  // preserved guest P4
        code.push_back(store_shared(23, 28));  // preserved guest P6
        code.push_back(lowered.instructions.back());

        LoggedEnvironment env{code};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                         Shader::HostTranslateInfo{});
        for (const auto& [ur6, packed, guest_mask] : std::array<std::tuple<u32, u32, u32>, 4>{{
                 {0xfffffffeU, 0x12340000U, cin_mask},             // !UP0=1 -> 0xfffffffe + 1 + 1 = 0, carry=1
                 {0xfffffffeU, 0x12340040U, cout_mask},            // !UP0=0 -> 0xfffffffe + 1 + 0 = 0xffffffff, carry=0
                 {0xffffffffU, 0x12340050U, cin_mask | cout_mask}, // !UP0=0 -> 0xffffffff + 1 + 0 = 0, carry=1
                 {0x00000010U, 0x12340010U, 0U},                   // !UP0=1 -> 0x10 + 1 + 1 = 0x12, carry=0
             }}) {
            std::array<u32, 8> shared{ur6, packed, guest_mask, 0U, 0U, 0U, 0U, 0U};
            execute(program, shared, 4);
            const bool cin = (packed & cin_mask) == 0U;
            const u64 sum = u64{ur6} + 1ULL + u64{cin ? 1U : 0U};
            const bool carry = (sum >> 32) != 0;
            CAPTURE(ur6, packed, guest_mask);
            CHECK(shared[4] == static_cast<u32>(sum));
            CHECK(shared[5] == ((packed & ~cout_mask) | (carry ? cout_mask : 0U)));
            CHECK(shared[6] == ((guest_mask & cout_mask) != 0U ? 1U : 0U));
            CHECK(shared[7] == ((guest_mask & cin_mask) != 0U ? 1U : 0U));
        }
        emit_spirv(program);
    }
}

TEST_CASE("Ampere LEA.HI 0x811 and 0xc11 preserve high registers across uniform mirrors",
          "[video_core][ampere][logged_numeric]") {
    using Shader::Ampere::NativeRegisterCopy;
    const Instruction uniform_marker{{0x0000fc02, 0, 0, 0}};
    const std::array templates{
        Instruction{{0x02017811U, 0x00000001U, (0x7U << 23) | (1U << 17) | (1U << 16) | 3U, 0x000fe400U}},
        Instruction{{0x02017c11U, 0x00000005U, (0x2U << 23) | (1U << 10) | (4U << 17) | (1U << 16) | 3U, 0x000fe400U}},
    };
    for (const auto& base_insn : templates) {
        for (const u32 field : {16U, 24U, 64U}) {
            for (const u32 high : {220U, 224U, 240U, 246U, 254U}) {
                auto insn = base_insn;
                const u32 word = field / 32, shift = field % 32;
                insn.words[word] = (insn.words[word] & ~(255U << shift)) | (high << shift);
                const auto pressure = Shader::Ampere::PrepareRegisterPressure(insn, 216);
                REQUIRE(pressure.valid);
                CHECK(pressure.instruction.Bits(field, 8) < 216);
                const u32 mask = 255U << shift;
                for (u32 w = 0; w < 4; ++w) {
                    CHECK((pressure.instruction.words[w] & ~(w == word ? mask : 0U)) ==
                          (insn.words[w] & ~(w == word ? mask : 0U)));
                }
                const auto lowered = LowerToMaxwell(std::array{uniform_marker, insn, Exit});
                INFO(lowered.error);
                REQUIRE(lowered);
                CHECK(std::equal(pressure.prefix.begin(), pressure.prefix.end(),
                                 lowered.instructions.begin()));
            }
        }
    }

    // Execute high-register 0x811 (R220, R224, R228) and 0xc11 (R220, R224, R228, UR5) end-to-end
    // through Maxwell translation and SPIR-V emission, verifying both Rd write-back and carry P1.
    const std::array exec_insns{
        Instruction{{0xe0dc7811U, 0x00000001U, (0x7U << 23) | (1U << 17) | (1U << 16) | 0xe4U, 0x000fe400U}},
        Instruction{{0xe0dc7c11U, 0x00000005U, (0x7U << 23) | (1U << 17) | (1U << 16) | 0xe4U, 0x000fe400U}},
    };
    for (size_t idx = 0; idx < exec_insns.size(); ++idx) {
        const auto lowered = idx == 0 ? LowerToMaxwell(std::array{uniform_marker, exec_insns[idx], Exit})
                                      : LowerToMaxwell(std::array{exec_insns[idx], Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        std::vector<u64> code{
            LoadShared(0, 0),
            NativeRegisterCopy(1, 224, 0, 0),
            LoadShared(1, 4),
            NativeRegisterCopy(1, 228, 0, 1),
            LoadShared(221, 8), // UR5 (for 0xc11)
        };
        code.insert(code.end(), lowered.instructions.begin(), lowered.instructions.end() - 1);
        code.push_back(NativeRegisterCopy(0, 0, 1, 220));
        code.push_back(MovImm(20, 1));
        code.push_back(SelPred(22, 20, 1));
        code.push_back(StoreShared(0, 16));
        code.push_back(StoreShared(22, 20));
        code.push_back(lowered.instructions.back());

        LoggedEnvironment env{code};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                         Shader::HostTranslateInfo{});
        for (const auto& [rc, urb] : std::array<std::pair<u32, u32>, 3>{{
                 {0xffffffffU, 2U},
                 {0xfffffffeU, 1U},
                 {0x12345678U, 0x00000005U},
             }}) {
            std::array<u32, 8> shared{0x12345678U, rc, urb, 0U, 0U, 0U, 0U, 0U};
            ExecuteSharedProgram(program, shared, 2);
            const u64 rhs = idx == 0 ? 1ULL : u64{urb};
            const u64 sum = u64{rc} + rhs;
            CAPTURE(idx, rc, urb);
            CHECK(shared[4] == static_cast<u32>(sum));
            CHECK(shared[5] == ((sum >> 32) != 0 ? 1U : 0U));
        }
        EmitAndCheckSpirv(program);
    }
}
