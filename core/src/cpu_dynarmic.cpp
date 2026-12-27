#include "ffubox/cpu_backend.h"
#include "ffubox/logger.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <sstream>

#ifdef FFUBOX_ENABLE_DYNARMIC
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>
#endif

namespace ffubox {

namespace thumb2 {

void EncodeMovw(uint32_t rd, uint16_t imm16, uint16_t& hw1, uint16_t& hw2) {
    // T3 encoding: 11110 i 100100 imm4 | 0 imm3 Rd imm8
    const uint16_t imm4 = (imm16 >> 12) & 0xFu;
    const uint16_t i    = (imm16 >> 11) & 0x1u;
    const uint16_t imm3 = (imm16 >> 8)  & 0x7u;
    const uint16_t imm8 = imm16 & 0xFFu;
    hw1 = static_cast<uint16_t>(0xF240u | (i << 10) | imm4);
    hw2 = static_cast<uint16_t>((imm3 << 12) | ((rd & 0xFu) << 8) | imm8);
}

void EncodeMovt(uint32_t rd, uint16_t imm16, uint16_t& hw1, uint16_t& hw2) {
    // T1 encoding: 11110 i 101100 imm4 | 0 imm3 Rd imm8
    const uint16_t imm4 = (imm16 >> 12) & 0xFu;
    const uint16_t i    = (imm16 >> 11) & 0x1u;
    const uint16_t imm3 = (imm16 >> 8)  & 0x7u;
    const uint16_t imm8 = imm16 & 0xFFu;
    hw1 = static_cast<uint16_t>(0xF2C0u | (i << 10) | imm4);
    hw2 = static_cast<uint16_t>((imm3 << 12) | ((rd & 0xFu) << 8) | imm8);
}

uint16_t EncodeSvc(uint8_t imm8) {
    return static_cast<uint16_t>(0xDF00u | imm8);
}

} // namespace thumb2

#ifdef FFUBOX_ENABLE_DYNARMIC

constexpr size_t kMaxDynarmicCores = 64;

Dynarmic::ExclusiveMonitor& GetSharedExclusiveMonitor() {
    static Dynarmic::ExclusiveMonitor monitor{kMaxDynarmicCores};
    return monitor;
}

class DynarmicCp15 final : public Dynarmic::A32::Coprocessor {
public:
    using CoprocReg = Dynarmic::A32::CoprocReg;

    explicit DynarmicCp15(CpuContext& ctx) : ctx_(ctx) {}

    std::optional<Callback> CompileInternalOperation(bool two, unsigned opc1, CoprocReg crd, CoprocReg crn, CoprocReg crm, unsigned opc2) override {
        LogOnce("CDP", two, opc1, crn, crm, opc2, static_cast<unsigned>(crd));
        return Callback{&NoopCallback, std::nullopt};
    }
    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, CoprocReg crn, CoprocReg crm, unsigned opc2) override {
        if (!two && opc1 == 0 && crn == CoprocReg::C13 && crm == CoprocReg::C0 && opc2 == 2) {
            return &ctx_.tpidrurw;
        }
        // Treat barriers (c7,c5,4 ISB; c7,c10,4 DSB; c7,c10,5 DMB) and other user MCR p15 as safe no-op writes
        if (!(!two && opc1 == 0 && crn == CoprocReg::C7)) {
            LogOnce("MCR", two, opc1, crn, crm, opc2);
        }
        return &scratch_cp15_;
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(bool two, unsigned opc, CoprocReg crm) override {
        LogOnce("MCRR", two, opc, CoprocReg::C0, crm, 0);
        return Callback{&NoopCallback, std::nullopt};
    }
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, CoprocReg crn, CoprocReg crm, unsigned opc2) override {
        if (!two && opc1 == 0 && crn == CoprocReg::C13 && crm == CoprocReg::C0 && opc2 == 2) {
            return &ctx_.tpidrurw;
        }
        if (!two && opc1 == 0 && crn == CoprocReg::C9 && crm == CoprocReg::C13 && opc2 == 0) {
            // PMCCNTR (cycle counter)
            return Callback{&CounterCallback32, std::nullopt};
        }
        if (!(!two && opc1 == 0 && crn == CoprocReg::C13 && crm == CoprocReg::C0 && opc2 == 3)) {
            LogOnce("MRC", two, opc1, crn, crm, opc2);
        }
        return Callback{&ZeroCallback, std::nullopt};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(bool two, unsigned opc, CoprocReg crm) override {
        LogOnce("MRRC", two, opc, CoprocReg::C0, crm, 0);
        // Generic timer / CNTPCT / CNTVCT (c14) or fallback monotonic 64-bit counter
        return Callback{&CounterCallback64, std::nullopt};
    }
    std::optional<Callback> CompileLoadWords(bool, bool, CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }
    std::optional<Callback> CompileStoreWords(bool, bool, CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }

private:
    static std::uint64_t NoopCallback(void*, std::uint32_t, std::uint32_t) { return 0; }
    static std::uint64_t ZeroCallback(void*, std::uint32_t, std::uint32_t) { return 0; }
    static std::uint64_t CounterCallback32(void*, std::uint32_t, std::uint32_t) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    }
    static std::uint64_t CounterCallback64(void*, std::uint32_t, std::uint32_t) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        // ~10 MHz generic timer ticks
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100);
    }
    static void LogOnce(const char* op, bool two, unsigned opc1, CoprocReg crn, CoprocReg crm, unsigned opc2, unsigned crd = 0) {
        std::ostringstream oss;
        oss << "CP15 " << op << (two ? "2" : "")
            << " opc1=" << opc1
            << " CRn=c" << static_cast<unsigned>(crn)
            << " CRm=c" << static_cast<unsigned>(crm)
            << " opc2=" << opc2;
        if (crd != 0) oss << " CRd=c" << crd;
        Logger::Instance().Log(LogTag::CPU_JIT, oss.str());
    }

    CpuContext& ctx_;
    uint32_t scratch_cp15_ = 0;
};

