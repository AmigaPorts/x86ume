/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Emu68::X86_64 {

enum Register : uint8_t {
    RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
    R8, R9, R10, R11, R12, R13, R14, R15, NO_REGISTER
};

enum VectorRegister : uint8_t {
    XMM0, XMM1, XMM2, XMM3, XMM4, XMM5, XMM6, XMM7,
    XMM8, XMM9, XMM10, XMM11, XMM12, XMM13, XMM14, XMM15, NO_VECTOR_REGISTER
};

enum class Precision : uint8_t { SINGLE = 2, DOUBLE = 3 };
enum class Scalar : uint8_t { SQRT = 0x51, ADD = 0x58, MULTIPLY = 0x59, SUBTRACT = 0x5c, DIVIDE = 0x5e };
enum class VectorLogical : uint8_t { AND = 0x54, AND_NOT, OR, XOR };
enum class Fused : uint8_t { ADD, SUBTRACT = 2, NEGATE_ADD = 4, NEGATE_SUBTRACT = 6 };
enum class FusedOrder : uint8_t { ORDER_132, ORDER_213 = 0x10, ORDER_231 = 0x20 };

enum Condition : uint8_t {
    OVERFLOW, NO_OVERFLOW, BELOW, ABOVE_EQUAL, EQUAL, NOT_EQUAL,
    BELOW_EQUAL, ABOVE, SIGN, NOT_SIGN, PARITY, NOT_PARITY,
    LESS, GREATER_EQUAL, LESS_EQUAL, GREATER
};

enum class Width : uint8_t { BYTE = 1, WORD = 2, LONG = 4, QUAD = 8 };
enum class Arithmetic : uint8_t {
    ADD = 0x00, OR = 0x08, ADC = 0x10, SBB = 0x18,
    AND = 0x20, SUB = 0x28, XOR = 0x30, CMP = 0x38
};
enum class Shift : uint8_t { ROL, ROR, RCL, RCR, SHL, SHR, SAR = 7 };
enum class Bit : uint8_t { TEST = 4, SET, RESET, COMPLEMENT };

// Native 64-bit addressing: base + index*2^shift + signed disp32.
// address32 truncates the effective address to 32 bits, then zero-extends it.
// NO_REGISTER is valid only in address fields; RSP cannot be an index, while
// R12 can. Without a base, the SIB form still uses a signed 32-bit displacement.
struct Address {
    Register base;
    Register index = NO_REGISTER;
    uint8_t shift = 0;
    int32_t displacement;
    bool address32 = false;

    explicit Address(Register b, int32_t offset = 0) : base(b), displacement(offset) {}
    Address(Register b, Register i, uint8_t scale, int32_t offset = 0)
        : base(b), index(i), shift(scale), displacement(offset) {}
};

struct Fixup {
    size_t displacement;
};

struct ShortFixup {
    size_t displacement;
};

// The emitter owns no memory. A failed emission invalidates the whole block;
// callers must check good() before publishing or executing it. Host pointers
// use 64-bit operands; guest handlers select their arithmetic operand widths.
class Emitter {
    uint8_t* m_code;
    size_t m_capacity;
    size_t m_size = 0;
    size_t m_instruction_count = 0;
    bool m_good = true;
    bool m_buffer_full = false;
    uint8_t** m_cursor = nullptr;

    void instruction() { if (good()) { ++m_instruction_count; } }

    void byte(uint8_t value)
    {
        if (!good()) { m_good = false; return; }
        if (size() == m_capacity) {
            m_buffer_full = true;
            m_good = false;
            return;
        }
        m_size = size();
        m_code[m_size++] = value;
        if (m_cursor) { *m_cursor = m_code + m_size; }
    }

    void word32(uint32_t value)
    {
        for (unsigned i = 0; i < 4; ++i) {
            byte(value >> (8 * i));
        }
    }

    void rex(bool wide, Register reg, Register rm)
    {
        uint8_t prefix = 0x40 | (wide ? 8 : 0) | ((reg >> 3) << 2) | (rm >> 3);
        if (prefix != 0x40) {
            byte(prefix);
        }
    }

    void regReg(uint8_t opcode, Register dest, Register source, bool wide = false)
    {
        instruction();
        rex(wide, source, dest);
        byte(opcode);
        byte(0xc0 | ((source & 7) << 3) | (dest & 7));
    }

    void operandPrefix(Width width, Register reg, Register rm)
    {
        if (width == Width::WORD) { byte(0x66); }
        if (width == Width::BYTE && reg < R8 && rm < R8) { byte(0x40); }
        rex(width == Width::QUAD, reg, rm);
    }

    void unary(Width width, Register reg, uint8_t operation)
    {
        instruction();
        operandPrefix(width, RAX, reg);
        byte(width == Width::BYTE ? 0xf6 : 0xf7);
        byte(0xc0 | (operation << 3) | (reg & 7));
    }

    // Unused vvvv fields encode 1111 (source=0). Use two-byte VEX when
    // map/W/B permit it. FP memory operands require no index extension.
    void vex(uint8_t map, uint8_t prefix, bool wide, uint8_t reg, uint8_t rm,
        uint8_t source = 0, bool long_vector = false)
    {
        if (map == 1 && !wide && rm < 8) {
            byte(0xc5);
            byte(((~reg & 8) << 4) | ((~source & 15) << 3) | (long_vector ? 4 : 0) | prefix);
            return;
        }
        byte(0xc4);
        byte(((~reg & 8) << 4) | 0x40 | ((~rm & 8) << 2) | map);
        byte((wide ? 0x80 : 0) | ((~source & 15) << 3) | (long_vector ? 4 : 0) | prefix);
    }

    bool validAddress(const Address& address)
    {
        if (address.base > NO_REGISTER || address.index > NO_REGISTER ||
            address.index == RSP || address.shift > 3) {
            m_good = false;
            return false;
        }
        return true;
    }

    bool validLane(Width width, uint8_t lane)
    {
        if ((width != Width::BYTE && width != Width::WORD && width != Width::LONG && width != Width::QUAD) ||
            lane >= 16 / static_cast<unsigned>(width)) {
            m_good = false;
            return false;
        }
        return true;
    }

    void memoryPrefix(Width width, uint8_t reg, const Address& address, bool locked = false)
    {
        if (!validAddress(address)) { return; }
        if (address.address32) { byte(0x67); }
        if (width == Width::WORD) { byte(0x66); }
        if (locked) { byte(0xf0); }
        uint8_t prefix = 0x40 | (width == Width::QUAD ? 8 : 0) | ((reg >> 3) << 2);
        if (address.index != NO_REGISTER) { prefix |= (address.index >> 3) << 1; }
        if (address.base != NO_REGISTER) { prefix |= address.base >> 3; }
        if (prefix != 0x40 || width == Width::BYTE) { byte(prefix); }
    }

    void moveBE(Width width, uint8_t opcode, Register reg, const Address& address)
    {
        instruction();
        memoryPrefix(width, reg, address);
        byte(0x0f);
        byte(0x38);
        byte(opcode);
        memoryOperand(reg, address);
    }

public:
    Emitter(void* buffer, size_t capacity, uint8_t** cursor = nullptr)
        : m_code(static_cast<uint8_t*>(buffer)), m_capacity(capacity), m_cursor(cursor)
    {
        if (m_cursor) { *m_cursor = m_code; }
        if (!buffer && capacity) { m_good = false; }
    }

    bool good() const
    {
        if (!m_good) { return false; }
        if (!m_cursor) { return true; }
        uintptr_t base = reinterpret_cast<uintptr_t>(m_code);
        uintptr_t position = reinterpret_cast<uintptr_t>(*m_cursor);
        return position >= base && position - base <= m_capacity;
    }
    size_t size() const
    {
        // The original translator also adjusts its cursor directly when copying
        // exits. A bound cursor is authoritative, subject to the buffer bounds.
        if (m_cursor && good()) {
            return reinterpret_cast<uintptr_t>(*m_cursor) - reinterpret_cast<uintptr_t>(m_code);
        }
        return m_size;
    }
    // Counts encoded instructions, excluding literal data. Invalid blocks have
    // no publishable count. Positions restore both quantities after rollback.
    struct Position {
        size_t offset;
        size_t instruction_count;
    };
    size_t capacity() const { return m_capacity; }
    bool bufferFull() const { return m_buffer_full; }
    size_t instructionCount() const { return m_instruction_count; }
    Position position() const { return {size(), instructionCount()}; }

    void invalidate() { m_good = false; }
    // Exit emission may restore a saved translation cursor. Retain the bytes
    // for copying the exit block, and never turn a failed emission valid again.
    void rewind(Position position)
    {
        if (!good() || position.offset > size() || position.instruction_count > m_instruction_count) {
            m_good = false;
            return;
        }
        if (m_good) {
            m_size = position.offset;
            m_instruction_count = position.instruction_count;
            if (m_cursor) { *m_cursor = m_size ? m_code + m_size : m_code; }
        }
    }

    void mov8(Register dest, uint8_t value)
    {
        instruction();
        operandPrefix(Width::BYTE, RAX, dest);
        byte(0xb0 + (dest & 7));
        byte(value);
    }

    void mov16(Register dest, uint16_t value)
    {
        instruction();
        operandPrefix(Width::WORD, RAX, dest);
        byte(0xb8 + (dest & 7));
        byte(value);
        byte(value >> 8);
    }

    void mov32(Register dest, uint32_t value)
    {
        instruction();
        rex(false, RAX, dest);
        byte(0xb8 + (dest & 7));
        word32(value);
    }

    void mov64(Register dest, uint64_t value)
    {
        instruction();
        rex(true, RAX, dest);
        byte(0xb8 + (dest & 7));
        word32(value);
        word32(value >> 32);
    }

    void mov32(Register dest, Register source) { regReg(0x89, dest, source); }
    void mov64(Register dest, Register source) { regReg(0x89, dest, source, true); }
    // Narrow register moves retain the rest of the destination and all flags.
    void mov(Width width, Register dest, Register source)
    {
        instruction();
        operandPrefix(width, source, dest);
        byte(width == Width::BYTE ? 0x88 : 0x89);
        byte(0xc0 | ((source & 7) << 3) | (dest & 7));
    }
    void add32(Register dest, Register source) { regReg(0x01, dest, source); }
    void sub32(Register dest, Register source) { regReg(0x29, dest, source); }
    void and32(Register dest, Register source) { regReg(0x21, dest, source); }
    void or32(Register dest, Register source) { regReg(0x09, dest, source); }
    void xor32(Register dest, Register source) { regReg(0x31, dest, source); }
    void cmp32(Register left, Register right) { regReg(0x39, left, right); }

    // Byte operands always carry REX so registers 4..7 mean SPL..DIL,
    // never AH..BH. Word prefixes must precede REX.
    void arithmetic(Arithmetic operation, Width width, Register dest, Register source)
    {
        instruction();
        operandPrefix(width, source, dest);
        byte(static_cast<uint8_t>(operation) + (width == Width::BYTE ? 0 : 1));
        byte(0xc0 | ((source & 7) << 3) | (dest & 7));
    }

    void test(Width width, Register left, Register right)
    {
        instruction();
        operandPrefix(width, right, left);
        byte(width == Width::BYTE ? 0x84 : 0x85);
        byte(0xc0 | ((right & 7) << 3) | (left & 7));
    }

    // Narrow immediates use their low operand-width bits. QUAD arithmetic
    // sign-extends the supplied 32-bit pattern, as required by the native ISA.
    void arithmeticImmediate(Arithmetic operation, Width width, Register dest, uint32_t value)
    {
        instruction();
        if (width == Width::BYTE) { value &= 0xff; }
        if (width == Width::WORD) { value &= 0xffff; }
        uint32_t short_value = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(value)));
        if (width == Width::WORD) { short_value &= 0xffff; }
        bool short_form = width != Width::BYTE && value == short_value;
        operandPrefix(width, RAX, dest);
        uint8_t operation_bits = static_cast<uint8_t>(operation);
        if (dest == RAX && !short_form) {
            byte(operation_bits + (width == Width::BYTE ? 4 : 5));
        } else {
            byte(width == Width::BYTE ? 0x80 : short_form ? 0x83 : 0x81);
            byte(0xc0 | operation_bits | (dest & 7));
        }
        if (width == Width::BYTE || short_form) { byte(value); }
        else if (width == Width::WORD) { byte(value); byte(value >> 8); }
        else { word32(value); }
    }

    void testImmediate(Width width, Register reg, uint32_t value)
    {
        instruction();
        operandPrefix(width, RAX, reg);
        if (reg == RAX) { byte(width == Width::BYTE ? 0xa8 : 0xa9); }
        else {
            byte(width == Width::BYTE ? 0xf6 : 0xf7);
            byte(0xc0 | (reg & 7));
        }
        byte(value);
        if (width != Width::BYTE) { byte(value >> 8); }
        if (width == Width::LONG || width == Width::QUAD) { byte(value >> 16); byte(value >> 24); }
    }

    void testImmediate(Width width, const Address& address, uint32_t value)
    {
        instruction();
        if (width != Width::BYTE && width != Width::WORD && width != Width::LONG && width != Width::QUAD) {
            m_good = false;
            return;
        }
        memoryPrefix(width, 0, address);
        byte(width == Width::BYTE ? 0xf6 : 0xf7);
        memoryOperand(0, address);
        byte(value);
        if (width != Width::BYTE) { byte(value >> 8); }
        if (width == Width::LONG || width == Width::QUAD) { byte(value >> 16); byte(value >> 24); }
    }

    // CMOV preserves flags. LONG clears the destination's upper half even
    // when the condition is false. There is no native BYTE form.
    void conditionalMove(Width width, Register dest, Register source, Condition condition)
    {
        instruction();
        if (width == Width::BYTE) { m_good = false; return; }
        operandPrefix(width, dest, source);
        byte(0x0f);
        byte(0x40 + condition);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    // BSF/BSR report the bit index, not a leading-zero count. ZF is set for
    // a zero input; callers must handle that case without using the result.
    // Other arithmetic flags are undefined. No LZCNT/BMI extension is needed.
    void bitScan(Width width, Register dest, Register source, bool reverse)
    {
        instruction();
        if (width == Width::BYTE) { m_good = false; return; }
        operandPrefix(width, dest, source);
        byte(0x0f);
        byte(reverse ? 0xbd : 0xbc);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    void negate(Width width, Register reg) { unary(width, reg, 3); }
    void complement(Width width, Register reg) { unary(width, reg, 2); }

    // These encode native count/flag semantics. Guest handlers must still
    // implement their own count masking, extended carry and overflow rules.
    void shift(Shift operation, Width width, Register reg, uint8_t amount)
    {
        instruction();
        operandPrefix(width, RAX, reg);
        byte(width == Width::BYTE ? 0xc0 : 0xc1);
        byte(0xc0 | (static_cast<uint8_t>(operation) << 3) | (reg & 7));
        byte(amount);
    }

    void shiftCl(Shift operation, Width width, Register reg)
    {
        instruction();
        operandPrefix(width, RAX, reg);
        byte(width == Width::BYTE ? 0xd2 : 0xd3);
        byte(0xc0 | (static_cast<uint8_t>(operation) << 3) | (reg & 7));
    }

    void shiftRightByRegister64(Register dest, Register source, Register count)
    {
        instruction();
        vex(2, 3, true, dest, source, count);
        byte(0xf7);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    void shiftLeft32(Register reg, uint8_t amount) { shift(Shift::SHL, Width::LONG, reg, amount); }
    void shiftRight32(Register reg, uint8_t amount) { shift(Shift::SHR, Width::LONG, reg, amount); }
    void shiftSigned32(Register reg, uint8_t amount) { shift(Shift::SAR, Width::LONG, reg, amount); }

    void bit(Bit operation, Width width, Register dest, Register index)
    {
        instruction();
        if (width == Width::BYTE) { m_good = false; return; }
        operandPrefix(width, index, dest);
        byte(0x0f);
        byte(0xa3 + ((static_cast<uint8_t>(operation) - 4) << 3));
        byte(0xc0 | ((index & 7) << 3) | (dest & 7));
    }

    void bit(Bit operation, Width width, Register dest, uint8_t index)
    {
        instruction();
        if (width == Width::BYTE) { m_good = false; return; }
        operandPrefix(width, RAX, dest);
        byte(0x0f);
        byte(0xba);
        byte(0xc0 | (static_cast<uint8_t>(operation) << 3) | (dest & 7));
        byte(index);
    }

    // MUL/IMUL consume the accumulator and produce the double-width product
    // in DX:AX, EDX:EAX or RDX:RAX (AX for BYTE). DIV/IDIV consume that pair
    // and return quotient/remainder there (AL/AH for BYTE). The translator
    // must guard divide-by-zero and quotient overflow before native division.
    void multiply(Width width, Register source, bool is_signed)
    {
        unary(width, source, is_signed ? 5 : 4);
    }

    void divide(Width width, Register source, bool is_signed)
    {
        unary(width, source, is_signed ? 7 : 6);
    }

    // CWD/CDQ/CQO prepare the high half of a signed dividend without changing flags.
    void signExtendDividend(Width width)
    {
        instruction();
        if (width != Width::WORD && width != Width::LONG && width != Width::QUAD) { m_good = false; return; }
        operandPrefix(width, RAX, RAX);
        byte(0x99);
    }

    void multiplyImmediate(Width width, Register dest, Register source, int32_t immediate)
    {
        instruction();
        if ((width != Width::WORD && width != Width::LONG && width != Width::QUAD) ||
            dest >= NO_REGISTER || source >= NO_REGISTER) { m_good = false; return; }
        if (width == Width::WORD) { immediate = static_cast<int16_t>(immediate); }
        operandPrefix(width, dest, source);
        bool short_immediate = immediate >= -128 && immediate <= 127;
        byte(short_immediate ? 0x6b : 0x69);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
        if (short_immediate) { byte(static_cast<uint8_t>(immediate)); }
        else if (width == Width::WORD) { byte(immediate); byte(static_cast<uint32_t>(immediate) >> 8); }
        else { word32(static_cast<uint32_t>(immediate)); }
    }

    void multiplyLow(Width width, Register dest, Register source)
    {
        instruction();
        if (width == Width::BYTE) { m_good = false; return; }
        operandPrefix(width, dest, source);
        byte(0x0f);
        byte(0xaf);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    // Register extensions preserve flags. A WORD destination retains its
    // upper bits; LONG-to-QUAD zero extension uses MOV's implicit upper clear.
    void extend(Width from, Width to, Register dest, Register source, bool is_signed)
    {
        if ((to != Width::WORD && to != Width::LONG && to != Width::QUAD) || from >= to) {
            m_good = false;
            return;
        }
        if (from == Width::LONG && !is_signed) {
            mov32(dest, source);
            return;
        }
        instruction();
        // A byte source in registers 4..7 must address SPL..DIL, including
        // when the destination's width would otherwise need no REX prefix.
        if (to == Width::WORD) { byte(0x66); }
        if (from == Width::BYTE && to != Width::QUAD && dest < R8 && source < R8) { byte(0x40); }
        rex(to == Width::QUAD, dest, source);
        if (from == Width::LONG) {
            byte(0x63);
        } else {
            byte(0x0f);
            byte((is_signed ? 0xbe : 0xb6) + (from == Width::WORD ? 1 : 0));
        }
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    // Native AVX scalar operations. Bits above the result through bit 127
    // come from left; higher vector bits are cleared. SQRT reads right and
    // uses left only for that merge. Guest NaN selection, saturation, flags
    // and rounding policy belong to the guest handlers, not these encodings.
    void scalar(Scalar operation, Precision precision, VectorRegister dest,
        VectorRegister left, VectorRegister right)
    {
        instruction();
        vex(1, static_cast<uint8_t>(precision), false, dest, right, left);
        byte(static_cast<uint8_t>(operation));
        byte(0xc0 | ((dest & 7) << 3) | (right & 7));
    }

    // 132: dest*second +/- first; 213: first*dest +/- second;
    // 231: first*second +/- dest. NEGATE forms negate the product.
    // Bits above the scalar through bit 127 remain from dest; higher bits clear.
    void fused(Fused operation, FusedOrder order, Precision precision, VectorRegister dest,
        VectorRegister first, VectorRegister second)
    {
        instruction();
        vex(2, 1, precision == Precision::DOUBLE, dest, second, first);
        byte(0x99 + static_cast<uint8_t>(operation) + static_cast<uint8_t>(order));
        byte(0xc0 | ((dest & 7) << 3) | (second & 7));
    }

    // quiet selects UCOMIS: quiet NaNs do not raise invalid; signaling NaNs
    // still do. COMIS raises invalid for either kind. Both set ZF/PF/CF.
    void compareScalar(Precision precision, VectorRegister left, VectorRegister right, bool quiet)
    {
        instruction();
        vex(1, precision == Precision::DOUBLE ? 1 : 0, false, left, right);
        byte(quiet ? 0x2e : 0x2f);
        byte(0xc0 | ((left & 7) << 3) | (right & 7));
    }

    void convertScalar(Precision from, Precision to, VectorRegister dest,
        VectorRegister merge, VectorRegister source)
    {
        instruction();
        if (from == to) { m_good = false; return; }
        vex(1, static_cast<uint8_t>(from), false, dest, source, merge);
        byte(0x5a);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    // Round to an integral FP value without raising precision/inexact, as in
    // the original FRINTI/FRINTZ encodings. Signaling NaNs still raise invalid.
    // truncate selects zero rounding; otherwise MXCSR selects the mode.
    // Bits above the scalar through bit 127 come from merge; higher bits clear.
    void roundScalar(Precision precision, VectorRegister dest, VectorRegister merge,
        VectorRegister source, bool truncate)
    {
        instruction();
        if ((precision != Precision::SINGLE && precision != Precision::DOUBLE) ||
            dest > XMM15 || merge > XMM15 || source > XMM15) {
            m_good = false;
            return;
        }
        vex(3, 1, false, dest, source, merge);
        byte(precision == Precision::DOUBLE ? 0x0b : 0x0a);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
        byte(truncate ? 0x0b : 0x0c);
    }

    // Signed integer input, with rounding controlled by MXCSR.
    void integerToScalar(Precision precision, Width width, VectorRegister dest,
        VectorRegister merge, Register source)
    {
        instruction();
        if (width != Width::LONG && width != Width::QUAD) { m_good = false; return; }
        vex(1, static_cast<uint8_t>(precision), width == Width::QUAD, dest, source, merge);
        byte(0x2a);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    // Signed conversions. truncate selects rounding toward zero independently
    // of MXCSR; otherwise use MXCSR rounding. Invalid inputs produce x86's
    // integer-indefinite value, which differs from ARM's saturation behavior.
    void scalarToInteger(Precision precision, Width width, Register dest,
        VectorRegister source, bool truncate)
    {
        instruction();
        if (width != Width::LONG && width != Width::QUAD) { m_good = false; return; }
        vex(1, static_cast<uint8_t>(precision), width == Width::QUAD, dest, source);
        byte(truncate ? 0x2c : 0x2d);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    // Register scalar moves merge upper lanes; memory scalar loads zero them.
    void moveScalar(Precision precision, VectorRegister dest, VectorRegister merge, VectorRegister source)
    {
        instruction();
        vex(1, static_cast<uint8_t>(precision), false, dest, source, merge);
        byte(0x10);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    // Copy scalar bits and zero all upper vector lanes, without FP processing.
    void moveScalarZero(Precision precision, VectorRegister dest, VectorRegister source)
    {
        instruction();
        if ((precision != Precision::SINGLE && precision != Precision::DOUBLE) || dest > XMM15 || source > XMM15) {
            m_good = false;
            return;
        }
        if (precision == Precision::DOUBLE) {
            // The store form has the same register result and permits VEX2
            // when only the source is an extended register.
            if (dest < XMM8 && source >= XMM8) {
                vex(1, 1, false, source, dest);
                byte(0xd6);
                byte(0xc0 | ((source & 7) << 3) | (dest & 7));
            } else {
                vex(1, 2, false, dest, source);
                byte(0x7e);
                byte(0xc0 | ((dest & 7) << 3) | (source & 7));
            }
        } else {
            vex(3, 1, false, dest, source, source);
            byte(0x21); // VINSERTPS, copy lane zero and clear lanes 1..3
            byte(0xc0 | ((dest & 7) << 3) | (source & 7));
            byte(0x0e);
        }
    }

    void moveVector(VectorRegister dest, VectorRegister source)
    {
        instruction();
        vex(1, 1, false, dest, source);
        byte(0x28);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    void logicalVector(VectorLogical operation, VectorRegister dest, VectorRegister left, VectorRegister right)
    {
        instruction();
        vex(1, 1, false, dest, right, left);
        byte(static_cast<uint8_t>(operation));
        byte(0xc0 | ((dest & 7) << 3) | (right & 7));
    }

    // Bit transfers, without numeric conversion. Moving into XMM clears all
    // bits above the transferred value; a LONG GPR destination clears bits 63:32.
    void integerToVector(Width width, VectorRegister dest, Register source)
    {
        instruction();
        if (width != Width::LONG && width != Width::QUAD) { m_good = false; return; }
        vex(1, 1, width == Width::QUAD, dest, source);
        byte(0x6e);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
    }

    void vectorToInteger(Width width, Register dest, VectorRegister source)
    {
        instruction();
        if (width != Width::LONG && width != Width::QUAD) { m_good = false; return; }
        vex(1, 1, width == Width::QUAD, source, dest);
        byte(0x7e);
        byte(0xc0 | ((source & 7) << 3) | (dest & 7));
    }

    // Integer lane transfers are bit copies, without FP conversion or flag
    // changes. Insert merges the other lanes in the low 128 bits and clears bits above
    // bit 127. Extract zero-extends BYTE/WORD/LONG to the complete GPR.
    void insertLane(Width width, VectorRegister dest, VectorRegister merge, Register source, uint8_t lane)
    {
        instruction();
        if (!validLane(width, lane)) { return; }
        vex(width == Width::WORD ? 1 : 3, 1, width == Width::QUAD, dest, source, merge);
        byte(width == Width::BYTE ? 0x20 : width == Width::WORD ? 0xc4 : 0x22);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
        byte(lane);
    }

    void extractLane(Width width, Register dest, VectorRegister source, uint8_t lane)
    {
        instruction();
        if (!validLane(width, lane)) { return; }
        if (width == Width::WORD) {
            vex(1, 1, false, dest, source);
            byte(0xc5);
            byte(0xc0 | ((dest & 7) << 3) | (source & 7));
        } else {
            vex(3, 1, width == Width::QUAD, source, dest);
            byte(width == Width::BYTE ? 0x14 : 0x16);
            byte(0xc0 | ((source & 7) << 3) | (dest & 7));
        }
        byte(lane);
    }

    // The register numbers here address their 256-bit YMM views. Insert
    // replaces one 128-bit half, preserving the other from merge. Extract
    // places the selected half in XMM and clears its upper 128 bits. These
    // AVX transfers also copy integer context bits; AVX2 is not required.
    void insertHalf(VectorRegister dest, VectorRegister merge, VectorRegister source, uint8_t half)
    {
        instruction();
        if (half > 1) { m_good = false; return; }
        vex(3, 1, false, dest, source, merge, true);
        byte(0x18);
        byte(0xc0 | ((dest & 7) << 3) | (source & 7));
        byte(half);
    }

    void extractHalf(VectorRegister dest, VectorRegister source, uint8_t half)
    {
        instruction();
        if (half > 1) { m_good = false; return; }
        vex(3, 1, false, source, dest, 0, true);
        byte(0x19);
        byte(0xc0 | ((source & 7) << 3) | (dest & 7));
        byte(half);
    }

    void loadScalar(Precision precision, VectorRegister dest, Register base, int32_t offset = 0)
    {
        instruction();
        vex(1, static_cast<uint8_t>(precision), false, dest, base);
        byte(0x10);
        memoryOperand(dest, base, offset);
    }

    void storeScalar(Precision precision, VectorRegister source, Register base, int32_t offset = 0)
    {
        instruction();
        vex(1, static_cast<uint8_t>(precision), false, source, base);
        byte(0x11);
        memoryOperand(source, base, offset);
    }

    // Unaligned 128-bit loads/stores; loads clear vector bits above 127.
    void loadVector(VectorRegister dest, Register base, int32_t offset = 0)
    {
        instruction();
        vex(1, 1, false, dest, base);
        byte(0x10);
        memoryOperand(dest, base, offset);
    }

    void storeVector(VectorRegister source, Register base, int32_t offset = 0)
    {
        instruction();
        vex(1, 1, false, source, base);
        byte(0x11);
        memoryOperand(source, base, offset);
    }

    void loadMxcsr(Register base, int32_t offset = 0)
    {
        instruction();
        rex(false, RAX, base);
        byte(0x0f);
        byte(0xae);
        memoryOperand(2, base, offset);
    }

    void storeMxcsr(Register base, int32_t offset = 0)
    {
        instruction();
        rex(false, RAX, base);
        byte(0x0f);
        byte(0xae);
        memoryOperand(3, base, offset);
    }

    // Materialize a condition without disturbing flags. The byte form retains
    // higher bits; set32 clears them. Several conditions may be captured in sequence.
    void set8(Register dest, Condition condition)
    {
        instruction();
        byte(0x40 | (dest >> 3));
        byte(0x0f);
        byte(0x90 + condition);
        byte(0xc0 | (dest & 7));
    }

    void set32(Register dest, Condition condition)
    {
        mov32(dest, uint32_t(0));
        set8(dest, condition);
    }

    // Narrow loads zero-extend to LONG, matching load8/load16. Address
    // arithmetic uses the width selected by Address::address32.
    void load(Width width, Register dest, const Address& address)
    {
        instruction();
        memoryPrefix(width == Width::QUAD ? Width::QUAD : Width::LONG, dest, address);
        if (width == Width::BYTE || width == Width::WORD) {
            byte(0x0f);
            byte(width == Width::BYTE ? 0xb6 : 0xb7);
        } else {
            byte(0x8b);
        }
        memoryOperand(dest, address);
    }

    void loadSigned(Width from, Width to, Register dest, const Address& address)
    {
        instruction();
        if ((to != Width::WORD && to != Width::LONG && to != Width::QUAD) || from >= to) {
            m_good = false;
            return;
        }
        memoryPrefix(to, dest, address);
        if (from == Width::LONG) {
            byte(0x63);
        } else {
            byte(0x0f);
            byte(from == Width::BYTE ? 0xbe : 0xbf);
        }
        memoryOperand(dest, address);
    }

    // Native byte/word loads retain all higher destination bits and flags.
    // Use load() when a narrow memory value needs zero extension instead.
    void loadPartial(Width width, Register dest, const Address& address)
    {
        instruction();
        if (width != Width::BYTE && width != Width::WORD) { m_good = false; return; }
        memoryPrefix(width, dest, address);
        byte(width == Width::BYTE ? 0x8a : 0x8b);
        memoryOperand(dest, address);
    }

    void store(Width width, Register source, const Address& address)
    {
        instruction();
        memoryPrefix(width, source, address);
        byte(width == Width::BYTE ? 0x88 : 0x89);
        memoryOperand(source, address);
    }

    // MOV retains flags; a QUAD store sign-extends the native imm32 operand.
    void storeImmediate(Width width, const Address& address, uint32_t immediate)
    {
        instruction();
        if (width != Width::BYTE && width != Width::WORD && width != Width::LONG && width != Width::QUAD) {
            m_good = false;
            return;
        }
        memoryPrefix(width, 0, address);
        byte(width == Width::BYTE ? 0xc6 : 0xc7);
        memoryOperand(0, address);
        if (width == Width::BYTE) { byte(immediate); }
        else if (width == Width::WORD) { byte(immediate); byte(immediate >> 8); }
        else { word32(immediate); }
    }

    void negate(Width width, const Address& address)
    {
        instruction();
        memoryPrefix(width, 3, address);
        byte(width == Width::BYTE ? 0xf6 : 0xf7);
        memoryOperand(3, address);
    }

    void complement(Width width, const Address& address)
    {
        instruction();
        memoryPrefix(width, 2, address);
        byte(width == Width::BYTE ? 0xf6 : 0xf7);
        memoryOperand(2, address);
    }

    void load8(Register dest, Register base, int32_t offset = 0) { load(Width::BYTE, dest, Address(base, offset)); }
    void load16(Register dest, Register base, int32_t offset = 0) { load(Width::WORD, dest, Address(base, offset)); }
    void load32(Register dest, Register base, int32_t offset = 0) { load(Width::LONG, dest, Address(base, offset)); }
    void load64(Register dest, Register base, int32_t offset = 0) { load(Width::QUAD, dest, Address(base, offset)); }
    void store8(Register source, Register base, int32_t offset = 0) { store(Width::BYTE, source, Address(base, offset)); }
    void store16(Register source, Register base, int32_t offset = 0) { store(Width::WORD, source, Address(base, offset)); }
    void store32(Register source, Register base, int32_t offset = 0) { store(Width::LONG, source, Address(base, offset)); }
    void store64(Register source, Register base, int32_t offset = 0) { store(Width::QUAD, source, Address(base, offset)); }
    void loadBE32(Register dest, Register base, int32_t offset) { loadBE32(dest, Address(base, offset)); }
    void storeBE32(Register source, Register base, int32_t offset) { storeBE32(source, Address(base, offset)); }
    void loadBE32(Register dest, const Address& address) { moveBE(Width::LONG, 0xf0, dest, address); }
    void storeBE32(Register source, const Address& address) { moveBE(Width::LONG, 0xf1, source, address); }
    void loadBE16(Register dest, const Address& address) { moveBE(Width::WORD, 0xf0, dest, address); }
    void storeBE16(Register source, const Address& address) { moveBE(Width::WORD, 0xf1, source, address); }
    void loadBE64(Register dest, const Address& address) { moveBE(Width::QUAD, 0xf0, dest, address); }
    void storeBE64(Register source, const Address& address) { moveBE(Width::QUAD, 0xf1, source, address); }

    // LEA preserves flags. A LONG destination truncates the address to 32 bits.
    void address(Width width, Register dest, const Address& operand)
    {
        instruction();
        if (width != Width::LONG && width != Width::QUAD) { m_good = false; return; }
        memoryPrefix(width, dest, operand);
        byte(0x8d);
        memoryOperand(dest, operand);
    }

    Fixup addressRelative(Register dest)
    {
        instruction();
        if (dest >= NO_REGISTER) { m_good = false; return {}; }
        rex(true, dest, RAX);
        byte(0x8d);
        byte(0x05 | ((dest & 7) << 3));
        Fixup fixup{m_size};
        word32(0);
        return fixup;
    }

    void arithmeticMemory(Arithmetic operation, Width width, const Address& address, Register source, bool locked)
    {
        instruction();
        if (locked && operation == Arithmetic::CMP) { m_good = false; return; }
        memoryPrefix(width, source, address, locked);
        byte(static_cast<uint8_t>(operation) + (width == Width::BYTE ? 0 : 1));
        memoryOperand(source, address);
    }

    void arithmeticMemoryImmediate(Arithmetic operation, Width width, const Address& address,
        uint32_t value, bool locked)
    {
        instruction();
        if (locked && operation == Arithmetic::CMP) { m_good = false; return; }
        if (width == Width::BYTE) { value &= 0xff; }
        if (width == Width::WORD) { value &= 0xffff; }
        uint32_t short_value = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(value)));
        if (width == Width::WORD) { short_value &= 0xffff; }
        bool short_form = width != Width::BYTE && value == short_value;
        uint8_t group = static_cast<uint8_t>(operation) >> 3;
        memoryPrefix(width, group, address, locked);
        byte(width == Width::BYTE ? 0x80 : short_form ? 0x83 : 0x81);
        memoryOperand(group, address);
        if (width == Width::BYTE || short_form) { byte(value); }
        else if (width == Width::WORD) { byte(value); byte(value >> 8); }
        else { word32(value); }
    }

    // A register exchange preserves flags and has no implicit lock.
    void exchange(Register first, Register second)
    {
        instruction();
        operandPrefix(Width::QUAD, first, second);
        byte(0x87);
        byte(0xc0 | ((first & 7) << 3) | (second & 7));
    }

    // XCHG with memory is implicitly locked. It exchanges the source register
    // and memory without changing flags. CMPXCHG uses AL/AX/EAX/RAX as its
    // expected value and returns the observed value there on failure. Success
    // preserves the accumulator, including its upper half for a LONG operand;
    // failure at LONG width writes EAX and clears the upper half. Flags reflect
    // expected minus observed, not the reverse comparison used by M68k CAS.
    // These native operations do not implement a PPC reservation monitor.
    void exchange(Width width, const Address& address, Register source)
    {
        instruction();
        memoryPrefix(width, source, address);
        byte(width == Width::BYTE ? 0x86 : 0x87);
        memoryOperand(source, address);
    }

    void compareExchange(Width width, const Address& address, Register source)
    {
        instruction();
        memoryPrefix(width, source, address, true);
        byte(0x0f);
        byte(width == Width::BYTE ? 0xb0 : 0xb1);
        memoryOperand(source, address);
    }

    // Both operations retain integer flags and use the supplied byte address.
    void flushCacheLine(const Address& address, bool optimized = false)
    {
        instruction();
        if (optimized) { byte(0x66); }
        memoryPrefix(Width::LONG, 7, address);
        byte(0x0f); byte(0xae);
        memoryOperand(7, address);
    }

    // PREFETCHT0 is a hint, available without an optional PREFETCHW feature.
    void prefetchData(const Address& address)
    {
        instruction();
        memoryPrefix(Width::LONG, 1, address);
        byte(0x0f); byte(0x18);
        memoryOperand(1, address);
    }

    void memoryFence() { instruction(); byte(0x0f); byte(0xae); byte(0xf0); }

    // CPUID serializes instruction execution; EAX/ECX select the query and
    // EAX/EBX/ECX/EDX receive its results.
    void cpuId() { instruction(); byte(0x0f); byte(0xa2); }

    // RDTSC returns the timestamp in EDX:EAX and preserves integer flags.
    void readTimestamp() { instruction(); byte(0x0f); byte(0x31); }

    void swap32(Register reg)
    {
        instruction();
        rex(false, RAX, reg);
        byte(0x0f);
        byte(0xc8 + (reg & 7));
    }

    void swap64(Register reg)
    {
        instruction();
        if (reg >= NO_REGISTER) { m_good = false; return; }
        rex(true, RAX, reg);
        byte(0x0f);
        byte(0xc8 + (reg & 7));
    }

    void pushFlags() { instruction(); byte(0x9c); }
    void popFlags() { instruction(); byte(0x9d); }

    void push(Register reg)
    {
        instruction();
        rex(false, RAX, reg);
        byte(0x50 + (reg & 7));
    }

    void pop(Register reg)
    {
        instruction();
        rex(false, RAX, reg);
        byte(0x58 + (reg & 7));
    }

    // Native counterpart of EMIT_SaveRegFrame/EMIT_RestoreRegFrame. The lowest
    // numbered selected register is at the lowest stack address; an odd count
    // adds one padding slot above the saved registers. Preserve flags and the
    // incoming stack alignment. Call-site ABI alignment remains the caller's
    // responsibility. RSP is restored by balancing the frame, not a saved slot.
    void saveRegisterFrame(uint32_t mask)
    {
        if (mask & 0xffff0010u) { m_good = false; return; }
        if (__builtin_popcount(mask) & 1) { address(Width::QUAD, RSP, Address(RSP, -8)); }
        for (int reg = 15; reg >= 0; --reg) {
            if (mask & (1u << reg)) { push(static_cast<Register>(reg)); }
        }
    }

    void restoreRegisterFrame(uint32_t mask)
    {
        if (mask & 0xffff0010u) { m_good = false; return; }
        for (unsigned reg = 0; reg < 16; ++reg) {
            if (mask & (1u << reg)) { pop(static_cast<Register>(reg)); }
        }
        if (__builtin_popcount(mask) & 1) { address(Width::QUAD, RSP, Address(RSP, 8)); }
    }

    void call(Register target)
    {
        instruction();
        rex(false, RAX, target);
        byte(0xff);
        byte(0xd0 | (target & 7));
    }

    Fixup call()
    {
        instruction();
        byte(0xe8);
        Fixup fixup{m_size};
        word32(0);
        return fixup;
    }

    void call(const Address& target)
    {
        instruction();
        memoryPrefix(Width::LONG, 2, target);
        byte(0xff);
        memoryOperand(2, target);
    }

    void jump(Register target)
    {
        instruction();
        rex(false, RAX, target);
        byte(0xff);
        byte(0xe0 | (target & 7));
    }

    void jump(const Address& target)
    {
        instruction();
        memoryPrefix(Width::LONG, 4, target);
        byte(0xff);
        memoryOperand(4, target);
    }

    Fixup jump()
    {
        instruction();
        byte(0xe9);
        Fixup fixup{m_size};
        word32(0);
        return fixup;
    }

    Fixup jump(Condition condition)
    {
        instruction();
        byte(0x0f);
        byte(0x80 + condition);
        Fixup fixup{m_size};
        word32(0);
        return fixup;
    }

    // Only use rel8 around bounded instruction sequences.
    ShortFixup jumpShort(Condition condition)
    {
        instruction();
        byte(0x70 + condition);
        ShortFixup fixup{m_size};
        byte(0);
        return fixup;
    }

    void bindShort(ShortFixup fixup, size_t target)
    {
        if (!good() || target > size() || fixup.displacement >= size() || size() > INT32_MAX) {
            m_good = false;
            return;
        }

        int32_t distance = int32_t(target) - int32_t(fixup.displacement + 1);
        if (distance < INT8_MIN || distance > INT8_MAX) {
            m_good = false;
            return;
        }
        m_code[fixup.displacement] = uint8_t(distance);
    }

    // Encoded rel32 displacement, measured from the end of the instruction.
    // Also permits forward targets that have not been emitted yet.
    void jumpRelative(Condition condition, int32_t displacement)
    {
        instruction();
        if (condition > GREATER) { m_good = false; return; }
        byte(0x0f);
        byte(0x80 + condition);
        word32(static_cast<uint32_t>(displacement));
    }

    // Targets and fixups are byte offsets within this buffer. Binding a label
    // at size() is allowed before emitting the instructions at that label.
    void bind(Fixup fixup, size_t target)
    {
        size_t end = size();
        if (!good() || target > end || fixup.displacement > end ||
            end - fixup.displacement < 4 || end > INT32_MAX) {
            m_good = false;
            return;
        }
        int64_t distance = static_cast<int64_t>(target) -
            static_cast<int64_t>(fixup.displacement + 4);
        if (distance < INT32_MIN || distance > INT32_MAX) {
            m_good = false;
            return;
        }
        uint32_t value = static_cast<uint32_t>(distance);
        for (unsigned i = 0; i < 4; ++i) {
            m_code[fixup.displacement + i] = value >> (8 * i);
        }
    }

    // Ring-zero interrupt masking for the guest SR IPL policy.
    void maskInterrupts(bool masked) { instruction(); byte(masked ? 0xfa : 0xfb); }
    void halt() { instruction(); byte(0xf4); }
    // RDMSR consumes ECX and replaces EDX:EAX.
    void readMsr() { instruction(); byte(0x0f); byte(0x32); }

    void ret() { instruction(); byte(0xc3); }
    void pause() { instruction(); byte(0xf3); byte(0x90); }
    void nop() { instruction(); byte(0x90); }
    // Diagnostic tags in a native NOP displacement; the operand is not read.
    void nop(uint32_t tag)
    {
        instruction();
        byte(0x0f); byte(0x1f); byte(0x80); word32(tag);
    }
    // Relocating a span retains its original instruction count, even if it
    // contains embedded literals. Source bytes must not overlap the destination.
    void append(const uint8_t* code, size_t length, size_t instruction_count)
    {
        if (!good() || (!code && length) ||
            instruction_count > length || instruction_count > SIZE_MAX - m_instruction_count) {
            m_good = false;
            return;
        }
        if (length > m_capacity - size()) {
            m_buffer_full = true;
            m_good = false;
            return;
        }
        for (size_t i = 0; i < length; ++i) { byte(code[i]); }
        m_instruction_count += instruction_count;
    }
    // Literal bytes, excluded from the native instruction count.
    void data8(uint8_t value) { byte(value); }
    // Translation metadata, not a native instruction.
    void data32(uint32_t value) { word32(value); }

private:
    void memoryOperand(uint8_t reg, Register base, int32_t offset)
    {
        memoryOperand(reg, Address(base, offset));
    }

    void memoryOperand(uint8_t reg, const Address& address)
    {
        if (!validAddress(address)) { return; }
        bool no_base = address.base == NO_REGISTER;
        bool sib = no_base || address.index != NO_REGISTER || (address.base & 7) == RSP;
        unsigned displacement_size = 4;
        uint8_t mode = 0;
        if (!no_base) {
            // RBP/R13 with mod=00 denotes RIP-relative/no-base addressing,
            // so even a zero offset needs the one-byte displacement form.
            if (address.displacement == 0 && (address.base & 7) != RBP) {
                displacement_size = 0;
            } else if (address.displacement >= -128 && address.displacement <= 127) {
                mode = 0x40;
                displacement_size = 1;
            } else {
                mode = 0x80;
            }
        }
        byte(mode | ((reg & 7) << 3) | (sib ? 4 : (address.base & 7)));
        if (sib) {
            unsigned index = address.index == NO_REGISTER ? 4 : address.index & 7;
            byte((address.shift << 6) | (index << 3) | (no_base ? 5 : (address.base & 7)));
        }
        if (displacement_size == 1) { byte(static_cast<uint8_t>(address.displacement)); }
        else if (displacement_size == 4) { word32(static_cast<uint32_t>(address.displacement)); }
    }
};

} // namespace Emu68::X86_64
