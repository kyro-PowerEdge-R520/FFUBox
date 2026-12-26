#pragma once

#include "ffubox/guest_arena.h"
#include "ffubox/types.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ffubox {

struct CpuContext;

// Marshaling context bridging ARM32 AAPCS-VFP <-> ARM64 host C++
class ThunkCallContext {
public:
    ThunkCallContext(CpuContext& cpu, GuestArena& arena) : cpu_(cpu), arena_(arena) {}

    uint32_t ReadArgU32(uint32_t index) const;
    uint64_t ReadArgU64(uint32_t start_reg_index) const;
    GuestAddr ReadArgGuestPtr(uint32_t index) const;
    uint8_t* ReadArgHostPtr(uint32_t index, uint32_t min_bytes = 1) const;
    float ReadArgF32(uint32_t s_reg_index) const;
    double ReadArgF64(uint32_t d_reg_index) const;

    void SetReturnU32(uint32_t value);
    void SetReturnU64(uint64_t value);
    void SetReturnF32(float value);
    void SetReturnF64(double value);

    CpuContext& Cpu() { return cpu_; }
    GuestArena& Arena() { return arena_; }

private:
    CpuContext& cpu_;
    GuestArena& arena_;
};

using ThunkFn = std::function<void(ThunkCallContext&)>;

// Pluggable per-DLL native ARM64 HLE thunk registry (Tier 3 fast-path).
// Emits Thumb-2 trampolines into kThunkStubRegionBase:
//   MOVW R12, #thunk_id
//   SVC  #0xFE
//   BX   LR
class ThunkRegistry {
public:
    ThunkRegistry() = default;

    void Initialize(GuestArena& arena);

    void RegisterThunk(const std::string& dll_name,
                       const std::string& symbol_name,
                       ThunkFn handler);

    uint32_t RegisterThunkAndGetId(const std::string& dll_name,
                                   const std::string& symbol_name,
                                   ThunkFn handler);

    void EnableDll(const std::string& dll_name);
    void DisableDll(const std::string& dll_name);
    bool IsDllEnabled(const std::string& dll_name) const;

    // Parses e.g. "--native-thunk=d3d11,dxgi,mfplat" or "d3d11,dxgi"
    void ParseToggleList(const std::string& spec);

    // Allocates/returns Thumb entry address (addr | 1) if dll is enabled & symbol registered; else 0.
    GuestAddr GetOrCreateStub(const std::string& dll_name, const std::string& symbol_name);

    bool Dispatch(uint32_t thunk_id, CpuContext& cpu, GuestArena& arena);
    std::string LookupName(uint32_t thunk_id) const;

private:
    struct Entry {
        uint32_t id = 0;
        std::string dll;
        std::string symbol;
        ThunkFn fn;
        GuestAddr stub_addr = 0; // Even address; callers receive stub_addr | 1
    };

    static std::string Normalize(const std::string& name);
    bool EmitStub(Entry& entry);

    mutable std::mutex mutex_;
    GuestArena* arena_ = nullptr;
    GuestAddr next_stub_addr_ = kThunkStubRegionBase;
    std::unordered_set<std::string> enabled_dlls_;
    std::unordered_map<std::string, uint32_t> key_to_id_;
    std::vector<Entry> entries_;
};

} // namespace ffubox
