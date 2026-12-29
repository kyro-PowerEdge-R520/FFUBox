#include "ffubox/nt32/nt_kernel.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/pe_armnt.h"
#include "ffubox/nt32/teb_kuser.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <atomic>
#include <map>
#include <mutex>
#include <random>
#include <sys/stat.h>
#include <thread>
#include <sstream>

namespace ffubox::nt32 {

namespace {

constexpr NtStatus STATUS_TIMEOUT               = 0x00000102u;
constexpr NtStatus STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034u;
constexpr NtStatus STATUS_BUFFER_TOO_SMALL      = 0xC0000023u;
constexpr NtStatus STATUS_END_OF_FILE           = 0xC0000011u;
constexpr NtStatus STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047u;
constexpr NtStatus STATUS_MUTANT_NOT_OWNED      = 0xC0000046u;
constexpr NtStatus STATUS_NO_TOKEN              = 0xC000007Cu;

constexpr uint32_t kCurrentThreadPseudoHandle  = 0xFFFFFFFEu;

thread_local void* tls_current_guest_thread = nullptr;

// Converts a Windows NT timeout (PLARGE_INTEGER in 100ns units) to a steady_clock deadline.
bool ComputeWaitDeadline(GuestArena& arena,
                         GuestAddr timeout_ptr,
                         bool& out_infinite,
                         bool& out_immediate,
                         std::chrono::steady_clock::time_point& out_deadline) {
    out_infinite = false;
    out_immediate = false;
    if (timeout_ptr == 0) {
        out_infinite = true;
        return true;
    }
    int64_t val = 0;
    if (!arena.ReadValue(timeout_ptr, val)) {
        return false;
    }
    if (val == 0) {
        out_immediate = true;
        return true;
    }
    if (val < 0) {
        const uint64_t ticks = static_cast<uint64_t>(-(val + 1)) + 1ULL;
        const uint64_t ns = (ticks > UINT64_MAX / 100ULL) ? UINT64_MAX : ticks * 100ULL;
        const uint64_t clamped_ns = std::min<uint64_t>(ns, 24ULL * 3600ULL * 1000000000ULL);
        out_deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(clamped_ns);
        return true;
    }
    // Positive value: absolute FILETIME (100ns since 1601-01-01 UTC)
    constexpr int64_t kEpochDiffTicks = 116444736000000000LL;
    const auto now_sys = std::chrono::system_clock::now();
    const int64_t now_ticks =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now_sys.time_since_epoch()).count() / 100 +
        kEpochDiffTicks;
    if (val <= now_ticks) {
        out_immediate = true;
        return true;
    }
    const uint64_t delta_ticks = static_cast<uint64_t>(val - now_ticks);
    const uint64_t delta_ns = std::min<uint64_t>(
        (delta_ticks > UINT64_MAX / 100ULL) ? UINT64_MAX : delta_ticks * 100ULL,
        24ULL * 3600ULL * 1000000000ULL);
    out_deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(delta_ns);
    return true;
}

constexpr uint32_t MEM_COMMIT  = 0x00001000u;
constexpr uint32_t MEM_RESERVE = 0x00002000u;
constexpr uint32_t MEM_RELEASE = 0x00008000u;

constexpr uint32_t PAGE_NOACCESS          = 0x01u;
constexpr uint32_t PAGE_READONLY          = 0x02u;
constexpr uint32_t PAGE_READWRITE         = 0x04u;
constexpr uint32_t PAGE_WRITECOPY         = 0x08u;
constexpr uint32_t PAGE_EXECUTE           = 0x10u;
constexpr uint32_t PAGE_EXECUTE_READ      = 0x20u;
constexpr uint32_t PAGE_EXECUTE_READWRITE = 0x40u;
constexpr uint32_t PAGE_EXECUTE_WRITECOPY = 0x80u;
constexpr uint32_t PAGE_GUARD             = 0x100u;

PageFlags WinProtectToPageFlags(uint32_t protect) {
    PageFlags flags = kPageNone;
    const uint32_t base = protect & 0xFFu;
    switch (base) {
        case PAGE_NOACCESS:          flags = kPageNone; break;
        case PAGE_READONLY:          flags = kPageRead; break;
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:         flags = kPageRead | kPageWrite; break;
        case PAGE_EXECUTE:           flags = kPageExec; break;
        case PAGE_EXECUTE_READ:      flags = kPageRead | kPageExec; break;
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY: flags = kPageRead | kPageWrite | kPageExec; break;
        default:                     flags = kPageRead | kPageWrite; break;
    }
    if (protect & PAGE_GUARD) {
        flags = flags | kPageGuard;
    }
    return flags;
}

uint32_t PageFlagsToWinProtect(PageFlags flags) {
    uint32_t base = PAGE_NOACCESS;
    const bool r = (flags & kPageRead) != 0;
    const bool w = (flags & kPageWrite) != 0;
    const bool x = (flags & kPageExec) != 0;
    if (x && w)      base = PAGE_EXECUTE_READWRITE;
    else if (x && r) base = PAGE_EXECUTE_READ;
    else if (x)      base = PAGE_EXECUTE;
    else if (w)      base = PAGE_READWRITE;
    else if (r)      base = PAGE_READONLY;
    if (flags & kPageGuard) base |= PAGE_GUARD;
    return base;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string WideToAscii(const std::u16string& ws) {
    std::string out;
    out.reserve(ws.size());
    for (char16_t ch : ws) {
        if (ch == 0) {
            out += "\\0";
        } else {
            out.push_back(ch < 128 ? static_cast<char>(ch) : '?');
        }
    }
    return out;
}

void WriteUtf16String(GuestArena& arena, GuestAddr addr, const std::string& ascii) {
    std::vector<uint16_t> buf(ascii.size() + 1, 0);
    for (size_t i = 0; i < ascii.size(); ++i) {
        buf[i] = static_cast<uint8_t>(ascii[i]);
    }
    arena.WriteDirect(addr, buf.data(), static_cast<uint32_t>(buf.size() * 2));
}

} // namespace

Nt32Kernel::Nt32Kernel(GuestArena& arena, ThunkRegistry& thunks, PeLoader& loader)
    : arena_(arena), thunks_(thunks), loader_(loader) {}

Nt32Kernel::~Nt32Kernel() {
    StopAndJoinAllThreads();
}

uint32_t Nt32Kernel::CurrentTid() const {
    if (auto* t = static_cast<GuestThread*>(tls_current_guest_thread)) {
        return t->tid;
    }
    return tid_;
}

CpuBackend* Nt32Kernel::CurrentCpu() const {
    if (auto* t = static_cast<GuestThread*>(tls_current_guest_thread)) {
        return t->cpu.get();
    }
    return cpu_.get();
}

std::string Nt32Kernel::SymbolizeAddress(GuestAddr addr) const {
    const std::string from_loader = loader_.SymbolizeAddress(addr);
    if (!from_loader.empty() && from_loader.rfind("0x", 0) != 0) {
        return from_loader;
    }
    const GuestAddr clean = addr & ~1u;
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (const auto& img : mapped_images_) {
        if (clean >= img.base && clean < img.base + img.size) {
            std::ostringstream oss;
            oss << img.name << "+0x" << std::hex << (clean - img.base);
            return oss.str();
        }
    }
    return from_loader;
}

std::string Nt32Kernel::LastUnimplLine() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_unimpl_line_;
}

std::string Nt32Kernel::LastHardErrorSummary() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_hard_error_summary_;
}

SyscallDiagnosticSummary Nt32Kernel::GetDiagnostics() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    SyscallDiagnosticSummary s;
    s.unimpl_nt_syscalls = unimpl_nt_list_;
    s.win32k_syscalls = win32k_list_;
    s.missing_files = missing_files_;
    s.debug_strings = debug_strings_;
    s.threads_created = threads_created_;
    s.total_syscalls = total_syscalls_;
    return s;
}

void Nt32Kernel::ResetDiagnostics() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    unimpl_nt_list_.clear();
    unimpl_nt_index_.clear();
    win32k_list_.clear();
    win32k_index_.clear();
    missing_files_.clear();
    missing_files_seen_.clear();
    debug_strings_.clear();
    threads_created_ = 0;
    total_syscalls_ = 0;
    last_unimpl_line_.clear();
}

std::vector<Nt32Kernel::MappedImageInfo> Nt32Kernel::MappedImages() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return mapped_images_;
}

void Nt32Kernel::RecordMissingFile(const std::string& nt_path) {
    if (nt_path.empty()) return;
    std::lock_guard<std::mutex> lock(state_mutex_);
    const std::string key = ToLower(nt_path);
    if (missing_files_seen_.emplace(key, true).second) {
        missing_files_.push_back(nt_path);
    }
}

void Nt32Kernel::RecordDebugString(const std::string& raw) {
    std::string msg = raw;
    const size_t nul = msg.find('\0');
    if (nul != std::string::npos) {
        msg.resize(nul);
    }
    while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n')) {
        msg.pop_back();
    }
    if (msg.empty()) return;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        debug_strings_.push_back(msg);
    }
    Logger::Instance().Log(LogTag::SYSCALL, "[OutputDebugString] " + msg);
    if (debug_string_cb_) {
        debug_string_cb_(msg);
    }
}

void Nt32Kernel::RequestStopAll() {
    terminated_.store(true, std::memory_order_release);
    if (cpu_) {
        cpu_->RequestStop();
    }
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        for (auto& wt : worker_threads_) {
            if (wt->cpu) {
                wt->cpu->RequestStop();
            }
            wt->suspend_cv.notify_all();
        }
        for (auto& kv : worker_factories_) {
            if (kv.second) {
                kv.second->cv.notify_all();
            }
        }
    }
    wait_cv_.notify_all();
}

NtStatus Nt32Kernel::SpawnGuestThread(GuestAddr start_routine,
                                      GuestAddr argument,
                                      uint32_t create_flags,
                                      uint32_t stack_reserve,
                                      uint32_t stack_max,
                                      uint32_t* out_handle,
                                      GuestArena& arena) {
    if (start_routine == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (terminated_.load(std::memory_order_acquire)) {
        return STATUS_UNSUCCESSFUL;
    }

    const uint32_t new_tid = next_tid_.fetch_add(4u);
    const uint32_t cpu_idx = next_cpu_index_.fetch_add(1u);
    const GuestAddr teb_va = next_worker_teb_.fetch_add(0x2000u);
    if (teb_va + 0x2000u > kSharedSectionBase) {
        return STATUS_NO_MEMORY;
    }
    if (arena.ReserveAndCommit(teb_va, 0x2000u, kPageRead | kPageWrite) != STATUS_SUCCESS) {
        return STATUS_NO_MEMORY;
    }

    uint32_t stack_sz = std::max<uint32_t>(std::max(stack_reserve, stack_max), 0x100000u);
    stack_sz = (stack_sz + (kNtAllocGranularity - 1u)) & ~(kNtAllocGranularity - 1u);
    GuestAddr stack_bottom = 0;
    if (arena.Reserve(stack_bottom, stack_sz) != STATUS_SUCCESS) {
        return STATUS_NO_MEMORY;
    }
    if (arena.Commit(stack_bottom, stack_sz, kPageRead | kPageWrite) != STATUS_SUCCESS) {
        arena.Release(stack_bottom, 0);
        return STATUS_NO_MEMORY;
    }
    arena.Protect(stack_bottom, kGuestPageSize, kPageRead | kPageWrite | kPageGuard);
    const GuestAddr stack_top = stack_bottom + stack_sz;

    Teb32 teb{};
    teb.NtTib.ExceptionList = 0xFFFFFFFFu;
    teb.NtTib.StackBase = stack_top;
    teb.NtTib.StackLimit = stack_bottom + kGuestPageSize;
    teb.NtTib.Self = teb_va;
    teb.ClientIdUniqueProcess = pid_;
    teb.ClientIdUniqueThread = new_tid;
    teb.ProcessEnvironmentBlock = kPebBase;
    arena.WriteDirect(teb_va, &teb, sizeof(teb));

    auto hobj = std::make_shared<KernelHandleObject>();
    hobj->kind = KernelHandleObject::Kind::Thread;
    hobj->thread_id = new_tid;
    hobj->path_or_key = "Thread_" + std::to_string(new_tid);

    auto gt = std::make_shared<GuestThread>();
    gt->tid = new_tid;
    gt->cpu_index = cpu_idx;
    gt->teb_addr = teb_va;
    gt->stack_base = stack_top;
    gt->stack_limit = stack_bottom;
    gt->handle_obj = hobj;
    gt->suspend_count = (create_flags & 0x1u) ? 1 : 0; // CREATE_SUSPENDED
    gt->cpu = CreateCpuBackend(arena_, enable_fastmem_, cpu_idx);
    gt->cpu->Context().tpidrurw = teb_va;
    gt->cpu->SetSyscallCallback([this](CpuContext& c, uint32_t imm) {
        HandleSvc(c, imm);
    });
    gt->cpu->SetCp15ReadCallback([](CpuContext& c, uint32_t crn, uint32_t opc1, uint32_t crm, uint32_t opc2) -> uint32_t {
        if (crn == 13 && opc1 == 0 && crm == 0 && opc2 == 2) {
            return c.tpidrurw;
        }
        return 0;
    });

    const GuestAddr ctx_va = (stack_top - 0x400u) & ~0xFu;
    ArmntContext32 gctx{};
    gctx.ContextFlags = 0x00200007u;
    gctx.R0 = argument;
    gctx.Sp = ctx_va - 0x40u;
    gctx.Lr = 0;
    gctx.Pc = start_routine | 1u;
    gctx.Cpsr = 0x00000030u;
    arena.WriteDirect(ctx_va, &gctx, sizeof(gctx));

    uint32_t h = 0;
    if (out_handle != nullptr) {
        h = AllocHandlePtr(hobj);
        *out_handle = h;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        threads_created_ += 1;
    }
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        worker_threads_.push_back(gt);
    }

    std::ostringstream oss;
    oss << "NtCreateThreadEx(tid=" << new_tid << ", start=0x" << std::hex << start_routine
        << " (" << SymbolizeAddress(start_routine) << ")"
        << ", arg=0x" << argument << ", flags=0x" << create_flags
        << ", teb=0x" << teb_va << ") -> handle=0x" << h;
    Logger::Instance().Log(LogTag::SYSCALL, oss.str());

    const GuestAddr ldr_entry = ldr_init_va_;
    const GuestAddr ntdll_b = ntdll_base_;
    gt->host_thread = std::thread([this, gt, ctx_va, start_routine, argument, ldr_entry, ntdll_b]() {
        tls_current_guest_thread = gt.get();
        {
            std::unique_lock<std::mutex> slock(gt->suspend_mutex);
            while (gt->suspend_count > 0 && !terminated_.load(std::memory_order_acquire) &&
                   !gt->exited.load(std::memory_order_acquire)) {
                gt->suspend_cv.wait_for(slock, std::chrono::milliseconds(20));
            }
        }
        if (!terminated_.load(std::memory_order_acquire) && !gt->exited.load(std::memory_order_acquire)) {
            auto& c = gt->cpu->Context();
            c.r.fill(0);
            c.tpidrurw = gt->teb_addr;
            c.SetThumb(true);
            c.SetLr(0);
            c.SetSp(ctx_va - 0x40u);
            if (ldr_entry != 0 && ntdll_b != 0) {
                c.r[0] = ctx_va;
                c.r[1] = ntdll_b;
                c.SetPc(ldr_entry & ~1u);
            } else {
                c.r[0] = argument;
                c.SetPc(start_routine & ~1u);
            }
            gt->cpu->Run(2000000000ULL);
            if (!gt->cpu->LastError().empty()) {
                Logger::Instance().Log(LogTag::CPU_JIT,
                    "Worker thread tid=" + std::to_string(gt->tid) +
                    " fault: " + gt->cpu->LastError());
            } else if (!terminated_.load(std::memory_order_acquire) &&
                       !gt->exited.load(std::memory_order_acquire)) {
                Logger::Instance().Log(LogTag::CPU_JIT,
                    "Worker thread tid=" + std::to_string(gt->tid) +
                    " stopped (instruction budget or halt) at PC=" +
                    SymbolizeAddress(gt->cpu->Context().Pc()));
            }
        }
        gt->exited.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> wlock(wait_mutex_);
            gt->handle_obj->thread_exited = true;
            gt->handle_obj->thread_exit_code = gt->exit_code.load(std::memory_order_acquire);
            gt->handle_obj->signaled = true;
        }
        wait_cv_.notify_all();
        tls_current_guest_thread = nullptr;
    });

    return STATUS_SUCCESS;
}

void Nt32Kernel::StopAndJoinAllThreads() {
    RequestStopAll();
    std::vector<std::shared_ptr<GuestThread>> to_join;
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        to_join.swap(worker_threads_);
    }
    for (auto& wt : to_join) {
        if (wt->host_thread.joinable()) {
            if (wt->host_thread.get_id() != std::this_thread::get_id()) {
                wt->host_thread.join();
            } else {
                wt->host_thread.detach();
            }
        }
    }
}

uint32_t Nt32Kernel::AllocHandle(KernelHandleObject obj) {
    return AllocHandlePtr(std::make_shared<KernelHandleObject>(std::move(obj)));
}

uint32_t Nt32Kernel::CreateSyntheticEvent(bool manual_reset, bool initial_state) {
    KernelHandleObject ev;
    ev.kind = KernelHandleObject::Kind::Event;
    ev.manual_reset = manual_reset;
    ev.signaled = initial_state;
    return AllocHandle(std::move(ev));
}

uint32_t Nt32Kernel::DuplicateSyntheticHandle(uint32_t handle) {
    auto obj = LookupHandle(handle);
    if (!obj) return 0;
    return AllocHandlePtr(std::move(obj));
}

bool Nt32Kernel::SignalSyntheticEvent(uint32_t handle) {
    auto obj = LookupHandle(handle);
    if (!obj) return false;
    {
        std::lock_guard<std::mutex> lock(wait_mutex_);
        if (obj->kind == KernelHandleObject::Kind::Event) {
            obj->signaled = true;
        } else if (obj->kind == KernelHandleObject::Kind::Semaphore) {
            if (obj->sem_count < obj->sem_max) {
                ++obj->sem_count;
            }
        } else {
            return false;
        }
    }
    wait_cv_.notify_all();
    return true;
}

bool Nt32Kernel::TryConsumeSignaledEvent(uint32_t handle) {
    auto obj = LookupHandle(handle);
    if (!obj) return false;
    std::lock_guard<std::mutex> lock(wait_mutex_);
    if (obj->kind == KernelHandleObject::Kind::Event) {
        if (!obj->signaled) return false;
        if (!obj->manual_reset) {
            obj->signaled = false;
        }
        return true;
    }
    if (obj->kind == KernelHandleObject::Kind::Semaphore) {
        if (obj->sem_count <= 0) return false;
        --obj->sem_count;
        return true;
    }
    return false;
}

int64_t Nt32Kernel::QueryQpcTicks() const {
    static const auto t0 = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count();
    return static_cast<int64_t>(ns / 100); // 10 MHz
}

uint32_t Nt32Kernel::AllocHandlePtr(std::shared_ptr<KernelHandleObject> obj) {
    std::lock_guard<std::mutex> lock(handles_mutex_);
    const uint32_t h = next_handle_;
    next_handle_ += 4u;
    handles_[h] = std::move(obj);
    return h;
}

std::shared_ptr<KernelHandleObject> Nt32Kernel::LookupHandle(uint32_t handle) const {
    std::lock_guard<std::mutex> lock(handles_mutex_);
    auto it = handles_.find(handle);
    return it != handles_.end() ? it->second : nullptr;
}

bool Nt32Kernel::IsWaitObjectSignaledLocked(const KernelHandleObject& obj, uint32_t tid) const {
    switch (obj.kind) {
        case KernelHandleObject::Kind::Event:
            return obj.signaled;
        case KernelHandleObject::Kind::Mutant:
            return obj.owner_tid == 0 || obj.owner_tid == tid;
        case KernelHandleObject::Kind::Semaphore:
            return obj.sem_count > 0;
        case KernelHandleObject::Kind::Thread:
            return obj.thread_exited;
        default:
            return true;
    }
}

void Nt32Kernel::AcquireWaitObjectLocked(KernelHandleObject& obj, uint32_t tid) {
    switch (obj.kind) {
        case KernelHandleObject::Kind::Event:
            if (!obj.manual_reset) {
                obj.signaled = false;
            }
            break;
        case KernelHandleObject::Kind::Mutant:
            if (obj.owner_tid == tid) {
                obj.recursion_count += 1;
            } else {
                obj.owner_tid = tid;
                obj.recursion_count = 1;
                obj.signaled = false;
            }
            break;
        case KernelHandleObject::Kind::Semaphore:
            if (obj.sem_count > 0) {
                obj.sem_count -= 1;
                obj.signaled = (obj.sem_count > 0);
            }
            break;
        default:
            break;
    }
}

NtStatus Nt32Kernel::WaitForHandles(const std::vector<std::shared_ptr<KernelHandleObject>>& objs,
                                    bool wait_all,
                                    GuestAddr timeout_ptr) {
    if (objs.empty() || objs.size() > 64) {
        return STATUS_INVALID_PARAMETER;
    }
    bool infinite = false;
    bool immediate = false;
    std::chrono::steady_clock::time_point deadline{};
    if (!ComputeWaitDeadline(arena_, timeout_ptr, infinite, immediate, deadline)) {
        return STATUS_ACCESS_VIOLATION;
    }
    const uint32_t tid = CurrentTid();
    std::unique_lock<std::mutex> lock(wait_mutex_);
    for (;;) {
        if (wait_all) {
            bool all_ready = true;
            for (const auto& obj : objs) {
                if (!IsWaitObjectSignaledLocked(*obj, tid)) {
                    all_ready = false;
                    break;
                }
            }
            if (all_ready) {
                for (const auto& obj : objs) {
                    AcquireWaitObjectLocked(*obj, tid);
                }
                return STATUS_SUCCESS;
            }
        } else {
            for (size_t i = 0; i < objs.size(); ++i) {
                if (IsWaitObjectSignaledLocked(*objs[i], tid)) {
                    AcquireWaitObjectLocked(*objs[i], tid);
                    return static_cast<NtStatus>(i); // WAIT_OBJECT_0 + i
                }
            }
        }

        if (immediate || terminated_.load(std::memory_order_acquire)) {
            return STATUS_TIMEOUT;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!infinite && now >= deadline) {
            return STATUS_TIMEOUT;
        }
        const auto slice = infinite
                               ? std::chrono::milliseconds(20)
                               : std::min<std::chrono::steady_clock::duration>(
                                     std::chrono::milliseconds(20), deadline - now);
        wait_cv_.wait_for(lock, slice);
    }
}

uint32_t Nt32Kernel::ReadSyscallArg(const CpuContext& ctx, uint32_t index) const {
    if (index < 4) {
        return ctx.r[index];
    }
    uint32_t val = 0;
    arena_.ReadValue(ctx.Sp() + (index - 4) * 4u, val);
    return val;
}

std::string Nt32Kernel::ReadUnicodeString(GuestAddr ustr_va) const {
    if (ustr_va == 0) return {};
    UnicodeString32 u{};
    if (arena_.Read(ustr_va, &u, sizeof(u)) != STATUS_SUCCESS || u.Buffer == 0 || u.Length == 0) {
        return {};
    }
    const uint32_t chars = std::min<uint32_t>(u.Length / 2u, 512u);
    std::u16string ws(chars, 0);
    if (arena_.Read(u.Buffer, ws.data(), chars * 2u) != STATUS_SUCCESS) {
        return {};
    }
    return WideToAscii(ws);
}

std::string Nt32Kernel::ReadObjectAttributesName(GuestAddr obj_attr_va) const {
    if (obj_attr_va == 0) return {};
    // OBJECT_ATTRIBUTES32: Length(+0), RootDirectory(+4), ObjectName(+8)
    GuestAddr name_ptr = 0;
    if (!arena_.ReadValue(obj_attr_va + 8, name_ptr) || name_ptr == 0) {
        return {};
    }
    return ReadUnicodeString(name_ptr);
}

bool Nt32Kernel::ParseRegistryNtPath(const std::string& nt_path,
                                     std::string& out_hive,
                                     std::string& out_subkey) const {
    const std::string lc = ToLower(nt_path);
    const std::string sys_prefix = "\\registry\\machine\\system";
    const std::string sw_prefix  = "\\registry\\machine\\software";
    if (lc.rfind(sys_prefix, 0) == 0) {
        out_hive = "SYSTEM";
        out_subkey = nt_path.size() > sys_prefix.size() ? nt_path.substr(sys_prefix.size() + 1) : "";
        return true;
    }
    if (lc.rfind(sw_prefix, 0) == 0) {
        out_hive = "SOFTWARE";
        out_subkey = nt_path.size() > sw_prefix.size() ? nt_path.substr(sw_prefix.size() + 1) : "";
        return true;
    }
    return false;
}

