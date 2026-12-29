#pragma once

#include "ffubox/cpu_backend.h"
#include "ffubox/guest_arena.h"
#include "ffubox/nt32/hle_thunk.h"
#include "ffubox/nt32/pe_loader.h"
#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/nt32/win32k.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ffubox::nt32 {

using NtSyscallHandler = std::function<NtStatus(CpuContext& ctx, GuestArena& arena)>;

// Abstract read-only registry backend (keeps ffubox_nt32 decoupled from ffubox_prep_lib).
class IRegistryReader {
public:
    virtual ~IRegistryReader() = default;
    virtual bool KeyExists(const std::string& hive, const std::string& subkey) const = 0;
    virtual bool QueryValue(const std::string& hive,
                            const std::string& subkey,
                            const std::string& value_name,
                            uint32_t& out_type,
                            std::vector<uint8_t>& out_data) const = 0;
    struct ValueEntry {
        std::string name;
        uint32_t type = 0;
        std::vector<uint8_t> data;
    };
    virtual bool EnumSubkeys(const std::string& /*hive*/,
                             const std::string& /*subkey*/,
                             std::vector<std::string>& /*out_subkeys*/) const {
        return false;
    }
    virtual bool EnumValues(const std::string& /*hive*/,
                            const std::string& /*subkey*/,
                            std::vector<ValueEntry>& /*out_values*/) const {
        return false;
    }
};

struct KernelHandleObject {
    enum class Kind : uint8_t {
        ConsoleStdout,
        ConsoleStdin,
        ConsoleStderr,
        File,
        Event,
        Mutant,
        Semaphore,
        Thread,
        RegistryKey,
        Directory,
        SymbolicLink,
        Section,
        Port,
    };
    Kind kind = Kind::File;
    std::string path_or_key;
    std::string hive_name;
    std::string host_path;
    bool signaled = false;
    bool manual_reset = false;
    bool section_is_image = false;
    bool dirty_write = false;
    std::vector<uint8_t> file_bytes;
    uint64_t file_pos = 0;
    uint64_t section_max_size = 0;

    // Synchronization / thread state (guarded by Nt32Kernel::wait_mutex_)
    std::mutex sync_mutex;
    std::condition_variable sync_cv;
    uint32_t owner_tid = 0;
    int32_t recursion_count = 0;
    int32_t sem_count = 0;
    int32_t sem_max = 1;
    uint32_t thread_id = 0;
    bool thread_exited = false;
    uint32_t thread_exit_code = 0;

    KernelHandleObject() = default;
    KernelHandleObject(const KernelHandleObject&) = delete;
    KernelHandleObject& operator=(const KernelHandleObject&) = delete;
    KernelHandleObject(KernelHandleObject&& o) noexcept
        : kind(o.kind),
          path_or_key(std::move(o.path_or_key)),
          hive_name(std::move(o.hive_name)),
          host_path(std::move(o.host_path)),
          signaled(o.signaled),
          manual_reset(o.manual_reset),
          section_is_image(o.section_is_image),
          dirty_write(o.dirty_write),
          file_bytes(std::move(o.file_bytes)),
          file_pos(o.file_pos),
          section_max_size(o.section_max_size),
          owner_tid(o.owner_tid),
          recursion_count(o.recursion_count),
          sem_count(o.sem_count),
          sem_max(o.sem_max),
          thread_id(o.thread_id),
          thread_exited(o.thread_exited),
          thread_exit_code(o.thread_exit_code) {}
    KernelHandleObject& operator=(KernelHandleObject&& o) noexcept {
        if (this != &o) {
            kind = o.kind;
            path_or_key = std::move(o.path_or_key);
            hive_name = std::move(o.hive_name);
            host_path = std::move(o.host_path);
            signaled = o.signaled;
            manual_reset = o.manual_reset;
            section_is_image = o.section_is_image;
            dirty_write = o.dirty_write;
            file_bytes = std::move(o.file_bytes);
            file_pos = o.file_pos;
            section_max_size = o.section_max_size;
            owner_tid = o.owner_tid;
            recursion_count = o.recursion_count;
            sem_count = o.sem_count;
            sem_max = o.sem_max;
            thread_id = o.thread_id;
            thread_exited = o.thread_exited;
            thread_exit_code = o.thread_exit_code;
        }
        return *this;
    }
};

struct SyscallTraceEntry {
    uint32_t ssn = 0;
    std::string name;
    std::string first_caller;
    GuestAddr first_pc = 0;
    uint32_t count = 0;
    bool is_win32k = false;
};

struct SyscallDiagnosticSummary {
    std::vector<SyscallTraceEntry> unimpl_nt_syscalls;
    std::vector<SyscallTraceEntry> win32k_syscalls;
    std::vector<std::string> missing_files;
    std::vector<std::string> debug_strings;
    uint32_t threads_created = 0;
    uint64_t total_syscalls = 0;
};

