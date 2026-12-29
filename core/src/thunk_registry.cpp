#include "ffubox/thunk_registry.h"
#include "ffubox/cpu_backend.h"
#include "ffubox/logger.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>

namespace ffubox {

uint32_t ThunkCallContext::ReadArgU32(uint32_t index) const {
    if (index < 4) {
        return cpu_.r[index];
    }
    uint32_t val = 0;
    const GuestAddr stack_addr = cpu_.Sp() + (index - 4) * 4u;
    arena_.ReadValue(stack_addr, val);
    return val;
}

uint64_t ThunkCallContext::ReadArgU64(uint32_t start_reg_index) const {
    const uint32_t lo = ReadArgU32(start_reg_index);
    const uint32_t hi = ReadArgU32(start_reg_index + 1);
    return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
}

GuestAddr ThunkCallContext::ReadArgGuestPtr(uint32_t index) const {
    return ReadArgU32(index);
}

uint8_t* ThunkCallContext::ReadArgHostPtr(uint32_t index, uint32_t min_bytes) const {
    const GuestAddr ga = ReadArgGuestPtr(index);
    if (ga == 0) {
        return nullptr;
    }
    if (!arena_.CheckAccess(ga, min_bytes, kPageRead)) {
        return nullptr;
    }
    return arena_.HostPtr(ga);
}

float ThunkCallContext::ReadArgF32(uint32_t s_reg_index) const {
    float f = 0.0f;
    if (s_reg_index < cpu_.vfp.size()) {
        std::memcpy(&f, &cpu_.vfp[s_reg_index], sizeof(f));
    }
    return f;
}

double ThunkCallContext::ReadArgF64(uint32_t d_reg_index) const {
    double d = 0.0;
    const uint32_t s = d_reg_index * 2u;
    if (s + 1 < cpu_.vfp.size()) {
        const uint64_t bits = static_cast<uint64_t>(cpu_.vfp[s]) |
                              (static_cast<uint64_t>(cpu_.vfp[s + 1]) << 32);
        std::memcpy(&d, &bits, sizeof(d));
    }
    return d;
}

void ThunkCallContext::SetReturnU32(uint32_t value) {
    cpu_.r[0] = value;
}

void ThunkCallContext::SetReturnU64(uint64_t value) {
    cpu_.r[0] = static_cast<uint32_t>(value & 0xFFFFFFFFu);
    cpu_.r[1] = static_cast<uint32_t>(value >> 32);
}

void ThunkCallContext::SetReturnF32(float value) {
    std::memcpy(&cpu_.vfp[0], &value, sizeof(value));
}

void ThunkCallContext::SetReturnF64(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    cpu_.vfp[0] = static_cast<uint32_t>(bits & 0xFFFFFFFFu);
    cpu_.vfp[1] = static_cast<uint32_t>(bits >> 32);
}

std::string ThunkRegistry::Normalize(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

void ThunkRegistry::Initialize(GuestArena& arena) {
    std::lock_guard<std::mutex> lock(mutex_);
    arena_ = &arena;
    next_stub_addr_ = kThunkStubRegionBase;
    arena_->ReserveAndCommit(kThunkStubRegionBase, kGuestPageSize * 16, kPageRead | kPageExec);
}

void ThunkRegistry::RegisterThunk(const std::string& dll_name,
                                  const std::string& symbol_name,
                                  ThunkFn handler) {
    (void)RegisterThunkAndGetId(dll_name, symbol_name, std::move(handler));
}

uint32_t ThunkRegistry::RegisterThunkAndGetId(const std::string& dll_name,
                                              const std::string& symbol_name,
                                              ThunkFn handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string norm_dll = Normalize(dll_name);
    const std::string key = norm_dll + "!" + Normalize(symbol_name);
    auto it = key_to_id_.find(key);
    if (it != key_to_id_.end()) {
        entries_[it->second].fn = std::move(handler);
        return it->second;
    }
    Entry entry;
    entry.id = static_cast<uint32_t>(entries_.size());
    entry.dll = norm_dll;
    entry.symbol = symbol_name;
    entry.fn = std::move(handler);
    const uint32_t id = entry.id;
    entries_.push_back(std::move(entry));
    key_to_id_[key] = id;
    return id;
}

void ThunkRegistry::EnableDll(const std::string& dll_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm = Normalize(dll_name);
    if (norm.size() < 4 || norm.substr(norm.size() - 4) != ".dll") {
        norm += ".dll";
    }
    enabled_dlls_.insert(norm);
}

void ThunkRegistry::DisableDll(const std::string& dll_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm = Normalize(dll_name);
    if (norm.size() < 4 || norm.substr(norm.size() - 4) != ".dll") {
        norm += ".dll";
    }
    enabled_dlls_.erase(norm);
}

bool ThunkRegistry::IsDllEnabled(const std::string& dll_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm = Normalize(dll_name);
    if (norm.size() < 4 || norm.substr(norm.size() - 4) != ".dll") {
        norm += ".dll";
    }
    return enabled_dlls_.count(norm) != 0;
}

void ThunkRegistry::ParseToggleList(const std::string& spec) {
    std::string list = spec;
    const std::string prefix = "--native-thunk=";
    if (list.rfind(prefix, 0) == 0) {
        list = list.substr(prefix.size());
    }
    std::istringstream iss(list);
    std::string token;
    while (std::getline(iss, token, ',')) {
        token.erase(std::remove_if(token.begin(), token.end(),
                                   [](unsigned char c) { return std::isspace(c); }),
                    token.end());
        if (!token.empty()) {
            EnableDll(token);
        }
    }
}

bool ThunkRegistry::EmitStub(Entry& entry) {
    if (!arena_) {
        return false;
    }
    // 8-byte stub (aligned to 4 bytes):
    //   MOVW R12, #thunk_id (4 bytes)
    //   SVC  #0xFE          (2 bytes)
    //   BX   LR             (2 bytes)
    constexpr uint32_t kStubSize = 8u;
    if (next_stub_addr_ + kStubSize > kThunkStubRegionBase + kThunkStubRegionSize) {
        return false;
    }
    const GuestAddr addr = next_stub_addr_;
    next_stub_addr_ += kStubSize;

    // Ensure backing page is committed if we cross 64KB
    if ((arena_->GetPageFlags(addr) & kPageCommitted) == 0) {
        arena_->Commit(addr, kGuestPageSize, kPageRead | kPageExec);
    }

    uint16_t hw[4]{};
    thumb2::EncodeMovw(12, static_cast<uint16_t>(entry.id & 0xFFFFu), hw[0], hw[1]);
    hw[2] = thumb2::EncodeSvc(kSvcHleThunk);
    hw[3] = thumb2::kBxLr;

    if (arena_->WriteDirect(addr, hw, sizeof(hw)) != STATUS_SUCCESS) {
        return false;
    }
    entry.stub_addr = addr;
    return true;
}

GuestAddr ThunkRegistry::GetOrCreateStub(const std::string& dll_name, const std::string& symbol_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm_dll = Normalize(dll_name);
    if (enabled_dlls_.count(norm_dll) == 0) {
        return 0;
    }
    const std::string key = norm_dll + "!" + Normalize(symbol_name);
    auto it = key_to_id_.find(key);
    if (it == key_to_id_.end()) {
        return 0;
    }
    Entry& entry = entries_[it->second];
    if (entry.stub_addr == 0) {
        if (!EmitStub(entry)) {
            return 0;
        }
#ifndef __ANDROID__
        std::ostringstream oss;
        oss << "Bound native HLE thunk " << entry.dll << "!" << entry.symbol
            << " -> stub=0x" << std::hex << entry.stub_addr << " id=" << std::dec << entry.id;
        Logger::Instance().Log(LogTag::THUNK, oss.str());
#endif
    }
    return entry.stub_addr | 1u; // Thumb interworking bit set
}

bool ThunkRegistry::Dispatch(uint32_t thunk_id, CpuContext& cpu, GuestArena& arena) {
    ThunkFn fn;
    std::string name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (thunk_id >= entries_.size()) {
            return false;
        }
        fn = entries_[thunk_id].fn;
        name = entries_[thunk_id].dll + "!" + entries_[thunk_id].symbol;
    }
    if (!fn) {
        return false;
    }
#ifndef __ANDROID__
    Logger::Instance().Log(LogTag::THUNK, "Dispatch HLE " + name);
#endif
    ThunkCallContext call_ctx(cpu, arena);
    fn(call_ctx);
    return true;
}

std::string ThunkRegistry::LookupName(uint32_t thunk_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (thunk_id >= entries_.size()) {
        return "<invalid-thunk>";
    }
    return entries_[thunk_id].dll + "!" + entries_[thunk_id].symbol;
}

} // namespace ffubox