bool Nt32Kernel::Initialize(const std::string& profile_name,
                            uint32_t os_major,
                            uint32_t os_minor,
                            uint32_t os_build,
                            bool enable_fastmem) {
    profile_name_ = profile_name;
    enable_fastmem_ = enable_fastmem;
    terminated_.store(false, std::memory_order_release);

    // 1. Pre-create console handles (stdin=0x10, stdout=0x14, stderr=0x18, console=0x1C)
    auto make_console_handle = [](KernelHandleObject::Kind kind, const char* name) {
        auto obj = std::make_shared<KernelHandleObject>();
        obj->kind = kind;
        obj->path_or_key = name;
        return obj;
    };
    {
        std::lock_guard<std::mutex> lock(handles_mutex_);
        handles_[0x10u] = make_console_handle(KernelHandleObject::Kind::ConsoleStdin, "stdin");
        handles_[0x14u] = make_console_handle(KernelHandleObject::Kind::ConsoleStdout, "stdout");
        handles_[0x18u] = make_console_handle(KernelHandleObject::Kind::ConsoleStderr, "stderr");
        handles_[0x1Cu] = make_console_handle(KernelHandleObject::Kind::ConsoleStdout, "\\Device\\ConDrv\\Connect");
    }

    // 2. Map & populate KUSER_SHARED_DATA at 0x7FFE0000 (read-only to guest)
    arena_.ReserveAndCommit(kKuserSharedDataBase, kGuestPageSize, kPageRead);
    KuserSharedData32 kuser{};
    kuser.TickCountMultiplier = 0x0FA00000u;
    kuser.ImageNumberLow = 0x01C4u;  // IMAGE_FILE_MACHINE_ARMNT
    kuser.ImageNumberHigh = 0x01C4u;
    const char* sys_root = "C:\\Windows";
    for (size_t i = 0; sys_root[i]; ++i) kuser.NtSystemRoot[i] = static_cast<uint16_t>(sys_root[i]);
    kuser.NtBuildNumber = os_build;
    kuser.NtProductType = 1; // NtProductWinNt
    kuser.ProductTypeIsValid = 1;
    kuser.NativeProcessorArchitecture = 5; // PROCESSOR_ARCHITECTURE_ARM
    kuser.NtMajorVersion = os_major;
    kuser.NtMinorVersion = os_minor;
    kuser.NumberOfPhysicalPages = 0x00080000u; // 2GB
    kuser.QpcFrequency = 10000000ULL;
    kuser.ActiveConsoleId = 1;
    arena_.WriteDirect(kKuserSharedDataBase, &kuser, sizeof(kuser));

    // 3. Map & populate RTL_USER_PROCESS_PARAMETERS at 0x7FFDC000
    // Place all strings at >= +0x800 so we never overlap Windows 10's full 0x2B0-byte struct.
    arena_.ReserveAndCommit(kProcessParamsBase, kGuestPageSize, kPageRead | kPageWrite);
    std::vector<uint8_t> pp_zero(kGuestPageSize, 0);
    arena_.WriteDirect(kProcessParamsBase, pp_zero.data(), kGuestPageSize);
    RtlUserProcessParameters32 pp{};
    pp.MaximumLength = kGuestPageSize;
    // Include all trailing string buffers (+0x800..+0xFFF) in Length so ntdll copies
    // the full block when normalizing/relocating RTL_USER_PROCESS_PARAMETERS onto the heap.
    pp.Length = kGuestPageSize;
    pp.Flags = 1; // RTL_USER_PROC_PARAMS_NORMALIZED
    pp.ConsoleHandle = 0; // Let ConDllInitialize skip when ImageSubsystem==2 (GUI)
    pp.StandardInput = 0x10u;
    pp.StandardOutput = 0x14u;
    pp.StandardError = 0x18u;
    const std::string img_path = "C:\\Windows\\System32\\cmd.exe";
    const GuestAddr img_str_va = kProcessParamsBase + 0x800u;
    WriteUtf16String(arena_, img_str_va, img_path);
    pp.ImagePathName.Length = static_cast<uint16_t>(img_path.size() * 2);
    pp.ImagePathName.MaximumLength = static_cast<uint16_t>((img_path.size() + 1) * 2);
    pp.ImagePathName.Buffer = img_str_va;
    pp.CommandLine = pp.ImagePathName;
    const std::string cur_dir = "C:\\Windows\\System32\\";
    const GuestAddr dir_str_va = kProcessParamsBase + 0x900u;
    WriteUtf16String(arena_, dir_str_va, cur_dir);
    pp.CurrentDirectoryDosPath.Length = static_cast<uint16_t>(cur_dir.size() * 2);
    pp.CurrentDirectoryDosPath.MaximumLength = static_cast<uint16_t>((cur_dir.size() + 1) * 2);
    pp.CurrentDirectoryDosPath.Buffer = dir_str_va;
    const std::string dll_path = "C:\\Windows\\System32";
    const GuestAddr dll_str_va = kProcessParamsBase + 0xA00u;
    WriteUtf16String(arena_, dll_str_va, dll_path);
    pp.DllPath.Length = static_cast<uint16_t>(dll_path.size() * 2);
    pp.DllPath.MaximumLength = static_cast<uint16_t>((dll_path.size() + 1) * 2);
    pp.DllPath.Buffer = dll_str_va;
    // Populate a dedicated 4KB W10M environment block (double-NUL-terminated UTF-16LE)
    // so RtlExpandEnvironmentStrings / SHGetKnownFolderPath resolve standard W10M vars
    // (ProgramData, LOCALAPPDATA, USERPROFILE, SystemDrive, windir, OSDataRoot, etc.)
    // without hitting STATUS_VARIABLE_NOT_FOUND on worker threads.
    arena_.ReserveAndCommit(kProcessEnvBase, kGuestPageSize, kPageRead | kPageWrite);
    std::vector<uint8_t> env_zero(kGuestPageSize, 0);
    arena_.WriteDirect(kProcessEnvBase, env_zero.data(), kGuestPageSize);
    static const char* const kEnvVars[] = {
        "ALLUSERSPROFILE=C:\\Data\\ProgramData",
        "APPDATA=C:\\Data\\Users\\DefApps\\AppData\\Roaming",
        "CommonProgramFiles=C:\\Programs\\CommonFiles",
        "ComSpec=C:\\Windows\\System32\\cmd.exe",
        "LOCALAPPDATA=C:\\Data\\Users\\DefApps\\AppData\\Local",
        "OSDataRoot=C:\\Data",
        "Path=C:\\Windows\\System32;C:\\Windows",
        "PATHEXT=.COM;.EXE;.BAT;.CMD",
        "PROCESSOR_ARCHITECTURE=ARM",
        "ProgramData=C:\\Data\\ProgramData",
        "ProgramFiles=C:\\Programs",
        "PUBLIC=C:\\Data\\Users\\Public",
        "SystemDrive=C:",
        "SystemRoot=C:\\Windows",
        "TEMP=C:\\Data\\Users\\DefApps\\AppData\\Local\\Temp",
        "TMP=C:\\Data\\Users\\DefApps\\AppData\\Local\\Temp",
        "USERPROFILE=C:\\Data\\Users\\DefApps",
        "windir=C:\\Windows",
    };
    std::vector<uint16_t> env_wchars;
    for (const char* kv : kEnvVars) {
        for (const char* p = kv; *p; ++p) {
            env_wchars.push_back(static_cast<uint16_t>(static_cast<unsigned char>(*p)));
        }
        env_wchars.push_back(0);
    }
    env_wchars.push_back(0); // double-NUL terminator
    const uint32_t env_bytes = static_cast<uint32_t>(env_wchars.size() * sizeof(uint16_t));
    arena_.WriteDirect(kProcessEnvBase, env_wchars.data(), env_bytes);
    pp.Environment = kProcessEnvBase;
    arena_.WriteDirect(kProcessParamsBase, &pp, sizeof(pp));
    // Win10 RTL_USER_PROCESS_PARAMETERS.EnvironmentSize (+0x290)
    arena_.WriteValue<uint32_t>(kProcessParamsBase + 0x290u, env_bytes);

    // 4. Map NLS codepage/case tables at 0x7FFA0000 (prefer real C_1252.NLS/C_437.NLS/l_intl.nls)
    auto load_host_file = [](const std::string& path) -> std::vector<uint8_t> {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f.is_open()) return {};
        const auto sz = f.tellg();
        if (sz <= 0) return {};
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        f.seekg(0, std::ios::beg);
        f.read(reinterpret_cast<char*>(buf.data()), sz);
        return buf;
    };

    constexpr uint32_t kNlsSlotSize = 0x20000u; // 128KB per table (C_1252/C_437 are ~66KB each)
    const GuestAddr ansi_cp = kNlsTablesBase;
    const GuestAddr oem_cp  = kNlsTablesBase + kNlsSlotSize;
    const GuestAddr uni_ct  = kNlsTablesBase + kNlsSlotSize * 2u;
    std::vector<uint8_t> real_1252, real_437, real_lintl;
    if (!rootfs_dir_.empty()) {
        auto load_nls = [&](const char* rel_name) -> std::vector<uint8_t> {
            const std::string resolved = ResolveRootfsRelPath(rel_name);
            if (!resolved.empty()) return load_host_file(resolved);
            return load_host_file((std::filesystem::path(rootfs_dir_) / rel_name).string());
        };
        real_1252  = load_nls("Windows/System32/C_1252.NLS");
        real_437   = load_nls("Windows/System32/C_437.NLS");
        real_lintl = load_nls("Windows/System32/l_intl.nls");
    }
    if (!real_1252.empty() && !real_437.empty() && !real_lintl.empty()) {
        arena_.ReserveAndCommit(kNlsTablesBase, kNlsSlotSize * 3u, kPageRead);
        arena_.WriteDirect(ansi_cp, real_1252.data(), static_cast<uint32_t>(real_1252.size()));
        arena_.WriteDirect(oem_cp, real_437.data(), static_cast<uint32_t>(real_437.size()));
        arena_.WriteDirect(uni_ct, real_lintl.data(), static_cast<uint32_t>(real_lintl.size()));
        const std::string loc_path = ResolveRootfsRelPath("Windows/System32/locale.nls");
        const auto real_locale = !loc_path.empty()
                                     ? load_host_file(loc_path)
                                     : load_host_file((std::filesystem::path(rootfs_dir_) / "Windows/System32/locale.nls").string());
        if (!real_locale.empty()) {
            const uint32_t loc_sz = static_cast<uint32_t>((real_locale.size() + kGuestPageMask) & ~kGuestPageMask);
            arena_.ReserveAndCommit(kLocaleNlsBase, loc_sz, kPageRead);
            arena_.WriteDirect(kLocaleNlsBase, real_locale.data(), static_cast<uint32_t>(real_locale.size()));
        }
        Logger::Instance().Log(LogTag::LOADER, "Mapped real C_1252.NLS, C_437.NLS, l_intl.nls, locale.nls");
    } else {
        arena_.ReserveAndCommit(kNlsTablesBase, kNlsSlotSize * 3u, kPageRead);
        auto write_identity_nls = [&](GuestAddr base, uint16_t codepage) {
            std::vector<uint16_t> words(0x200, 0);
            words[0] = 0x000D;
            words[1] = codepage;
            words[2] = 0x0001;
            words[3] = 0x003F;
            words[4] = 0x003F;
            words[13] = 0x0103;
            for (uint16_t c = 0; c < 256; ++c) words[14 + c] = c;
            arena_.WriteDirect(base, words.data(), static_cast<uint32_t>(words.size() * 2));
        };
        write_identity_nls(ansi_cp, 1252);
        write_identity_nls(oem_cp, 437);
        const uint16_t uni_hdr[2] = {0x0001, 0x0000};
        arena_.WriteDirect(uni_ct, uni_hdr, sizeof(uni_hdr));
    }

    // 4b. Pre-map \Windows\SharedSection (BASE_STATIC_SERVER_DATA)
    arena_.ReserveAndCommit(kSharedSectionBase, 0x110000u, kPageRead | kPageWrite);
    // Server DLL pointer table at +0x1000 and +0x100000 pointing to BASE_STATIC_SERVER_DATA at +0x0000
    const uint32_t srv_table[8] = {
        kSharedSectionBase, kSharedSectionBase, kSharedSectionBase, kSharedSectionBase,
        kSharedSectionBase, kSharedSectionBase, kSharedSectionBase, kSharedSectionBase,
    };
    arena_.WriteDirect(kSharedSectionBase + 0x1000u, srv_table, sizeof(srv_table));
    arena_.WriteDirect(kSharedSectionBase + 0x100000u, srv_table, sizeof(srv_table));
    auto write_shared_ustr = [&](size_t off, size_t str_off, const char* s) {
        const uint16_t len = static_cast<uint16_t>(std::strlen(s) * 2);
        const uint16_t max_len = static_cast<uint16_t>(len + 2);
        // Stored as offset relative to kSharedSectionBase (ReadOnlySharedMemoryBase)
        const uint32_t ptr = static_cast<uint32_t>(str_off);
        arena_.WriteDirect(kSharedSectionBase + off + 0, &len, 2);
        arena_.WriteDirect(kSharedSectionBase + off + 2, &max_len, 2);
        arena_.WriteDirect(kSharedSectionBase + off + 4, &ptr, 4);
        WriteUtf16String(arena_, kSharedSectionBase + static_cast<uint32_t>(str_off), s);
    };
    write_shared_ustr(0x000, 0x2000, "C:\\Windows");
    write_shared_ustr(0x008, 0x2100, "C:\\Windows\\System32");

    // Populate BASE_STATIC_SERVER_DATA.SysInfo (SYSTEM_BASIC_INFORMATION at +0x124)
    // so GlobalMemoryStatusEx (KERNELBASE.dll+0xbfe3e) gets PageSize=4096 instead of dividing by zero.
    const uint32_t sys_basic[11] = {
        0u,          // +0x124: Reserved
        156250u,     // +0x128: TimerResolution (15.625ms in 100ns units)
        4096u,       // +0x12C: PageSize
        0x80000u,    // +0x130: NumberOfPhysicalPages (2 GB)
        1u,          // +0x134: LowestPhysicalPageNumber
        0x80000u,    // +0x138: HighestPhysicalPageNumber
        0x10000u,    // +0x13C: AllocationGranularity
        0x10000u,    // +0x140: MinimumUserModeAddress
        0x7FFEFFFFu, // +0x144: MaximumUserModeAddress
        0xFu,        // +0x148: ActiveProcessorsAffinityMask
        4u,          // +0x14C: NumberOfProcessors
    };
    arena_.WriteDirect(kSharedSectionBase + 0x124u, sys_basic, sizeof(sys_basic));

    // 5. Map & populate PEB at 0x7FFDF000
    arena_.ReserveAndCommit(kPebBase, kGuestPageSize, kPageRead | kPageWrite);
    Peb32 peb{};
    peb.ProcessParameters = kProcessParamsBase;
    peb.ReadOnlySharedMemoryBase = kSharedSectionBase;
    peb.ReadOnlyStaticServerData = kSharedSectionBase + 0x1000u;
    peb.AnsiCodePageData = ansi_cp;
    peb.OemCodePageData = oem_cp;
    peb.UnicodeCaseTableData = uni_ct;
    peb.NumberOfProcessors = 4;
    peb.OSMajorVersion = os_major;
    peb.OSMinorVersion = os_minor;
    peb.OSBuildNumber = static_cast<uint16_t>(os_build);
    peb.OSPlatformId = 2; // VER_PLATFORM_WIN32_NT
    peb.ImageSubsystem = 3; // IMAGE_SUBSYSTEM_WINDOWS_CUI
    peb.ImageSubsystemMajor = 6;
    peb.SessionId = 1;
    arena_.WriteDirect(kPebBase, &peb, sizeof(peb));

    // 5. Map & populate TEB at 0x7FFDE000
    arena_.ReserveAndCommit(kTebBase, kGuestPageSize * 2, kPageRead | kPageWrite);
    Teb32 teb{};
    teb.NtTib.ExceptionList = 0xFFFFFFFFu;
    teb.NtTib.StackBase = stack_top_;
    teb.NtTib.StackLimit = stack_top_ - 0x00100000u;
    teb.NtTib.Self = kTebBase;
    teb.ClientIdUniqueProcess = pid_;
    teb.ClientIdUniqueThread = tid_;
    teb.ProcessEnvironmentBlock = kPebBase;
    arena_.WriteDirect(kTebBase, &teb, sizeof(teb));

    // 6. Commit guest user stack (1MB) with a 4KB software guard page at bottom
    const GuestAddr stack_bottom = stack_top_ - 0x00100000u;
    arena_.ReserveAndCommit(stack_bottom, 0x00100000u, kPageRead | kPageWrite);
    arena_.Protect(stack_bottom, kGuestPageSize, kPageRead | kPageWrite | kPageGuard);

    // 7. Create CPU backend (Dynarmic on CMake with FFUBOX_ENABLE_DYNARMIC, or Thumb2BringupCpu)
    cpu_ = CreateCpuBackend(arena_, enable_fastmem, /*processor_id=*/0);
    cpu_->Context().tpidrurw = kTebBase;
    cpu_->SetSyscallCallback([this](CpuContext& ctx, uint32_t svc_imm) {
        HandleSvc(ctx, svc_imm);
    });
    cpu_->SetCp15ReadCallback([](CpuContext& ctx, uint32_t crn, uint32_t opc1, uint32_t crm, uint32_t opc2) -> uint32_t {
        if (crn == 13 && opc1 == 0 && crm == 0 && opc2 == 2) {
            return ctx.tpidrurw;
        }
        return 0;
    });

    RegisterBuiltinSyscalls();
    return true;
}

void Nt32Kernel::SetImageSubsystem(uint32_t subsystem) {
    Peb32 peb{};
    arena_.Read(kPebBase, &peb, sizeof(peb));
    peb.ImageSubsystem = subsystem;
    arena_.WriteDirect(kPebBase, &peb, sizeof(peb));
}

void Nt32Kernel::SetConsoleHandle(GuestAddr handle) {
    RtlUserProcessParameters32 pp{};
    arena_.Read(kProcessParamsBase, &pp, sizeof(pp));
    pp.ConsoleHandle = handle;
    arena_.WriteDirect(kProcessParamsBase, &pp, sizeof(pp));
}

void Nt32Kernel::SetProcessCommandLine(const std::string& image_path, const std::string& cmd_line) {
    RtlUserProcessParameters32 pp{};
    arena_.Read(kProcessParamsBase, &pp, sizeof(pp));
    const GuestAddr img_va = kProcessParamsBase + 0x800u;
    const GuestAddr cmd_va = kProcessParamsBase + 0xC00u;
    WriteUtf16String(arena_, img_va, image_path);
    pp.ImagePathName.Length = static_cast<uint16_t>(image_path.size() * 2);
    pp.ImagePathName.MaximumLength = static_cast<uint16_t>((image_path.size() + 1) * 2);
    pp.ImagePathName.Buffer = img_va;
    WriteUtf16String(arena_, cmd_va, cmd_line);
    pp.CommandLine.Length = static_cast<uint16_t>(cmd_line.size() * 2);
    pp.CommandLine.MaximumLength = static_cast<uint16_t>((cmd_line.size() + 1) * 2);
    pp.CommandLine.Buffer = cmd_va;
    arena_.WriteDirect(kProcessParamsBase, &pp, sizeof(pp));
}

void Nt32Kernel::SetOverlayDir(const std::string& overlay_dir) {
    overlay_dir_ = overlay_dir;
    if (!overlay_dir_.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(overlay_dir_, ec);
    }
}

bool Nt32Kernel::NtPathToRelative(const std::string& nt_path, std::string& out_rel) const {
    if (nt_path.empty()) return false;
    std::string rel = nt_path;
    const std::string lc = ToLower(rel);
    if (lc.rfind("\\??\\c:\\", 0) == 0) {
        rel = rel.substr(7);
    } else if (lc == "\\??\\c:") {
        rel.clear();
    } else {
        return false;
    }
    std::replace(rel.begin(), rel.end(), '\\', '/');
    out_rel = std::move(rel);
    return true;
}

std::string Nt32Kernel::ResolveCaseInsensitive(const std::string& base_dir, const std::string& rel) const {
    if (base_dir.empty()) return {};
    std::string norm = rel;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    while (!norm.empty() && norm.front() == '/') norm.erase(norm.begin());
    while (!norm.empty() && norm.back() == '/') norm.pop_back();
    std::error_code ec;
    if (norm.empty()) {
        return std::filesystem::exists(base_dir, ec) ? base_dir : std::string{};
    }

    const auto direct = std::filesystem::path(base_dir) / norm;
    if (std::filesystem::exists(direct, ec)) {
        return direct.string();
    }

    std::filesystem::path cur = base_dir;
    size_t pos = 0;
    while (pos < norm.size()) {
        const size_t slash = norm.find('/', pos);
        const std::string comp = (slash == std::string::npos)
                                     ? norm.substr(pos)
                                     : norm.substr(pos, slash - pos);
        pos = (slash == std::string::npos) ? norm.size() : slash + 1;
        if (comp.empty()) continue;

        const auto next_direct = cur / comp;
        if (std::filesystem::exists(next_direct, ec)) {
            cur = next_direct;
            continue;
        }
        const std::string comp_lc = ToLower(comp);
        bool matched = false;
        for (const auto& entry : std::filesystem::directory_iterator(cur, ec)) {
            if (ec) break;
            if (ToLower(entry.path().filename().string()) == comp_lc) {
                cur = entry.path();
                matched = true;
                break;
            }
        }
        if (!matched) {
            return {};
        }
    }
    return cur.string();
}

std::string Nt32Kernel::ResolveRootfsRelPath(const std::string& rel) const {
    std::string resolved = loader_.ResolveRelativePath(rel);
    if (!resolved.empty()) return resolved;
    if (!rootfs_dir_.empty()) {
        return ResolveCaseInsensitive(rootfs_dir_, rel);
    }
    return {};
}

std::string Nt32Kernel::MakeRegKeyId(const std::string& hive, const std::string& subkey) const {
    return ToLower(hive) + "\\" + ToLower(subkey);
}

std::string Nt32Kernel::MakeRegValueId(const std::string& hive,
                                       const std::string& subkey,
                                       const std::string& value_name) const {
    return ToLower(hive) + "\\" + ToLower(subkey) + "::" + ToLower(value_name);
}