class Nt32Kernel {
public:
    Nt32Kernel(GuestArena& arena, ThunkRegistry& thunks, PeLoader& loader);
    ~Nt32Kernel();

    Nt32Kernel(const Nt32Kernel&) = delete;
    Nt32Kernel& operator=(const Nt32Kernel&) = delete;

    bool Initialize(const std::string& profile_name,
                    uint32_t os_major = 10,
                    uint32_t os_minor = 0,
                    uint32_t os_build = 10586,
                    bool enable_fastmem = true);

    void SetSsnTable(SsnTable table);
    void MergeSsnTable(const SsnTable& extra);
    void SetApiSetMap(const std::vector<uint8_t>& raw_apiset_section);
    void SetRegistryReader(const IRegistryReader* reader) { reg_reader_ = reader; }
    void SetRootfsDir(const std::string& rootfs_dir) { rootfs_dir_ = rootfs_dir; }
    void SetOverlayDir(const std::string& overlay_dir);
    void SetTraceSyscalls(bool trace) { trace_syscalls_ = trace; }
    void SetStopOnUnimpl(bool stop) { stop_on_unimpl_ = stop; }
    void SetImageSubsystem(uint32_t subsystem);
    void SetConsoleHandle(GuestAddr handle);
    void SetProcessCommandLine(const std::string& image_path, const std::string& cmd_line);
    uint32_t CreateSyntheticEvent(bool manual_reset, bool initial_state);
    uint32_t DuplicateSyntheticHandle(uint32_t handle);
    bool SignalSyntheticEvent(uint32_t handle);
    bool TryConsumeSignaledEvent(uint32_t handle);
    int64_t QueryQpcTicks() const;

    void RegisterSyscall(const std::string& name, NtSyscallHandler handler);
    void SetStdoutCallback(std::function<void(const std::string&)> cb) { stdout_cb_ = std::move(cb); }
    void SetDebugStringCallback(std::function<void(const std::string&)> cb) { debug_string_cb_ = std::move(cb); }

    bool ExecuteModule(const LoadedModule& mod,
                       uint64_t max_instructions = 100000,
                       uint32_t* exit_code_out = nullptr);

    // Executes real ntdll!LdrInitializeThunk(PCONTEXT, BaseOfNtdll)
    bool ExecuteLdrInitializeThunk(const LoadedModule& ntdll_mod,
                                   GuestAddr image_base,
                                   GuestAddr target_entry_va,
                                   uint64_t max_instructions = 200000);

    void RequestStopAll();
    void StopAndJoinAllThreads();

    void HandleSvc(CpuContext& ctx, uint32_t svc_imm);

    CpuBackend* Cpu() { return cpu_.get(); }
    HleExportPatcher& HlePatcher() { return hle_patcher_; }
    bool DidTerminate() const { return terminated_.load(std::memory_order_acquire); }
    bool HitUnimpl() const { return hit_unimpl_.load(std::memory_order_acquire); }
    std::string LastUnimplLine() const;
    std::string LastHardErrorSummary() const;
    uint32_t ExitCode() const { return exit_code_.load(std::memory_order_acquire); }
    GuestAddr TebAddress() const { return kTebBase; }
    GuestAddr PebAddress() const { return kPebBase; }
    GuestAddr KuserAddress() const { return kKuserSharedDataBase; }
    std::string SymbolizeAddress(GuestAddr addr) const;

    struct MappedImageInfo {
        GuestAddr base = 0;
        uint32_t size = 0;
        std::string name;
    };

    SyscallDiagnosticSummary GetDiagnostics() const;
    void ResetDiagnostics();
    std::vector<MappedImageInfo> MappedImages() const;

    uint32_t ReadSyscallArg(const CpuContext& ctx, uint32_t index) const;
    std::string ReadUnicodeString(GuestAddr ustr_va) const;
    std::string ReadObjectAttributesName(GuestAddr obj_attr_va) const;

private:
    struct GuestThread {
        uint32_t tid = 0;
        uint32_t cpu_index = 0;
        GuestAddr teb_addr = 0;
        GuestAddr stack_base = 0;
        GuestAddr stack_limit = 0;
        std::unique_ptr<CpuBackend> cpu;
        std::thread host_thread;
        std::shared_ptr<KernelHandleObject> handle_obj;
        std::mutex suspend_mutex;
        std::condition_variable suspend_cv;
        int32_t suspend_count = 0;
        std::atomic<bool> exited{false};
        std::atomic<uint32_t> exit_code{0};
    };

    void RegisterBuiltinSyscalls();
    uint32_t AllocHandle(KernelHandleObject obj);
    uint32_t AllocHandlePtr(std::shared_ptr<KernelHandleObject> obj);
    std::shared_ptr<KernelHandleObject> LookupHandle(uint32_t handle) const;
    bool ParseRegistryNtPath(const std::string& nt_path, std::string& out_hive, std::string& out_subkey) const;