class DynarmicCpuBackend final : public CpuBackend, public Dynarmic::A32::UserCallbacks {
public:
    explicit DynarmicCpuBackend(GuestArena& arena, bool enable_fastmem, uint32_t processor_id)
        : arena_(arena) {
        Dynarmic::A32::UserConfig cfg;
        cfg.callbacks = this;
        cfg.global_monitor = &GetSharedExclusiveMonitor();
        cfg.processor_id = static_cast<size_t>(processor_id % kMaxDynarmicCores);
        cfg.arch_version = Dynarmic::A32::ArchVersion::v8;
        cfg.coprocessors[15] = std::make_shared<DynarmicCp15>(ctx_);
        if (enable_fastmem && arena_.ArenaSize() == kFullGuestArenaSize && arena_.BasePtr() != nullptr) {
            cfg.fastmem_pointer = reinterpret_cast<uintptr_t>(arena_.BasePtr());
        } else {
            cfg.fastmem_pointer = std::nullopt;
        }
        cfg.fastmem_exclusive_access = false;
        cfg.always_little_endian = true;
        cfg.define_unpredictable_behaviour = true;
        jit_ = std::make_unique<Dynarmic::A32::Jit>(cfg);
    }

    ExecutionTier Tier() const override { return ExecutionTier::Tier2DynarmicJit; }
    CpuContext& Context() override { return ctx_; }
    const CpuContext& Context() const override { return ctx_; }
    void SetSyscallCallback(SyscallCallback cb) override { svc_cb_ = std::move(cb); }
    void SetCp15ReadCallback(Cp15ReadCallback cb) override { cp15_cb_ = std::move(cb); }
    void RequestStop() override {
        stop_requested_.store(true, std::memory_order_release);
        jit_->HaltExecution();
    }
    void InvalidateCache(GuestAddr base, size_t len) override {
        if (base == 0 || len == 0) {
            jit_->ClearCache();
        } else {
            jit_->InvalidateCacheRange(base, len);
        }
    }

    bool Run(uint64_t max_instructions) override {
        stop_requested_.store(false, std::memory_order_release);
        last_error_.clear();
        jit_->Regs() = ctx_.r;
        jit_->ExtRegs() = ctx_.vfp;
        jit_->SetCpsr(ctx_.cpsr);
        jit_->SetFpscr(ctx_.fpscr);
        ticks_remaining_ = max_instructions;
        if (std::getenv("FFUBOX_TRACE_MEM")) {
            std::fprintf(stderr, "[TRACE] Run start PC=0x%08x SP=0x%08x CPSR=0x%08x\n",
                         ctx_.r[15], ctx_.r[13], ctx_.cpsr);
        }
        while (!stop_requested_.load(std::memory_order_acquire) && ticks_remaining_ > 0 && last_error_.empty()) {
            const auto hr = jit_->Run();
            if (hr == Dynarmic::HaltReason::CacheInvalidation) {
                jit_->ClearHalt(hr);
                continue;
            }
            if ((hr & Dynarmic::HaltReason::UserDefined1) != Dynarmic::HaltReason{}) {
                break;
            }
            break;
        }
        ctx_.r = jit_->Regs();
        ctx_.vfp = jit_->ExtRegs();
        ctx_.cpsr = jit_->Cpsr();
        ctx_.fpscr = jit_->Fpscr();
        return last_error_.empty();
    }