void Nt32Kernel::FlushFileHandle(KernelHandleObject& obj) {
    if (!obj.dirty_write || obj.host_path.empty()) return;
    std::error_code ec;
    const auto parent = std::filesystem::path(obj.host_path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream f(obj.host_path, std::ios::binary | std::ios::trunc);
    if (f.is_open()) {
        if (!obj.file_bytes.empty()) {
            f.write(reinterpret_cast<const char*>(obj.file_bytes.data()),
                    static_cast<std::streamsize>(obj.file_bytes.size()));
        }
        obj.dirty_write = false;
    }
}

void Nt32Kernel::SetApiSetMap(const std::vector<uint8_t>& raw_apiset_section) {
    if (raw_apiset_section.empty()) return;
    const uint32_t map_size = static_cast<uint32_t>(
        (raw_apiset_section.size() + kGuestPageMask) & ~kGuestPageMask);
    arena_.ReserveAndCommit(kApiSetMapBase, map_size, kPageRead);
    arena_.WriteDirect(kApiSetMapBase, raw_apiset_section.data(),
                       static_cast<uint32_t>(raw_apiset_section.size()));

    Peb32 peb{};
    arena_.Read(kPebBase, &peb, sizeof(peb));
    peb.ApiSetMap = kApiSetMapBase;
    arena_.WriteDirect(kPebBase, &peb, sizeof(peb));
}

void Nt32Kernel::SetSsnTable(SsnTable table) {
    ssn_table_ = std::move(table);
    std::ostringstream oss;
    oss << "Installed dynamic SSN table for " << ssn_table_.module_name
        << " (" << ssn_table_.ssn_to_name.size() << " entries)";
    Logger::Instance().Log(LogTag::SYSCALL, oss.str());
}

void Nt32Kernel::MergeSsnTable(const SsnTable& extra) {
    size_t added = 0;
    for (const auto& e : extra.entries) {
        if (ssn_table_.ssn_to_name.find(e.ssn) == ssn_table_.ssn_to_name.end()) {
            ssn_table_.Add(e.ssn, e.name, e.export_rva);
            ++added;
        }
    }
    std::ostringstream oss;
    oss << "Merged " << added << " SSN entries from " << extra.module_name
        << " (total=" << ssn_table_.ssn_to_name.size() << ")";
    Logger::Instance().Log(LogTag::SYSCALL, oss.str());
}

void Nt32Kernel::RegisterSyscall(const std::string& name, NtSyscallHandler handler) {
    handlers_[name] = std::move(handler);
}

void Nt32Kernel::RegisterBuiltinSyscalls() {
    // --- Memory ---
    RegisterSyscall("NtAllocateVirtualMemory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr base_ptr_addr = ReadSyscallArg(ctx, 1);
        const GuestAddr size_ptr_addr = ReadSyscallArg(ctx, 3);
        const uint32_t alloc_type = ReadSyscallArg(ctx, 4);
        const uint32_t protect = ReadSyscallArg(ctx, 5);
        if (base_ptr_addr == 0 || size_ptr_addr == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        GuestAddr base = 0;
        uint32_t size = 0;
        if (!arena.ReadValue(base_ptr_addr, base) || !arena.ReadValue(size_ptr_addr, size)) {
            return STATUS_ACCESS_VIOLATION;
        }
        if (size == 0) return STATUS_INVALID_PARAMETER;
        const PageFlags flags = WinProtectToPageFlags(protect ? protect : PAGE_READWRITE);
        NtStatus st = STATUS_SUCCESS;
        if (alloc_type & MEM_RESERVE) {
            const uint32_t rsize = (size + (kNtAllocGranularity - 1u)) & ~(kNtAllocGranularity - 1u);
            st = arena.Reserve(base, rsize);
            if (st != STATUS_SUCCESS) {
                std::ostringstream oss;
                oss << "  NtAllocateVirtualMemory RESERVE FAILED: req_base=0x" << std::hex << base
                    << " size=0x" << rsize << " type=0x" << alloc_type
                    << " prot=0x" << protect << " st=0x" << st
                    << " caller=" << SymbolizeAddress(ctx.Lr());
                Logger::Instance().Log(LogTag::SYSCALL, oss.str());
                return st;
            }
            size = rsize;
        }
        if ((alloc_type & MEM_COMMIT) || alloc_type == 0) {
            const GuestAddr cbase = base & ~kGuestPageMask;
            const uint32_t csize = static_cast<uint32_t>(
                ((static_cast<uint64_t>(base) + size + kGuestPageMask) & ~static_cast<uint64_t>(kGuestPageMask)) - cbase);
            st = arena.Commit(cbase, csize, flags);
            if (st != STATUS_SUCCESS) {
                std::ostringstream oss;
                oss << "  NtAllocateVirtualMemory COMMIT FAILED: req_base=0x" << std::hex << cbase
                    << " size=0x" << csize << " type=0x" << alloc_type
                    << " prot=0x" << protect << " st=0x" << st;
                Logger::Instance().Log(LogTag::SYSCALL, oss.str());
                return st;
            }
            base = cbase;
            size = csize;
        }
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  NtAllocateVirtualMemory(type=0x" << std::hex << alloc_type
                << ", prot=0x" << protect << ") -> base=0x" << base << " size=0x" << size;
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        arena.WriteValue(base_ptr_addr, base);
        arena.WriteValue(size_ptr_addr, size);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtFreeVirtualMemory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr base_ptr_addr = ReadSyscallArg(ctx, 1);
        const GuestAddr size_ptr_addr = ReadSyscallArg(ctx, 2);
        const uint32_t free_type = ReadSyscallArg(ctx, 3);
        GuestAddr base = 0;
        uint32_t size = 0;
        if (!arena.ReadValue(base_ptr_addr, base) || !arena.ReadValue(size_ptr_addr, size)) {
            return STATUS_ACCESS_VIOLATION;
        }
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  NtFreeVirtualMemory(base=0x" << std::hex << base
                << ", size=0x" << size << ", type=0x" << free_type << ")";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        NtStatus st = STATUS_SUCCESS;
        if (free_type & MEM_RELEASE) {
            st = arena.Release(base, size);
        } else {
            const GuestAddr dbase = base & ~kGuestPageMask;
            const uint32_t dsize = size ? static_cast<uint32_t>(
                ((static_cast<uint64_t>(base) + size + kGuestPageMask) & ~static_cast<uint64_t>(kGuestPageMask)) - dbase)
                : kGuestPageSize;
            st = arena.Decommit(dbase, dsize);
            if (st == STATUS_SUCCESS) {
                base = dbase;
                size = dsize;
            }
        }
        if (st == STATUS_SUCCESS) {
            arena.WriteValue(base_ptr_addr, base);
            arena.WriteValue(size_ptr_addr, size);
        }
        return st;
    });

    RegisterSyscall("NtProtectVirtualMemory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr base_ptr_addr = ReadSyscallArg(ctx, 1);
        const GuestAddr size_ptr_addr = ReadSyscallArg(ctx, 2);
        const uint32_t new_prot = ReadSyscallArg(ctx, 3);
        const GuestAddr old_prot_addr = ReadSyscallArg(ctx, 4);
        GuestAddr base = 0;
        uint32_t size = 0;
        if (!arena.ReadValue(base_ptr_addr, base) || !arena.ReadValue(size_ptr_addr, size)) {
            return STATUS_ACCESS_VIOLATION;
        }
        PageFlags old_flags = kPageNone;
        const NtStatus st = arena.Protect(base, size ? size : kGuestPageSize,
                                          WinProtectToPageFlags(new_prot), &old_flags);
        if (st == STATUS_SUCCESS && old_prot_addr != 0) {
            const uint32_t old_win = PageFlagsToWinProtect(old_flags);
            arena.WriteValue(old_prot_addr, old_win);
        }
        return st;
    });

    RegisterSyscall("NtReadVirtualMemory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t proc_handle = ReadSyscallArg(ctx, 0);
        const GuestAddr base_addr = ReadSyscallArg(ctx, 1);
        const GuestAddr buf_addr = ReadSyscallArg(ctx, 2);
        const uint32_t buf_size = ReadSyscallArg(ctx, 3);
        const GuestAddr bytes_read_ptr = ReadSyscallArg(ctx, 4);
        if (proc_handle != 0xFFFFFFFFu && proc_handle != 0) {
            return STATUS_INVALID_HANDLE;
        }
        if (buf_size == 0) {
            if (bytes_read_ptr != 0) arena.WriteValue(bytes_read_ptr, 0u);
            return STATUS_SUCCESS;
        }
        std::vector<uint8_t> tmp(buf_size, 0);
        const NtStatus st = arena.Read(base_addr, tmp.data(), buf_size);
        if (st != STATUS_SUCCESS) {
            if (bytes_read_ptr != 0) arena.WriteValue(bytes_read_ptr, 0u);
            return 0x8000000Du; // STATUS_PARTIAL_COPY
        }
        if (arena.Write(buf_addr, tmp.data(), buf_size) != STATUS_SUCCESS) {
            return STATUS_ACCESS_VIOLATION;
        }
        if (bytes_read_ptr != 0) {
            arena.WriteValue(bytes_read_ptr, buf_size);
        }
        return STATUS_SUCCESS;
    });

    auto add_atom_impl = [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr name_ptr = ReadSyscallArg(ctx, 0);
        const uint32_t length_bytes = ReadSyscallArg(ctx, 1);
        const GuestAddr atom_out = ReadSyscallArg(ctx, 2);
        if (name_ptr == 0 || length_bytes == 0 || length_bytes > 512) {
            return STATUS_INVALID_PARAMETER;
        }
        const uint32_t chars = length_bytes / 2u;
        std::vector<uint16_t> wbuf(chars, 0);
        if (arena.Read(name_ptr, wbuf.data(), chars * 2u) != STATUS_SUCCESS) {
            return STATUS_ACCESS_VIOLATION;
        }
        std::string key;
        key.reserve(chars);
        for (uint16_t ch : wbuf) {
            if (ch == 0) break;
            key.push_back(static_cast<char>(ch < 128 ? std::tolower(ch) : '?'));
        }
        uint16_t atom = 0;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            auto it = atoms_.find(key);
            if (it != atoms_.end()) {
                atom = it->second;
            } else {
                atom = next_atom_++;
                if (next_atom_ == 0) next_atom_ = 0xC000u;
                atoms_[key] = atom;
            }
        }
        if (atom_out != 0) {
            arena.WriteValue(atom_out, atom);
        }
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  NtAddAtomEx(\"" << key << "\") -> 0x" << std::hex << atom;
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        return STATUS_SUCCESS;
    };
    RegisterSyscall("NtAddAtomEx", add_atom_impl);
    RegisterSyscall("NtAddAtom", add_atom_impl);

    RegisterSyscall("NtQueryWnfStateData", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr change_stamp_ptr = ReadSyscallArg(ctx, 3);
        const GuestAddr buffer_size_ptr = ReadSyscallArg(ctx, 5);
        if (change_stamp_ptr != 0) arena.WriteValue(change_stamp_ptr, 0u);
        if (buffer_size_ptr != 0) arena.WriteValue(buffer_size_ptr, 0u);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetWnfProcessNotificationEvent", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSubscribeWnfStateChange", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtUnsubscribeWnfStateChange", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtUpdateWnfStateData", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtWaitForAlertByThreadId", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr timeout_ptr = ReadSyscallArg(ctx, 1);
        bool infinite = false;
        bool immediate = false;
        std::chrono::steady_clock::time_point deadline;
        if (!ComputeWaitDeadline(arena, timeout_ptr, infinite, immediate, deadline)) {
            return STATUS_INVALID_PARAMETER;
        }
        if (immediate) {
            return STATUS_TIMEOUT;
        }
        std::unique_lock<std::mutex> lock(wait_mutex_);
        if (terminated_.load(std::memory_order_acquire)) {
            return STATUS_SUCCESS;
        }
        if (infinite) {
            wait_cv_.wait_for(lock, std::chrono::milliseconds(50),
                              [this]() { return terminated_.load(std::memory_order_acquire); });
            return terminated_.load(std::memory_order_acquire) ? STATUS_SUCCESS : STATUS_TIMEOUT;
        }
        const bool woke = wait_cv_.wait_until(
            lock, deadline, [this]() { return terminated_.load(std::memory_order_acquire); });
        return woke ? STATUS_SUCCESS : STATUS_TIMEOUT;
    });

    RegisterSyscall("NtAlertThreadByThreadId", [this](CpuContext&, GuestArena&) -> NtStatus {
        wait_cv_.notify_all();
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryVirtualMemory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr query_addr = ReadSyscallArg(ctx, 1);
        const uint32_t info_class = ReadSyscallArg(ctx, 2);
        const GuestAddr buf_addr = ReadSyscallArg(ctx, 3);
        const uint32_t buf_len = ReadSyscallArg(ctx, 4);
        const GuestAddr ret_len_addr = ReadSyscallArg(ctx, 5);
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  NtQueryVirtualMemory(addr=0x" << std::hex << query_addr
                << ", class=0x" << info_class << ", len=0x" << buf_len << ")";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        if (info_class == 3) { // MemoryRegionInformation
            if (buf_len < 0x14u || buf_addr == 0) {
                return 0xC0000004u; // STATUS_INFO_LENGTH_MISMATCH
            }
            struct MemoryRegionInformation32 {
                uint32_t AllocationBase;
                uint32_t AllocationProtect;
                uint32_t RegionType;
                uint32_t RegionSize;
                uint32_t CommitSize;
            } mri{};
            GuestAddr mod_base = 0;
            uint32_t mod_size = 0;
            bool found = false;
            if (loader_.FindModuleContaining(query_addr, mod_base, mod_size)) {
                mri.AllocationBase = mod_base;
                mri.AllocationProtect = PAGE_EXECUTE_READ;
                mri.RegionType = 0x4u; // MappedImage
                mri.RegionSize = mod_size;
                mri.CommitSize = mod_size;
                found = true;
            }
            if (!found) {
                std::lock_guard<std::mutex> lock(state_mutex_);
                for (const auto& img : mapped_images_) {
                    if (query_addr >= img.base && query_addr < img.base + img.size) {
                        mri.AllocationBase = img.base;
                        mri.AllocationProtect = PAGE_EXECUTE_READ;
                        mri.RegionType = 0x4u; // MappedImage
                        mri.RegionSize = img.size;
                        mri.CommitSize = img.size;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    for (const auto& view : mapped_data_views_) {
                        if (query_addr >= view.base && query_addr < view.base + view.size) {
                            mri.AllocationBase = view.base;
                            mri.AllocationProtect = PAGE_READWRITE;
                            mri.RegionType = view.is_file_backed ? 0x2u /*MappedDataFile*/ : 0x8u /*MappedPageFile*/;
                            mri.RegionSize = view.size;
                            mri.CommitSize = view.size;
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (!found) {
                const GuestAddr page_base = query_addr & ~kGuestPageMask;
                const PageFlags flags = arena.GetPageFlags(page_base);
                if ((flags & (kPageCommitted | kPageReserved)) == 0) {
                    return STATUS_INVALID_PARAMETER;
                }
                mri.AllocationBase = page_base & ~(kNtAllocGranularity - 1u);
                mri.AllocationProtect = PAGE_READWRITE;
                mri.RegionType = 0x1u; // Private
                mri.RegionSize = kGuestPageSize;
                mri.CommitSize = (flags & kPageCommitted) ? kGuestPageSize : 0u;
            }
            arena.Write(buf_addr, &mri, sizeof(mri));
            if (ret_len_addr) {
                const uint32_t rl = sizeof(mri);
                arena.WriteValue(ret_len_addr, rl);
            }
            return STATUS_SUCCESS;
        }
        if (info_class == 6 && buf_len >= 12 && buf_addr != 0) { // MemoryImageInformation
            GuestAddr mod_base = 0;
            uint32_t mod_size = 0;
            if (loader_.FindModuleContaining(query_addr, mod_base, mod_size)) {
                const uint32_t mii[3]{mod_base, mod_size, 0};
                arena.Write(buf_addr, mii, sizeof(mii));
                if (ret_len_addr) {
                    const uint32_t rl = sizeof(mii);
                    arena.WriteValue(ret_len_addr, rl);
                }
                return STATUS_SUCCESS;
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                for (const auto& img : mapped_images_) {
                    if (query_addr >= img.base && query_addr < img.base + img.size) {
                        const uint32_t mii[3]{img.base, img.size, 0};
                        arena.Write(buf_addr, mii, sizeof(mii));
                        if (ret_len_addr) {
                            const uint32_t rl = sizeof(mii);
                            arena.WriteValue(ret_len_addr, rl);
                        }
                        return STATUS_SUCCESS;
                    }
                }
            }
            return STATUS_INVALID_PARAMETER;
        }
        if (info_class != 0 || buf_len < 28 || buf_addr == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        // MEMORY_BASIC_INFORMATION32 (28 bytes)
        const GuestAddr page_base = query_addr & ~kGuestPageMask;
        const PageFlags flags = arena.GetPageFlags(page_base);
        struct Mbi32 {
            uint32_t BaseAddress;
            uint32_t AllocationBase;
            uint32_t AllocationProtect;
            uint32_t RegionSize;
            uint32_t State;
            uint32_t Protect;
            uint32_t Type;
        } mbi{};
        mbi.BaseAddress = page_base;
        mbi.AllocationBase = page_base & ~(kNtAllocGranularity - 1u);
        mbi.AllocationProtect = PAGE_READWRITE;
        mbi.RegionSize = kGuestPageSize;
        if (flags & kPageCommitted)      mbi.State = MEM_COMMIT;
        else if (flags & kPageReserved)  mbi.State = MEM_RESERVE;
        else                             mbi.State = 0x10000u; // MEM_FREE
        mbi.Protect = PageFlagsToWinProtect(flags);
        mbi.Type = 0x20000u; // MEM_PRIVATE
        arena.Write(buf_addr, &mbi, sizeof(mbi));
        if (ret_len_addr) {
            const uint32_t rl = sizeof(mbi);
            arena.WriteValue(ret_len_addr, rl);
        }
        return STATUS_SUCCESS;
    });

    // --- File / Console ---
    auto open_file_common = [this](CpuContext& ctx, GuestArena& arena, bool is_create) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const uint32_t desired_access = ReadSyscallArg(ctx, 1);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const GuestAddr io_status_ptr = ReadSyscallArg(ctx, 3);
        const uint32_t create_disp = is_create ? ReadSyscallArg(ctx, 7) : 1u /*FILE_OPEN*/;
        const uint32_t create_opts = is_create ? ReadSyscallArg(ctx, 8) : ReadSyscallArg(ctx, 5);
        const std::string nt_name = ReadObjectAttributesName(obj_attr_ptr);
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  " << (is_create ? "NtCreateFile" : "NtOpenFile")
                << " path=\"" << nt_name << "\" disp=" << create_disp
                << " opts=0x" << std::hex << create_opts
                << " access=0x" << desired_access
                << " LR=0x" << ctx.Lr();
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;

        const std::string nt_lc = ToLower(nt_name);
        if (nt_lc == "\\device\\cng" ||
            nt_lc == "\\device\\deviceapi" ||
            nt_lc.rfind("\\device\\deviceapi\\", 0) == 0) {
            KernelHandleObject obj;
            obj.kind = KernelHandleObject::Kind::File;
            obj.path_or_key = nt_name;
            const uint32_t h = AllocHandle(std::move(obj));
            arena.WriteValue(out_handle_ptr, h);
            if (io_status_ptr != 0) {
                const uint32_t iosb[2]{STATUS_SUCCESS, 1u /*FILE_OPENED*/};
                arena.Write(io_status_ptr, iosb, sizeof(iosb));
            }
            return STATUS_SUCCESS;
        }
        if (nt_lc.rfind("\\device\\condrv\\", 0) == 0 ||
            nt_lc == "\\reference" || nt_lc == "\\connect" ||
            nt_lc == "\\input" || nt_lc == "\\output") {
            KernelHandleObject obj;
            obj.kind = KernelHandleObject::Kind::ConsoleStdout;
            obj.path_or_key = nt_name;
            const uint32_t h = AllocHandle(std::move(obj));
            arena.WriteValue(out_handle_ptr, h);
            if (io_status_ptr != 0) {
                const uint32_t iosb[2]{STATUS_SUCCESS, 1u /*FILE_OPENED*/};
                arena.Write(io_status_ptr, iosb, sizeof(iosb));
            }
            return STATUS_SUCCESS;
        }

        std::string rel;
        if (NtPathToRelative(nt_name, rel)) {
            const bool is_dir_req = (create_opts & 0x00000001u) != 0; // FILE_DIRECTORY_FILE
            const bool want_create = is_create && (create_disp == 2u /*FILE_CREATE*/ ||
                                                   create_disp == 3u /*FILE_OPEN_IF*/ ||
                                                   create_disp == 4u /*FILE_OVERWRITE*/ ||
                                                   create_disp == 5u /*FILE_OVERWRITE_IF*/);
            const bool want_overwrite = is_create && (create_disp == 4u || create_disp == 5u);

            std::error_code ec;
            std::filesystem::path overlay_path;
            bool exists_in_overlay = false;
            if (!overlay_dir_.empty()) {
                const std::string ov = ResolveCaseInsensitive(overlay_dir_, rel);
                if (!ov.empty()) {
                    overlay_path = ov;
                    exists_in_overlay = true;
                }
            }
            std::filesystem::path rootfs_path;
            bool exists_in_rootfs = false;
            if (!rootfs_dir_.empty()) {
                const std::string rf = ResolveRootfsRelPath(rel);
                if (!rf.empty()) {
                    rootfs_path = rf;
                    exists_in_rootfs = true;
                }
            }
            if (!overlay_dir_.empty() && !exists_in_overlay) {
                if (exists_in_rootfs) {
                    const auto canon_rel = std::filesystem::relative(rootfs_path, rootfs_dir_, ec);
                    overlay_path = (!ec && !canon_rel.empty())
                                       ? (std::filesystem::path(overlay_dir_) / canon_rel)
                                       : (std::filesystem::path(overlay_dir_) / rel);
                } else {
                    overlay_path = std::filesystem::path(overlay_dir_) / rel;
                }
            }

            if (exists_in_overlay || exists_in_rootfs) {
                const auto& read_path = exists_in_overlay ? overlay_path : rootfs_path;
                KernelHandleObject obj;
                obj.path_or_key = nt_name;
                if (!overlay_dir_.empty()) {
                    obj.host_path = overlay_path.string();
                }
                if (std::filesystem::is_directory(read_path, ec)) {
                    obj.kind = KernelHandleObject::Kind::Directory;
                    obj.host_path = read_path.string();
                } else {
                    obj.kind = KernelHandleObject::Kind::File;
                    if (!want_overwrite) {
                        std::ifstream f(read_path, std::ios::binary | std::ios::ate);
                        if (f.is_open()) {
                            const auto sz = f.tellg();
                            if (sz > 0) {
                                obj.file_bytes.resize(static_cast<size_t>(sz));
                                f.seekg(0, std::ios::beg);
                                f.read(reinterpret_cast<char*>(obj.file_bytes.data()), sz);
                            }
                        }
                    } else if (!overlay_dir_.empty()) {
                        obj.dirty_write = true;
                        FlushFileHandle(obj);
                    }
                }
                const uint32_t h = AllocHandle(std::move(obj));
                arena.WriteValue(out_handle_ptr, h);
                if (io_status_ptr != 0) {
                    const uint32_t iosb[2]{STATUS_SUCCESS, want_overwrite ? 3u /*FILE_OVERWRITTEN*/ : 1u /*FILE_OPENED*/};
                    arena.Write(io_status_ptr, iosb, sizeof(iosb));
                }
                return STATUS_SUCCESS;
            }

            if (want_create && !overlay_dir_.empty()) {
                KernelHandleObject obj;
                obj.path_or_key = nt_name;
                obj.host_path = overlay_path.string();
                if (is_dir_req) {
                    std::filesystem::create_directories(overlay_path, ec);
                    obj.kind = KernelHandleObject::Kind::Directory;
                } else {
                    const auto parent = overlay_path.parent_path();
                    if (!parent.empty()) {
                        std::filesystem::create_directories(parent, ec);
                    }
                    obj.kind = KernelHandleObject::Kind::File;
                    obj.dirty_write = true;
                    FlushFileHandle(obj);
                }
                const uint32_t h = AllocHandle(std::move(obj));
                arena.WriteValue(out_handle_ptr, h);
                if (io_status_ptr != 0) {
                    const uint32_t iosb[2]{STATUS_SUCCESS, 2u /*FILE_CREATED*/};
                    arena.Write(io_status_ptr, iosb, sizeof(iosb));
                }
                return STATUS_SUCCESS;
            }
        }
        RecordMissingFile(nt_name);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    };

    RegisterSyscall("NtCreateFile", [open_file_common](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        return open_file_common(ctx, arena, true);
    });
    RegisterSyscall("NtOpenFile", [open_file_common](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        return open_file_common(ctx, arena, false);
    });

    RegisterSyscall("NtDeviceIoControlFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t handle = ReadSyscallArg(ctx, 0);
        const GuestAddr io_status_ptr = ReadSyscallArg(ctx, 4);
        const uint32_t ioctl = ReadSyscallArg(ctx, 5);
        const GuestAddr in_buf = ReadSyscallArg(ctx, 6);
        const uint32_t in_len = ReadSyscallArg(ctx, 7);
        const GuestAddr out_buf = ReadSyscallArg(ctx, 8);
        const uint32_t out_len = ReadSyscallArg(ctx, 9);
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  NtDeviceIoControlFile(h=0x" << std::hex << handle
                << ", ioctl=0x" << ioctl
                << ", in=0x" << in_buf << "(" << std::dec << in_len << ")"
                << ", out=0x" << std::hex << out_buf << "(" << std::dec << out_len << "))";
            if (in_buf != 0 && in_len >= 16 && in_len <= 128) {
                oss << " words=[";
                for (uint32_t off = 0; off + 4 <= in_len; off += 4) {
                    uint32_t w = 0;
                    arena.ReadValue(in_buf + off, w);
                    if (off > 0) oss << ",";
                    oss << "0x" << std::hex << w;
                }
                oss << "]";
            }
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        if (auto hobj = LookupHandle(handle);
            hobj && ToLower(hobj->path_or_key) == "\\device\\cng") {
            uint32_t bytes_written = 0;
            if (out_buf != 0 && out_len > 0) {
                std::vector<uint8_t> rnd(out_len);
                std::random_device rd;
                for (uint32_t i = 0; i < out_len; i += 4) {
                    const uint32_t r = rd();
                    const uint32_t take = std::min<uint32_t>(4, out_len - i);
                    std::memcpy(rnd.data() + i, &r, take);
                }
                arena.Write(out_buf, rnd.data(), out_len);
                bytes_written = out_len;
            }
            if (io_status_ptr != 0) {
                const uint32_t iosb[2]{STATUS_SUCCESS, bytes_written};
                arena.Write(io_status_ptr, iosb, sizeof(iosb));
            }
            return STATUS_SUCCESS;
        }
        // Windows 10 ConDrv: IOCTL_CONDRV_ISSUE_USER_IO (0x500016)
        // Layout (32-bit): { Object, Function, InputSize, OutputSize, BufferCount, CD_IO_BUFFER... }
        // CD_IO_BUFFER: { uint32_t Size; uint32_t Buffer; }
        if (ioctl == 0x500016u && in_buf != 0 && in_len >= 20) {
            uint32_t hdr[5]{};
            if (arena.Read(in_buf, hdr, sizeof(hdr)) == STATUS_SUCCESS) {
                // Header: hdr[0]=Object/State, hdr[1]=ApiNumber, hdr[2]=BufferOffset/Size...
                // Capture any readable text buffers referenced by CD_IO_BUFFER descriptors
                // starting at +0x0C (or +0x10) when stdout_cb_ is set.
                const uint32_t buf_size = hdr[2];
                const GuestAddr buf_ptr = hdr[3];
                if (buf_size > 0 && buf_size <= 4096 && buf_ptr >= 0x10000u && buf_ptr < 0x7FFF0000u) {
                    std::vector<uint8_t> tmp(buf_size);
                    if (arena.Read(buf_ptr, tmp.data(), buf_size) == STATUS_SUCCESS && stdout_cb_) {
                        std::string text(reinterpret_cast<const char*>(tmp.data()), tmp.size());
                        if (text.find_first_not_of('\0') != std::string::npos) {
                            stdout_cb_(text);
                        }
                    }
                }
            }
        }
        if (io_status_ptr != 0) {
            const uint32_t iosb[2]{STATUS_SUCCESS, 0u};
            arena.Write(io_status_ptr, iosb, sizeof(iosb));
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtFsControlFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr io_status_ptr = ReadSyscallArg(ctx, 4);
        if (io_status_ptr != 0) {
            const uint32_t iosb[2]{STATUS_SUCCESS, 0u};
            arena.Write(io_status_ptr, iosb, sizeof(iosb));
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryAttributesFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr info_ptr = ReadSyscallArg(ctx, 1);
        const std::string nt_name = ReadObjectAttributesName(obj_attr_ptr);
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL, "  NtQueryAttributesFile path=\"" + nt_name + "\"");
        }
        std::string rel;
        if (!NtPathToRelative(nt_name, rel)) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        std::error_code ec;
        std::filesystem::path found;
        if (!overlay_dir_.empty()) {
            const std::string ov = ResolveCaseInsensitive(overlay_dir_, rel);
            if (!ov.empty()) found = ov;
        }
        if (found.empty() && !rootfs_dir_.empty()) {
            const std::string rf = ResolveRootfsRelPath(rel);
            if (!rf.empty()) found = rf;
        }
        if (found.empty()) {
            RecordMissingFile(nt_name);
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        if (info_ptr != 0) {
            uint8_t info[40]{}; // FILE_BASIC_INFORMATION
            const uint32_t attrs = std::filesystem::is_directory(found, ec) ? 0x10u : 0x80u;
            std::memcpy(info + 32, &attrs, 4);
            arena.Write(info_ptr, info, sizeof(info));
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtReadFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t handle = ReadSyscallArg(ctx, 0);
        const GuestAddr io_status_ptr = ReadSyscallArg(ctx, 4);
        const GuestAddr buf_ptr = ReadSyscallArg(ctx, 5);
        const uint32_t len = ReadSyscallArg(ctx, 6);
        auto obj = LookupHandle(handle);
        if (!obj || obj->kind != KernelHandleObject::Kind::File) {
            return STATUS_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> flock(obj->sync_mutex);
        if (obj->file_pos >= obj->file_bytes.size()) {
            return STATUS_END_OF_FILE;
        }
        const size_t avail = obj->file_bytes.size() - static_cast<size_t>(obj->file_pos);
        const size_t take = std::min<size_t>(avail, len);
        arena.Write(buf_ptr, obj->file_bytes.data() + obj->file_pos, static_cast<uint32_t>(take));
        obj->file_pos += take;
        if (io_status_ptr) {
            const uint32_t st = STATUS_SUCCESS;
            const uint32_t info = static_cast<uint32_t>(take);
            arena.WriteValue(io_status_ptr, st);
            arena.WriteValue(io_status_ptr + 4, info);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtWriteFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        // Supports both real NT signature (R0=Handle, [SP+4]=Buf, [SP+8]=Len)
        // and compact Phase 1 synthetic test signature (R0=1, R1=Buf, R2=Len).
        const uint32_t handle = ctx.r[0];
        GuestAddr buf_ptr = 0;
        uint32_t len = 0;
        GuestAddr io_status_ptr = 0;
        if (handle == 1 || handle == 2) {
            buf_ptr = ctx.r[1];
            len = ctx.r[2];
        } else {
            io_status_ptr = ReadSyscallArg(ctx, 4);
            buf_ptr = ReadSyscallArg(ctx, 5);
            len = ReadSyscallArg(ctx, 6);
        }
        if (len > 0 && buf_ptr != 0) {
            auto obj = LookupHandle(handle);
            if (obj && obj->kind == KernelHandleObject::Kind::File) {
                std::lock_guard<std::mutex> flock(obj->sync_mutex);
                const size_t pos = static_cast<size_t>(obj->file_pos);
                if (pos + len > obj->file_bytes.size()) {
                    obj->file_bytes.resize(pos + len);
                }
                if (arena.Read(buf_ptr, obj->file_bytes.data() + pos, len) != STATUS_SUCCESS) {
                    return STATUS_ACCESS_VIOLATION;
                }
                obj->file_pos += len;
                obj->dirty_write = true;
                FlushFileHandle(*obj);
            } else {
                std::string text(len, '\0');
                if (arena.Read(buf_ptr, text.data(), len) != STATUS_SUCCESS) {
                    return STATUS_ACCESS_VIOLATION;
                }
                if (stdout_cb_) {
                    stdout_cb_(text);
                }
                Logger::Instance().Log(LogTag::SYSCALL, "NtWriteFile: " + text);
            }
        }
        if (io_status_ptr) {
            const uint32_t st = STATUS_SUCCESS;
            arena.WriteValue(io_status_ptr, st);
            arena.WriteValue(io_status_ptr + 4, len);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtClose", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        if (h == 0x10u || h == 0x14u || h == 0x18u || h == 0x1Cu) return STATUS_SUCCESS;
        std::shared_ptr<KernelHandleObject> obj;
        {
            std::lock_guard<std::mutex> lock(handles_mutex_);
            auto it = handles_.find(h);
            if (it != handles_.end()) {
                obj = it->second;
                handles_.erase(it);
            }
        }
        if (obj) {
            std::lock_guard<std::mutex> flock(obj->sync_mutex);
            FlushFileHandle(*obj);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtDuplicateObject", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t src_handle = ReadSyscallArg(ctx, 1);
        const GuestAddr dst_handle_ptr = ReadSyscallArg(ctx, 3);
        if (dst_handle_ptr == 0) {
            return STATUS_SUCCESS;
        }
        std::shared_ptr<KernelHandleObject> obj;
        if (src_handle == kCurrentThreadPseudoHandle) {
            obj = std::make_shared<KernelHandleObject>();
            obj->kind = KernelHandleObject::Kind::Thread;
            obj->thread_id = CurrentTid();
        } else if (src_handle == 0xFFFFFFFFu) {
            obj = std::make_shared<KernelHandleObject>();
            obj->kind = KernelHandleObject::Kind::Event;
            obj->path_or_key = "CurrentProcess";
        } else {
            obj = LookupHandle(src_handle);
            if (!obj) {
                return STATUS_INVALID_HANDLE;
            }
        }
        const uint32_t new_h = AllocHandlePtr(std::move(obj));
        if (!arena.WriteValue(dst_handle_ptr, new_h)) {
            return STATUS_ACCESS_VIOLATION;
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCompareObjects", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t h1 = ReadSyscallArg(ctx, 0);
        const uint32_t h2 = ReadSyscallArg(ctx, 1);
        if (h1 == h2) {
            return STATUS_SUCCESS;
        }
        auto o1 = LookupHandle(h1);
        auto o2 = LookupHandle(h2);
        if (o1 && o2 && o1.get() == o2.get()) {
            return STATUS_SUCCESS;
        }
        return static_cast<NtStatus>(0xC0000148u); // STATUS_NOT_SAME_OBJECT
    });

    RegisterSyscall("NtQueryDirectoryFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        // NTSTATUS NtQueryDirectoryFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine,
        //   PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock [arg4], PVOID FileInformation [arg5],
        //   ULONG Length [arg6], FILE_INFORMATION_CLASS FileInformationClass [arg7],
        //   BOOLEAN ReturnSingleEntry [arg8], PUNICODE_STRING FileName [arg9], BOOLEAN RestartScan [arg10])
        const uint32_t handle = ReadSyscallArg(ctx, 0);
        const GuestAddr iosb = ReadSyscallArg(ctx, 4);
        const GuestAddr buf_ptr = ReadSyscallArg(ctx, 5);
        const uint32_t buf_len = ReadSyscallArg(ctx, 6);
        const uint32_t info_class = ReadSyscallArg(ctx, 7);
        const bool return_single = (ReadSyscallArg(ctx, 8) & 0xFFu) != 0;
        const GuestAddr pattern_ptr = ReadSyscallArg(ctx, 9);
        const bool restart_scan = (ReadSyscallArg(ctx, 10) & 0xFFu) != 0;

        constexpr NtStatus kNoMoreFiles    = static_cast<NtStatus>(0x80000006u);
        constexpr NtStatus kNoSuchFile     = static_cast<NtStatus>(0xC000000Fu);
        constexpr NtStatus kBufferOverflow = static_cast<NtStatus>(0x80000005u);
        auto write_iosb = [&](NtStatus st, uint32_t info) {
            if (iosb != 0) {
                arena.WriteValue(iosb, static_cast<uint32_t>(st));
                arena.WriteValue(iosb + 4u, info);
            }
        };

        auto obj = LookupHandle(handle);
        if (!obj || obj->kind != KernelHandleObject::Kind::Directory || obj->host_path.empty()) {
            write_iosb(kNoMoreFiles, 0);
            return kNoMoreFiles;
        }
        if (buf_ptr == 0 || buf_len < 16) {
            write_iosb(STATUS_BUFFER_TOO_SMALL, 0);
            return STATUS_BUFFER_TOO_SMALL;
        }

        auto wildcard_match = [](const std::string& pat, const std::string& str) -> bool {
            if (pat.empty() || pat == "*" || pat == "*.*") return true;
            size_t p = 0, s = 0, star = std::string::npos, match = 0;
            while (s < str.size()) {
                if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
                    ++p; ++s;
                } else if (p < pat.size() && pat[p] == '*') {
                    star = p++;
                    match = s;
                } else if (star != std::string::npos) {
                    p = star + 1;
                    s = ++match;
                } else {
                    return false;
                }
            }
            while (p < pat.size() && pat[p] == '*') ++p;
            return p == pat.size();
        };

        std::lock_guard<std::mutex> flock(obj->sync_mutex);
        if (restart_scan) {
            obj->file_pos = 0;
        }
        std::string pattern;
        if (pattern_ptr != 0) {
            pattern = ToLower(ReadUnicodeString(pattern_ptr));
            obj->hive_name = pattern; // cache search pattern across calls
        } else {
            pattern = obj->hive_name;
        }

        std::error_code ec;
        std::vector<std::filesystem::directory_entry> entries;
        for (const auto& de : std::filesystem::directory_iterator(obj->host_path, ec)) {
            const std::string name_lower = ToLower(de.path().filename().string());
            if (wildcard_match(pattern, name_lower)) {
                entries.push_back(de);
            }
        }
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            return a.path().filename().string() < b.path().filename().string();
        });

        const bool first_call = (obj->file_pos == 0);
        if (obj->file_pos >= entries.size()) {
            const NtStatus st = first_call ? kNoSuchFile : kNoMoreFiles;
            write_iosb(st, 0);
            return st;
        }

        uint32_t hdr_size = 0;
        switch (info_class) {
            case 1:  hdr_size = 0x40; break; // FileDirectoryInformation
            case 2:  hdr_size = 0x44; break; // FileFullDirectoryInformation
            case 3:  hdr_size = 0x5E; break; // FileBothDirectoryInformation
            case 12: hdr_size = 0x0C; break; // FileNamesInformation
            case 37: hdr_size = 0x68; break; // FileIdBothDirectoryInformation
            case 38: hdr_size = 0x50; break; // FileIdFullDirectoryInformation
            default:
                write_iosb(STATUS_INVALID_PARAMETER, 0);
                return STATUS_INVALID_PARAMETER;
        }

        std::vector<uint8_t> out(buf_len, 0);
        uint32_t offset = 0;
        uint32_t last_entry_off = UINT32_MAX;
        uint32_t written_count = 0;

        while (obj->file_pos < entries.size()) {
            const auto& de = entries[obj->file_pos];
            const std::string fname = de.path().filename().string();
            const uint32_t name_bytes = static_cast<uint32_t>(fname.size() * 2);
            const uint32_t entry_size = hdr_size + name_bytes;
            const uint32_t aligned_off = (offset + 7u) & ~7u;
            if (aligned_off + entry_size > buf_len) {
                if (written_count == 0) {
                    write_iosb(kBufferOverflow, 0);
                    return kBufferOverflow;
                }
                break;
            }
            if (last_entry_off != UINT32_MAX) {
                const uint32_t next_delta = aligned_off - last_entry_off;
                std::memcpy(out.data() + last_entry_off, &next_delta, 4);
            }
            const bool is_dir = de.is_directory(ec);
            const uint64_t fsize = is_dir ? 0ull : static_cast<uint64_t>(de.file_size(ec));
            const uint64_t fake_ft = 132000000000000000ull; // ~2019 FILETIME
            const uint32_t attrs = is_dir ? 0x10u : 0x80u;
            uint8_t* p = out.data() + aligned_off;
            if (info_class == 12) {
                std::memcpy(p + 0x08, &name_bytes, 4);
            } else {
                std::memcpy(p + 0x08, &fake_ft, 8);
                std::memcpy(p + 0x10, &fake_ft, 8);
                std::memcpy(p + 0x18, &fake_ft, 8);
                std::memcpy(p + 0x20, &fake_ft, 8);
                std::memcpy(p + 0x28, &fsize, 8);
                std::memcpy(p + 0x30, &fsize, 8);
                std::memcpy(p + 0x38, &attrs, 4);
                std::memcpy(p + 0x3C, &name_bytes, 4);
            }
            for (size_t i = 0; i < fname.size(); ++i) {
                const uint16_t ch = static_cast<uint8_t>(fname[i]);
                std::memcpy(p + hdr_size + i * 2, &ch, 2);
            }
            last_entry_off = aligned_off;
            offset = aligned_off + entry_size;
            ++obj->file_pos;
            ++written_count;
            if (return_single) break;
        }

        arena.Write(buf_ptr, out.data(), offset);
        write_iosb(STATUS_SUCCESS, offset);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryInformationFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr io_status_ptr = ReadSyscallArg(ctx, 1);
        const GuestAddr buf_ptr = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const uint32_t info_class = ReadSyscallArg(ctx, 4);
        auto obj = LookupHandle(h);
        if (!obj) return STATUS_INVALID_HANDLE;

        auto write_iosb = [&](NtStatus st, uint32_t info) {
            if (io_status_ptr != 0) {
                arena.WriteValue(io_status_ptr, static_cast<uint32_t>(st));
                arena.WriteValue(io_status_ptr + 4u, info);
            }
        };

        constexpr NtStatus kInfoLengthMismatch = 0xC0000004u;
        constexpr NtStatus kBufferOverflow     = 0x80000005u;

        if (buf_ptr == 0) {
            write_iosb(STATUS_INVALID_PARAMETER, 0);
            return STATUS_INVALID_PARAMETER;
        }

        const bool is_dir = (obj->kind == KernelHandleObject::Kind::Directory);
        uint64_t fsize = 0;
        uint64_t fpos = 0;
        uint64_t ctime = 132000000000000000ull;
        uint64_t atime = ctime;
        uint64_t mtime = ctime;
        uint64_t ino = static_cast<uint64_t>(h);
        std::string nt_path;
        std::string host_path;
        {
            std::lock_guard<std::mutex> flock(obj->sync_mutex);
            fsize = obj->file_bytes.size();
            fpos = obj->file_pos;
            nt_path = obj->path_or_key;
            host_path = obj->host_path;
        }

        if (!host_path.empty()) {
            struct stat st{};
            if (::stat(host_path.c_str(), &st) == 0) {
                auto unix_to_ft = [](time_t t) -> uint64_t {
                    if (t <= 0) return 132000000000000000ull;
                    return static_cast<uint64_t>(t) * 10000000ull + 116444736000000000ull;
                };
                ctime = unix_to_ft(st.st_ctime);
                atime = unix_to_ft(st.st_atime);
                mtime = unix_to_ft(st.st_mtime);
                if (st.st_ino != 0) ino = static_cast<uint64_t>(st.st_ino);
                if (!is_dir && fsize == 0 && st.st_size > 0) {
                    fsize = static_cast<uint64_t>(st.st_size);
                }
            }
        }
        const uint64_t alloc_size = is_dir ? 0ull : ((fsize + 4095ull) & ~4095ull);
        const uint32_t attrs = is_dir ? 0x10u : 0x80u;

        // Volume-relative NT path (strip \??\C: or \DosDevices\C:)
        auto make_vol_rel = [](const std::string& p) -> std::string {
            std::string s = p;
            if (s.size() >= 6 && s.rfind("\\??\\", 0) == 0 && s[5] == ':') {
                s = s.substr(6);
            } else if (s.size() >= 14 && s.rfind("\\DosDevices\\", 0) == 0 && s[13] == ':') {
                s = s.substr(14);
            }
            if (s.empty()) s = "\\";
            return s;
        };

        auto write_utf16 = [](uint8_t* dst, const std::string& s, uint32_t max_bytes) -> uint32_t {
            const uint32_t total = static_cast<uint32_t>(s.size() * 2);
            const uint32_t copy_bytes = std::min(total, max_bytes & ~1u);
            for (uint32_t i = 0; i < copy_bytes / 2; ++i) {
                const uint16_t ch = static_cast<uint8_t>(s[i]);
                std::memcpy(dst + i * 2, &ch, 2);
            }
            return copy_bytes;
        };

        switch (info_class) {
            case 4: { // FileBasicInformation (40 bytes)
                if (len < 40) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                uint8_t info[40]{};
                std::memcpy(info + 0x00, &ctime, 8);
                std::memcpy(info + 0x08, &atime, 8);
                std::memcpy(info + 0x10, &mtime, 8);
                std::memcpy(info + 0x18, &mtime, 8);
                std::memcpy(info + 0x20, &attrs, 4);
                arena.Write(buf_ptr, info, sizeof(info));
                write_iosb(STATUS_SUCCESS, sizeof(info));
                return STATUS_SUCCESS;
            }
            case 5: { // FileStandardInformation (24 bytes)
                if (len < 24) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                uint8_t info[24]{};
                const uint32_t nlinks = 1;
                info[0x15] = is_dir ? 1 : 0;
                std::memcpy(info + 0x00, &alloc_size, 8);
                std::memcpy(info + 0x08, &fsize, 8);
                std::memcpy(info + 0x10, &nlinks, 4);
                arena.Write(buf_ptr, info, sizeof(info));
                write_iosb(STATUS_SUCCESS, sizeof(info));
                return STATUS_SUCCESS;
            }
            case 6: { // FileInternalInformation (8 bytes)
                if (len < 8) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                arena.Write(buf_ptr, &ino, 8);
                write_iosb(STATUS_SUCCESS, 8);
                return STATUS_SUCCESS;
            }
            case 7: { // FileEaInformation (4 bytes)
                if (len < 4) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const uint32_t ea = 0;
                arena.Write(buf_ptr, &ea, 4);
                write_iosb(STATUS_SUCCESS, 4);
                return STATUS_SUCCESS;
            }
            case 8: { // FileAccessInformation (4 bytes)
                if (len < 4) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const uint32_t access = 0x00120089u; // FILE_GENERIC_READ
                arena.Write(buf_ptr, &access, 4);
                write_iosb(STATUS_SUCCESS, 4);
                return STATUS_SUCCESS;
            }
            case 9:   // FileNameInformation
            case 21: { // FileAlternateNameInformation
                if (len < 4) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const std::string rel = make_vol_rel(nt_path);
                const uint32_t name_bytes = static_cast<uint32_t>(rel.size() * 2);
                const uint32_t total = 4u + name_bytes;
                const uint32_t out_len = std::min(len, total);
                std::vector<uint8_t> info(out_len, 0);
                std::memcpy(info.data(), &name_bytes, 4);
                if (out_len > 4) {
                    write_utf16(info.data() + 4, rel, out_len - 4);
                }
                arena.Write(buf_ptr, info.data(), out_len);
                const NtStatus st = (len < total) ? kBufferOverflow : STATUS_SUCCESS;
                write_iosb(st, out_len);
                return st;
            }
            case 14: { // FilePositionInformation (8 bytes)
                if (len < 8) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                arena.Write(buf_ptr, &fpos, 8);
                write_iosb(STATUS_SUCCESS, 8);
                return STATUS_SUCCESS;
            }
            case 16: { // FileModeInformation (4 bytes)
                if (len < 4) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const uint32_t mode = 0x20u; // FILE_SYNCHRONOUS_IO_NONALERT
                arena.Write(buf_ptr, &mode, 4);
                write_iosb(STATUS_SUCCESS, 4);
                return STATUS_SUCCESS;
            }
            case 17: { // FileAlignmentInformation (4 bytes)
                if (len < 4) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const uint32_t align = 0;
                arena.Write(buf_ptr, &align, 4);
                write_iosb(STATUS_SUCCESS, 4);
                return STATUS_SUCCESS;
            }
            case 18: { // FileAllInformation (0x64 + name_bytes)
                if (len < 0x64) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const std::string rel = make_vol_rel(nt_path);
                const uint32_t name_bytes = static_cast<uint32_t>(rel.size() * 2);
                const uint32_t total = 0x64u + name_bytes;
                const uint32_t out_len = std::min(len, total);
                std::vector<uint8_t> info(out_len, 0);
                // BasicInformation (0x00..0x27)
                std::memcpy(info.data() + 0x00, &ctime, 8);
                std::memcpy(info.data() + 0x08, &atime, 8);
                std::memcpy(info.data() + 0x10, &mtime, 8);
                std::memcpy(info.data() + 0x18, &mtime, 8);
                std::memcpy(info.data() + 0x20, &attrs, 4);
                // StandardInformation (0x28..0x3F)
                const uint32_t nlinks = 1;
                std::memcpy(info.data() + 0x28, &alloc_size, 8);
                std::memcpy(info.data() + 0x30, &fsize, 8);
                std::memcpy(info.data() + 0x38, &nlinks, 4);
                info[0x3D] = is_dir ? 1 : 0;
                // InternalInformation (0x40..0x47)
                std::memcpy(info.data() + 0x40, &ino, 8);
                // EaInformation (0x48..0x4B) = 0
                // AccessInformation (0x4C..0x4F)
                const uint32_t access = 0x00120089u;
                std::memcpy(info.data() + 0x4C, &access, 4);
                // PositionInformation (0x50..0x57)
                std::memcpy(info.data() + 0x50, &fpos, 8);
                // ModeInformation (0x58..0x5B)
                const uint32_t mode = 0x20u;
                std::memcpy(info.data() + 0x58, &mode, 4);
                // AlignmentInformation (0x5C..0x5F) = 0
                // NameInformation (0x60..)
                std::memcpy(info.data() + 0x60, &name_bytes, 4);
                if (out_len > 0x64) {
                    write_utf16(info.data() + 0x64, rel, out_len - 0x64);
                }
                arena.Write(buf_ptr, info.data(), out_len);
                const NtStatus st = (len < total) ? kBufferOverflow : STATUS_SUCCESS;
                write_iosb(st, out_len);
                return st;
            }
            case 34: { // FileNetworkOpenInformation (56 bytes)
                if (len < 56) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                uint8_t info[56]{};
                std::memcpy(info + 0x00, &ctime, 8);
                std::memcpy(info + 0x08, &atime, 8);
                std::memcpy(info + 0x10, &mtime, 8);
                std::memcpy(info + 0x18, &mtime, 8);
                std::memcpy(info + 0x20, &alloc_size, 8);
                std::memcpy(info + 0x28, &fsize, 8);
                std::memcpy(info + 0x30, &attrs, 4);
                arena.Write(buf_ptr, info, sizeof(info));
                write_iosb(STATUS_SUCCESS, sizeof(info));
                return STATUS_SUCCESS;
            }
            case 35: { // FileAttributeTagInformation (8 bytes)
                if (len < 8) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                uint8_t info[8]{};
                std::memcpy(info + 0x00, &attrs, 4);
                arena.Write(buf_ptr, info, sizeof(info));
                write_iosb(STATUS_SUCCESS, sizeof(info));
                return STATUS_SUCCESS;
            }
            default: {
                std::ostringstream oss;
                oss << "  NtQueryInformationFile(h=0x" << std::hex << h
                    << ", class=" << std::dec << info_class
                    << ", len=" << len << ") [UNHANDLED]";
                Logger::Instance().Log(LogTag::SYSCALL, oss.str());
                write_iosb(STATUS_SUCCESS, 0);
                return STATUS_SUCCESS;
            }
        }
    });

    RegisterSyscall("NtSetInformationFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        // NTSTATUS NtSetInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock,
        //                               PVOID FileInformation, ULONG Length,
        //                               FILE_INFORMATION_CLASS FileInformationClass)
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr io_status_ptr = ReadSyscallArg(ctx, 1);
        const GuestAddr buf_ptr = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const uint32_t info_class = ReadSyscallArg(ctx, 4);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::File) {
            return STATUS_INVALID_HANDLE;
        }

        auto write_iosb = [&](NtStatus st, uint32_t info) {
            if (io_status_ptr != 0) {
                arena.WriteValue(io_status_ptr, st);
                arena.WriteValue(io_status_ptr + 4, info);
            }
        };

        NtStatus status = STATUS_SUCCESS;
        int64_t new_val = 0;
        bool has_val = false;
        if (info_class == 14) { // FilePositionInformation
            if (buf_ptr == 0 || len < 8) {
                return STATUS_INVALID_PARAMETER;
            }
            if (!arena.ReadValue(buf_ptr, new_val)) {
                return STATUS_ACCESS_VIOLATION;
            }
            if (new_val < 0) {
                return STATUS_INVALID_PARAMETER;
            }
            {
                std::lock_guard<std::mutex> flock(obj->sync_mutex);
                obj->file_pos = static_cast<uint64_t>(new_val);
            }
            has_val = true;
        } else if (info_class == 20) { // FileEndOfFileInformation
            if (buf_ptr != 0 && len >= 8 && arena.ReadValue(buf_ptr, new_val) && new_val >= 0 &&
                new_val <= 64LL * 1024LL * 1024LL) {
                std::lock_guard<std::mutex> flock(obj->sync_mutex);
                obj->file_bytes.resize(static_cast<size_t>(new_val));
                has_val = true;
            }
        } else if (info_class == 4 || info_class == 13) {
            // FileBasicInformation (4), FileDispositionInformation (13): clean STATUS_SUCCESS
        }

        write_iosb(status, 0);
        {
            std::ostringstream oss;
            oss << "  NtSetInformationFile(h=0x" << std::hex << h
                << ", class=" << std::dec << info_class
                << ", len=" << len;
            if (has_val) {
                oss << ", val=" << new_val;
            }
            oss << ") -> 0x" << std::hex << status;
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        return status;
    });

    RegisterSyscall("NtQueryVolumeInformationFile", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr io_status_ptr = ReadSyscallArg(ctx, 1);
        const GuestAddr buf_ptr = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const uint32_t fs_class = ReadSyscallArg(ctx, 4);
        auto obj = LookupHandle(h);
        if (!obj) return STATUS_INVALID_HANDLE;

        auto write_iosb = [&](NtStatus st, uint32_t info) {
            if (io_status_ptr != 0) {
                arena.WriteValue(io_status_ptr, static_cast<uint32_t>(st));
                arena.WriteValue(io_status_ptr + 4u, info);
            }
        };

        constexpr NtStatus kInfoLengthMismatch = 0xC0000004u;
        constexpr NtStatus kBufferOverflow     = 0x80000005u;

        if (buf_ptr == 0) {
            write_iosb(STATUS_INVALID_PARAMETER, 0);
            return STATUS_INVALID_PARAMETER;
        }

        switch (fs_class) {
            case 1: { // FileFsVolumeInformation (18 + label_bytes)
                if (len < 18) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const std::string label = "MainOS";
                const uint32_t label_bytes = static_cast<uint32_t>(label.size() * 2);
                const uint32_t total = 18u + label_bytes;
                const uint32_t out_len = std::min(len, total);
                std::vector<uint8_t> info(out_len, 0);
                const uint64_t vtime = 132000000000000000ull;
                const uint32_t serial = 0x46465531u; // "FFU1"
                std::memcpy(info.data() + 0x00, &vtime, 8);
                std::memcpy(info.data() + 0x08, &serial, 4);
                std::memcpy(info.data() + 0x0C, &label_bytes, 4);
                info[0x10] = 0; // SupportsObjects
                if (out_len > 18) {
                    const uint32_t copy_bytes = std::min(label_bytes, (out_len - 18u) & ~1u);
                    for (uint32_t i = 0; i < copy_bytes / 2; ++i) {
                        const uint16_t ch = static_cast<uint8_t>(label[i]);
                        std::memcpy(info.data() + 18 + i * 2, &ch, 2);
                    }
                }
                arena.Write(buf_ptr, info.data(), out_len);
                const NtStatus st = (len < total) ? kBufferOverflow : STATUS_SUCCESS;
                write_iosb(st, out_len);
                return st;
            }
            case 3: { // FileFsSizeInformation (24 bytes)
                if (len < 24) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                uint8_t info[24]{};
                const uint64_t total_au = 0x400000ull;
                const uint64_t avail_au = 0x200000ull;
                const uint32_t spau = 8;
                const uint32_t bps = 512;
                std::memcpy(info + 0x00, &total_au, 8);
                std::memcpy(info + 0x08, &avail_au, 8);
                std::memcpy(info + 0x10, &spau, 4);
                std::memcpy(info + 0x14, &bps, 4);
                arena.Write(buf_ptr, info, sizeof(info));
                write_iosb(STATUS_SUCCESS, sizeof(info));
                return STATUS_SUCCESS;
            }
            case 4: { // FileFsDeviceInformation (8 bytes)
                if (len < 8) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                uint8_t info[8]{};
                const uint32_t dev_type = 0x00000007u; // FILE_DEVICE_DISK
                const uint32_t chars = 0x00000020u;    // FILE_DEVICE_IS_MOUNTED
                std::memcpy(info + 0x00, &dev_type, 4);
                std::memcpy(info + 0x04, &chars, 4);
                arena.Write(buf_ptr, info, sizeof(info));
                write_iosb(STATUS_SUCCESS, sizeof(info));
                return STATUS_SUCCESS;
            }
            case 5: { // FileFsAttributeInformation (12 + fsname_bytes)
                if (len < 12) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                const std::string fsname = "NTFS";
                const uint32_t fsname_bytes = static_cast<uint32_t>(fsname.size() * 2);
                const uint32_t total = 12u + fsname_bytes;
                const uint32_t out_len = std::min(len, total);
                std::vector<uint8_t> info(out_len, 0);
                const uint32_t fs_attrs = 0x0000000Fu;
                const uint32_t max_comp = 255;
                std::memcpy(info.data() + 0x00, &fs_attrs, 4);
                std::memcpy(info.data() + 0x04, &max_comp, 4);
                std::memcpy(info.data() + 0x08, &fsname_bytes, 4);
                if (out_len > 12) {
                    const uint32_t copy_bytes = std::min(fsname_bytes, (out_len - 12u) & ~1u);
                    for (uint32_t i = 0; i < copy_bytes / 2; ++i) {
                        const uint16_t ch = static_cast<uint8_t>(fsname[i]);
                        std::memcpy(info.data() + 12 + i * 2, &ch, 2);
                    }
                }
                arena.Write(buf_ptr, info.data(), out_len);
                const NtStatus st = (len < total) ? kBufferOverflow : STATUS_SUCCESS;
                write_iosb(st, out_len);
                return st;
            }
            case 7: { // FileFsFullSizeInformation (32 bytes)
                if (len < 32) { write_iosb(kInfoLengthMismatch, 0); return kInfoLengthMismatch; }
                uint8_t info[32]{};
                const uint64_t total_au = 0x400000ull;
                const uint64_t avail_au = 0x200000ull;
                const uint32_t spau = 8;
                const uint32_t bps = 512;
                std::memcpy(info + 0x00, &total_au, 8);
                std::memcpy(info + 0x08, &avail_au, 8);
                std::memcpy(info + 0x10, &avail_au, 8);
                std::memcpy(info + 0x18, &spau, 4);
                std::memcpy(info + 0x1C, &bps, 4);
                arena.Write(buf_ptr, info, sizeof(info));
                write_iosb(STATUS_SUCCESS, sizeof(info));
                return STATUS_SUCCESS;
            }
            default: {
                std::ostringstream oss;
                oss << "  NtQueryVolumeInformationFile(h=0x" << std::hex << h
                    << ", class=" << std::dec << fs_class
                    << ", len=" << len << ") [UNHANDLED]";
                Logger::Instance().Log(LogTag::SYSCALL, oss.str());
                write_iosb(STATUS_SUCCESS, 0);
                return STATUS_SUCCESS;
            }
        }
    });

    // --- Sync / Process ---
    RegisterSyscall("NtQueryPerformanceCounter", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        // NTSTATUS NtQueryPerformanceCounter(PLARGE_INTEGER PerformanceCounter, PLARGE_INTEGER PerformanceFrequency)
        const GuestAddr counter_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr freq_ptr = ReadSyscallArg(ctx, 1);
        if (counter_ptr == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        const int64_t ticks = QueryQpcTicks(); // 10 MHz
        const int64_t freq = 10000000LL;
        if (!arena.WriteValue(counter_ptr, ticks)) {
            return STATUS_ACCESS_VIOLATION;
        }
        if (freq_ptr != 0) {
            arena.WriteValue(freq_ptr, freq);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQuerySystemTime", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        // NTSTATUS NtQuerySystemTime(PLARGE_INTEGER SystemTime)
        const GuestAddr time_ptr = ReadSyscallArg(ctx, 0);
        if (time_ptr == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        constexpr int64_t kEpochDiffTicks = 116444736000000000LL;
        const auto now_sys = std::chrono::system_clock::now();
        const int64_t filetime =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now_sys.time_since_epoch()).count() / 100 +
            kEpochDiffTicks;
        if (!arena.WriteValue(time_ptr, filetime)) {
            return STATUS_ACCESS_VIOLATION;
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQuerySystemInformation", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t info_class = ReadSyscallArg(ctx, 0);
        const GuestAddr buf = ReadSyscallArg(ctx, 1);
        const uint32_t len = ReadSyscallArg(ctx, 2);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 3);
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  NtQuerySystemInformation(class=0x" << std::hex << info_class
                << ", buf=0x" << buf << ", len=0x" << len << ")";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        if (info_class == 0x37 && buf != 0 && len >= 8) { // SystemNumaProcessorMap
            const uint32_t highest_node = 0;
            const uint32_t mask = 0xFu; // 4 CPUs in node 0
            arena.WriteValue(buf, highest_node);
            arena.WriteValue(buf + 4, mask);
            if (ret_len_ptr) {
                const uint32_t rl = 8;
                arena.WriteValue(ret_len_ptr, rl);
            }
            return STATUS_SUCCESS;
        }
        if (info_class == 0 && buf != 0 && len >= 44) { // SystemBasicInformation (32-bit, 44 bytes)
            uint8_t sbi[44]{};
            const uint32_t timer_res = 156250u;
            const uint32_t page_size = kGuestPageSize;
            const uint32_t num_pages = 0x00080000u;
            const uint32_t low_page  = 1u;
            const uint32_t high_page = 0x00080000u;
            const uint32_t gran      = kNtAllocGranularity;
            const uint32_t min_va    = 0x00010000u;
            const uint32_t max_va    = 0x7FFEFFFFu;
            const uint32_t affinity  = 0x0Fu;
            std::memcpy(sbi + 4,  &timer_res, 4);
            std::memcpy(sbi + 8,  &page_size, 4);
            std::memcpy(sbi + 12, &num_pages, 4);
            std::memcpy(sbi + 16, &low_page,  4);
            std::memcpy(sbi + 20, &high_page, 4);
            std::memcpy(sbi + 24, &gran,      4);
            std::memcpy(sbi + 28, &min_va,    4);
            std::memcpy(sbi + 32, &max_va,    4);
            std::memcpy(sbi + 36, &affinity,  4);
            sbi[40] = 4; // NumberOfProcessors
            arena.Write(buf, sbi, sizeof(sbi));
            if (ret_len_ptr) {
                const uint32_t rl = sizeof(sbi);
                arena.WriteValue(ret_len_ptr, rl);
            }
            return STATUS_SUCCESS;
        }
        if (info_class == 1 && buf != 0 && len >= 12) { // SystemProcessorInformation (32-bit, 12 bytes)
            uint8_t spi[12]{};
            const uint16_t arch = 5u; // PROCESSOR_ARCHITECTURE_ARM
            const uint16_t level = 7u;
            const uint16_t max_procs = 4u;
            std::memcpy(spi + 0, &arch, 2);
            std::memcpy(spi + 2, &level, 2);
            std::memcpy(spi + 6, &max_procs, 2);
            arena.Write(buf, spi, sizeof(spi));
            if (ret_len_ptr) {
                const uint32_t rl = sizeof(spi);
                arena.WriteValue(ret_len_ptr, rl);
            }
            return STATUS_SUCCESS;
        }
        if (ret_len_ptr) {
            const uint32_t ret_len = 0;
            arena.WriteValue(ret_len_ptr, ret_len);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryInformationProcess", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t info_class = ReadSyscallArg(ctx, 1);
        const GuestAddr buf = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 4);
        if (info_class == 0 && buf != 0 && len >= 24) { // ProcessBasicInformation
            uint32_t pbi[6]{0, kPebBase, 0, 0, pid_, 0};
            arena.Write(buf, pbi, sizeof(pbi));
            if (ret_len_ptr) {
                const uint32_t rl = sizeof(pbi);
                arena.WriteValue(ret_len_ptr, rl);
            }
            return STATUS_SUCCESS;
        }
        if (info_class == 7 && buf != 0 && len >= 4) { // ProcessDebugPort
            const uint32_t port = 0;
            arena.WriteValue(buf, port);
            return STATUS_SUCCESS;
        }
        if (info_class == 36 && buf != 0 && len >= 4) { // ProcessCookie
            const uint32_t cookie = 0x5A3C9E17u;
            arena.WriteValue(buf, cookie);
            return STATUS_SUCCESS;
        }
        if (ret_len_ptr) {
            const uint32_t rl = 0;
            arena.WriteValue(ret_len_ptr, rl);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryInformationThread", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t info_class = ReadSyscallArg(ctx, 1);
        const GuestAddr info_buf = ReadSyscallArg(ctx, 2);
        const uint32_t info_len = ReadSyscallArg(ctx, 3);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 4);
        if (info_buf != 0 && info_len > 0) {
            std::vector<uint8_t> zeros(info_len, 0);
            arena.Write(info_buf, zeros.data(), info_len);
        }
        uint32_t ret_len = 0;
        if (info_class == 0 && info_buf != 0 && info_len >= 28) {
            // ThreadBasicInformation (32-bit: 28 bytes)
            const uint32_t exit_status = 0;
            const uint32_t teb_va = ctx.tpidrurw;
            const uint32_t pid = 100u;
            const uint32_t tid = CurrentTid();
            const uint32_t affinity = 1u;
            const uint32_t priority = 8u;
            const uint32_t base_priority = 8u;
            arena.WriteValue(info_buf + 0x00, exit_status);
            arena.WriteValue(info_buf + 0x04, teb_va);
            arena.WriteValue(info_buf + 0x08, pid);
            arena.WriteValue(info_buf + 0x0C, tid);
            arena.WriteValue(info_buf + 0x10, affinity);
            arena.WriteValue(info_buf + 0x14, priority);
            arena.WriteValue(info_buf + 0x18, base_priority);
            ret_len = 28;
        } else if (info_class == 1 && info_len >= 32) {
            // ThreadTimes (zeroed timestamps)
            ret_len = 32;
        } else if (info_class == 9 && info_buf != 0 && info_len >= 4) {
            // ThreadQuerySetWin32StartAddress
            arena.WriteValue(info_buf, 0u);
            ret_len = 4;
        } else if (info_class == 16 && info_buf != 0 && info_len >= 4) {
            // ThreadIsIoPending
            arena.WriteValue(info_buf, 0u);
            ret_len = 4;
        } else if (info_class == 23 && info_buf != 0 && info_len >= 16) {
            // ThreadCycleTime (0x17)
            const uint64_t cycles = 1000ULL;
            arena.WriteValue(info_buf + 0x00, cycles);
            arena.WriteValue(info_buf + 0x08, cycles);
            ret_len = 16;
        }
        if (ret_len_ptr != 0) {
            arena.WriteValue(ret_len_ptr, ret_len);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetInformationThread", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetInformationProcess", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t info_class = ReadSyscallArg(ctx, 1);
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "STUB NtSetInformationProcess(class=0x" << std::hex << info_class << ") -> STATUS_SUCCESS";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtTerminateProcess", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t code = ReadSyscallArg(ctx, 1);
        exit_code_.store(code, std::memory_order_release);
        std::ostringstream oss;
        oss << "NtTerminateProcess(exit_code=0x" << std::hex << code
            << ", lr=" << SymbolizeAddress(ctx.Lr()) << ")";
        if (code != 0) {
            oss << " stack=[";
            const GuestAddr sp = ctx.Sp();
            int shown = 0;
            for (uint32_t off = 0; off < 0x2000 && shown < 16; off += 4) {
                uint32_t w = 0;
                if (!arena.ReadValue(sp + off, w)) break;
                if (w >= 0x00100000u && w < 0x7F000000u && (w & 1u) != 0) {
                    const std::string sym = SymbolizeAddress(w);
                    if (sym.find('+') != std::string::npos &&
                        sym.find("ntdll.dll+") == std::string::npos &&
                        sym.find("KERNELBASE.dll+") == std::string::npos) {
                        if (shown > 0) oss << ", ";
                        oss << sym;
                        ++shown;
                    }
                }
            }
            oss << "]";
            std::fprintf(stderr, "  [NT] %s\n", oss.str().c_str());
        }
        Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        RequestStopAll();
        return STATUS_SUCCESS;
    });

    // --- Threading ---
    RegisterSyscall("NtCreateThreadEx", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr start_routine  = ReadSyscallArg(ctx, 4);
        const GuestAddr argument       = ReadSyscallArg(ctx, 5);
        const uint32_t create_flags    = ReadSyscallArg(ctx, 6);
        const uint32_t stack_reserve   = ReadSyscallArg(ctx, 8);
        const uint32_t stack_max       = ReadSyscallArg(ctx, 9);
        if (out_handle_ptr == 0 || start_routine == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        uint32_t h = 0;
        const NtStatus st = SpawnGuestThread(
            start_routine, argument, create_flags, stack_reserve, stack_max, &h, arena);
        if (st == STATUS_SUCCESS) {
            arena.WriteValue(out_handle_ptr, h);
        }
        return st;
    });

    RegisterSyscall("NtResumeThread", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr prev_ptr = ReadSyscallArg(ctx, 1);
        auto hobj = LookupHandle(h);
        if (!hobj || hobj->kind != KernelHandleObject::Kind::Thread) {
            return STATUS_INVALID_HANDLE;
        }
        std::shared_ptr<GuestThread> target;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            for (auto& wt : worker_threads_) {
                if (wt->tid == hobj->thread_id) {
                    target = wt;
                    break;
                }
            }
        }
        int32_t prev = 0;
        if (target) {
            std::lock_guard<std::mutex> slock(target->suspend_mutex);
            prev = target->suspend_count;
            if (target->suspend_count > 0) {
                target->suspend_count -= 1;
            }
            if (target->suspend_count == 0) {
                target->suspend_cv.notify_all();
            }
        }
        if (prev_ptr) {
            const uint32_t p = static_cast<uint32_t>(prev);
            arena.WriteValue(prev_ptr, p);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSuspendThread", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr prev_ptr = ReadSyscallArg(ctx, 1);
        auto hobj = LookupHandle(h);
        if (!hobj || hobj->kind != KernelHandleObject::Kind::Thread) {
            return STATUS_INVALID_HANDLE;
        }
        std::shared_ptr<GuestThread> target;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            for (auto& wt : worker_threads_) {
                if (wt->tid == hobj->thread_id) {
                    target = wt;
                    break;
                }
            }
        }
        int32_t prev = 0;
        if (target) {
            std::lock_guard<std::mutex> slock(target->suspend_mutex);
            prev = target->suspend_count;
            target->suspend_count += 1;
        }
        if (prev_ptr) {
            const uint32_t p = static_cast<uint32_t>(prev);
            arena.WriteValue(prev_ptr, p);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtTerminateThread", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const uint32_t code = ReadSyscallArg(ctx, 1);
        if (h == 0 || h == kCurrentThreadPseudoHandle) {
            if (auto* cur = static_cast<GuestThread*>(tls_current_guest_thread)) {
                cur->exit_code.store(code, std::memory_order_release);
                cur->exited.store(true, std::memory_order_release);
                if (cur->cpu) cur->cpu->RequestStop();
                return STATUS_SUCCESS;
            }
            exit_code_.store(code, std::memory_order_release);
            RequestStopAll();
            return STATUS_SUCCESS;
        }
        auto hobj = LookupHandle(h);
        if (!hobj || hobj->kind != KernelHandleObject::Kind::Thread) {
            return STATUS_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(threads_mutex_);
        for (auto& wt : worker_threads_) {
            if (wt->tid == hobj->thread_id) {
                wt->exit_code.store(code, std::memory_order_release);
                wt->exited.store(true, std::memory_order_release);
                if (wt->cpu) wt->cpu->RequestStop();
                wt->suspend_cv.notify_all();
                break;
            }
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtDelayExecution", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr interval_ptr = ReadSyscallArg(ctx, 1);
        bool infinite = false;
        bool immediate = false;
        std::chrono::steady_clock::time_point deadline{};
        if (!ComputeWaitDeadline(arena, interval_ptr, infinite, immediate, deadline)) {
            return STATUS_INVALID_PARAMETER;
        }
        if (immediate) {
            std::this_thread::yield();
            return STATUS_SUCCESS;
        }
        while (!terminated_.load(std::memory_order_acquire)) {
            const auto now = std::chrono::steady_clock::now();
            if (!infinite && now >= deadline) break;
            const auto slice = infinite
                                   ? std::chrono::milliseconds(10)
                                   : std::min<std::chrono::steady_clock::duration>(
                                         std::chrono::milliseconds(10), deadline - now);
            std::this_thread::sleep_for(slice);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtYieldExecution", [](CpuContext&, GuestArena&) -> NtStatus {
        std::this_thread::yield();
        return STATUS_SUCCESS;
    });

    // --- Synchronization (Event / Mutant / Semaphore / Wait) ---
    RegisterSyscall("NtCreateEvent", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const uint32_t event_type = ReadSyscallArg(ctx, 3);
        const uint32_t initial_state = ReadSyscallArg(ctx, 4);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = ReadObjectAttributesName(obj_attr_ptr);
        obj.manual_reset = (event_type == 0);
        obj.signaled = (initial_state != 0);
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtOpenEvent", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        const std::string name = ToLower(ReadObjectAttributesName(obj_attr_ptr));
        if (name.empty()) return STATUS_OBJECT_NAME_NOT_FOUND;
        auto ends_with = [](const std::string& s, const std::string& suffix) {
            return s.size() >= suffix.size() &&
                   s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
        };
        if (name == "dbwin_buffer_ready" || ends_with(name, "\\dbwin_buffer_ready")) {
            KernelHandleObject obj;
            obj.kind = KernelHandleObject::Kind::Event;
            obj.path_or_key = "DBWIN_BUFFER_READY";
            obj.manual_reset = true;
            obj.signaled = true;
            const uint32_t h = AllocHandle(std::move(obj));
            arena.WriteValue(out_handle_ptr, h);
            return STATUS_SUCCESS;
        }
        if (name == "dbwin_data_ready" || ends_with(name, "\\dbwin_data_ready")) {
            KernelHandleObject obj;
            obj.kind = KernelHandleObject::Kind::Event;
            obj.path_or_key = "DBWIN_DATA_READY";
            obj.manual_reset = false;
            obj.signaled = false;
            const uint32_t h = AllocHandle(std::move(obj));
            arena.WriteValue(out_handle_ptr, h);
            return STATUS_SUCCESS;
        }
        std::shared_ptr<KernelHandleObject> found;
        {
            std::lock_guard<std::mutex> lock(handles_mutex_);
            for (const auto& [_, hobj] : handles_) {
                if (hobj->kind == KernelHandleObject::Kind::Event &&
                    ToLower(hobj->path_or_key) == name) {
                    found = hobj;
                    break;
                }
            }
        }
        if (!found) return STATUS_OBJECT_NAME_NOT_FOUND;
        const uint32_t h = AllocHandlePtr(found);
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetEvent", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr prev_state_ptr = ReadSyscallArg(ctx, 1);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Event) return STATUS_INVALID_HANDLE;
        if (obj->path_or_key == "DBWIN_DATA_READY" && dbwin_buffer_va_ != 0) {
            char buf[4092]{};
            if (arena.Read(dbwin_buffer_va_ + 4u, buf, sizeof(buf)) == STATUS_SUCCESS) {
                const size_t n = strnlen(buf, sizeof(buf));
                if (n > 0) {
                    RecordDebugString(std::string(buf, n));
                }
            }
        }
        uint32_t prev = 0;
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            prev = obj->signaled ? 1u : 0u;
            obj->signaled = true;
        }
        if (prev_state_ptr) {
            arena.WriteValue(prev_state_ptr, prev);
        }
        wait_cv_.notify_all();
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtResetEvent", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr prev_state_ptr = ReadSyscallArg(ctx, 1);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Event) return STATUS_INVALID_HANDLE;
        if (obj->path_or_key == "DBWIN_DATA_READY" && dbwin_buffer_va_ != 0) {
            char buf[4092]{};
            if (arena.Read(dbwin_buffer_va_ + 4u, buf, sizeof(buf)) == STATUS_SUCCESS) {
                const size_t n = strnlen(buf, sizeof(buf));
                if (n > 0) {
                    RecordDebugString(std::string(buf, n));
                }
            }
        }
        uint32_t prev = 0;
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            prev = obj->signaled ? 1u : 0u;
            obj->signaled = false;
        }
        if (prev_state_ptr) {
            arena.WriteValue(prev_state_ptr, prev);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtClearEvent", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Event) return STATUS_INVALID_HANDLE;
        std::lock_guard<std::mutex> lock(wait_mutex_);
        obj->signaled = false;
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtPulseEvent", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr prev_state_ptr = ReadSyscallArg(ctx, 1);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Event) return STATUS_INVALID_HANDLE;
        if (obj->path_or_key == "DBWIN_DATA_READY" && dbwin_buffer_va_ != 0) {
            char buf[4092]{};
            if (arena.Read(dbwin_buffer_va_ + 4u, buf, sizeof(buf)) == STATUS_SUCCESS) {
                const size_t n = strnlen(buf, sizeof(buf));
                if (n > 0) {
                    RecordDebugString(std::string(buf, n));
                }
            }
        }
        uint32_t prev = 0;
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            prev = obj->signaled ? 1u : 0u;
            obj->signaled = true;
        }
        wait_cv_.notify_all();
        std::this_thread::yield();
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            obj->signaled = false;
        }
        if (prev_state_ptr) {
            arena.WriteValue(prev_state_ptr, prev);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCreateMutant", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const uint32_t initial_owner = ReadSyscallArg(ctx, 3);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Mutant;
        obj.path_or_key = ReadObjectAttributesName(obj_attr_ptr);
        if (initial_owner != 0) {
            obj.owner_tid = CurrentTid();
            obj.recursion_count = 1;
            obj.signaled = false;
        } else {
            obj.owner_tid = 0;
            obj.recursion_count = 0;
            obj.signaled = true;
        }
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtReleaseMutant", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr prev_count_ptr = ReadSyscallArg(ctx, 1);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Mutant) return STATUS_INVALID_HANDLE;
        int32_t prev = 0;
        bool released = false;
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            if (obj->owner_tid != CurrentTid()) {
                return STATUS_MUTANT_NOT_OWNED;
            }
            prev = obj->recursion_count;
            obj->recursion_count -= 1;
            if (obj->recursion_count <= 0) {
                obj->recursion_count = 0;
                obj->owner_tid = 0;
                obj->signaled = true;
                released = true;
            }
        }
        if (prev_count_ptr) {
            const uint32_t p = static_cast<uint32_t>(prev);
            arena.WriteValue(prev_count_ptr, p);
        }
        if (released) {
            wait_cv_.notify_all();
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCreateSemaphore", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const int32_t initial_count = static_cast<int32_t>(ReadSyscallArg(ctx, 3));
        const int32_t max_count = static_cast<int32_t>(ReadSyscallArg(ctx, 4));
        if (out_handle_ptr == 0 || max_count <= 0 || initial_count < 0 || initial_count > max_count) {
            return STATUS_INVALID_PARAMETER;
        }
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Semaphore;
        obj.path_or_key = ReadObjectAttributesName(obj_attr_ptr);
        obj.sem_count = initial_count;
        obj.sem_max = max_count;
        obj.signaled = (initial_count > 0);
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtOpenSemaphore", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        const std::string raw_name = ReadObjectAttributesName(obj_attr_ptr);
        const std::string name = ToLower(raw_name);
        Logger::Instance().Log(LogTag::SYSCALL, "NtOpenSemaphore name=\"" + raw_name + "\"");
        if (name.empty()) return STATUS_OBJECT_NAME_NOT_FOUND;
        std::shared_ptr<KernelHandleObject> found;
        {
            std::lock_guard<std::mutex> lock(handles_mutex_);
            for (const auto& [_, hobj] : handles_) {
                if (hobj->kind == KernelHandleObject::Kind::Semaphore &&
                    ToLower(hobj->path_or_key) == name) {
                    found = hobj;
                    break;
                }
            }
        }
        if (!found) return STATUS_OBJECT_NAME_NOT_FOUND;
        const uint32_t h = AllocHandlePtr(found);
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtReleaseSemaphore", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const int32_t release_count = static_cast<int32_t>(ReadSyscallArg(ctx, 1));
        const GuestAddr prev_count_ptr = ReadSyscallArg(ctx, 2);
        if (release_count <= 0) return STATUS_INVALID_PARAMETER;
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Semaphore) return STATUS_INVALID_HANDLE;
        int32_t prev = 0;
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            prev = obj->sem_count;
            if (static_cast<int64_t>(obj->sem_count) + release_count > obj->sem_max) {
                return STATUS_SEMAPHORE_LIMIT_EXCEEDED;
            }
            obj->sem_count += release_count;
            obj->signaled = (obj->sem_count > 0);
        }
        if (prev_count_ptr) {
            const uint32_t p = static_cast<uint32_t>(prev);
            arena.WriteValue(prev_count_ptr, p);
        }
        wait_cv_.notify_all();
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtWaitForSingleObject", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr timeout_ptr = ReadSyscallArg(ctx, 2);
        auto obj = LookupHandle(h);
        if (!obj) return STATUS_INVALID_HANDLE;
        return WaitForHandles({obj}, /*wait_all=*/false, timeout_ptr);
    });

    RegisterSyscall("NtWaitForMultipleObjects", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t count = ReadSyscallArg(ctx, 0);
        const GuestAddr handles_ptr = ReadSyscallArg(ctx, 1);
        const uint32_t wait_type = ReadSyscallArg(ctx, 2);
        const GuestAddr timeout_ptr = ReadSyscallArg(ctx, 4);
        if (count == 0 || count > 64 || handles_ptr == 0 || wait_type > 1) {
            return STATUS_INVALID_PARAMETER;
        }
        std::vector<std::shared_ptr<KernelHandleObject>> objs;
        objs.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t h = 0;
            if (!arena.ReadValue(handles_ptr + i * 4u, h)) {
                return STATUS_ACCESS_VIOLATION;
            }
            auto obj = LookupHandle(h);
            if (!obj) return STATUS_INVALID_HANDLE;
            objs.push_back(std::move(obj));
        }
        return WaitForHandles(objs, /*wait_all=*/(wait_type == 0), timeout_ptr);
    });

    // --- Registry (read-only RegfHive + in-memory write overlay) ---
    auto open_key_common = [this](CpuContext& ctx, GuestArena& arena, const char* call_name) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        std::string nt_path = ReadObjectAttributesName(obj_attr_ptr);
        // Resolve relative key path against OBJECT_ATTRIBUTES.RootDirectory (+4)
        GuestAddr root_dir_handle = 0;
        if (obj_attr_ptr != 0 && arena.ReadValue(obj_attr_ptr + 4, root_dir_handle) && root_dir_handle != 0) {
            auto root_obj = LookupHandle(root_dir_handle);
            if (root_obj && root_obj->kind == KernelHandleObject::Kind::RegistryKey) {
                if (root_obj->hive_name == "MACHINE") {
                    nt_path = "\\REGISTRY\\MACHINE\\" + nt_path;
                } else {
                    nt_path = "\\REGISTRY\\MACHINE\\" + root_obj->hive_name +
                              (root_obj->path_or_key.empty() ? "" : "\\" + root_obj->path_or_key) +
                              (nt_path.empty() ? "" : "\\" + nt_path);
                }
            }
        }
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL, std::string("  ") + call_name + " path=\"" + nt_path + "\"");
        }
        // Support opening the \REGISTRY\MACHINE root handle itself
        std::string lc = ToLower(nt_path);
        while (!lc.empty() && lc.back() == '\\') lc.pop_back();
        if (lc == "\\registry\\machine") {
            KernelHandleObject obj;
            obj.kind = KernelHandleObject::Kind::RegistryKey;
            obj.hive_name = "MACHINE";
            const uint32_t h = AllocHandle(std::move(obj));
            arena.WriteValue(out_handle_ptr, h);
            return STATUS_SUCCESS;
        }
        std::string hive, subkey;
        if (!ParseRegistryNtPath(nt_path, hive, subkey)) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        while (!subkey.empty() && subkey.back() == '\\') subkey.pop_back();
        bool in_overlay = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            in_overlay = overlay_reg_keys_.count(MakeRegKeyId(hive, subkey)) > 0;
        }
        const bool in_hive = reg_reader_ && reg_reader_->KeyExists(hive, subkey);
        if (!in_overlay && !in_hive) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::RegistryKey;
        obj.hive_name = std::move(hive);
        obj.path_or_key = std::move(subkey);
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    };

    RegisterSyscall("NtOpenKey", [open_key_common](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        return open_key_common(ctx, arena, "NtOpenKey");
    });

    RegisterSyscall("NtOpenKeyEx", [open_key_common](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        return open_key_common(ctx, arena, "NtOpenKeyEx");
    });

    RegisterSyscall("NtCreateKey", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr   = ReadSyscallArg(ctx, 2);
        const GuestAddr disp_ptr       = ReadSyscallArg(ctx, 6);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        const std::string nt_path = ReadObjectAttributesName(obj_attr_ptr);
        std::string hive, subkey;
        if (!ParseRegistryNtPath(nt_path, hive, subkey)) {
            hive = "OVERLAY";
            subkey = nt_path;
        }
        const std::string key_id = MakeRegKeyId(hive, subkey);
        bool exists = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            exists = (overlay_reg_keys_.count(key_id) > 0);
            overlay_reg_keys_[key_id] = true;
        }
        if (!exists && reg_reader_ && reg_reader_->KeyExists(hive, subkey)) {
            exists = true;
        }
        if (disp_ptr != 0) {
            const uint32_t disp = exists ? 2u /* REG_OPENED_EXISTING_KEY */ : 1u /* REG_CREATED_NEW_KEY */;
            arena.WriteValue(disp_ptr, disp);
        }
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::RegistryKey;
        obj.hive_name = std::move(hive);
        obj.path_or_key = std::move(subkey);
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        Logger::Instance().Log(LogTag::REG,
            "NtCreateKey path=\"" + nt_path + "\" -> handle=0x" + std::to_string(h) +
            (exists ? " (opened)" : " (created overlay)"));
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetValueKey", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr val_name_ptr = ReadSyscallArg(ctx, 1);
        const uint32_t type = ReadSyscallArg(ctx, 3);
        const GuestAddr data_ptr = ReadSyscallArg(ctx, 4);
        const uint32_t data_size = ReadSyscallArg(ctx, 5);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::RegistryKey) {
            return STATUS_INVALID_HANDLE;
        }
        const std::string val_name = ReadUnicodeString(val_name_ptr);
        OverlayRegValue ov;
        ov.deleted = false;
        ov.type = type;
        if (data_size > 0 && data_ptr != 0) {
            ov.data.resize(data_size);
            if (arena.Read(data_ptr, ov.data.data(), data_size) != STATUS_SUCCESS) {
                return STATUS_ACCESS_VIOLATION;
            }
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            overlay_reg_values_[MakeRegValueId(obj->hive_name, obj->path_or_key, val_name)] = std::move(ov);
        }
        Logger::Instance().Log(LogTag::REG,
            "NtSetValueKey key=\"" + obj->path_or_key + "\" value=\"" + val_name +
            "\" type=" + std::to_string(type) + " size=" + std::to_string(data_size) + " -> overlay");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtDeleteValueKey", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr val_name_ptr = ReadSyscallArg(ctx, 1);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::RegistryKey) {
            return STATUS_INVALID_HANDLE;
        }
        const std::string val_name = ReadUnicodeString(val_name_ptr);
        OverlayRegValue ov;
        ov.deleted = true;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            overlay_reg_values_[MakeRegValueId(obj->hive_name, obj->path_or_key, val_name)] = std::move(ov);
        }
        Logger::Instance().Log(LogTag::REG,
            "NtDeleteValueKey key=\"" + obj->path_or_key + "\" value=\"" + val_name + "\" -> tombstone");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtNotifyChangeKey", [](CpuContext&, GuestArena&) -> NtStatus {
        return 0x00000103u; // STATUS_PENDING (async registry watch stub)
    });

    RegisterSyscall("NtQueryMultipleValueKey", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    });

    RegisterSyscall("NtQueryValueKey", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr val_name_ptr = ReadSyscallArg(ctx, 1);
        const uint32_t info_class = ReadSyscallArg(ctx, 2);
        const GuestAddr out_buf = ReadSyscallArg(ctx, 3);
        const uint32_t out_len = ReadSyscallArg(ctx, 4);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 5);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::RegistryKey) {
            return STATUS_INVALID_HANDLE;
        }
        const std::string val_name = ReadUnicodeString(val_name_ptr);
        uint32_t type = 0;
        std::vector<uint8_t> data;
        const std::string vid = MakeRegValueId(obj->hive_name, obj->path_or_key, val_name);
        bool found_overlay = false;
        bool deleted_overlay = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            auto oit = overlay_reg_values_.find(vid);
            if (oit != overlay_reg_values_.end()) {
                found_overlay = true;
                deleted_overlay = oit->second.deleted;
                if (!deleted_overlay) {
                    type = oit->second.type;
                    data = oit->second.data;
                }
            }
        }
        if (found_overlay) {
            if (deleted_overlay) {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }
        } else if (!reg_reader_ || !reg_reader_->QueryValue(obj->hive_name, obj->path_or_key, val_name, type, data)) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        if (info_class == 2) { // KeyValuePartialInformation (12 + data)
            const uint32_t needed = 12u + static_cast<uint32_t>(data.size());
            if (ret_len_ptr) arena.WriteValue(ret_len_ptr, needed);
            if (out_len < needed || out_buf == 0) return STATUS_BUFFER_TOO_SMALL;
            const uint32_t hdr[3]{0, type, static_cast<uint32_t>(data.size())};
            arena.Write(out_buf, hdr, sizeof(hdr));
            if (!data.empty()) arena.Write(out_buf + 12u, data.data(), static_cast<uint32_t>(data.size()));
            return STATUS_SUCCESS;
        }
        return STATUS_NOT_IMPLEMENTED;
    });

    RegisterSyscall("NtEnumerateValueKey", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t key_handle = ReadSyscallArg(ctx, 0);
        const uint32_t index = ReadSyscallArg(ctx, 1);
        const uint32_t info_class = ReadSyscallArg(ctx, 2);
        const GuestAddr info_buf = ReadSyscallArg(ctx, 3);
        const uint32_t info_len = ReadSyscallArg(ctx, 4);
        const GuestAddr res_len_ptr = ReadSyscallArg(ctx, 5);
        auto obj = LookupHandle(key_handle);
        if (!obj || obj->kind != KernelHandleObject::Kind::RegistryKey) {
            return STATUS_INVALID_HANDLE;
        }
        std::vector<IRegistryReader::ValueEntry> vals;
        if (!reg_reader_ || !reg_reader_->EnumValues(obj->hive_name, obj->path_or_key, vals) ||
            index >= vals.size()) {
            return 0x8000001Au; // STATUS_NO_MORE_ENTRIES
        }
        const auto& val = vals[index];
        const uint32_t name_bytes = static_cast<uint32_t>(val.name.size() * 2u);
        const uint32_t data_bytes = static_cast<uint32_t>(val.data.size());
        if (info_class == 0) { // KeyValueBasicInformation: TitleIndex(4), Type(4), NameLength(4), Name[]
            const uint32_t needed = 12u + name_bytes;
            if (res_len_ptr != 0) arena.WriteValue(res_len_ptr, needed);
            if (info_buf == 0 || info_len < 12u) return STATUS_BUFFER_TOO_SMALL;
            std::vector<uint8_t> out(std::min(info_len, needed), 0);
            std::memcpy(out.data() + 4, &val.type, 4);
            std::memcpy(out.data() + 8, &name_bytes, 4);
            for (size_t i = 0; i < val.name.size() && 12u + i * 2u + 1u < out.size(); ++i) {
                out[12u + i * 2u] = static_cast<uint8_t>(val.name[i]);
            }
            arena.WriteDirect(info_buf, out.data(), out.size());
            return info_len < needed ? 0x80000005u : STATUS_SUCCESS;
        }
        if (info_class == 1) { // KeyValueFullInformation: TitleIndex(4), Type(4), DataOffset(4), DataLength(4), NameLength(4), Name[], [align4], Data[]
            const uint32_t data_offset = (20u + name_bytes + 3u) & ~3u;
            const uint32_t needed = data_offset + data_bytes;
            if (res_len_ptr != 0) arena.WriteValue(res_len_ptr, needed);
            if (info_buf == 0 || info_len < 20u) return STATUS_BUFFER_TOO_SMALL;
            std::vector<uint8_t> out(std::min(info_len, needed), 0);
            std::memcpy(out.data() + 4, &val.type, 4);
            std::memcpy(out.data() + 8, &data_offset, 4);
            std::memcpy(out.data() + 12, &data_bytes, 4);
            std::memcpy(out.data() + 16, &name_bytes, 4);
            for (size_t i = 0; i < val.name.size() && 20u + i * 2u + 1u < out.size(); ++i) {
                out[20u + i * 2u] = static_cast<uint8_t>(val.name[i]);
            }
            if (data_bytes > 0 && out.size() > data_offset) {
                const uint32_t copy_len = std::min(data_bytes, static_cast<uint32_t>(out.size() - data_offset));
                std::memcpy(out.data() + data_offset, val.data.data(), copy_len);
            }
            arena.WriteDirect(info_buf, out.data(), out.size());
            return info_len < needed ? 0x80000005u : STATUS_SUCCESS;
        }
        if (info_class == 2) { // KeyValuePartialInformation: TitleIndex(4), Type(4), DataLength(4), Data[]
            const uint32_t needed = 12u + data_bytes;
            if (res_len_ptr != 0) arena.WriteValue(res_len_ptr, needed);
            if (info_buf == 0 || info_len < 12u) return STATUS_BUFFER_TOO_SMALL;
            std::vector<uint8_t> out(std::min(info_len, needed), 0);
            std::memcpy(out.data() + 4, &val.type, 4);
            std::memcpy(out.data() + 8, &data_bytes, 4);
            if (data_bytes > 0 && out.size() > 12u) {
                const uint32_t copy_len = std::min(data_bytes, static_cast<uint32_t>(out.size() - 12u));
                std::memcpy(out.data() + 12u, val.data.data(), copy_len);
            }
            arena.WriteDirect(info_buf, out.data(), out.size());
            return info_len < needed ? 0x80000005u : STATUS_SUCCESS;
        }
        return 0x8000001Au;
    });

    RegisterSyscall("NtEnumerateKey", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t key_handle = ReadSyscallArg(ctx, 0);
        const uint32_t index = ReadSyscallArg(ctx, 1);
        const uint32_t info_class = ReadSyscallArg(ctx, 2);
        const GuestAddr info_buf = ReadSyscallArg(ctx, 3);
        const uint32_t info_len = ReadSyscallArg(ctx, 4);
        const GuestAddr res_len_ptr = ReadSyscallArg(ctx, 5);
        auto obj = LookupHandle(key_handle);
        if (!obj || obj->kind != KernelHandleObject::Kind::RegistryKey) {
            return STATUS_INVALID_HANDLE;
        }
        std::vector<std::string> subkeys;
        if (!reg_reader_ || !reg_reader_->EnumSubkeys(obj->hive_name, obj->path_or_key, subkeys) ||
            index >= subkeys.size()) {
            return 0x8000001Au; // STATUS_NO_MORE_ENTRIES
        }
        const std::string& name = subkeys[index];
        const uint32_t name_bytes = static_cast<uint32_t>(name.size() * 2u);
        if (info_class == 0) { // KeyBasicInformation: LastWriteTime(8), TitleIndex(4), NameLength(4), Name[]
            const uint32_t needed = 16u + name_bytes;
            if (res_len_ptr != 0) arena.WriteValue(res_len_ptr, needed);
            if (info_buf == 0 || info_len < 16u) return STATUS_BUFFER_TOO_SMALL;
            std::vector<uint8_t> out(std::min(info_len, needed), 0);
            std::memcpy(out.data() + 12, &name_bytes, 4);
            for (size_t i = 0; i < name.size() && 16u + i * 2u + 1u < out.size(); ++i) {
                out[16u + i * 2u] = static_cast<uint8_t>(name[i]);
            }
            arena.WriteDirect(info_buf, out.data(), out.size());
            return info_len < needed ? 0x80000005u : STATUS_SUCCESS;
        }
        if (info_class == 3) { // KeyNameInformation: NameLength(4), Name[]
            const uint32_t needed = 4u + name_bytes;
            if (res_len_ptr != 0) arena.WriteValue(res_len_ptr, needed);
            if (info_buf == 0 || info_len < 4u) return STATUS_BUFFER_TOO_SMALL;
            std::vector<uint8_t> out(std::min(info_len, needed), 0);
            std::memcpy(out.data(), &name_bytes, 4);
            for (size_t i = 0; i < name.size() && 4u + i * 2u + 1u < out.size(); ++i) {
                out[4u + i * 2u] = static_cast<uint8_t>(name[i]);
            }
            arena.WriteDirect(info_buf, out.data(), out.size());
            return info_len < needed ? 0x80000005u : STATUS_SUCCESS;
        }
        return 0x8000001Au;
    });

    RegisterSyscall("NtQueryKey", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const uint32_t info_class = ReadSyscallArg(ctx, 1);
        const GuestAddr buf = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const GuestAddr res_len_ptr = ReadSyscallArg(ctx, 4);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::RegistryKey) return STATUS_INVALID_HANDLE;
        std::vector<std::string> subkeys;
        if (reg_reader_) reg_reader_->EnumSubkeys(obj->hive_name, obj->path_or_key, subkeys);
        std::string leaf = obj->path_or_key;
        const size_t bs = leaf.find_last_of('\\');
        if (bs != std::string::npos) leaf = leaf.substr(bs + 1);
        std::string full = "\\REGISTRY\\" + obj->hive_name;
        if (!obj->path_or_key.empty()) full += "\\" + obj->path_or_key;
        auto put16 = [](std::vector<uint8_t>& o, const std::string& n) {
            for (char c : n) { o.push_back(static_cast<uint8_t>(c)); o.push_back(0); }
        };
        auto u32 = [](std::vector<uint8_t>& o, uint32_t v) {
            for (int i = 0; i < 4; ++i) o.push_back(static_cast<uint8_t>(v >> (8 * i)));
        };
        std::vector<uint8_t> out;
        const uint32_t kLastWrite[2] = {0, 0};
        auto lw = [&]() { u32(out, kLastWrite[0]); u32(out, kLastWrite[1]); };
        switch (info_class) {
            case 0: // KeyBasicInformation
                lw(); u32(out, 0); u32(out, static_cast<uint32_t>(leaf.size() * 2)); put16(out, leaf); break;
            case 1: // KeyNodeInformation
                lw(); u32(out, 0); u32(out, 24 + static_cast<uint32_t>(leaf.size() * 2)); u32(out, 0);
                u32(out, static_cast<uint32_t>(leaf.size() * 2)); put16(out, leaf); break;
            case 2: { // KeyFullInformation
                uint32_t maxname = 0;
                for (const auto& k : subkeys) maxname = std::max<uint32_t>(maxname, static_cast<uint32_t>(k.size() * 2));
                lw(); u32(out, 0); u32(out, 44); u32(out, 0);
                u32(out, static_cast<uint32_t>(subkeys.size())); u32(out, maxname); u32(out, 0);
                u32(out, 0); u32(out, 0); u32(out, 0); break;
            }
            case 3: // KeyNameInformation
                u32(out, static_cast<uint32_t>(full.size() * 2)); put16(out, full); break;
            default:
                return STATUS_INVALID_PARAMETER;
        }
        if (res_len_ptr != 0) arena.WriteValue(res_len_ptr, static_cast<uint32_t>(out.size()));
        const uint32_t fixed = (info_class == 0) ? 16u : (info_class == 1) ? 24u : (info_class == 2) ? 44u : 4u;
        if (buf == 0 || len < fixed) return STATUS_BUFFER_TOO_SMALL;
        const uint32_t n = std::min<uint32_t>(len, static_cast<uint32_t>(out.size()));
        arena.WriteDirect(buf, out.data(), n);
        return len < out.size() ? 0x80000005u : STATUS_SUCCESS; // STATUS_BUFFER_OVERFLOW
    });

    // Timers modelled as Event objects signaled by a helper thread.
    RegisterSyscall("NtCreateTimer", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const uint32_t timer_type = ReadSyscallArg(ctx, 3); // 0 notification, 1 synchronization
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = ReadObjectAttributesName(obj_attr_ptr);
        obj.manual_reset = (timer_type == 0);
        obj.signaled = false;
        arena.WriteValue(out_handle_ptr, AllocHandle(std::move(obj)));
        return STATUS_SUCCESS;
    });

    auto set_timer = [this](GuestArena& arena, uint32_t h, GuestAddr due_ptr, uint32_t period_ms, GuestAddr prev_ptr) -> NtStatus {
        static std::mutex gen_mutex;
        static std::map<KernelHandleObject*, std::shared_ptr<std::atomic<uint64_t>>> gens;
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Event || due_ptr == 0) return STATUS_INVALID_HANDLE;
        int64_t due = 0;
        arena.ReadValue(due_ptr, due);
        const int64_t delay_us = due < 0 ? (-due) / 10 : 0; // absolute times fire immediately
        std::shared_ptr<std::atomic<uint64_t>> gen;
        {
            std::lock_guard<std::mutex> g(gen_mutex);
            auto& slot = gens[obj.get()];
            if (!slot) slot = std::make_shared<std::atomic<uint64_t>>(0);
            gen = slot;
        }
        uint32_t prev;
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            prev = obj->signaled ? 1u : 0u;
            obj->signaled = false;
        }
        if (prev_ptr) arena.WriteValue(prev_ptr, static_cast<uint8_t>(prev));
        const uint64_t my = ++(*gen);
        std::thread([this, obj, gen, my, delay_us, period_ms]() {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
            do {
                if (gen->load() != my) return;
                { std::lock_guard<std::mutex> lock(wait_mutex_); obj->signaled = true; }
                wait_cv_.notify_all();
                if (period_ms == 0) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(period_ms));
            } while (gen->load() == my);
        }).detach();
        return STATUS_SUCCESS;
    };
    RegisterSyscall("NtSetTimer", [this, set_timer](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        return set_timer(arena, ReadSyscallArg(ctx, 0), ReadSyscallArg(ctx, 1), ReadSyscallArg(ctx, 5), ReadSyscallArg(ctx, 6));
    });
    // NtSetTimerEx(Handle, Class, Info, Length); class 0 = TIMER_SET_COALESCABLE_TIMER_INFO (32-bit)
    RegisterSyscall("NtSetTimerEx", [this, set_timer](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const uint32_t cls = ReadSyscallArg(ctx, 1);
        const GuestAddr info = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        if (cls != 0) return 0xC0000003u;
        if (info == 0 || len < 0x20) return 0xC0000004u;
        uint32_t period = 0, prev_ptr = 0;
        arena.ReadValue(info + 0x14, period);
        arena.ReadValue(info + 0x1c, prev_ptr);
        return set_timer(arena, h, info, period, prev_ptr);
    });

    RegisterSyscall("NtCancelTimer", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr state_ptr = ReadSyscallArg(ctx, 1);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::Event) return STATUS_INVALID_HANDLE;
        // Generation bump happens lazily: mark unsignaled; periodic threads exit on next SetTimer/Cancel.
        uint32_t prev;
        { std::lock_guard<std::mutex> lock(wait_mutex_); prev = obj->signaled ? 1u : 0u; obj->signaled = false; }
        if (state_ptr) arena.WriteValue(state_ptr, prev);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryDefaultLocale", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_lcid_ptr = ReadSyscallArg(ctx, 1);
        if (out_lcid_ptr != 0) {
            arena.WriteValue<uint32_t>(out_lcid_ptr, 0x0409u); // en-US
        }
        return STATUS_SUCCESS;
    });

    // --- Object Manager & Sections ---
    RegisterSyscall("NtCreateSection", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr max_size_ptr = ReadSyscallArg(ctx, 3);
        const uint32_t alloc_attrs = ReadSyscallArg(ctx, 5);
        const uint32_t file_handle = ReadSyscallArg(ctx, 6);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject sec;
        sec.kind = KernelHandleObject::Kind::Section;
        sec.section_is_image = (alloc_attrs & 0x01000000u) != 0; // SEC_IMAGE
        if (file_handle != 0) {
            auto fobj = LookupHandle(file_handle);
            if (!fobj || fobj->kind != KernelHandleObject::Kind::File) {
                return STATUS_INVALID_HANDLE;
            }
            std::lock_guard<std::mutex> flock(fobj->sync_mutex);
            sec.file_bytes = fobj->file_bytes;
            sec.path_or_key = fobj->path_or_key;
        } else if (max_size_ptr != 0) {
            uint64_t max_sz = 0;
            if (arena.ReadValue(max_size_ptr, max_sz) && max_sz > 0) {
                constexpr uint64_t kMaxAnonSection = 64ULL * 1024ULL * 1024ULL;
                const uint64_t clamped = std::min<uint64_t>(max_sz, kMaxAnonSection);
                sec.section_max_size = (clamped + kGuestPageMask) & ~static_cast<uint64_t>(kGuestPageMask);
            }
        }
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL,
                "  NtCreateSection(image=" + std::string(sec.section_is_image ? "yes" : "no") +
                ", file=\"" + sec.path_or_key + "\", bytes=" + std::to_string(sec.file_bytes.size()) +
                ", max_sz=" + std::to_string(sec.section_max_size) + ")");
        }
        const uint32_t h = AllocHandle(std::move(sec));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtMapViewOfSection", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t sec_handle = ReadSyscallArg(ctx, 0);
        const GuestAddr base_ptr_addr = ReadSyscallArg(ctx, 2);
        const GuestAddr view_size_ptr = ReadSyscallArg(ctx, 6);
        auto sec = LookupHandle(sec_handle);
        if (!sec || sec->kind != KernelHandleObject::Kind::Section || base_ptr_addr == 0) {
            return STATUS_INVALID_HANDLE;
        }
        GuestAddr req_base = 0;
        arena.ReadValue(base_ptr_addr, req_base);

        if (sec->section_is_image && sec->file_bytes.size() >= sizeof(ImageDosHeader)) {
            const uint8_t* data = sec->file_bytes.data();
            const size_t size = sec->file_bytes.size();
            ImageDosHeader dos{};
            std::memcpy(&dos, data, sizeof(dos));
            if (dos.e_magic != IMAGE_DOS_SIGNATURE ||
                static_cast<size_t>(dos.e_lfanew) + sizeof(ImageNtHeaders32) > size) {
                return 0xC000012Fu; // STATUS_INVALID_IMAGE_NOT_MZ
            }
            ImageNtHeaders32 nt{};
            std::memcpy(&nt, data + dos.e_lfanew, sizeof(nt));
            if (nt.Signature != IMAGE_NT_SIGNATURE ||
                nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
                return 0xC000012Fu;
            }
            GuestAddr target_base = req_base ? req_base : nt.OptionalHeader.ImageBase;
            bool relocated = false;
            if (target_base == 0 || (arena.GetPageFlags(target_base) & kPageReserved) != 0) {
                target_base = 0;
                relocated = true;
            }
            if (arena.Reserve(target_base, nt.OptionalHeader.SizeOfImage) != STATUS_SUCCESS) {
                return STATUS_NO_MEMORY;
            }
            const uint32_t hdr_size = std::min<uint32_t>(nt.OptionalHeader.SizeOfHeaders, static_cast<uint32_t>(size));
            arena.Commit(target_base, std::max<uint32_t>(hdr_size, kGuestPageSize), kPageRead);
            arena.WriteDirect(target_base, data, hdr_size);

            const size_t sec_off = static_cast<size_t>(dos.e_lfanew) + 4u +
                                   sizeof(ImageFileHeader) + nt.FileHeader.SizeOfOptionalHeader;
            for (uint16_t i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
                if (sec_off + (i + 1) * sizeof(ImageSectionHeader) > size) break;
                ImageSectionHeader sh{};
                std::memcpy(&sh, data + sec_off + i * sizeof(ImageSectionHeader), sizeof(sh));
                const uint32_t msz = std::max(sh.VirtualSize, sh.SizeOfRawData);
                if (msz == 0) continue;
                PageFlags flags = kPageNone;
                if (sh.Characteristics & IMAGE_SCN_MEM_READ)    flags = flags | kPageRead;
                if (sh.Characteristics & IMAGE_SCN_MEM_WRITE)   flags = flags | kPageWrite;
                if (sh.Characteristics & IMAGE_SCN_MEM_EXECUTE) flags = flags | kPageExec;
                if (flags == kPageNone) flags = kPageRead;
                arena.Commit(target_base + sh.VirtualAddress, msz, flags);
                if (sh.SizeOfRawData > 0 && static_cast<size_t>(sh.PointerToRawData) + sh.SizeOfRawData <= size) {
                    arena.WriteDirect(target_base + sh.VirtualAddress, data + sh.PointerToRawData, sh.SizeOfRawData);
                }
            }
            {
                std::string img_name = sec->path_or_key;
                const auto slash = img_name.find_last_of("/\\");
                if (slash != std::string::npos) {
                    img_name = img_name.substr(slash + 1);
                }
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    mapped_images_.push_back(MappedImageInfo{target_base, nt.OptionalHeader.SizeOfImage, img_name});
                }
                hle_patcher_.PatchMappedModule(img_name, target_base, arena, thunks_, CurrentCpu());
            }
            arena.WriteValue(base_ptr_addr, target_base);
            if (view_size_ptr) arena.WriteValue(view_size_ptr, nt.OptionalHeader.SizeOfImage);
            if (trace_syscalls_) {
                std::ostringstream oss;
                oss << "  NtMapViewOfSection(IMAGE) \"" << sec->path_or_key
                    << "\" -> base=0x" << std::hex << target_base
                    << " size=0x" << nt.OptionalHeader.SizeOfImage
                    << (relocated ? " (RELOCATED)" : "");
                Logger::Instance().Log(LogTag::SYSCALL, oss.str());
            }
            return (relocated || target_base != nt.OptionalHeader.ImageBase) ? 0x40000003u : STATUS_SUCCESS;
        }

        // Data section fallback (including \Windows\SharedSection and DBWIN_BUFFER)
        constexpr GuestAddr kDbwinBufferBase = 0x7FCA0000u;
        const bool is_dbwin = (sec->path_or_key == "DBWIN_BUFFER");
        uint32_t sz = sec->file_bytes.empty()
                          ? kGuestPageSize
                          : static_cast<uint32_t>((sec->file_bytes.size() + kGuestPageMask) & ~kGuestPageMask);
        if (sec->section_max_size > sz) {
            sz = static_cast<uint32_t>(sec->section_max_size);
        }
        GuestAddr base = req_base;
        if (is_dbwin && base == 0) {
            base = kDbwinBufferBase;
        } else if (ToLower(sec->path_or_key) == "\\windows\\sharedsection" && base == 0) {
            base = kSharedSectionBase;
        }
        if (arena.Reserve(base, sz) != STATUS_SUCCESS ||
            arena.Commit(base, sz, kPageRead | kPageWrite) != STATUS_SUCCESS) {
            return STATUS_NO_MEMORY;
        }
        if (is_dbwin) {
            dbwin_buffer_va_ = base;
        }
        if (!sec->file_bytes.empty()) {
            arena.WriteDirect(base, sec->file_bytes.data(), static_cast<uint32_t>(sec->file_bytes.size()));
            if (ToLower(sec->path_or_key) == "\\windows\\sharedsection") {
                const uint32_t srv_table[8] = {
                    base, base, base, base, base, base, base, base,
                };
                arena.WriteDirect(base + 0x1000u, srv_table, sizeof(srv_table));
                arena.ReserveAndCommit(base + 0x100000u, 0x10000u, kPageRead | kPageWrite);
                arena.WriteDirect(base + 0x100000u, srv_table, sizeof(srv_table));
            }
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            mapped_data_views_.push_back(MappedDataViewInfo{base, sz, !sec->file_bytes.empty()});
        }
        arena.WriteValue(base_ptr_addr, base);
        if (view_size_ptr) arena.WriteValue(view_size_ptr, sz);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtUnmapViewOfSection", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtUnmapViewOfSectionEx", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtOpenSection", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const std::string name = ReadObjectAttributesName(obj_attr_ptr);
        const std::string name_lc = ToLower(name);
        auto ends_with = [](const std::string& s, const std::string& suffix) {
            return s.size() >= suffix.size() &&
                   s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
        };
        if ((name_lc == "asynckeystatetrackersharedmemory" ||
             ends_with(name_lc, "\\asynckeystatetrackersharedmemory")) && out_handle_ptr != 0) {
            KernelHandleObject sec;
            sec.kind = KernelHandleObject::Kind::Section;
            sec.section_is_image = false;
            sec.section_max_size = kGuestPageSize;
            sec.path_or_key = "AsyncKeyStateTrackerSharedMemory";
            sec.file_bytes.assign(kGuestPageSize, 0);
            const uint32_t h = AllocHandle(std::move(sec));
            arena.WriteValue(out_handle_ptr, h);
            Logger::Instance().Log(LogTag::SYSCALL,
                "  NtOpenSection name=\"" + name + "\" -> AsyncKeyStateTrackerSharedMemory handle=0x" + std::to_string(h));
            return STATUS_SUCCESS;
        }
        if ((name_lc == "dbwin_buffer" || ends_with(name_lc, "\\dbwin_buffer")) && out_handle_ptr != 0) {
            KernelHandleObject sec;
            sec.kind = KernelHandleObject::Kind::Section;
            sec.section_is_image = false;
            sec.path_or_key = "DBWIN_BUFFER";
            sec.file_bytes.assign(kGuestPageSize, 0);
            const uint32_t h = AllocHandle(std::move(sec));
            arena.WriteValue(out_handle_ptr, h);
            Logger::Instance().Log(LogTag::SYSCALL,
                "  NtOpenSection name=\"" + name + "\" -> DBWIN_BUFFER handle=0x" + std::to_string(h));
            return STATUS_SUCCESS;
        }
        if (name_lc == "\\windows\\sharedsection" && out_handle_ptr != 0) {
            // 64KB synthetic BASE_STATIC_SERVER_DATA / \Windows\SharedSection
            KernelHandleObject sec;
            sec.kind = KernelHandleObject::Kind::Section;
            sec.section_is_image = false;
            sec.path_or_key = name;
            sec.file_bytes.assign(0x10000u, 0);
            // Populate WindowsDirectory ("C:\Windows") and WindowsSystemDirectory ("C:\Windows\System32")
            auto write_ustr = [&](size_t off, size_t str_off, const char* s) {
                const uint16_t len = static_cast<uint16_t>(std::strlen(s) * 2);
                const uint16_t max_len = static_cast<uint16_t>(len + 2);
                // Stored as offset relative to kSharedSectionBase
                const uint32_t ptr = static_cast<uint32_t>(str_off);
                std::memcpy(sec.file_bytes.data() + off + 0, &len, 2);
                std::memcpy(sec.file_bytes.data() + off + 2, &max_len, 2);
                std::memcpy(sec.file_bytes.data() + off + 4, &ptr, 4);
                for (size_t i = 0; s[i]; ++i) {
                    const uint16_t ch = static_cast<uint8_t>(s[i]);
                    std::memcpy(sec.file_bytes.data() + str_off + i * 2, &ch, 2);
                }
            };
            // Minimal BASE_STATIC_SERVER_DATA layout (strings in high region)
            write_ustr(0x000, 0x2000, "C:\\Windows");
            write_ustr(0x008, 0x2100, "C:\\Windows\\System32");
            // Keep BASE_STATIC_SERVER_DATA.SysInfo (SYSTEM_BASIC_INFORMATION at +0x124)
            // populated so GlobalMemoryStatusEx never hits __brkdiv0 on PageSize.
            const uint32_t sys_basic[11] = {
                0u,          // +0x124: Reserved
                156250u,     // +0x128: TimerResolution (15.625ms in 100ns units)
                4096u,       // +0x12C: PageSize
                0x80000u,    // +0x130: NumberOfPhysicalPages (2 GB)
                1u,          // +0x134: LowestPhysicalPageNumber
                0x80000u,    // +0x138: HighestPhysicalPageNumber
                0x10000u,    // +0x13C: AllocationGranularity
                0x10000u,    // +0x140: MinimumUserModeAddress
                0x7FFEFFFFu, // +0x144: MaximumUserModeAddress
                0xFu,        // +0x148: ActiveProcessorsAffinityMask
                4u,          // +0x14C: NumberOfProcessors
            };
            std::memcpy(sec.file_bytes.data() + 0x124u, sys_basic, sizeof(sys_basic));
            const uint32_t h = AllocHandle(std::move(sec));
            arena.WriteValue(out_handle_ptr, h);
            Logger::Instance().Log(LogTag::SYSCALL,
                "  NtOpenSection name=\"\\Windows\\SharedSection\" -> handle=0x" + std::to_string(h) + " (64KB synthetic)");
            return STATUS_SUCCESS;
        }
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL, "  NtOpenSection name=\"" + name + "\" -> STATUS_OBJECT_NAME_NOT_FOUND");
        }
        return STATUS_OBJECT_NAME_NOT_FOUND;
    });

    RegisterSyscall("NtOpenDirectoryObject", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const std::string name = ReadObjectAttributesName(obj_attr_ptr);
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL, "  NtOpenDirectoryObject name=\"" + name + "\"");
        }
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Directory;
        obj.path_or_key = name;
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtOpenSymbolicLinkObject", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 2);
        const std::string name = ReadObjectAttributesName(obj_attr_ptr);
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL, "  NtOpenSymbolicLinkObject name=\"" + name + "\"");
        }
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::SymbolicLink;
        obj.path_or_key = name;
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQuerySymbolicLinkObject", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t h = ReadSyscallArg(ctx, 0);
        const GuestAddr target_ustr_ptr = ReadSyscallArg(ctx, 1);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 2);
        auto obj = LookupHandle(h);
        if (!obj || obj->kind != KernelHandleObject::Kind::SymbolicLink) {
            return STATUS_INVALID_HANDLE;
        }
        const std::string target = (ToLower(obj->path_or_key).find("knowndllpath") != std::string::npos)
                                       ? "C:\\Windows\\System32"
                                       : "C:\\Windows";
        const uint32_t len_bytes = static_cast<uint32_t>(target.size() * 2);
        const uint32_t needed_with_nul = len_bytes + 2;
        if (ret_len_ptr) arena.WriteValue(ret_len_ptr, needed_with_nul);
        if (target_ustr_ptr == 0) return STATUS_BUFFER_TOO_SMALL;
        UnicodeString32 u{};
        if (arena.Read(target_ustr_ptr, &u, sizeof(u)) != STATUS_SUCCESS) return STATUS_ACCESS_VIOLATION;
        if (u.MaximumLength < needed_with_nul || u.Buffer == 0) return STATUS_BUFFER_TOO_SMALL;
        std::vector<uint16_t> wbuf(target.size() + 1, 0);
        for (size_t i = 0; i < target.size(); ++i) wbuf[i] = static_cast<uint8_t>(target[i]);
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "  NtQuerySymbolicLinkObject(buf=0x" << std::hex << u.Buffer
                << ", max_len=0x" << u.MaximumLength << ") -> \"" << target << "\"";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        if (arena.Write(u.Buffer, wbuf.data(), needed_with_nul) != STATUS_SUCCESS) {
            return STATUS_ACCESS_VIOLATION;
        }
        u.Length = static_cast<uint16_t>(len_bytes);
        arena.Write(target_ustr_ptr, &u, sizeof(u));
        return STATUS_SUCCESS;
    });

    // --- Non-critical Security / Telemetry / Token stubs (logged clearly) ---
    RegisterSyscall("NtTestAlert", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtInitializeNlsFiles", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr base_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr lcid_ptr = ReadSyscallArg(ctx, 1);
        const GuestAddr size_ptr = ReadSyscallArg(ctx, 2);
        if (base_ptr) {
            const GuestAddr nls_base = (arena.GetPageFlags(kLocaleNlsBase) & kPageCommitted)
                                           ? kLocaleNlsBase
                                           : kNlsTablesBase;
            arena.WriteValue(base_ptr, nls_base);
        }
        if (lcid_ptr) {
            const uint32_t lcid = 0x0409u; // en-US
            arena.WriteValue(lcid_ptr, lcid);
        }
        if (size_ptr) {
            const int64_t sz = 0x10000LL;
            arena.WriteValue(size_ptr, sz);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtFlushInstructionCache", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const GuestAddr base = ReadSyscallArg(ctx, 1);
        const uint32_t len = ReadSyscallArg(ctx, 2);
        if (cpu_) {
            cpu_->InvalidateCache(base, len);
        }
        std::lock_guard<std::mutex> lock(threads_mutex_);
        for (auto& wt : worker_threads_) {
            if (wt->cpu) {
                wt->cpu->InvalidateCache(base, len);
            }
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtTraceEvent", [](CpuContext&, GuestArena&) -> NtStatus {
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtTraceEvent -> STATUS_SUCCESS");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtTraceControl", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 5);
        if (ret_len_ptr != 0) {
            const uint32_t zero = 0;
            arena.WriteValue(ret_len_ptr, zero);
        }
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtTraceControl -> STATUS_SUCCESS");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetSystemInformation", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const uint32_t cls = ReadSyscallArg(ctx, 0);
        std::ostringstream oss;
        oss << "STUB NtSetSystemInformation(class=0x" << std::hex << cls << ") -> STATUS_SUCCESS";
        Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCreateIoCompletion", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = "IoCompletion";
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCreateWorkerFactory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const uint32_t completion_port = ReadSyscallArg(ctx, 3);
        const GuestAddr start_routine  = ReadSyscallArg(ctx, 5);
        const GuestAddr start_param    = ReadSyscallArg(ctx, 6);
        const uint32_t max_threads     = ReadSyscallArg(ctx, 7);
        const uint32_t stack_reserve   = ReadSyscallArg(ctx, 8);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = "WorkerFactory";
        const uint32_t h = AllocHandle(std::move(obj));
        auto wf = std::make_shared<WorkerFactoryState>();
        wf->start_routine = start_routine;
        wf->start_parameter = start_param;
        wf->completion_port = completion_port;
        wf->max_threads = (max_threads > 0 && max_threads < 8) ? max_threads : 4u;
        wf->stack_reserve = stack_reserve;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            worker_factories_[h] = wf;
        }
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetInformationWorkerFactory", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtReleaseWorkerFactoryWorker", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t wf_handle = ReadSyscallArg(ctx, 0);
        std::shared_ptr<WorkerFactoryState> wf;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            auto it = worker_factories_.find(wf_handle);
            if (it != worker_factories_.end()) wf = it->second;
        }
        if (!wf) {
            return STATUS_SUCCESS;
        }
        bool should_spawn = false;
        {
            std::lock_guard<std::mutex> lock(wf->mutex);
            wf->pending_releases += 1;
            if (wf->waiting_workers == 0 && wf->active_workers < wf->max_threads) {
                wf->active_workers += 1;
                should_spawn = true;
            }
        }
        wf->cv.notify_one();
        if (should_spawn && wf->start_routine != 0 && !terminated_.load(std::memory_order_acquire)) {
            const NtStatus st = SpawnGuestThread(
                wf->start_routine, wf->start_parameter, 0, wf->stack_reserve, wf->stack_reserve, nullptr, arena);
            if (st != STATUS_SUCCESS) {
                std::lock_guard<std::mutex> lock(wf->mutex);
                if (wf->active_workers > 0) wf->active_workers -= 1;
            }
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtWaitForWorkViaWorkerFactory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t wf_handle = ReadSyscallArg(ctx, 0);
        const GuestAddr mini_packets_ptr = ReadSyscallArg(ctx, 1);
        const GuestAddr packets_returned_ptr = ReadSyscallArg(ctx, 3);
        std::shared_ptr<WorkerFactoryState> wf;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            auto it = worker_factories_.find(wf_handle);
            if (it != worker_factories_.end()) wf = it->second;
        }
        if (!wf) {
            if (packets_returned_ptr != 0) arena.WriteValue(packets_returned_ptr, static_cast<uint32_t>(0));
            return 0x00000102u; // STATUS_TIMEOUT
        }
        std::unique_lock<std::mutex> lock(wf->mutex);
        wf->waiting_workers += 1;
        while (wf->pending_releases == 0 && !wf->shutdown && !terminated_.load(std::memory_order_acquire)) {
            wf->cv.wait_for(lock, std::chrono::milliseconds(20));
        }
        wf->waiting_workers -= 1;
        if (wf->shutdown || terminated_.load(std::memory_order_acquire)) {
            if (packets_returned_ptr != 0) arena.WriteValue(packets_returned_ptr, static_cast<uint32_t>(0));
            return 0x00000102u; // STATUS_TIMEOUT
        }
        if (wf->pending_releases > 0) {
            wf->pending_releases -= 1;
        }
        lock.unlock();
        // TppWorkerThread's packet loop requires *PacketsReturned >= 1; a 16-byte zeroed
        // FILE_IO_COMPLETION_INFORMATION (KeyContext == 0) signals a user-mode TP_WORK wake.
        if (mini_packets_ptr != 0) {
            uint8_t zero_pkt[16]{};
            arena.Write(mini_packets_ptr, zero_pkt, sizeof(zero_pkt));
        }
        if (packets_returned_ptr != 0) {
            arena.WriteValue(packets_returned_ptr, static_cast<uint32_t>(1));
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtWorkerFactoryWorkerReady", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtShutdownWorkerFactory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t wf_handle = ReadSyscallArg(ctx, 0);
        const GuestAddr pending_ptr = ReadSyscallArg(ctx, 1);
        std::shared_ptr<WorkerFactoryState> wf;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            auto it = worker_factories_.find(wf_handle);
            if (it != worker_factories_.end()) wf = it->second;
        }
        if (wf) {
            {
                std::lock_guard<std::mutex> lock(wf->mutex);
                wf->shutdown = true;
            }
            wf->cv.notify_all();
        }
        if (pending_ptr != 0) {
            arena.WriteValue(pending_ptr, static_cast<uint32_t>(0));
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryInformationWorkerFactory", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr info_buf = ReadSyscallArg(ctx, 2);
        const uint32_t info_len = ReadSyscallArg(ctx, 3);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 4);
        if (info_buf != 0 && info_len > 0) {
            const uint32_t to_zero = (info_len > 4096u) ? 4096u : info_len;
            std::vector<uint8_t> zeros(to_zero, 0);
            arena.Write(info_buf, zeros.data(), to_zero);
        }
        if (ret_len_ptr != 0) {
            arena.WriteValue(ret_len_ptr, info_len);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCreateTimer2", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = "Timer2";
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCreateWaitCompletionPacket", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = "WaitCompletionPacket";
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtAssociateWaitCompletionPacket", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtCancelWaitCompletionPacket", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQuerySystemInformationEx", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t cls = ReadSyscallArg(ctx, 0);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 5);
        if (ret_len_ptr) {
            const uint32_t zero = 0;
            arena.WriteValue(ret_len_ptr, zero);
        }
        std::ostringstream oss;
        oss << "STUB NtQuerySystemInformationEx(class=0x" << std::hex << cls << ") -> STATUS_SUCCESS";
        Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtApphelpCacheControl", [](CpuContext&, GuestArena&) -> NtStatus {
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtApphelpCacheControl -> STATUS_NOT_FOUND");
        return 0xC0000225u; // STATUS_NOT_FOUND
    });

    // --- LPC / ALPC (minimal \Windows\ApiPort stub for CsrClientConnectToServer) ---
    auto connect_port_stub = [this](CpuContext& ctx, GuestArena& arena, const char* api_name) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr port_name_ptr  = ReadSyscallArg(ctx, 1);
        const GuestAddr arg3 = ReadSyscallArg(ctx, 3);
        const GuestAddr arg4 = ReadSyscallArg(ctx, 4);
        const std::string port_name = ReadUnicodeString(port_name_ptr);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        const bool is_alpc = (std::strcmp(api_name, "NtAlpcConnectPort") == 0);
        const std::string port_lower = ToLower(port_name);
        const bool is_csr_port = (port_lower.find("apiport") != std::string::npos ||
                                  port_lower.find("csrss") != std::string::npos);
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Port;
        obj.path_or_key = port_name;
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);

        if (!is_alpc || is_csr_port) {
            // If ClientView (PORT_VIEW) was supplied, give it a dedicated 64KB CSR heap page
            // (do NOT alias kSharedSectionBase, or RtlCreateHeap will clobber BASE_STATIC_SERVER_DATA).
            if (arg3 != 0) {
                constexpr GuestAddr kCsrClientViewBase = 0x7FC90000u;
                uint32_t view_size = 0x10000u;
                arena.ReadValue(arg3 + 12, view_size);
                if (view_size == 0) view_size = 0x10000u;
                const uint32_t align_sz = (view_size + kGuestPageMask) & ~kGuestPageMask;
                arena.ReserveAndCommit(kCsrClientViewBase, align_sz, kPageRead | kPageWrite);
                arena.WriteValue(arg3 + 16, kCsrClientViewBase);
                arena.WriteValue(arg3 + 20, kCsrClientViewBase);
            }
            if (arg4 != 0 && !is_alpc) {
                arena.WriteValue(arg4 + 4, 0x10000u);
                arena.WriteValue(arg4 + 8, kSharedSectionBase);
            }
            // Populate CSR_API_CONNECTINFO if passed (arg 6 = ConnectionInformation)
            const GuestAddr conn_info_ptr = ReadSyscallArg(ctx, 6);
            if (conn_info_ptr != 0) {
                const uint32_t conn_len = ReadSyscallArg(ctx, 7);
                uint32_t len_val = 0;
                if (conn_len != 0) arena.ReadValue(conn_len, len_val);
                uint32_t words[7]{};
                arena.Read(conn_info_ptr, words, sizeof(words));
                std::ostringstream ci;
                ci << "  " << api_name << " ClientView=0x" << std::hex << arg3
                   << " ServerView=0x" << arg4
                   << " ConnInfo=0x" << conn_info_ptr << " (len=" << std::dec << len_val << ") in=["
                   << std::hex << words[0] << "," << words[1] << "," << words[2] << ","
                   << words[3] << "," << words[4] << "," << words[5] << "," << words[6] << "]";
                Logger::Instance().Log(LogTag::ALPC, ci.str());
                // Set ConnInfo[0] = SharedSectionBase and ConnInfo[1] = ReadOnlyStaticServerData
                const uint32_t out_base = kSharedSectionBase;
                const uint32_t out_srv  = kSharedSectionBase + 0x1000u;
                arena.WriteValue(conn_info_ptr + 0, out_base);
                arena.WriteValue(conn_info_ptr + 4, out_srv);
            }
        }

        std::ostringstream oss;
        oss << "STUB " << api_name << "(\"" << port_name << "\") -> handle=0x" << std::hex << h;
        Logger::Instance().Log(LogTag::ALPC, oss.str());
        return STATUS_SUCCESS;
    };

    RegisterSyscall("NtConnectPort", [connect_port_stub](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        return connect_port_stub(ctx, arena, "NtConnectPort");
    });

    RegisterSyscall("NtAlpcConnectPort", [connect_port_stub](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        return connect_port_stub(ctx, arena, "NtAlpcConnectPort");
    });

    RegisterSyscall("NtRequestWaitReplyPort", [](CpuContext&, GuestArena&) -> NtStatus {
        Logger::Instance().Log(LogTag::ALPC, "STUB NtRequestWaitReplyPort -> STATUS_SUCCESS");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtAlpcSendWaitReceivePort", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t port_handle = ReadSyscallArg(ctx, 0);
        const uint32_t flags = ReadSyscallArg(ctx, 1);
        const GuestAddr send_msg = ReadSyscallArg(ctx, 2);
        const GuestAddr send_attr = ReadSyscallArg(ctx, 3);
        const GuestAddr recv_msg = ReadSyscallArg(ctx, 4);
        const GuestAddr buf_len_ptr = ReadSyscallArg(ctx, 5);
        std::string port_name;
        if (auto obj = LookupHandle(port_handle)) {
            port_name = obj->path_or_key;
        }
        std::ostringstream oss;
        oss << "STUB NtAlpcSendWaitReceivePort(h=0x" << std::hex << port_handle
            << " \"" << port_name << "\", flags=0x" << flags
            << ", send=0x" << send_msg << ", recv=0x" << recv_msg
            << ", caller=" << SymbolizeAddress(ctx.Lr()) << ")";
        if (send_msg != 0) {
            uint32_t words[20]{};
            if (arena.Read(send_msg, words, sizeof(words)) == STATUS_SUCCESS) {
                oss << " send_words=[";
                for (int i = 0; i < 20; ++i) {
                    if (i) oss << ",";
                    oss << std::hex << words[i];
                }
                oss << "]";
            }
        }
        if (buf_len_ptr != 0) {
            uint32_t blen = 0;
            arena.ReadValue(buf_len_ptr, blen);
            oss << " recv_len=" << std::dec << blen;
        }
        Logger::Instance().Log(LogTag::ALPC, oss.str());
        if (ToLower(port_name).find("fontcacheport") != std::string::npos) {
            Logger::Instance().Log(LogTag::ALPC,
                "  -> STATUS_PORT_DISCONNECTED (FontCachePort: trigger dwrite.dll local-font fallback)");
            return static_cast<NtStatus>(0xC0000037u); // STATUS_PORT_DISCONNECTED
        }
        if (recv_msg != 0 && ToLower(port_name).find("coremessagingregistrar") != std::string::npos) {
            uint8_t reply[0x48]{};
            const uint16_t data_len = 0x30u;   // TotalLength - 0x18 (PORT_MESSAGE32 header)
            const uint16_t total_len = 0x48u;  // 0x40 header + 8-byte payload
            const uint16_t msg_type = 2u;      // LPC_REPLY
            const uint32_t msg_flags = 0u;
            const uint16_t chunk_idx = 0u;
            const uint16_t chunk_cnt = 1u;
            const uint32_t payload_len = 8u;
            const uint32_t rpc_total_len = 8u;
            const uint8_t  rpc_version = 1u;
            const uint16_t rpc_method_id = 0u;
            std::memcpy(reply + 0x00, &data_len, 2);
            std::memcpy(reply + 0x02, &total_len, 2);
            std::memcpy(reply + 0x04, &msg_type, 2);
            std::memcpy(reply + 0x28, &msg_flags, 4);
            std::memcpy(reply + 0x30, &chunk_idx, 2);
            std::memcpy(reply + 0x32, &chunk_cnt, 2);
            std::memcpy(reply + 0x38, &payload_len, 4);
            std::memcpy(reply + 0x40, &rpc_total_len, 4);
            std::memcpy(reply + 0x44, &rpc_version, 1);
            std::memcpy(reply + 0x46, &rpc_method_id, 2);
            arena.Write(recv_msg, reply, sizeof(reply));
            if (buf_len_ptr != 0) {
                const uint32_t out_len = sizeof(reply);
                arena.WriteValue(buf_len_ptr, out_len);
            }
            Logger::Instance().Log(LogTag::ALPC,
                "  -> synthesized CoreMessagingRegistrar LPC_REPLY (0x48 bytes, ver=1, method=0)");
        }
        (void)send_attr;
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtRaiseHardError", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t err_status = ReadSyscallArg(ctx, 0);
        const uint32_t num_params = ReadSyscallArg(ctx, 1);
        const uint32_t params_ptr = ReadSyscallArg(ctx, 3);
        std::ostringstream oss;
        oss << "NtRaiseHardError(status=0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0')
            << err_status << ", num_params=" << std::dec << num_params
            << ", params=0x" << std::hex << params_ptr
            << ", lr=" << SymbolizeAddress(ctx.Lr()) << ") — halting";
        Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        std::string hard_err_summary = oss.str();
        // If called from RaiseFailFastException, r5 holds EXCEPTION_RECORD*.
        const GuestAddr exrec = ctx.r[5];
        uint32_t ex_code = 0, ex_flags = 0, ex_addr = 0, ex_nparams = 0;
        if (exrec >= 0x10000u &&
            arena.ReadValue(exrec + 0x00, ex_code) &&
            arena.ReadValue(exrec + 0x04, ex_flags) &&
            arena.ReadValue(exrec + 0x0c, ex_addr) &&
            arena.ReadValue(exrec + 0x10, ex_nparams)) {
            std::ostringstream eoss;
            eoss << "  HardError ExRec=0x" << std::hex << exrec
                 << " code=0x" << ex_code << " flags=0x" << ex_flags
                 << " addr=" << SymbolizeAddress(ex_addr)
                 << " nparams=" << std::dec << ex_nparams;
            for (uint32_t pi = 0; pi < std::min<uint32_t>(ex_nparams, 4u); ++pi) {
                uint32_t pv = 0;
                if (arena.ReadValue(exrec + 0x14u + pi * 4u, pv)) {
                    eoss << " p[" << pi << "]=0x" << std::hex << pv;
                }
            }
            Logger::Instance().Log(LogTag::SYSCALL, eoss.str());
            hard_err_summary = eoss.str();
        }
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            last_hard_error_summary_ = std::move(hard_err_summary);
        }
        // Log symbolized code pointers from the calling stack to aid diagnosing unhandled exceptions.
        const GuestAddr sp = ctx.Sp();
        int shown = 0;
        for (uint32_t off = 0; off < 0x1000u && shown < 20; off += 4u) {
            uint32_t val = 0;
            if (arena.Read(sp + off, &val, 4) != STATUS_SUCCESS) break;
            if ((val & 1u) == 0 || val < 0x10000u) continue;
            const std::string sym = SymbolizeAddress(val);
            if (sym.find('+') != std::string::npos &&
                sym.find("ntdll.dll+") == std::string::npos &&
                sym.find("KERNELBASE.dll+") == std::string::npos &&
                sym.find("kernelbase.dll+") == std::string::npos) {
                std::ostringstream soss;
                soss << "  HardError stack[+0x" << std::hex << off << "] = " << sym;
                Logger::Instance().Log(LogTag::SYSCALL, soss.str());
                ++shown;
            }
        }
        exit_code_.store(err_status, std::memory_order_release);
        RequestStopAll();
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQuerySecurityAttributesToken", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 5);
        if (ret_len_ptr != 0) {
            const uint32_t zero = 0;
            arena.WriteValue(ret_len_ptr, zero);
        }
        Logger::Instance().Log(LogTag::SYSCALL,
            "STUB NtQuerySecurityAttributesToken -> STATUS_NOT_FOUND");
        return 0xC0000225u; // STATUS_NOT_FOUND
    });

    RegisterSyscall("NtGetMUIRegistryInfo", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr size_ptr = ReadSyscallArg(ctx, 1);
        if (size_ptr != 0) {
            const uint32_t zero = 0;
            arena.WriteValue(size_ptr, zero);
        }
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtGetMUIRegistryInfo -> STATUS_NOT_FOUND");
        return 0xC0000225u; // STATUS_NOT_FOUND (fallback to embedded MUI resources)
    });

    RegisterSyscall("NtQueryLicenseValue", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const std::string name = ReadUnicodeString(ReadSyscallArg(ctx, 0));
        Logger::Instance().Log(LogTag::SYSCALL,
            "STUB NtQueryLicenseValue(\"" + name + "\") -> STATUS_OBJECT_NAME_NOT_FOUND");
        return STATUS_OBJECT_NAME_NOT_FOUND;
    });

    RegisterSyscall("NtIsUILanguageComitted", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryInstallUILanguage", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr lang_ptr = ReadSyscallArg(ctx, 0);
        if (lang_ptr != 0) {
            const uint16_t lang = 0x0409u; // en-US
            arena.WriteValue(lang_ptr, lang);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryDefaultUILanguage", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr lang_ptr = ReadSyscallArg(ctx, 0);
        if (lang_ptr != 0) {
            const uint16_t lang = 0x0409u; // en-US
            arena.WriteValue(lang_ptr, lang);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtMapCMFModule", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    });

    RegisterSyscall("NtOpenProcessToken", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 2);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = "ProcessToken";
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtOpenProcessToken -> STATUS_SUCCESS");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtOpenProcessTokenEx", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr out_handle_ptr = ReadSyscallArg(ctx, 3);
        if (out_handle_ptr == 0) return STATUS_INVALID_PARAMETER;
        KernelHandleObject obj;
        obj.kind = KernelHandleObject::Kind::Event;
        obj.path_or_key = "ProcessToken";
        const uint32_t h = AllocHandle(std::move(obj));
        arena.WriteValue(out_handle_ptr, h);
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtOpenProcessTokenEx -> STATUS_SUCCESS");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtOpenThreadToken", [this](CpuContext&, GuestArena&) -> NtStatus {
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL, "NtOpenThreadToken -> STATUS_NO_TOKEN");
        }
        return STATUS_NO_TOKEN;
    });

    RegisterSyscall("NtOpenThreadTokenEx", [this](CpuContext&, GuestArena&) -> NtStatus {
        if (trace_syscalls_) {
            Logger::Instance().Log(LogTag::SYSCALL, "NtOpenThreadTokenEx -> STATUS_NO_TOKEN");
        }
        return STATUS_NO_TOKEN;
    });

    RegisterSyscall("NtAdjustPrivilegesToken", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 5);
        if (ret_len_ptr != 0) {
            const uint32_t zero = 0;
            arena.WriteValue(ret_len_ptr, zero);
        }
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtAdjustPrivilegesToken -> STATUS_SUCCESS");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryInformationToken", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t info_class = ReadSyscallArg(ctx, 1);
        const GuestAddr buf = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 4);
        if (info_class == 1) { // TokenUser -> S-1-5-18 (SYSTEM)
            const uint32_t needed = 20u; // SID_AND_ATTRIBUTES (8) + SID (12)
            if (ret_len_ptr) arena.WriteValue(ret_len_ptr, needed);
            if (buf == 0 || len < needed) return STATUS_BUFFER_TOO_SMALL;
            const GuestAddr sid_va = buf + 8u;
            const uint32_t hdr[2]{sid_va, 0u};
            const uint8_t sid[12]{1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};
            arena.Write(buf, hdr, sizeof(hdr));
            arena.Write(sid_va, sid, sizeof(sid));
            return STATUS_SUCCESS;
        }
        if (info_class == 0x19) { // TokenIntegrityLevel -> S-1-16-8192 (Medium Integrity)
            const uint32_t needed = 0x14u; // TOKEN_MANDATORY_LABEL (8) + SID (12)
            if (ret_len_ptr) arena.WriteValue(ret_len_ptr, needed);
            if (buf == 0 || len < needed) return STATUS_BUFFER_TOO_SMALL;
            const GuestAddr sid_va = buf + 8u;
            const uint32_t hdr[2]{sid_va, 0x00000020u}; // SE_GROUP_INTEGRITY
            const uint8_t sid[12]{1, 1, 0, 0, 0, 0, 0, 16, 0x00, 0x20, 0x00, 0x00};
            arena.Write(buf, hdr, sizeof(hdr));
            arena.Write(sid_va, sid, sizeof(sid));
            return STATUS_SUCCESS;
        }
        if (ret_len_ptr) {
            const uint32_t zero = 0;
            arena.WriteValue(ret_len_ptr, zero);
        }
        Logger::Instance().Log(LogTag::SYSCALL, "STUB NtQueryInformationToken -> STATUS_SUCCESS");
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtDeleteFile", [this](CpuContext& ctx, GuestArena&) -> NtStatus {
        const GuestAddr obj_attr_ptr = ReadSyscallArg(ctx, 0);
        const std::string path = ReadObjectAttributesName(obj_attr_ptr);
        Logger::Instance().Log(LogTag::SYSCALL,
            "STUB NtDeleteFile(\"" + path + "\") -> STATUS_OBJECT_NAME_NOT_FOUND");
        return STATUS_OBJECT_NAME_NOT_FOUND;
    });

    RegisterSyscall("NtQueryWnfStateNameInformation", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        // NTSTATUS NtQueryWnfStateNameInformation(
        //   PCUWNF_STATE_NAME StateName, WNF_STATE_NAME_INFORMATION NameInfoClass,
        //   PVOID ExplicitScope, PVOID InfoBuffer, ULONG InfoBufferSize)
        const uint32_t info_class = ReadSyscallArg(ctx, 1);
        const GuestAddr buf_ptr = ReadSyscallArg(ctx, 3);
        const uint32_t buf_size = ReadSyscallArg(ctx, 4);
        if (buf_ptr != 0 && buf_size > 0) {
            std::vector<uint8_t> zeros(std::min<uint32_t>(buf_size, 256u), 0);
            arena.Write(buf_ptr, zeros.data(), static_cast<uint32_t>(zeros.size()));
        }
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "STUB NtQueryWnfStateNameInformation(class=" << info_class
                << ", size=" << buf_size << ") -> STATUS_SUCCESS";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryObject", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const uint32_t info_class = ReadSyscallArg(ctx, 1);
        const GuestAddr buf = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 4);
        if (buf != 0 && len > 0) {
            const uint32_t zero_len = std::min<uint32_t>(len, 4096u);
            std::vector<uint8_t> zeros(zero_len, 0);
            arena.Write(buf, zeros.data(), zero_len);
        }
        if (ret_len_ptr != 0) {
            const uint32_t out_len = (info_class == 4u) ? 2u : len;
            arena.WriteValue(ret_len_ptr, out_len);
        }
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "STUB NtQueryObject(class=" << info_class << ", len=" << len << ") -> STATUS_SUCCESS";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtSetInformationObject", [](CpuContext&, GuestArena&) -> NtStatus {
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtQueryDebugFilterState", [](CpuContext&, GuestArena&) -> NtStatus {
        return 0u; // FALSE (disabled)
    });

    RegisterSyscall("NtQueryInformationJobObject", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr buf = ReadSyscallArg(ctx, 2);
        const uint32_t len = ReadSyscallArg(ctx, 3);
        const GuestAddr ret_len_ptr = ReadSyscallArg(ctx, 4);
        if (buf != 0 && len > 0) {
            const uint32_t zero_len = std::min<uint32_t>(len, 4096u);
            std::vector<uint8_t> zeros(zero_len, 0);
            arena.Write(buf, zeros.data(), zero_len);
        }
        if (ret_len_ptr != 0) {
            const uint32_t out_len = (buf != 0) ? len : 0u;
            arena.WriteValue(ret_len_ptr, out_len);
        }
        return STATUS_SUCCESS;
    });

    RegisterSyscall("NtRaiseException", [this](CpuContext& ctx, GuestArena& arena) -> NtStatus {
        const GuestAddr exc_rec_ptr = ReadSyscallArg(ctx, 0);
        const GuestAddr ctx_rec_ptr = ReadSyscallArg(ctx, 1);
        const uint32_t first_chance = ReadSyscallArg(ctx, 2);
        uint32_t exc_code = 0;
        uint32_t exc_flags = 0;
        GuestAddr exc_addr = 0;
        if (exc_rec_ptr != 0) {
            arena.ReadValue(exc_rec_ptr, exc_code);
            arena.ReadValue(exc_rec_ptr + 4u, exc_flags);
            arena.ReadValue(exc_rec_ptr + 12u, exc_addr);
            // DBG_PRINTEXCEPTION_C (0x40010006) or DBG_PRINTEXCEPTION_WIDE_C (0x4001000A)
            if (exc_code == 0x40010006u || exc_code == 0x4001000Au) {
                uint32_t info0 = 0; // length in chars (including NUL)
                GuestAddr info1 = 0; // string pointer
                arena.ReadValue(exc_rec_ptr + 0x14u, info0);
                arena.ReadValue(exc_rec_ptr + 0x18u, info1);
                if (info0 == 0 || info1 == 0) {
                    // Also check +0x18/+0x1C fallback per plan
                    arena.ReadValue(exc_rec_ptr + 0x18u, info0);
                    arena.ReadValue(exc_rec_ptr + 0x1Cu, info1);
                }
                if (info1 >= 0x10000u && info0 > 0 && info0 <= 4096u) {
                    if (exc_code == 0x40010006u) {
                        std::string msg(info0, '\0');
                        if (arena.Read(info1, msg.data(), info0) == STATUS_SUCCESS) {
                            RecordDebugString(msg);
                        }
                    } else {
                        std::u16string wmsg(info0, 0);
                        if (arena.Read(info1, wmsg.data(), info0 * 2u) == STATUS_SUCCESS) {
                            RecordDebugString(WideToAscii(wmsg));
                        }
                    }
                }
                return STATUS_SUCCESS;
            }
        }
        {
            std::ostringstream oss;
            oss << "NtRaiseException(code=0x" << std::hex << exc_code
                << ", flags=0x" << exc_flags
                << ", addr=0x" << exc_addr << " (" << SymbolizeAddress(exc_addr) << ")"
                << ", ctx=0x" << ctx_rec_ptr
                << ", first_chance=" << std::dec << first_chance
                << ", lr=" << SymbolizeAddress(ctx.Lr()) << ")";
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
            std::fprintf(stderr, "  [SYSCALL] %s\n", oss.str().c_str());
        }
        // Dump symbolized stack return addresses to pinpoint the throw site.
        for (uint32_t off = 0; off < 0x400u; off += 4u) {
            uint32_t w = 0;
            if (arena.ReadValue(ctx.Sp() + off, w) && (w & 1u) && w >= 0x10000u && w < 0x7F000000u) {
                const std::string sym = SymbolizeAddress(w & ~1u);
                if (sym.find('+') != std::string::npos &&
                    sym.rfind("ntdll.dll+", 0) != 0 &&
                    sym.rfind("KERNELBASE.dll+", 0) != 0 &&
                    sym.rfind("kernelbase.dll+", 0) != 0) {
                    std::ostringstream s;
                    s << "  RaiseExc stack[+0x" << std::hex << off << "] = " << sym;
                    Logger::Instance().Log(LogTag::SYSCALL, s.str());
                    std::fprintf(stderr, "  [SYSCALL] %s\n", s.str().c_str());
                }
            }
        }
        // Unhandled exception: terminate cleanly instead of returning STATUS_NOT_IMPLEMENTED
        // (which causes ntdll!RtlRaiseException -> RtlRaiseStatus infinite recursion).
        exit_code_.store(exc_code ? exc_code : 0xC0000001u, std::memory_order_release);
        RequestStopAll();
        return STATUS_SUCCESS;
    });
}