    uint32_t CurrentTid() const;
    CpuBackend* CurrentCpu() const;
    bool IsWaitObjectSignaledLocked(const KernelHandleObject& obj, uint32_t tid) const;
    void AcquireWaitObjectLocked(KernelHandleObject& obj, uint32_t tid);
    NtStatus WaitForHandles(const std::vector<std::shared_ptr<KernelHandleObject>>& objs,
                            bool wait_all,
                            GuestAddr timeout_ptr);
    void RecordMissingFile(const std::string& nt_path);
    void RecordDebugString(const std::string& msg);

    GuestArena& arena_;
    ThunkRegistry& thunks_;
    PeLoader& loader_;
    const IRegistryReader* reg_reader_ = nullptr;
    std::string rootfs_dir_;
    std::string overlay_dir_;
    std::unique_ptr<CpuBackend> cpu_;
    SsnTable ssn_table_;
    std::unordered_map<std::string, NtSyscallHandler> handlers_;

    mutable std::mutex handles_mutex_;
    std::unordered_map<uint32_t, std::shared_ptr<KernelHandleObject>> handles_;
    uint32_t next_handle_ = 0x100u;

    mutable std::mutex wait_mutex_;
    std::condition_variable wait_cv_;

    struct WorkerFactoryState {
        GuestAddr start_routine = 0;
        GuestAddr start_parameter = 0;
        uint32_t completion_port = 0;
        uint32_t max_threads = 4;
        uint32_t stack_reserve = 0;
        std::mutex mutex;
        std::condition_variable cv;
        uint32_t pending_releases = 0;
        uint32_t active_workers = 0;
        uint32_t waiting_workers = 0;
        bool shutdown = false;
    };

    NtStatus SpawnGuestThread(GuestAddr start_routine,
                              GuestAddr argument,
                              uint32_t create_flags,
                              uint32_t stack_reserve,
                              uint32_t stack_max,
                              uint32_t* out_handle,
                              GuestArena& arena);

    mutable std::mutex threads_mutex_;
    std::vector<std::shared_ptr<GuestThread>> worker_threads_;
    std::unordered_map<uint32_t, std::shared_ptr<WorkerFactoryState>> worker_factories_;
    std::atomic<uint32_t> next_tid_{108u};
    std::atomic<uint32_t> next_cpu_index_{1u};
    std::atomic<GuestAddr> next_worker_teb_{0x7FC00000u};
    GuestAddr ntdll_base_ = 0;
    GuestAddr ldr_init_va_ = 0;
    bool enable_fastmem_ = true;

    std::function<void(const std::string&)> stdout_cb_;
    std::function<void(const std::string&)> debug_string_cb_;

    mutable std::mutex state_mutex_;
    struct OverlayRegValue {
        bool deleted = false;
        uint32_t type = 0;
        std::vector<uint8_t> data;
    };
    std::unordered_map<std::string, bool> overlay_reg_keys_;
    std::unordered_map<std::string, OverlayRegValue> overlay_reg_values_;

    struct MappedDataViewInfo {
        GuestAddr base = 0;
        uint32_t size = 0;
        bool is_file_backed = false;
    };

    std::vector<MappedImageInfo> mapped_images_;
    std::vector<MappedDataViewInfo> mapped_data_views_;
    HleExportPatcher hle_patcher_;
    Win32kSubsystem win32k_;

    std::vector<SyscallTraceEntry> unimpl_nt_list_;
    std::unordered_map<uint32_t, size_t> unimpl_nt_index_;
    std::vector<SyscallTraceEntry> win32k_list_;
    std::unordered_map<uint32_t, size_t> win32k_index_;
    std::vector<std::string> missing_files_;
    std::unordered_map<std::string, bool> missing_files_seen_;
    std::vector<std::string> debug_strings_;
    std::unordered_map<std::string, uint16_t> atoms_;
    uint16_t next_atom_ = 0xC000u;
    GuestAddr dbwin_buffer_va_ = 0;
    uint32_t threads_created_ = 0;
    uint64_t total_syscalls_ = 0;

    bool NtPathToRelative(const std::string& nt_path, std::string& out_rel) const;
    std::string ResolveCaseInsensitive(const std::string& base_dir, const std::string& rel) const;
    std::string ResolveRootfsRelPath(const std::string& rel) const;
    std::string MakeRegKeyId(const std::string& hive, const std::string& subkey) const;
    std::string MakeRegValueId(const std::string& hive, const std::string& subkey, const std::string& value_name) const;
    void FlushFileHandle(KernelHandleObject& obj);

    std::string profile_name_ = "default";
    uint32_t pid_ = 100;
    uint32_t tid_ = 104;
    GuestAddr stack_top_ = 0x01000000u;
    std::atomic<bool> terminated_{false};
    std::atomic<bool> hit_unimpl_{false};
    bool trace_syscalls_ = false;
    bool stop_on_unimpl_ = false;
    std::string last_unimpl_line_;
    std::string last_hard_error_summary_;
    std::atomic<uint32_t> exit_code_{0};
};

} // namespace ffubox::nt32