    std::string LastError() const override { return last_error_; }

    // Dynarmic UserCallbacks
    std::optional<uint32_t> MemoryReadCode(uint32_t vaddr) override {
        if (std::getenv("FFUBOX_TRACE_MEM")) {
            std::fprintf(stderr, "[TRACE] ReadCode 0x%08x\n", vaddr);
        }
        uint32_t v = 0;
        if (arena_.Read(vaddr, &v, 4) != STATUS_SUCCESS) {
            return std::nullopt;
        }
        return v;
    }
    uint8_t MemoryRead8(uint32_t vaddr) override {
        uint8_t v = 0;
        if (arena_.Read(vaddr, &v, 1) != STATUS_SUCCESS) {
            RecordFault("read8", vaddr);
        }
        return v;
    }
    uint16_t MemoryRead16(uint32_t vaddr) override {
        uint16_t v = 0;
        if (arena_.Read(vaddr, &v, 2) != STATUS_SUCCESS) {
            RecordFault("read16", vaddr);
        }
        return v;
    }
    uint32_t MemoryRead32(uint32_t vaddr) override {
        uint32_t v = 0;
        if (arena_.Read(vaddr, &v, 4) != STATUS_SUCCESS) {
            RecordFault("read32", vaddr);
        }
        return v;
    }
    uint64_t MemoryRead64(uint32_t vaddr) override {
        uint64_t v = 0;
        if (arena_.Read(vaddr, &v, 8) != STATUS_SUCCESS) {
            RecordFault("read64", vaddr);
        }
        return v;
    }
    void MemoryWrite8(uint32_t vaddr, uint8_t value) override {
        if (arena_.Write(vaddr, &value, 1) != STATUS_SUCCESS) RecordFault("write8", vaddr);
    }
    void MemoryWrite16(uint32_t vaddr, uint16_t value) override {
        if (arena_.Write(vaddr, &value, 2) != STATUS_SUCCESS) RecordFault("write16", vaddr);
    }
    void MemoryWrite32(uint32_t vaddr, uint32_t value) override {
        if (arena_.Write(vaddr, &value, 4) != STATUS_SUCCESS) RecordFault("write32", vaddr);
    }
    void MemoryWrite64(uint32_t vaddr, uint64_t value) override {
        if (arena_.Write(vaddr, &value, 8) != STATUS_SUCCESS) RecordFault("write64", vaddr);
    }

