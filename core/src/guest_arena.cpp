#include "ffubox/guest_arena.h"
#include "ffubox/logger.h"

#include <algorithm>
#include <cstring>
#include <sstream>
#include <sys/mman.h>
#include <unistd.h>

namespace ffubox {

namespace {

inline uint32_t AlignDown(uint32_t v, uint32_t align) {
    return v & ~(align - 1u);
}

inline uint32_t AlignUp(uint32_t v, uint32_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

inline uint64_t AlignDown64(uint64_t v, uint64_t align) {
    return v & ~(align - 1ULL);
}

inline uint64_t AlignUp64(uint64_t v, uint64_t align) {
    return (v + align - 1ULL) & ~(align - 1ULL);
}

} // namespace

GuestArena::~GuestArena() {
    Shutdown();
}

bool GuestArena::Initialize(uint64_t arena_size) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (base_ != nullptr) {
        return true;
    }

    const long ps = sysconf(_SC_PAGESIZE);
    host_page_size_ = ps > 0 ? static_cast<size_t>(ps) : 4096u;
    if (arena_size == 0 || (arena_size & kGuestPageMask) != 0) {
        arena_size = kFullGuestArenaSize;
    }

    void* ptr = mmap(nullptr, static_cast<size_t>(arena_size), PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ptr == MAP_FAILED) {
        // Fallback: try 2GB if the host denies a 4GB reservation
        const uint64_t fallback_size = 0x80000000ULL;
        if (arena_size > fallback_size) {
            ptr = mmap(nullptr, static_cast<size_t>(fallback_size), PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (ptr != MAP_FAILED) {
                arena_size = fallback_size;
            }
        }
    }
    if (ptr == MAP_FAILED) {
        Logger::Instance().Log(LogTag::CPU_JIT, "GuestArena: mmap PROT_NONE failed");
        return false;
    }

    base_ = static_cast<uint8_t*>(ptr);
    arena_size_ = arena_size;
    guest_pages_.assign(static_cast<size_t>(arena_size_ >> kGuestPageShift), kPageNone);

    std::ostringstream oss;
    oss << "GuestArena initialized: size=0x" << std::hex << arena_size_
        << " host_page_size=" << std::dec << host_page_size_
        << " guest_pages=" << guest_pages_.size();
    Logger::Instance().Log(LogTag::CPU_JIT, oss.str());
    return true;
}

void GuestArena::Shutdown() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (base_ != nullptr) {
        munmap(base_, static_cast<size_t>(arena_size_));
        base_ = nullptr;
    }
    arena_size_ = 0;
    guest_pages_.clear();
}

bool GuestArena::ApplyHostProtectLocked(GuestAddr guest_start, GuestAddr guest_end) {
    if (base_ == nullptr || guest_start >= guest_end) {
        return true;
    }
    const uint64_t hps = static_cast<uint64_t>(host_page_size_);
    const uint64_t host_start = AlignDown64(guest_start, hps);
    const uint64_t host_end = std::min<uint64_t>(AlignUp64(guest_end, hps), arena_size_);

    for (uint64_t hp = host_start; hp < host_end; hp += hps) {
        // Compute the union of permissions across all 4KB guest pages inside this host page.
        // Note: on 16KB host pages, guest-level read/write/exec/guard isolation is enforced
        // by CheckAccess() and Dynarmic slow-path checks while host memory remains mapped RW.
        int host_prot = PROT_NONE;
        const size_t first_gp = static_cast<size_t>(hp >> kGuestPageShift);
        const size_t end_gp = std::min(guest_pages_.size(),
                                       static_cast<size_t>((hp + hps) >> kGuestPageShift));
        for (size_t gp = first_gp; gp < end_gp; ++gp) {
            const uint16_t flags = guest_pages_[gp];
            if ((flags & kPageCommitted) == 0) {
                continue;
            }
            if ((flags & kPageRead) != 0)  host_prot |= PROT_READ;
            if ((flags & kPageWrite) != 0) host_prot |= PROT_WRITE;
            // On macOS / strict W^X Android devices, keep guest code pages RW on the host
            // when running under Tier 2 Dynarmic/interpreter (guest X is enforced in software).
            // Never trigger W^X rejection for guest data/code pages inside the arena.
        }
        // Ensure committed pages remain host-accessible for fastmem/loader access;
        // software table holds exact 4KB guest R/W/X/Guard bits.
        if (mprotect(base_ + hp, static_cast<size_t>(hps), host_prot) != 0) {
            return false;
        }
    }
    return true;
}

NtStatus GuestArena::Reserve(GuestAddr& addr_in_out, uint32_t size) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!base_ || size == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    const uint32_t aligned_size = AlignUp(size, kNtAllocGranularity);
    if (addr_in_out == 0) {
        // Simple top-down/linear free range search starting at 0x00100000
        for (uint64_t candidate = 0x00100000ULL;
             candidate + aligned_size <= std::min<uint64_t>(arena_size_, 0x7F000000ULL);
             candidate += kNtAllocGranularity) {
            const size_t start_gp = static_cast<size_t>(candidate >> kGuestPageShift);
            const size_t end_gp = static_cast<size_t>((candidate + aligned_size) >> kGuestPageShift);
            bool free = true;
            for (size_t gp = start_gp; gp < end_gp; ++gp) {
                if ((guest_pages_[gp] & kPageReserved) != 0) {
                    free = false;
                    break;
                }
            }
            if (free) {
                for (size_t gp = start_gp; gp < end_gp; ++gp) {
                    guest_pages_[gp] |= kPageReserved;
                }
                addr_in_out = static_cast<GuestAddr>(candidate);
                return STATUS_SUCCESS;
            }
        }
        return STATUS_NO_MEMORY;
    }