void Nt32Kernel::HandleSvc(CpuContext& ctx, uint32_t svc_imm) {
    if (svc_imm == kSvcHleThunk) {
        const uint32_t thunk_id = ctx.r[12];
        if (!thunks_.Dispatch(thunk_id, ctx, arena_)) {
            ctx.r[0] = STATUS_NOT_IMPLEMENTED;
        }
        return;
    }

    if (svc_imm == kSvcNtSyscall) {
        const uint32_t ssn = ctx.r[12];
        const uint32_t cur_tid = CurrentTid();
        const std::string resolved = ssn_table_.LookupName(ssn);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            total_syscalls_ += 1;
        }
        if (trace_syscalls_) {
            std::ostringstream oss;
            oss << "[" << profile_name_ << "][" << pid_ << ":" << cur_tid << "] "
                << "SYSCALL SSN=0x" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << ssn
                << " Name=" << (resolved.empty() ? "<unknown>" : resolved)
                << " R0=0x" << std::setw(8) << ctx.r[0]
                << " R1=0x" << std::setw(8) << ctx.r[1];
            Logger::Instance().Log(LogTag::SYSCALL, oss.str());
        }
        if (resolved == "NtContinue") {
            const GuestAddr gctx_va = ReadSyscallArg(ctx, 0);
            ArmntContext32 gctx{};
            if (gctx_va == 0 || arena_.Read(gctx_va, &gctx, sizeof(gctx)) != STATUS_SUCCESS) {
                ctx.r[0] = STATUS_INVALID_PARAMETER;
                return;
            }
            ctx.r[0]  = gctx.R0;  ctx.r[1]  = gctx.R1;  ctx.r[2]  = gctx.R2;  ctx.r[3]  = gctx.R3;
            ctx.r[4]  = gctx.R4;  ctx.r[5]  = gctx.R5;  ctx.r[6]  = gctx.R6;  ctx.r[7]  = gctx.R7;
            ctx.r[8]  = gctx.R8;  ctx.r[9]  = gctx.R9;  ctx.r[10] = gctx.R10; ctx.r[11] = gctx.R11;
            ctx.r[12] = gctx.R12; ctx.r[13] = gctx.Sp;  ctx.r[14] = gctx.Lr;
            ctx.r[15] = gctx.Pc & ~1u;
            ctx.cpsr  = gctx.Cpsr | (1u << 5); // Ensure Thumb bit
            ctx.fpscr = gctx.Fpscr;
            if (trace_syscalls_) {
                std::ostringstream oss;
                oss << "  -> NtContinue restored PC=0x" << std::hex << ctx.r[15]
                    << " (" << SymbolizeAddress(ctx.r[15]) << ")"
                    << " SP=0x" << ctx.r[13] << " R0=0x" << ctx.r[0];
                Logger::Instance().Log(LogTag::SYSCALL, oss.str());
            }
            return;
        }
        auto it = handlers_.find(resolved);
        if (!resolved.empty() && it != handlers_.end()) {
            const NtStatus st = it->second(ctx, arena_);
            ctx.r[0] = st;
            if (trace_syscalls_) {
                std::ostringstream oss;
                oss << "  -> " << resolved << " returned 0x"
                    << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << st;
                Logger::Instance().Log(LogTag::SYSCALL, oss.str());
            }
            return;
        }

        if (ssn >= 0x1000u) {
            const std::string caller = SymbolizeAddress(ctx.Lr());
            NtStatus w32_status = STATUS_NOT_IMPLEMENTED;
            std::string w32_name;
            const bool handled = win32k_.DispatchSyscall(ssn, ctx, arena_, w32_status, w32_name);
            const std::string display_name = !w32_name.empty() ? w32_name : resolved;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                auto wit = win32k_index_.find(ssn);
                if (wit == win32k_index_.end()) {
                    win32k_index_[ssn] = win32k_list_.size();
                    win32k_list_.push_back(SyscallTraceEntry{ssn, display_name, caller, ctx.Pc(), 1, true});
                } else {
                    win32k_list_[wit->second].count += 1;
                }
            }
            ctx.r[0] = w32_status;
            if (!handled) {
                Logger::Instance().LogUnimplementedSyscall(
                    profile_name_, pid_, cur_tid, ssn, display_name,
                    ctx.Pc(), caller,
                    ctx.r[0], ctx.r[1], ctx.r[2], ctx.r[3]);
                hit_unimpl_.store(true, std::memory_order_release);
                if (stop_on_unimpl_) {
                    if (auto* cur_cpu = CurrentCpu()) {
                        cur_cpu->RequestStop();
                    }
                }
            }
            return;
        }

        const std::string caller = SymbolizeAddress(ctx.Lr());
        const bool is_win32k = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (is_win32k) {
                auto wit = win32k_index_.find(ssn);
                if (wit == win32k_index_.end()) {
                    win32k_index_[ssn] = win32k_list_.size();
                    win32k_list_.push_back(SyscallTraceEntry{ssn, resolved, caller, ctx.Pc(), 1, true});
                } else {
                    win32k_list_[wit->second].count += 1;
                }
            } else {
                auto uit = unimpl_nt_index_.find(ssn);
                if (uit == unimpl_nt_index_.end()) {
                    unimpl_nt_index_[ssn] = unimpl_nt_list_.size();
                    unimpl_nt_list_.push_back(SyscallTraceEntry{ssn, resolved, caller, ctx.Pc(), 1, false});
                } else {
                    unimpl_nt_list_[uit->second].count += 1;
                }
            }
        }
        Logger::Instance().LogUnimplementedSyscall(
            profile_name_, pid_, cur_tid, ssn, resolved,
            ctx.Pc(), caller,
            ctx.r[0], ctx.r[1], ctx.r[2], ctx.r[3]);
        {
            std::ostringstream oss;
            oss << "[" << profile_name_ << "][" << pid_ << ":" << cur_tid << "] "
                << "UNIMPL SSN=0x" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << ssn
                << " Name=" << (resolved.empty() ? "<unknown>" : resolved)
                << " GuestPC=0x" << std::setw(8) << ctx.Pc()
                << " Caller=" << caller
                << " R0..R3=(0x" << std::setw(8) << ctx.r[0]
                << ", 0x" << std::setw(8) << ctx.r[1]
                << ", 0x" << std::setw(8) << ctx.r[2]
                << ", 0x" << std::setw(8) << ctx.r[3] << ")";
            std::lock_guard<std::mutex> lock(state_mutex_);
            last_unimpl_line_ = oss.str();
        }
        hit_unimpl_.store(true, std::memory_order_release);
        ctx.r[0] = STATUS_NOT_IMPLEMENTED;
        if (stop_on_unimpl_) {
            if (auto* cur_cpu = CurrentCpu()) {
                cur_cpu->RequestStop();
            }
        }
        return;
    }

    Logger::Instance().Log(LogTag::SYSCALL, "Unexpected SVC immediate: 0x" + std::to_string(svc_imm));
    ctx.r[0] = STATUS_NOT_IMPLEMENTED;
}