    bool MemoryWriteExclusive8(uint32_t vaddr, uint8_t value, uint8_t expected) override {
        if (!arena_.CheckAccess(vaddr, 1, kPageRead | kPageWrite)) return false;
        auto* ptr = arena_.HostPtr(vaddr);
        if (!ptr) return false;
        return __atomic_compare_exchange_n(ptr, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    bool MemoryWriteExclusive16(uint32_t vaddr, uint16_t value, uint16_t expected) override {
        if (!arena_.CheckAccess(vaddr, 2, kPageRead | kPageWrite)) return false;
        auto* ptr = reinterpret_cast<uint16_t*>(arena_.HostPtr(vaddr));
        if (!ptr) return false;
        return __atomic_compare_exchange_n(ptr, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    bool MemoryWriteExclusive32(uint32_t vaddr, uint32_t value, uint32_t expected) override {
        if (!arena_.CheckAccess(vaddr, 4, kPageRead | kPageWrite)) return false;
        auto* ptr = reinterpret_cast<uint32_t*>(arena_.HostPtr(vaddr));
        if (!ptr) return false;
        return __atomic_compare_exchange_n(ptr, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    bool MemoryWriteExclusive64(uint32_t vaddr, uint64_t value, uint64_t expected) override {
        if (!arena_.CheckAccess(vaddr, 8, kPageRead | kPageWrite)) return false;
        auto* ptr = reinterpret_cast<uint64_t*>(arena_.HostPtr(vaddr));
        if (!ptr) return false;
        return __atomic_compare_exchange_n(ptr, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }

    void InterpreterFallback(uint32_t pc, size_t) override {
        std::ostringstream oss;
        oss << "Dynarmic InterpreterFallback at PC=0x" << std::hex << pc;
        last_error_ = oss.str();
        jit_->HaltExecution();
    }

    void CallSVC(uint32_t swi) override {
        ctx_.r = jit_->Regs();
        ctx_.vfp = jit_->ExtRegs();
        ctx_.cpsr = jit_->Cpsr();
        ctx_.fpscr = jit_->Fpscr();
        if (svc_cb_) {
            svc_cb_(ctx_, swi);
        }
        jit_->Regs() = ctx_.r;
        jit_->ExtRegs() = ctx_.vfp;
        jit_->SetCpsr(ctx_.cpsr);
        jit_->SetFpscr(ctx_.fpscr);
        if (stop_requested_.load(std::memory_order_acquire)) {
            jit_->HaltExecution();
        }
    }

    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception ex) override {
        if (ex == Dynarmic::A32::Exception::PreloadData ||
            ex == Dynarmic::A32::Exception::PreloadDataWithIntentToWrite ||
            ex == Dynarmic::A32::Exception::PreloadInstruction ||
            ex == Dynarmic::A32::Exception::Yield ||
            ex == Dynarmic::A32::Exception::SendEvent ||
            ex == Dynarmic::A32::Exception::SendEventLocal) {
            return;
        }
        if (ex == Dynarmic::A32::Exception::UndefinedInstruction &&
            (jit_->Cpsr() & (1u << 5)) != 0) {
            // Windows-on-ARM32 kernel-emulated 16-bit Thumb UDF traps:
            //   0xdefa (udf #0xfa): __rdpmccntr64 / ReadCycleCounter64 -> R0:R1 = 64-bit cycle counter
            //   0xdefb (udf #0xfb): __fastfail(code in R0) -> fall through to fault handler
            //   0xdefe (udf #0xfe): __debugbreak() -> fall through to fault handler
            uint16_t insn = 0;
            if (arena_.Read(pc & ~1u, &insn, sizeof(insn)) == STATUS_SUCCESS) {
                if (insn == 0xDEFAu) {
                    static std::atomic<uint64_t> s_cycle_seq{0};
                    const auto now_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    const uint64_t cycles = now_ns + (++s_cycle_seq * 64ULL);
                    auto& regs = jit_->Regs();
                    regs[0] = static_cast<uint32_t>(cycles & 0xFFFFFFFFULL);
                    regs[1] = static_cast<uint32_t>(cycles >> 32);
                    // Dynarmic advances PC by current_instruction_size before ExceptionRaised;
                    // enforce (pc & ~1) + 2 and preserve Thumb state explicitly.
                    regs[15] = (pc & ~1u) + 2u;
                    jit_->SetCpsr(jit_->Cpsr() | (1u << 5));
                    return;
                }
            }
        }
        std::ostringstream oss;
        oss << "Dynarmic ExceptionRaised(" << static_cast<int>(ex)
            << ") at PC=0x" << std::hex << pc
            << " LR=0x" << jit_->Regs()[14]
            << " SP=0x" << jit_->Regs()[13]
            << " R0=0x" << jit_->Regs()[0]
            << " R1=0x" << jit_->Regs()[1]
            << " R2=0x" << jit_->Regs()[2]
            << " R3=0x" << jit_->Regs()[3];
        if (ex == Dynarmic::A32::Exception::UndefinedInstruction && jit_->Regs()[0] == 7) {
            // __fastfail diagnostics: dump code pointers and ASCII/UTF-16 strings from the stack.
            uint32_t sp = jit_->Regs()[13];
            for (uint32_t i = 0; i < 0x1800 / 4; ++i) {
                uint32_t w = 0;
                if (arena_.Read(sp + i * 4, &w, 4) != STATUS_SUCCESS) break;
                char s[48] = {};
                if (w > 0x10000 && arena_.Read(w, s, 40) == STATUS_SUCCESS) {
                    bool a = s[0] >= 0x20 && s[0] < 0x7f && s[1] >= 0x20 && s[1] < 0x7f && s[2] >= 0x20 && s[2] < 0x7f;
                    bool u = s[0] >= 0x20 && s[0] < 0x7f && s[1] == 0 && s[2] >= 0x20 && s[2] < 0x7f && s[3] == 0;
                    if (a || u) {
                        std::string t;
                        for (int k = 0; k < 40 && (a ? s[k] : (k % 2 == 0 ? s[k] : 'x')) && (a || k % 2 == 1 ? true : true); ++k) {
                            if (!a && (k % 2)) continue;
                            t += (s[k] >= 0x20 && s[k] < 0x7f) ? s[k] : '.';
                            if (!a && s[k + 1] != 0) { }
                        }
                        fprintf(stderr, "[FASTFAIL-STACK] sp+0x%x = 0x%x %s \"%s\"\n", i * 4, w, a ? "A" : "W", t.c_str());
                        continue;
                    }
                }
                if (w >= 0x2300000 && w < 0x2600000) fprintf(stderr, "[FASTFAIL-STACK] sp+0x%x = 0x%x\n", i * 4, w);
                else if (i < 64) fprintf(stderr, "[FASTFAIL-STACK] sp+0x%x = 0x%x\n", i * 4, w);
            }
        }
        last_error_ = oss.str();
        jit_->HaltExecution();
    }

    void AddTicks(uint64_t ticks) override {
        if (ticks >= ticks_remaining_) {
            ticks_remaining_ = 0;
            jit_->HaltExecution();
        } else {
            ticks_remaining_ -= ticks;
        }
    }

    uint64_t GetTicksRemaining() override { return ticks_remaining_; }

private:
    void RecordFault(const char* kind, uint32_t vaddr) {
        if (last_error_.empty()) {
            const auto& r = jit_->Regs();
            std::ostringstream oss;
            oss << "Memory fault (" << kind << ") at VA=0x" << std::hex << vaddr
                << " PC=0x" << r[15] << " LR=0x" << r[14]
                << " R0=0x" << r[0] << " R1=0x" << r[1]
                << " R2=0x" << r[2] << " R3=0x" << r[3];
            last_error_ = oss.str();
            jit_->HaltExecution();
        }
    }

    GuestArena& arena_;
    CpuContext ctx_{};
    SyscallCallback svc_cb_;
    Cp15ReadCallback cp15_cb_;
    std::unique_ptr<Dynarmic::A32::Jit> jit_;
    uint64_t ticks_remaining_ = 0;
    std::atomic<bool> stop_requested_{false};
    std::string last_error_;
};

#else

// Lightweight Thumb-2 / Thumb-1 bring-up CPU for hosts/CI without Dynarmic installed.
// Supports the core ARMNT instruction subset used in Phase 1 bring-up & unit tests.
class Thumb2BringupCpu final : public CpuBackend {
public:
    explicit Thumb2BringupCpu(GuestArena& arena) : arena_(arena) {}

    ExecutionTier Tier() const override { return ExecutionTier::Tier2InterpreterFallback; }
    CpuContext& Context() override { return ctx_; }
    const CpuContext& Context() const override { return ctx_; }
    void SetSyscallCallback(SyscallCallback cb) override { svc_cb_ = std::move(cb); }
    void SetCp15ReadCallback(Cp15ReadCallback cb) override { cp15_cb_ = std::move(cb); }
    void RequestStop() override { stop_requested_.store(true, std::memory_order_release); }
    std::string LastError() const override { return last_error_; }

    bool Run(uint64_t max_instructions) override {
        stop_requested_.store(false, std::memory_order_release);
        last_error_.clear();

        for (uint64_t step = 0; step < max_instructions && !stop_requested_.load(std::memory_order_acquire); ++step) {
            const uint32_t pc = ctx_.r[15] & ~1u;
            uint16_t hw1 = 0;
            NtStatus fault = STATUS_SUCCESS;
            if (!arena_.CheckAccess(pc, 2, kPageRead | kPageExec, &fault)) {
                last_error_ = "Instruction fetch fault at PC=0x" + Hex(pc);
                return false;
            }
            arena_.ReadValue(pc, hw1);

            if (IsThumb32(hw1)) {
                uint16_t hw2 = 0;
                if (!arena_.CheckAccess(pc + 2, 2, kPageRead | kPageExec, &fault)) {
                    last_error_ = "Instruction fetch fault (hw2) at PC=0x" + Hex(pc + 2);
                    return false;
                }
                arena_.ReadValue(pc + 2, hw2);
                if (!ExecThumb32(pc, hw1, hw2)) {
                    return false;
                }
            } else {
                if (!ExecThumb16(pc, hw1)) {
                    return false;
                }
            }
        }
        return true;
    }

private:
    static std::string Hex(uint32_t v) {
        std::ostringstream oss;
        oss << std::hex << v;
        return oss.str();
    }

    static bool IsThumb32(uint16_t hw1) {
        const uint16_t top = hw1 >> 11;
        return top == 0b11101 || top == 0b11110 || top == 0b11111;
    }

    void UpdateNz(uint32_t result) {
        ctx_.cpsr &= ~(0xCu << 28);
        if (result & 0x80000000u) ctx_.cpsr |= (1u << 31);
        if (result == 0)           ctx_.cpsr |= (1u << 30);
    }

    bool ExecThumb32(uint32_t pc, uint16_t hw1, uint16_t hw2) {
        // MOVW Rd, #imm16: 11110 i 100100 imm4 | 0 imm3 Rd imm8
        if ((hw1 & 0xFBF0u) == 0xF240u && (hw2 & 0x8000u) == 0) {
            const uint32_t i    = (hw1 >> 10) & 1u;
            const uint32_t imm4 = hw1 & 0xFu;
            const uint32_t imm3 = (hw2 >> 12) & 0x7u;
            const uint32_t rd   = (hw2 >> 8) & 0xFu;
            const uint32_t imm8 = hw2 & 0xFFu;
            const uint32_t imm  = (imm4 << 12) | (i << 11) | (imm3 << 8) | imm8;
            ctx_.r[rd] = imm;
            ctx_.r[15] = pc + 4;
            return true;
        }
        // MOVT Rd, #imm16: 11110 i 101100 imm4 | 0 imm3 Rd imm8
        if ((hw1 & 0xFBF0u) == 0xF2C0u && (hw2 & 0x8000u) == 0) {
            const uint32_t i    = (hw1 >> 10) & 1u;
            const uint32_t imm4 = hw1 & 0xFu;
            const uint32_t imm3 = (hw2 >> 12) & 0x7u;
            const uint32_t rd   = (hw2 >> 8) & 0xFu;
            const uint32_t imm8 = hw2 & 0xFFu;
            const uint32_t imm  = (imm4 << 12) | (i << 11) | (imm3 << 8) | imm8;
            ctx_.r[rd] = (ctx_.r[rd] & 0x0000FFFFu) | (imm << 16);
            ctx_.r[15] = pc + 4;
            return true;
        }
        // MRC p15, opc1, Rt, CRn, CRm, opc2: 11101110 opc1 1 CRn | Rt 1111 opc2 1 CRm
        if ((hw1 & 0xFF10u) == 0xEE10u && (hw2 & 0x0F10u) == 0x0F10u) {
            const uint32_t opc1 = (hw1 >> 5) & 0x7u;
            const uint32_t crn  = hw1 & 0xFu;
            const uint32_t rt   = (hw2 >> 12) & 0xFu;
            const uint32_t opc2 = (hw2 >> 5) & 0x7u;
            const uint32_t crm  = hw2 & 0xFu;
            uint32_t val = 0;
            if (cp15_cb_) {
                val = cp15_cb_(ctx_, crn, opc1, crm, opc2);
            } else if (crn == 13 && opc1 == 0 && crm == 0 && opc2 == 2) {
                val = ctx_.tpidrurw;
            }
            ctx_.r[rt] = val;
            ctx_.r[15] = pc + 4;
            return true;
        }
        // BL <label> (T1): 11110 S imm10 | 11 J1 1 J2 imm11
        if ((hw1 & 0xF800u) == 0xF000u && (hw2 & 0xD000u) == 0xD000u) {
            const uint32_t s     = (hw1 >> 10) & 1u;
            const uint32_t imm10 = hw1 & 0x3FFu;
            const uint32_t j1    = (hw2 >> 13) & 1u;
            const uint32_t j2    = (hw2 >> 11) & 1u;
            const uint32_t imm11 = hw2 & 0x7FFu;
            const uint32_t i1    = (~(j1 ^ s)) & 1u;
            const uint32_t i2    = (~(j2 ^ s)) & 1u;
            int32_t imm32 = static_cast<int32_t>((s << 24) | (i1 << 23) | (i2 << 22) | (imm10 << 12) | (imm11 << 1));
            if (s) imm32 |= static_cast<int32_t>(0xFE000000u);
            ctx_.r[14] = (pc + 4) | 1u;
            ctx_.r[15] = static_cast<uint32_t>(static_cast<int32_t>(pc + 4) + imm32);
            return true;
        }

        last_error_ = "Unsupported Thumb-32 opcode 0x" + Hex(hw1) + " 0x" + Hex(hw2) + " at PC=0x" + Hex(pc);
        return false;
    }

    bool ExecThumb16(uint32_t pc, uint16_t ins) {
        // NOP / hints
        if (ins == 0xBF00u) {
            ctx_.r[15] = pc + 2;
            return true;
        }
        // UDF #0xFA: __rdpmccntr64 / ReadCycleCounter64 (WoA32 kernel-emulated cycle counter)
        if (ins == 0xDEFAu) {
            static std::atomic<uint64_t> s_cycle_seq{0};
            const auto now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            const uint64_t cycles = now_ns + (++s_cycle_seq * 64ULL);
            ctx_.r[0] = static_cast<uint32_t>(cycles & 0xFFFFFFFFULL);
            ctx_.r[1] = static_cast<uint32_t>(cycles >> 32);
            ctx_.r[15] = pc + 2;
            return true;
        }
        // SVC #imm8: 1101 1111 imm8
        if ((ins & 0xFF00u) == 0xDF00u) {
            const uint32_t imm = ins & 0xFFu;
            ctx_.r[15] = pc + 2;
            if (svc_cb_) {
                svc_cb_(ctx_, imm);
            }
            return true;
        }
        // MOVS Rd, #imm8: 0010 0 Rd imm8
        if ((ins & 0xF800u) == 0x2000u) {
            const uint32_t rd = (ins >> 8) & 0x7u;
            ctx_.r[rd] = ins & 0xFFu;
            UpdateNz(ctx_.r[rd]);
            ctx_.r[15] = pc + 2;
            return true;
        }
        // ADDS Rd, #imm8: 0011 0 Rd imm8
        if ((ins & 0xF800u) == 0x3000u) {
            const uint32_t rd = (ins >> 8) & 0x7u;
            ctx_.r[rd] += (ins & 0xFFu);
            UpdateNz(ctx_.r[rd]);
            ctx_.r[15] = pc + 2;
            return true;
        }
        // SUBS Rd, #imm8: 0011 1 Rd imm8
        if ((ins & 0xF800u) == 0x3800u) {
            const uint32_t rd = (ins >> 8) & 0x7u;
            ctx_.r[rd] -= (ins & 0xFFu);
            UpdateNz(ctx_.r[rd]);
            ctx_.r[15] = pc + 2;
            return true;
        }
        // MOV Rd, Rm (high registers): 0100 0110 D Rm Rd
        if ((ins & 0xFF00u) == 0x4600u) {
            const uint32_t rd = ((ins >> 4) & 0x8u) | (ins & 0x7u);
            const uint32_t rm = (ins >> 3) & 0xFu;
            ctx_.r[rd] = (rm == 15) ? (pc + 4) : ctx_.r[rm];
            ctx_.r[15] = pc + 2;
            return true;
        }
        // BX Rm: 0100 0111 0 Rm 000
        if ((ins & 0xFF87u) == 0x4700u) {
            const uint32_t rm = (ins >> 3) & 0xFu;
            const uint32_t target = ctx_.r[rm];
            ctx_.SetThumb((target & 1u) != 0);
            ctx_.r[15] = target & ~1u;
            return true;
        }
        // BLX Rm: 0100 0111 1 Rm 000
        if ((ins & 0xFF87u) == 0x4780u) {
            const uint32_t rm = (ins >> 3) & 0xFu;
            const uint32_t target = ctx_.r[rm];
            ctx_.r[14] = (pc + 2) | 1u;
            ctx_.SetThumb((target & 1u) != 0);
            ctx_.r[15] = target & ~1u;
            return true;
        }
        // LDR Rt, [Rn, #imm5*4]: 0110 1 imm5 Rn Rt
        if ((ins & 0xF800u) == 0x6800u) {
            const uint32_t imm = ((ins >> 6) & 0x1Fu) * 4u;
            const uint32_t rn  = (ins >> 3) & 0x7u;
            const uint32_t rt  = ins & 0x7u;
            uint32_t val = 0;
            if (arena_.Read(ctx_.r[rn] + imm, &val, 4) != STATUS_SUCCESS) {
                last_error_ = "Data read fault at 0x" + Hex(ctx_.r[rn] + imm);
                return false;
            }
            ctx_.r[rt] = val;
            ctx_.r[15] = pc + 2;
            return true;
        }
        // STR Rt, [Rn, #imm5*4]: 0110 0 imm5 Rn Rt
        if ((ins & 0xF800u) == 0x6000u) {
            const uint32_t imm = ((ins >> 6) & 0x1Fu) * 4u;
            const uint32_t rn  = (ins >> 3) & 0x7u;
            const uint32_t rt  = ins & 0x7u;
            if (arena_.Write(ctx_.r[rn] + imm, &ctx_.r[rt], 4) != STATUS_SUCCESS) {
                last_error_ = "Data write fault at 0x" + Hex(ctx_.r[rn] + imm);
                return false;
            }
            ctx_.r[15] = pc + 2;
            return true;
        }
        // PUSH {regs, lr}: 1011 010 M reglist
        if ((ins & 0xFE00u) == 0xB400u) {
            const uint32_t m = (ins >> 8) & 1u;
            const uint32_t list = ins & 0xFFu;
            if (m) {
                ctx_.r[13] -= 4;
                arena_.WriteValue(ctx_.r[13], ctx_.r[14]);
            }
            for (int r = 7; r >= 0; --r) {
                if (list & (1u << r)) {
                    ctx_.r[13] -= 4;
                    arena_.WriteValue(ctx_.r[13], ctx_.r[r]);
                }
            }
            ctx_.r[15] = pc + 2;
            return true;
        }
        // POP {regs, pc}: 1011 110 P reglist
        if ((ins & 0xFE00u) == 0xBC00u) {
            const uint32_t p = (ins >> 8) & 1u;
            const uint32_t list = ins & 0xFFu;
            for (int r = 0; r <= 7; ++r) {
                if (list & (1u << r)) {
                    arena_.ReadValue(ctx_.r[13], ctx_.r[r]);
                    ctx_.r[13] += 4;
                }
            }
            if (p) {
                uint32_t ret = 0;
                arena_.ReadValue(ctx_.r[13], ret);
                ctx_.r[13] += 4;
                ctx_.SetThumb((ret & 1u) != 0);
                ctx_.r[15] = ret & ~1u;
            } else {
                ctx_.r[15] = pc + 2;
            }
            return true;
        }
        // CMP Rn, Rm: 0100 0010 10 Rm Rn
        if ((ins & 0xFFC0u) == 0x4280u) {
            const uint32_t rn = ins & 0x7u;
            const uint32_t rm = (ins >> 3) & 0x7u;
            UpdateNz(ctx_.r[rn] - ctx_.r[rm]);
            ctx_.r[15] = pc + 2;
            return true;
        }
        // B.cond (simple BNE/BEQ): 1101 cond imm8
        if ((ins & 0xF000u) == 0xD000u && (ins & 0x0F00u) != 0x0F00u) {
            const uint32_t cond = (ins >> 8) & 0xFu;
            const int32_t imm = static_cast<int8_t>(ins & 0xFFu) * 2;
            const bool z = (ctx_.cpsr & (1u << 30)) != 0;
            bool take = false;
            if (cond == 0x0) take = z;       // BEQ
            else if (cond == 0x1) take = !z; // BNE
            ctx_.r[15] = take ? static_cast<uint32_t>(static_cast<int32_t>(pc + 4) + imm) : (pc + 2);
            return true;
        }
        // Unconditional B: 1110 0 imm11
        if ((ins & 0xF800u) == 0xE000u) {
            int32_t imm = static_cast<int32_t>(ins & 0x7FFu);
            if (imm & 0x400) imm |= ~0x7FF;
            ctx_.r[15] = static_cast<uint32_t>(static_cast<int32_t>(pc + 4) + imm * 2);
            return true;
        }

        last_error_ = "Unsupported Thumb-16 opcode 0x" + Hex(ins) + " at PC=0x" + Hex(pc);
        return false;
    }

    GuestArena& arena_;
    CpuContext ctx_{};
    SyscallCallback svc_cb_;
    Cp15ReadCallback cp15_cb_;
    std::atomic<bool> stop_requested_{false};
    std::string last_error_;
};

#endif // FFUBOX_ENABLE_DYNARMIC

std::unique_ptr<CpuBackend> CreateCpuBackend(GuestArena& arena,
                                             bool enable_fastmem,
                                             uint32_t processor_id) {
#ifdef FFUBOX_ENABLE_DYNARMIC
    Logger::Instance().Log(LogTag::CPU_JIT,
        std::string("Creating Tier 2 Dynarmic ARM32->ARM64 CPU backend (fastmem=") +
        (enable_fastmem ? "on" : "off") + ", cpu=" + std::to_string(processor_id) + ")");
    return std::make_unique<DynarmicCpuBackend>(arena, enable_fastmem, processor_id);
#else
    (void)enable_fastmem;
    (void)processor_id;
    Logger::Instance().Log(LogTag::CPU_JIT, "Creating Thumb2BringupCpu fallback backend (Dynarmic disabled)");
    return std::make_unique<Thumb2BringupCpu>(arena);
#endif
}

} // namespace ffubox