    const uint32_t start = AlignDown(addr_in_out, kNtAllocGranularity);
    const uint64_t end = AlignUp64(static_cast<uint64_t>(addr_in_out) + size, kNtAllocGranularity);
    if (end > arena_size_) {
        return STATUS_INVALID_PARAMETER;
    }
    for (size_t gp = start >> kGuestPageShift; gp < static_cast<size_t>(end >> kGuestPageShift); ++gp) {
        guest_pages_[gp] |= kPageReserved;
    }
    addr_in_out = start;
    return STATUS_SUCCESS;
}

NtStatus GuestArena::Commit(GuestAddr addr, uint32_t size, PageFlags prot) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!base_ || size == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    const uint32_t start = AlignDown(addr, kGuestPageSize);
    const uint64_t end = AlignUp64(static_cast<uint64_t>(addr) + size, kGuestPageSize);
    if (end > arena_size_) {
        return STATUS_INVALID_PARAMETER;
    }
    const size_t start_gp = start >> kGuestPageShift;
    const size_t end_gp = static_cast<size_t>(end >> kGuestPageShift);
    for (size_t gp = start_gp; gp < end_gp; ++gp) {
        guest_pages_[gp] = static_cast<uint16_t>(kPageReserved | kPageCommitted | prot);
    }
    if (!ApplyHostProtectLocked(start, static_cast<GuestAddr>(end))) {
        return STATUS_NO_MEMORY;
    }
    return STATUS_SUCCESS;
}

NtStatus GuestArena::ReserveAndCommit(GuestAddr addr, uint32_t size, PageFlags prot) {
    if (addr == 0) {
        NtStatus st = Reserve(addr, size);
        if (st != STATUS_SUCCESS) return st;
        return Commit(addr, size, prot);
    }
    // Commit marks reserved + committed at 4KB granularity without clobbering adjacent pages
    return Commit(addr, size, prot);
}

NtStatus GuestArena::Protect(GuestAddr addr, uint32_t size, PageFlags new_prot, PageFlags* old_prot_out) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!base_ || size == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    const uint32_t start = AlignDown(addr, kGuestPageSize);
    const uint64_t end = AlignUp64(static_cast<uint64_t>(addr) + size, kGuestPageSize);
    if (end > arena_size_) {
        return STATUS_INVALID_PARAMETER;
    }
    const size_t start_gp = start >> kGuestPageShift;
    const size_t end_gp = static_cast<size_t>(end >> kGuestPageShift);
    if (old_prot_out != nullptr) {
        *old_prot_out = static_cast<PageFlags>(guest_pages_[start_gp] & ~(kPageReserved | kPageCommitted));
    }
    for (size_t gp = start_gp; gp < end_gp; ++gp) {
        if ((guest_pages_[gp] & kPageCommitted) == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        guest_pages_[gp] = static_cast<uint16_t>(kPageReserved | kPageCommitted | new_prot);
    }
    if (!ApplyHostProtectLocked(start, static_cast<GuestAddr>(end))) {
        return STATUS_ACCESS_VIOLATION;
    }
    return STATUS_SUCCESS;
}

NtStatus GuestArena::Decommit(GuestAddr addr, uint32_t size) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!base_ || size == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    const uint32_t start = AlignDown(addr, kGuestPageSize);
    const uint64_t end = AlignUp64(static_cast<uint64_t>(addr) + size, kGuestPageSize);
    if (end > arena_size_) {
        return STATUS_INVALID_PARAMETER;
    }
    for (size_t gp = start >> kGuestPageShift; gp < static_cast<size_t>(end >> kGuestPageShift); ++gp) {
        guest_pages_[gp] = static_cast<uint16_t>(guest_pages_[gp] & kPageReserved);
    }
    ApplyHostProtectLocked(start, static_cast<GuestAddr>(end));
    return STATUS_SUCCESS;
}

