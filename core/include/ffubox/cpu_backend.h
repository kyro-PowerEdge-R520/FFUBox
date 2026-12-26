#pragma once

#include "ffubox/guest_arena.h"
#include "ffubox/types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ffubox {

struct CpuContext {
    std::array<uint32_t, 16> r{};   // R0..R15 (R13=SP, R14=LR, R15=PC)
    uint32_t cpsr = 0x00000030u;    // User mode + Thumb (T=1, bit 5)
    uint32_t tpidrurw = 0;          // CP15 c13,c0,2 -> Windows ARMNT TEB pointer
    uint32_t fpscr = 0;
    std::array<uint32_t, 64> vfp{}; // S0..S31 (or D0..D31 view)

    bool IsThumb() const { return (cpsr & (1u << 5)) != 0; }
    void SetThumb(bool t) {
        if (t) cpsr |= (1u << 5);
        else   cpsr &= ~(1u << 5);
    }

    uint32_t Sp() const { return r[13]; }
    uint32_t Lr() const { return r[14]; }
    uint32_t Pc() const { return r[15]; }
    void SetSp(uint32_t v) { r[13] = v; }
    void SetLr(uint32_t v) { r[14] = v; }
    void SetPc(uint32_t v) { r[15] = v; }
};

using SyscallCallback = std::function<void(CpuContext& ctx, uint32_t svc_imm)>;
using Cp15ReadCallback = std::function<uint32_t(CpuContext& ctx, uint32_t crn, uint32_t opc1, uint32_t crm, uint32_t opc2)>;

// Unified CPU interface for Tier 2 Dynarmic JIT and bring-up interpreter fallback.
class CpuBackend {
public:
    virtual ~CpuBackend() = default;

    virtual ExecutionTier Tier() const = 0;
    virtual CpuContext& Context() = 0;
    virtual const CpuContext& Context() const = 0;

    virtual void SetSyscallCallback(SyscallCallback cb) = 0;
    virtual void SetCp15ReadCallback(Cp15ReadCallback cb) = 0;

    virtual void RequestStop() = 0;
    virtual void InvalidateCache(GuestAddr /*base*/, size_t /*len*/) {}
    virtual bool Run(uint64_t max_instructions = 1000000) = 0;
    virtual std::string LastError() const = 0;
};

// Creates Dynarmic A32->AArch64 backend if compiled with FFUBOX_ENABLE_DYNARMIC,
// otherwise creates the Thumb2BringupCpu interpreter fallback.
std::unique_ptr<CpuBackend> CreateCpuBackend(GuestArena& arena,
                                             bool enable_fastmem = true,
                                             uint32_t processor_id = 0);

// Helper encoders for Thumb-2 machine code (shared by thunk stubs and tests)
namespace thumb2 {
void EncodeMovw(uint32_t rd, uint16_t imm16, uint16_t& hw1, uint16_t& hw2);
void EncodeMovt(uint32_t rd, uint16_t imm16, uint16_t& hw1, uint16_t& hw2);
uint16_t EncodeSvc(uint8_t imm8);
constexpr uint16_t kBxLr = 0x4770u;
// MRC p15, 0, Rt, c13, c0, 2 -> reads TPIDRURW (TEB pointer)
inline void EncodeMrcTpidrurw(uint32_t rt, uint16_t& hw1, uint16_t& hw2) {
    hw1 = 0xEE1Du;
    hw2 = static_cast<uint16_t>(((rt & 0xFu) << 12) | 0x0F50u);
}
} // namespace thumb2

} // namespace ffubox