bool Nt32Kernel::ExecuteModule(const LoadedModule& mod,
                               uint64_t max_instructions,
                               uint32_t* exit_code_out) {
    if (!cpu_) {
        return false;
    }
    terminated_.store(false, std::memory_order_release);
    hit_unimpl_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        last_unimpl_line_.clear();
    }
    exit_code_.store(0, std::memory_order_release);

    Peb32 peb{};
    arena_.Read(kPebBase, &peb, sizeof(peb));
    peb.ImageBaseAddress = mod.base;
    arena_.WriteDirect(kPebBase, &peb, sizeof(peb));

    auto& ctx = cpu_->Context();
    ctx.r.fill(0);
    ctx.SetSp(stack_top_ - 16u);
    ctx.SetLr(0);
    ctx.SetThumb(true);
    ctx.SetPc(mod.entry_point & ~1u);
    ctx.tpidrurw = kTebBase;

    const bool ok = cpu_->Run(max_instructions);
    StopAndJoinAllThreads();
    if (exit_code_out) {
        *exit_code_out = exit_code_.load(std::memory_order_acquire);
    }
    return ok;
}

bool Nt32Kernel::ExecuteLdrInitializeThunk(const LoadedModule& ntdll_mod,
                                           GuestAddr image_base,
                                           GuestAddr target_entry_va,
                                           uint64_t max_instructions) {
    if (!cpu_) return false;
    auto it = ntdll_mod.exports.find("LdrInitializeThunk");
    if (it == ntdll_mod.exports.end()) {
        return false;
    }
    const GuestAddr ldr_init = it->second & ~1u;
    ntdll_base_ = ntdll_mod.base;
    ldr_init_va_ = ldr_init;

    // Populate PEB->ImageBaseAddress so LdrpInitializeProcess reads valid PE headers
    Peb32 peb{};
    arena_.Read(kPebBase, &peb, sizeof(peb));
    peb.ImageBaseAddress = image_base;
    arena_.WriteDirect(kPebBase, &peb, sizeof(peb));

    terminated_.store(false, std::memory_order_release);
    hit_unimpl_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        last_unimpl_line_.clear();
    }
    exit_code_.store(0, std::memory_order_release);

    // Prepare ARMNT CONTEXT on guest stack
    const GuestAddr ctx_va = (stack_top_ - 0x400u) & ~0xFu;
    ArmntContext32 gctx{};
    gctx.ContextFlags = 0x00200007u; // CONTEXT_ARM | CONTEXT_CONTROL | CONTEXT_INTEGER
    gctx.R0 = kPebBase;              // NtProcessStartup(PPEB Peb) / initial thread param
    gctx.Sp = ctx_va - 0x40u;
    gctx.Pc = target_entry_va | 1u;
    gctx.Cpsr = 0x00000030u; // User + Thumb
    arena_.WriteDirect(ctx_va, &gctx, sizeof(gctx));

    auto& ctx = cpu_->Context();
    ctx.r.fill(0);
    ctx.r[0] = ctx_va;          // PCONTEXT
    ctx.r[1] = ntdll_mod.base;  // BaseOfNtdll
    ctx.SetSp(ctx_va - 0x40u);
    ctx.SetLr(0);
    ctx.SetThumb(true);
    ctx.SetPc(ldr_init);
    ctx.tpidrurw = kTebBase;

    const bool ok = cpu_->Run(max_instructions);
    StopAndJoinAllThreads();
    return ok;
}

} // namespace ffubox::nt32