NtStatus GuestArena::Release(GuestAddr addr, uint32_t size) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!base_) {
        return STATUS_INVALID_PARAMETER;
    }
    if (size == 0) {
        const uint32_t start = AlignDown(addr, kNtAllocGranularity);
        if (start >= arena_size_) {
            return STATUS_INVALID_PARAMETER;
        }
        const size_t start_gp = start >> kGuestPageShift;
        if ((guest_pages_[start_gp] & kPageReserved) == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        size_t end_gp = start_gp;
        while (end_gp < guest_pages_.size() && (guest_pages_[end_gp] & kPageReserved) != 0) {
            guest_pages_[end_gp] = kPageNone;
            ++end_gp;
        }
        ApplyHostProtectLocked(start, static_cast<GuestAddr>(end_gp << kGuestPageShift));
        return STATUS_SUCCESS;
    }
    const uint32_t start = AlignDown(addr, kGuestPageSize);
    const uint64_t end = AlignUp64(static_cast<uint64_t>(addr) + size, kGuestPageSize);
    if (end > arena_size_) {
        return STATUS_INVALID_PARAMETER;
    }
    for (size_t gp = start >> kGuestPageShift; gp < static_cast<size_t>(end >> kGuestPageShift); ++gp) {
        guest_pages_[gp] = kPageNone;
    }
    ApplyHostProtectLocked(start, static_cast<GuestAddr>(end));
    return STATUS_SUCCESS;
}

PageFlags GuestArena::GetPageFlags(GuestAddr addr) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!base_ || static_cast<uint64_t>(addr) >= arena_size_) {
        return kPageNone;
    }
    return static_cast<PageFlags>(guest_pages_[PageIndex(addr)]);
}

bool GuestArena::CheckAccessLocked(GuestAddr addr, uint32_t size, PageFlags required, NtStatus* fault_status) const {
    if (!base_ || size == 0) {
        if (fault_status) *fault_status = STATUS_ACCESS_VIOLATION;
        return false;
    }
    const uint64_t end = static_cast<uint64_t>(addr) + size;
    if (end > arena_size_) {
        if (fault_status) *fault_status = STATUS_ACCESS_VIOLATION;
        return false;
    }
    const size_t start_gp = addr >> kGuestPageShift;
    const size_t end_gp = static_cast<size_t>((end - 1) >> kGuestPageShift);
    for (size_t gp = start_gp; gp <= end_gp; ++gp) {
        const uint16_t flags = guest_pages_[gp];
        if ((flags & kPageCommitted) == 0) {
            if (fault_status) *fault_status = STATUS_ACCESS_VIOLATION;
            return false;
        }
        if ((flags & kPageGuard) != 0) {
            if (fault_status) *fault_status = STATUS_GUARD_PAGE_VIOLATION;
            return false;
        }
        if ((flags & required) != required) {
            if (fault_status) *fault_status = STATUS_ACCESS_VIOLATION;
            return false;
        }
    }
    if (fault_status) *fault_status = STATUS_SUCCESS;
    return true;
}

bool GuestArena::CheckAccess(GuestAddr addr, uint32_t size, PageFlags required, NtStatus* fault_status) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return CheckAccessLocked(addr, size, required, fault_status);
}

NtStatus GuestArena::Read(GuestAddr addr, void* dst, uint32_t size) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    NtStatus fault = STATUS_SUCCESS;
    if (!CheckAccessLocked(addr, size, kPageRead, &fault)) {
        return fault;
    }
    std::memcpy(dst, base_ + addr, size);
    return STATUS_SUCCESS;
}

NtStatus GuestArena::Write(GuestAddr addr, const void* src, uint32_t size) {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    NtStatus fault = STATUS_SUCCESS;
    if (!CheckAccessLocked(addr, size, kPageWrite, &fault)) {
        return fault;
    }
    std::memcpy(base_ + addr, src, size);
    return STATUS_SUCCESS;
}

NtStatus GuestArena::WriteDirect(GuestAddr addr, const void* src, uint32_t size) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!base_ || size == 0 || static_cast<uint64_t>(addr) + size > arena_size_) {
        return STATUS_ACCESS_VIOLATION;
    }
    const uint64_t hps = static_cast<uint64_t>(host_page_size_);
    const uint64_t host_start = AlignDown64(addr, hps);
    const uint64_t host_end = std::min<uint64_t>(AlignUp64(static_cast<uint64_t>(addr) + size, hps), arena_size_);
    if (mprotect(base_ + host_start, static_cast<size_t>(host_end - host_start), PROT_READ | PROT_WRITE) != 0) {
        return STATUS_ACCESS_VIOLATION;
    }
    std::memcpy(base_ + addr, src, size);
    ApplyHostProtectLocked(addr, addr + size);
    return STATUS_SUCCESS;
}

uint8_t* GuestArena::HostPtr(GuestAddr addr) const {
    if (!base_ || static_cast<uint64_t>(addr) >= arena_size_) {
        return nullptr;
    }
    return base_ + addr;
}

std::string GuestArena::ReadCString(GuestAddr addr, size_t max_len) const {
    std::string out;
    out.reserve(64);
    for (size_t i = 0; i < max_len; ++i) {
        char c = 0;
        if (!ReadValue(addr + static_cast<uint32_t>(i), c) || c == '\0') {
            break;
        }
        out.push_back(c);
    }
    return out;
}

} // namespace ffubox
