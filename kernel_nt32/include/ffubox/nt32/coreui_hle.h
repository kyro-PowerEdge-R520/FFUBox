#pragma once

#include "ffubox/guest_arena.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/types.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ffubox::nt32 {

class Nt32Kernel;

// Reusable in-process CoreMessaging / CoreUIComponents HLE shim and
// dwmmobile entry-point logger. (DXGI/D3D11 live in D3D11Hle.)
//
// Opt-in via Install(); leaves unrelated binaries untouched.
// Implements a thread-safe per-ICoreUI work queue and emits a tiny Thumb-2
// dispatch loop for ICoreUI::vtable[28] so guest worker threads execute
// queued callbacks natively without re-entering Dynarmic from CallSVC.
class CoreUiHle {
public:
    CoreUiHle() = default;
    ~CoreUiHle();

    CoreUiHle(const CoreUiHle&) = delete;
    CoreUiHle& operator=(const CoreUiHle&) = delete;

    bool Install(Nt32Kernel& kernel, GuestArena& arena, ThunkRegistry& thunks);
    void RequestStop();

    struct Stats {
        uint64_t messages_enqueued = 0;
        uint64_t messages_dispatched = 0;
        uint64_t v28_iterations = 0;
        uint32_t handlers_registered = 0;
        uint32_t coreui_instances = 0;
        uint32_t dwm_calls = 0;
    };

    Stats GetStats() const;

private:
    struct RegisteredHandler {
        GuestAddr owner_coreui = 0;
        GuestAddr callback_fn = 0;
        GuestAddr callback_ctx = 0;
        uint32_t handler_id = 0;
    };

    struct RegisteredTimer {
        GuestAddr owner_coreui = 0;
        GuestAddr callback_fn = 0;
        GuestAddr callback_ctx = 0;
        bool is_v15_timer = false;
        bool armed = false;
        std::chrono::steady_clock::time_point due_time{};
        int64_t period_100ns = 0;
    };

    struct SharedBuf {
        GuestAddr buf_va = 0;
        uint32_t size = 0;
    };

    struct QueuedTask {
        GuestAddr target_coreui = 0;
        uint32_t target_handler_id = 0;
        GuestAddr callback_fn = 0;
        GuestAddr callback_ctx = 0;
        GuestAddr buf_va = 0;
        uint32_t msg_size = 0;
    };

    struct RegisteredWaitHandle {
        uint32_t handle = 0;
        GuestAddr callback_fn = 0;
        GuestAddr callback_ctx = 0;
    };

    struct CoreUiQueue {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<QueuedTask> tasks;
        std::vector<RegisteredWaitHandle> wait_handles;
        uint64_t dispatched = 0;
        bool quit_requested = false;
        GuestAddr tick_fn = 0;
        GuestAddr tick_ctx = 0;
        GuestAddr tick_deadline_va = 0;
        uint64_t ticks_dispatched = 0;
    };

    struct PendingMsg {
        bool valid = false;
        GuestAddr source_coreui = 0;
        uint32_t target_handler_id = 0;
        GuestAddr buf_va = 0;
        uint32_t msg_size = 0;
        GuestAddr caller_lr = 0;
        std::chrono::steady_clock::time_point created_at{};
    };

    struct PageClientState {
        uint32_t page_id = 0;
        GuestAddr user_data = 0;    // Page* (from vtable[14], returned by vtable[13])
        GuestAddr listener = 0;     // Page+0x20 COM callback interface (from vtable[3])
        GuestAddr owner_coreui = 0; // ICoreUI dispatcher for page lifecycle callbacks
        GuestAddr cb_fn4 = 0;       // OnNavigatingTo (enqueued on vtable[6] PageReady)
        GuestAddr cb_fn3 = 0;       // OnNavigatedTo (enqueued on vtable[7] NavigatingReady)
    };

    struct SessionClientState {
        GuestAddr owner_coreui = 0;
        GuestAddr top_page_client = 0;
        GuestAddr pending_page_client = 0;
    };

    GuestAddr MakeFakeComObject(const char* tag, uint32_t num_slots);
    bool EmitDispatchLoopStub(GuestAddr stub_va, uint32_t pop_thunk_id);
    GuestAddr AllocMsgBuffer(uint32_t size);

    void CommitPendingForCaller(uint64_t caller_key);
    void CommitAllPendingForTarget(GuestAddr target_coreui);
    void CommitPendingMsgLocked(PendingMsg& pm);
    void EnqueueTask(const QueuedTask& task);
    void EnqueueTaskFront(const QueuedTask& task);
    std::shared_ptr<CoreUiQueue> GetOrCreateQueue(GuestAddr coreui_va);

    void HandleICoreUiSlot(const char* tag, uint32_t slot, ThunkCallContext& tc);
    void HandlePopDispatchTask(ThunkCallContext& tc);

    static uint64_t CurrentCallerKey();

    Nt32Kernel* kernel_ = nullptr;
    GuestArena* arena_ = nullptr;
    ThunkRegistry* thunks_ = nullptr;

    GuestAddr dispatch_loop_va_ = 0;
    uint32_t next_com_off_ = 0x1000u;
    uint32_t next_msg_off_ = 0;
    uint32_t next_id_ = 0x101u;

    std::atomic<bool> stop_requested_{false};
    std::atomic<uint64_t> messages_enqueued_{0};
    std::atomic<uint64_t> messages_dispatched_{0};
    std::atomic<uint64_t> v28_iterations_{0};
    std::atomic<uint32_t> handlers_registered_{0};
    std::atomic<uint32_t> coreui_instances_{0};
    std::atomic<uint32_t> dwm_calls_{0};

    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, GuestAddr> coreui_by_thread_;
    std::unordered_map<uint32_t, RegisteredHandler> handlers_;
    std::unordered_map<GuestAddr, RegisteredTimer> timers_;
    std::unordered_map<uint32_t, SharedBuf> shared_bufs_;
    std::unordered_map<GuestAddr, std::shared_ptr<CoreUiQueue>> queues_;
    std::unordered_map<uint64_t, PendingMsg> pending_by_caller_;
    std::unordered_map<GuestAddr, PageClientState> page_clients_;
    std::unordered_map<GuestAddr, SessionClientState> session_clients_;
    struct StreamState {
        std::vector<uint8_t> data;
        size_t pos = 0;
    };

    std::unordered_map<GuestAddr, std::vector<GuestAddr>> object_collections_;
    std::unordered_map<GuestAddr, StreamState> streams_;
    std::unordered_map<std::string, uint32_t> slot_log_counts_;
    GuestAddr start_menu_model_va_{0};
    GuestAddr client_window_coreui_{0};
    GuestAddr client_window_cb_obj_{0};
    GuestAddr client_window_cb_fn4_{0};
    bool client_window_visible_redelivered_{false};
    bool startpage_uib_guarded_{false};
    uint32_t last_r1_14_4c_{0};
};

} // namespace ffubox::nt32
