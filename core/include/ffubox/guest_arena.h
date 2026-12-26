#pragma once

#include "ffubox/types.h"

#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <string>
#include <vector>

namespace ffubox {

// Manages a contiguous 4GB guest virtual address arena (or graceful fallback)
// with 64KB NT MEM_RESERVE granularity and 4KB guest commit/protect/guard tracking,
// completely decoupled from the Android host page size (4KB or 16KB).
class GuestArena {
public:
    GuestArena() = default;
    ~GuestArena();

    GuestArena(const GuestArena&) = delete;
    GuestArena& operator=(const GuestArena&) = delete;

    bool Initialize(uint64_t arena_size = kFullGuestArenaSize);
    void Shutdown();

    bool IsInitialized() const { return base_ != nullptr; }
    uint8_t* BasePtr() const { return base_; }
    uint64_t ArenaSize() const { return arena_size_; }
    size_t HostPageSize() const { return host_page_size_; }

    // NT-style virtual memory operations
    NtStatus Reserve(GuestAddr& addr_in_out, uint32_t size);
    NtStatus Commit(GuestAddr addr, uint32_t size, PageFlags prot);
    NtStatus ReserveAndCommit(GuestAddr addr, uint32_t size, PageFlags prot);
    NtStatus Protect(GuestAddr addr, uint32_t size, PageFlags new_prot, PageFlags* old_prot_out = nullptr);
    NtStatus Decommit(GuestAddr addr, uint32_t size);
    NtStatus Release(GuestAddr addr, uint32_t size);

    PageFlags GetPageFlags(GuestAddr addr) const;

    // Software-checked accessors (enforce 4KB permissions & guard pages even on 16KB host)
    bool CheckAccess(GuestAddr addr, uint32_t size, PageFlags required, NtStatus* fault_status = nullptr) const;
    NtStatus Read(GuestAddr addr, void* dst, uint32_t size) const;
    NtStatus Write(GuestAddr addr, const void* src, uint32_t size);
    NtStatus WriteDirect(GuestAddr addr, const void* src, uint32_t size); // Kernel bypass for loading

    template <typename T>
    bool ReadValue(GuestAddr addr, T& out) const {
        return Read(addr, &out, sizeof(T)) == STATUS_SUCCESS;
    }

    template <typename T>
    bool WriteValue(GuestAddr addr, const T& value) {
        return Write(addr, &value, sizeof(T)) == STATUS_SUCCESS;
    }

    // Fastmem pointer helper (caller must ensure range is committed)
    uint8_t* HostPtr(GuestAddr addr) const;
    std::string ReadCString(GuestAddr addr, size_t max_len = 512) const;

private:
    bool ApplyHostProtectLocked(GuestAddr guest_start, GuestAddr guest_end);
    bool CheckAccessLocked(GuestAddr addr, uint32_t size, PageFlags required, NtStatus* fault_status) const;
    size_t PageIndex(GuestAddr addr) const { return addr >> kGuestPageShift; }

    mutable std::shared_mutex mutex_;
    uint8_t* base_ = nullptr;
    uint64_t arena_size_ = 0;
    size_t host_page_size_ = 4096;
    std::vector<uint16_t> guest_pages_; // 1 entry per 4KB guest page
};

} // namespace ffubox
