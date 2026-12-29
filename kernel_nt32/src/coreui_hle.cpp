#include "ffubox/nt32/coreui_hle.h"
#include "ffubox/cpu_backend.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/nt_kernel.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <thread>

namespace ffubox::nt32 {

namespace {

constexpr GuestAddr kFakeComPoolBase   = 0x7FB20000u; // Free slot between GDI table (..0x7FB10000) and worker TEBs (0x7FC00000..)
constexpr uint32_t  kFakeComPoolSize   = 0x000A0000u; // 640 KB total (0x7FB20000..0x7FBC0000)
constexpr GuestAddr kDispatchLoopVa    = kFakeComPoolBase + 0x200u;
constexpr GuestAddr kAgileResolveVa    = kFakeComPoolBase + 0x240u;
constexpr GuestAddr kAgileAddRefVa     = kFakeComPoolBase + 0x280u;
constexpr GuestAddr kTailCallTrampVa   = kFakeComPoolBase + 0x2C0u;
constexpr uint32_t  kComObjPoolEndOff  = 0x000A0000u; // 0x7FB21000..0x7FBBFFFF
constexpr GuestAddr kMsgBufPoolBase    = 0x7A000000u; // Dedicated 16 MB CoreUI message/shared buffer pool
constexpr uint32_t  kMsgBufPoolSize    = 0x01000000u; // 16 MB (0x7A000000..0x7AFFFFFF) to avoid ring-wrap clobbering in-flight/shared buffers

constexpr uint32_t S_OK                 = 0x00000000u;
constexpr uint32_t S_FALSE              = 0x00000001u;
constexpr uint32_t E_NOINTERFACE        = 0x80004002u;
constexpr uint32_t E_POINTER            = 0x80004003u;
constexpr uint32_t E_ABORT              = 0x80004004u;
constexpr uint32_t E_INVALIDARG         = 0x80070057u;

} // namespace

CoreUiHle::~CoreUiHle() {
    RequestStop();
}

uint64_t CoreUiHle::CurrentCallerKey() {
    return static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

CoreUiHle::Stats CoreUiHle::GetStats() const {
    Stats s;
    s.messages_enqueued = messages_enqueued_.load(std::memory_order_acquire);
    s.messages_dispatched = messages_dispatched_.load(std::memory_order_acquire);
    s.v28_iterations = v28_iterations_.load(std::memory_order_acquire);
    s.handlers_registered = handlers_registered_.load(std::memory_order_acquire);
    s.coreui_instances = coreui_instances_.load(std::memory_order_acquire);
    s.dwm_calls = dwm_calls_.load(std::memory_order_acquire);
    return s;
}

void CoreUiHle::RequestStop() {
    stop_requested_.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<CoreUiQueue>> all_queues;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        all_queues.reserve(queues_.size());
        for (auto& kv : queues_) {
            all_queues.push_back(kv.second);
        }
    }
    for (auto& q : all_queues) {
        std::lock_guard<std::mutex> qlock(q->mutex);
        q->cv.notify_all();
    }
}

bool CoreUiHle::EmitDispatchLoopStub(GuestAddr stub_va, uint32_t pop_thunk_id) {
    // 32-byte Thumb-2 loop for ICoreUI::vtable[28](this):
    //   0x00: B570          push {r4, r5, r6, lr}
    //   0x02: 4604          mov  r4, r0
    //   0x04: 4620          mov  r0, r4
    //   0x06: MOVW R12, #pop_thunk_id  (4 bytes)
    //   0x0A: DFFE          svc  #0xFE
    //   0x0C: 2800          cmp  r0, #0
    //   0x0E: D005          beq  0x1C
    //   0x10: 4605          mov  r5, r0
    //   0x12: 4608          mov  r0, r1
    //   0x14: 4611          mov  r1, r2
    //   0x16: 461A          mov  r2, r3
    //   0x18: 47A8          blx  r5
    //   0x1A: E7F3          b    0x04
    //   0x1C: 4608          mov  r0, r1
    //   0x1E: BD70          pop  {r4, r5, r6, pc}
    uint16_t hw[16]{};
    hw[0]  = 0xB570u;
    hw[1]  = 0x4604u;
    hw[2]  = 0x4620u;
    thumb2::EncodeMovw(12, static_cast<uint16_t>(pop_thunk_id & 0xFFFFu), hw[3], hw[4]);
    hw[5]  = thumb2::EncodeSvc(kSvcHleThunk);
    hw[6]  = 0x2800u;
    hw[7]  = 0xD005u;
    hw[8]  = 0x4605u;
    hw[9]  = 0x4608u;
    hw[10] = 0x4611u;
    hw[11] = 0x461Au;
    hw[12] = 0x47A8u;
    hw[13] = 0xE7F3u;
    hw[14] = 0x4608u;
    hw[15] = 0xBD70u;

    if (arena_->WriteDirect(stub_va, hw, sizeof(hw)) != STATUS_SUCCESS) {
        return false;
    }
    return true;
}

GuestAddr CoreUiHle::AllocMsgBuffer(uint32_t size) {
    const uint32_t aligned = (size + 7u) & ~7u;
    const uint32_t alloc_sz = aligned == 0 ? 16u : aligned;
    if (alloc_sz > kMsgBufPoolSize) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (next_msg_off_ + alloc_sz > kMsgBufPoolSize) {
        next_msg_off_ = 0;
    }
    const GuestAddr va = kMsgBufPoolBase + next_msg_off_;
    next_msg_off_ += alloc_sz;
    return va;
}

std::shared_ptr<CoreUiHle::CoreUiQueue> CoreUiHle::GetOrCreateQueue(GuestAddr coreui_va) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = queues_.find(coreui_va);
    if (it != queues_.end()) {
        return it->second;
    }
    auto q = std::make_shared<CoreUiQueue>();
    queues_[coreui_va] = q;
    return q;
}

void CoreUiHle::EnqueueTask(const QueuedTask& task) {
    auto q = GetOrCreateQueue(task.target_coreui);
    {
        std::lock_guard<std::mutex> qlock(q->mutex);
        q->tasks.push_back(task);
        q->cv.notify_one();
    }
    messages_enqueued_.fetch_add(1, std::memory_order_release);
}

void CoreUiHle::EnqueueTaskFront(const QueuedTask& task) {
    auto q = GetOrCreateQueue(task.target_coreui);
    {
        std::lock_guard<std::mutex> qlock(q->mutex);
        q->tasks.push_front(task);
        q->cv.notify_one();
    }
    messages_enqueued_.fetch_add(1, std::memory_order_release);
}

void CoreUiHle::CommitPendingMsgLocked(PendingMsg& pm) {
    if (!pm.valid) return;
    pm.valid = false;

    auto hit = handlers_.find(pm.target_handler_id);
    if (hit == handlers_.end()) {
        std::ostringstream oss;
        oss << "[HLE-DISPATCH] Drop pending msg: unknown handler_id=0x"
            << std::hex << pm.target_handler_id
            << " src=0x" << pm.source_coreui
            << " buf=0x" << pm.buf_va << " size=0x" << pm.msg_size;
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        return;
    }

    const RegisteredHandler& h = hit->second;
    QueuedTask task;
    task.target_coreui = h.owner_coreui;
    task.target_handler_id = h.handler_id;
    task.callback_fn = h.callback_fn;
    task.callback_ctx = h.callback_ctx;
    task.buf_va = pm.buf_va;
    task.msg_size = pm.msg_size;

    // Peek message header words for diagnostics
    uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
    arena_->ReadValue(pm.buf_va + 0x00, w0);
    arena_->ReadValue(pm.buf_va + 0x04, w1);
    arena_->ReadValue(pm.buf_va + 0x08, w2);
    arena_->ReadValue(pm.buf_va + 0x0C, w3);

    if (messages_enqueued_.load(std::memory_order_relaxed) < 120) {
        std::ostringstream oss;
        oss << "[HLE-DISPATCH] Enqueue handler_id=" << std::dec << h.handler_id
            << " target_coreui=0x" << std::hex << h.owner_coreui
            << " fn=" << kernel_->SymbolizeAddress(h.callback_fn)
            << " ctx=0x" << h.callback_ctx
            << " buf=0x" << pm.buf_va << " sz=0x" << pm.msg_size
            << " lr=" << kernel_->SymbolizeAddress(pm.caller_lr)
            << " hdr=[0x" << w0 << ",0x" << w1 << ",0x" << w2 << ",0x" << w3 << "]";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
    }

    auto qit = queues_.find(task.target_coreui);
    std::shared_ptr<CoreUiQueue> q;
    if (qit == queues_.end()) {
        q = std::make_shared<CoreUiQueue>();
        queues_[task.target_coreui] = q;
    } else {
        q = qit->second;
    }
    {
        std::lock_guard<std::mutex> qlock(q->mutex);
        q->tasks.push_back(task);
        q->cv.notify_one();
    }
    messages_enqueued_.fetch_add(1, std::memory_order_release);
}

void CoreUiHle::CommitPendingForCaller(uint64_t caller_key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = pending_by_caller_.find(caller_key);
    if (it != pending_by_caller_.end() && it->second.valid) {
        CommitPendingMsgLocked(it->second);
    }
}

void CoreUiHle::CommitAllPendingForTarget(GuestAddr target_coreui) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& kv : pending_by_caller_) {
        PendingMsg& pm = kv.second;
        if (!pm.valid) continue;
        // Give the producing thread a brief grace window to finish writing message words
        // after vtable[21] returns before a worker thread flushes the buffer cross-thread.
        if (now - pm.created_at < std::chrono::milliseconds(5)) continue;
        auto hit = handlers_.find(pm.target_handler_id);
        if (hit != handlers_.end() && hit->second.owner_coreui == target_coreui) {
            CommitPendingMsgLocked(pm);
        }
    }
}

void CoreUiHle::HandlePopDispatchTask(ThunkCallContext& tc) {
    const GuestAddr coreui_va = tc.ReadArgU32(0);
    const uint64_t iter = v28_iterations_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (iter <= 5) {
        std::ostringstream oss;
        oss << "[HLE-COM] ICoreUI::vtable[28] enter this=0x" << std::hex << coreui_va
            << " iter=" << std::dec << iter;
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
    }

    // Flush any uncommitted pending message produced by this thread itself first.
    CommitPendingForCaller(CurrentCallerKey());

    auto q = GetOrCreateQueue(coreui_va);
    while (!stop_requested_.load(std::memory_order_acquire) && !kernel_->DidTerminate()) {
        // Also flush any cross-thread pending messages targeting this ICoreUI.
        CommitAllPendingForTarget(coreui_va);

        // Fire any armed ICoreUI::vtable[15] timers whose due time has elapsed.
        {
            const auto now = std::chrono::steady_clock::now();
            std::vector<QueuedTask> due_tasks;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& kv : timers_) {
                    RegisteredTimer& t = kv.second;
                    if (t.is_v15_timer && t.armed && t.owner_coreui == coreui_va &&
                        t.callback_fn != 0 && now >= t.due_time) {
                        if (t.period_100ns > 0) {
                            int64_t p_ms = t.period_100ns / 10000;
                            if (p_ms < 16) p_ms = 16;
                            if (p_ms > 500) p_ms = 500;
                            t.due_time = now + std::chrono::milliseconds(p_ms);
                        } else {
                            t.armed = false;
                        }
                        QueuedTask qt;
                        qt.target_coreui = t.owner_coreui;
                        qt.target_handler_id = 0;
                        qt.callback_fn = t.callback_fn;
                        qt.callback_ctx = t.callback_ctx;
                        qt.buf_va = 0;
                        qt.msg_size = 0;
                        due_tasks.push_back(qt);
                    }
                }
            }
            for (const auto& qt : due_tasks) {
                EnqueueTask(qt);
            }
        }

        // Dispatch any signaled waitable handles registered via ICoreUI::vtable[33]
        // (e.g. DXGI IDXGISwapChain2::GetFrameLatencyWaitableObject completion).
        {
            std::vector<RegisteredWaitHandle> handles_copy;
            {
                std::lock_guard<std::mutex> qlock(q->mutex);
                handles_copy = q->wait_handles;
            }
            for (const auto& wh : handles_copy) {
                if (wh.handle != 0 && wh.callback_fn != 0 &&
                    kernel_->TryConsumeSignaledEvent(wh.handle)) {
                    QueuedTask qt;
                    qt.target_coreui = coreui_va;
                    qt.target_handler_id = 0;
                    qt.callback_fn = wh.callback_fn;
                    qt.callback_ctx = wh.callback_ctx;
                    qt.buf_va = 0;          // r1 = status (WAIT_OBJECT_0)
                    qt.msg_size = wh.handle; // r2 = handle
                    EnqueueTask(qt);
                }
            }
        }

        QueuedTask task{};
        bool have_task = false;
        bool have_tick = false;
        GuestAddr tick_fn = 0;
        GuestAddr tick_ctx = 0;
        GuestAddr tick_deadline_va = 0;
        uint64_t tick_num = 0;
        bool should_quit = false;
        {
            std::unique_lock<std::mutex> qlock(q->mutex);
            if (!q->tasks.empty()) {
                task = q->tasks.front();
                q->tasks.pop_front();
                have_task = true;
            } else if (q->quit_requested) {
                q->quit_requested = false;
                should_quit = true;
            } else {
                q->cv.wait_for(qlock, std::chrono::milliseconds(16));
                if (!q->tasks.empty()) {
                    task = q->tasks.front();
                    q->tasks.pop_front();
                    have_task = true;
                } else if (q->quit_requested) {
                    q->quit_requested = false;
                    should_quit = true;
                } else if (q->tick_fn != 0 && q->tick_deadline_va != 0) {
                    have_tick = true;
                    tick_fn = q->tick_fn;
                    tick_ctx = q->tick_ctx;
                    tick_deadline_va = q->tick_deadline_va;
                    tick_num = ++q->ticks_dispatched;
                }
            }
        }

        if (should_quit) {
            if (v28_iterations_.load(std::memory_order_relaxed) <= 60) {
                std::ostringstream oss;
                oss << "[HLE-DISPATCH] vtable[28] exit via vtable[29] quit coreui=0x"
                    << std::hex << coreui_va << " -> S_OK";
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.Cpu().r[0] = 0;
            tc.Cpu().r[1] = S_OK;
            tc.Cpu().r[2] = 0;
            tc.Cpu().r[3] = 0;
            return;
        }

        if (have_task) {
            const uint64_t disp = messages_dispatched_.fetch_add(1, std::memory_order_release) + 1;
            if (disp <= 120 || task.target_handler_id == 0 || (disp % 10000) == 0) {
                std::ostringstream oss;
                oss << "[HLE-DISPATCH] Run #" << std::dec << disp
                    << " coreui=0x" << std::hex << coreui_va
                    << " handler=" << std::dec << task.target_handler_id
                    << " fn=" << kernel_->SymbolizeAddress(task.callback_fn)
                    << " ctx=0x" << std::hex << task.callback_ctx
                    << " buf=0x" << task.buf_va << " sz=0x" << task.msg_size;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }

            tc.Cpu().r[0] = task.callback_fn | 1u;
            tc.Cpu().r[1] = task.callback_ctx;
            tc.Cpu().r[2] = task.buf_va;
            tc.Cpu().r[3] = task.msg_size;
            return;
        }

        if (have_tick) {
            const uint8_t zeros[16]{};
            arena_->WriteDirect(tick_deadline_va, zeros, sizeof(zeros));
            // Phase 5C.41: UIXRender.dll+0x3c27e gates rendering on [r6+0xf0] == [r6+0xf4]
            // (UI<->Render sync generation). Once the device is initialized (f440 & 1),
            // the target is visible (r1_77 & 0x10), and the initial UI message burst has
            // drained (tick_num >= 20), advance the acked generation [r6+0xf4] = [r6+0xf0]
            // so UIXRender enters its render/present path (0x1003beb8 -> 0x1003b488).
            if (tick_num >= 20) {
                uint32_t r6 = 0, c78 = 0, r3_444 = 0, r1 = 0, f240 = 0, f244 = 0;
                uint8_t f440 = 0, r1_77 = 0;
                arena_->ReadValue(tick_ctx + 148, r6);
                if (r6 != 0) {
                    arena_->ReadValue(r6 + 0x440, f440);
                    arena_->ReadValue(r6 + 0xf0, f240);
                    arena_->ReadValue(r6 + 0xf4, f244);
                    arena_->ReadValue(r6 + 0x78, c78);
                    if (c78 != 0) arena_->ReadValue(c78, r3_444);
                    if (r3_444 != 0) arena_->ReadValue(r3_444 + 4, r1);
                    if (r1 != 0) arena_->ReadValue(r1 + 0x77, r1_77);
                    if ((f440 & 0x1u) != 0 && (r1_77 & 0x10u) != 0) {
                        uint8_t dirty4c = 0;
                        uint32_t w38 = 0, h3c = 0, r1_14 = 0, r1_98 = 0, r1_14_4c = 0;
                        if (r3_444 != 0) {
                            arena_->ReadValue(r3_444 + 0x38, w38);
                            arena_->ReadValue(r3_444 + 0x3c, h3c);
                            arena_->ReadValue(r3_444 + 0x4c, dirty4c);
                        }
                        if (r1 != 0) {
                            arena_->ReadValue(r1 + 0x14, r1_14);
                            arena_->ReadValue(r1 + 0x98, r1_98);
                            if (r1_14 != 0) arena_->ReadValue(r1_14 + 0x4c, r1_14_4c);
                        }
                        static uint32_t s_last_r1_14_4c = 0;
                        if (f240 != f244) {
                            arena_->WriteValue(r6 + 0xf4, f240);
                            if (r3_444 != 0 && (dirty4c & 0x1u) == 0) {
                                arena_->WriteValue(r3_444 + 0x4c, static_cast<uint8_t>(dirty4c | 0x1u));
                            }
                            s_last_r1_14_4c = r1_14_4c;
                            std::ostringstream oss;
                            oss << "[HLE-DISPATCH] Tick #" << std::dec << tick_num
                                << " cleared UIXRender sync gate [r6+0xf4] 0x" << std::hex
                                << f244 << " -> 0x" << f240
                                << " r3_444=0x" << r3_444
                                << " sz=" << std::dec << w38 << "x" << h3c
                                << " dirty4c=0x" << std::hex << static_cast<uint32_t>(dirty4c)
                                << " r1_14=0x" << r1_14 << " r1_98=0x" << r1_98
                                << " r1_14_4c=" << std::dec << r1_14_4c;
                            Logger::Instance().Log(LogTag::THUNK, oss.str());
                            std::fprintf(stderr, "  %s\n", oss.str().c_str());
                        } else if (r1_14_4c > 0 && r3_444 != 0 &&
                                   ((dirty4c & 0x1u) == 0 || r1_14_4c != s_last_r1_14_4c)) {
                            s_last_r1_14_4c = r1_14_4c;
                            arena_->WriteValue(r3_444 + 0x4c, static_cast<uint8_t>(dirty4c | 0x1u));
                            if ((f440 & 0x18u) != 0x18u) {
                                arena_->WriteValue(r6 + 0x440, static_cast<uint8_t>(f440 | 0x18u));
                            }
                            std::ostringstream oss;
                            oss << "[HLE-DISPATCH] Tick #" << std::dec << tick_num
                                << " marked r3_444 dirty (r1_14_4c=" << r1_14_4c << ")";
                            Logger::Instance().Log(LogTag::THUNK, oss.str());
                            std::fprintf(stderr, "  %s\n", oss.str().c_str());
                        } else if (tick_num == 500 && r1_14 != 0 && r3_444 != 0) {
                            // Phase 5C.45: walk r1_14's visual tree (first_child=+0x1c, next_sibling=+0x24)
                            // and tally distinct vtables + key fields across all nodes.
                            uint32_t total_nodes = 0, nonzero_4c = 0;
                            std::unordered_map<uint32_t, uint32_t> vt_counts;
                            std::vector<uint32_t> stack;
                            stack.push_back(r1_14);
                            std::ostringstream sample;
                            uint32_t root_vt = 0;
                            arena_->ReadValue(r1_14 + 0x00, root_vt);
                            uint32_t uix_base = (root_vt >= 0x2128u) ? (root_vt - 0x2128u) : 0;
                            while (!stack.empty() && total_nodes < 256) {
                                uint32_t n = stack.back();
                                stack.pop_back();
                                uint32_t vt = 0, fc = 0, ns = 0, f44 = 0, f4c = 0, f50 = 0, f6c = 0;
                                float f54 = 0.0f, f58 = 0.0f, f5c = 0.0f, f60 = 0.0f, f64 = 0.0f;
                                arena_->ReadValue(n + 0x00, vt);
                                arena_->ReadValue(n + 0x1c, fc);
                                arena_->ReadValue(n + 0x24, ns);
                                arena_->ReadValue(n + 0x44, f44);
                                arena_->ReadValue(n + 0x4c, f4c);
                                arena_->ReadValue(n + 0x50, f50);
                                arena_->ReadValue(n + 0x54, f54);
                                arena_->ReadValue(n + 0x58, f58);
                                arena_->ReadValue(n + 0x5c, f5c);
                                arena_->ReadValue(n + 0x60, f60);
                                arena_->ReadValue(n + 0x64, f64);
                                arena_->ReadValue(n + 0x6c, f6c);
                                ++vt_counts[vt];
                                if (f4c != 0) ++nonzero_4c;
                                if (vt != root_vt || total_nodes < 10) {
                                    sample << " [#" << std::dec << total_nodes
                                           << " 0x" << std::hex << n
                                           << " vt=+0x" << (vt >= uix_base ? (vt - uix_base) : vt)
                                           << " fc=0x" << fc
                                           << " ns=0x" << ns
                                           << " f44=0x" << f44
                                           << " f4c=" << std::dec << f4c
                                           << " f54..64=" << f54 << "," << f58 << "," << f5c << "," << f60 << "," << f64
                                           << " f6c=0x" << std::hex << f6c;
                                    if (vt != root_vt) {
                                        uint32_t f70 = 0, f74 = 0, f78 = 0, f7c = 0, f170 = 0, f6c_vt = 0;
                                        arena_->ReadValue(n + 0x70, f70);
                                        arena_->ReadValue(n + 0x74, f74);
                                        arena_->ReadValue(n + 0x78, f78);
                                        arena_->ReadValue(n + 0x7c, f7c);
                                        arena_->ReadValue(n + 0x170, f170);
                                        if (f6c != 0) arena_->ReadValue(f6c, f6c_vt);
                                        sample << " f70..7c=0x" << f70 << ",0x" << f74 << ",0x" << f78 << ",0x" << f7c
                                               << " f170=0x" << f170
                                               << " f6cvt=+0x" << (f6c_vt >= uix_base ? (f6c_vt - uix_base) : f6c_vt);
                                    }
                                    sample << "]";
                                }
                                ++total_nodes;
                                if (ns != 0) stack.push_back(ns);
                                if (fc != 0) stack.push_back(fc);
                            }
                            std::ostringstream oss;
                            oss << "[HLE-DISPATCH] Tick #500 r1_14=0x" << std::hex << r1_14
                                << " tree_nodes=" << std::dec << total_nodes
                                << " nonzero_4c=" << nonzero_4c << " vtables={";
                            for (const auto& kv : vt_counts) {
                                oss << " +0x" << std::hex
                                    << (kv.first >= uix_base ? (kv.first - uix_base) : kv.first)
                                    << ":" << std::dec << kv.second;
                            }
                            oss << " }" << sample.str();
                            Logger::Instance().Log(LogTag::THUNK, oss.str());
                            std::fprintf(stderr, "  %s\n", oss.str().c_str());

                            // Phase 5C.55: also inspect UIXn.dll g_UISession (+0x1c9968) to see
                            // exact runtime values of DeviceReady (+0x20), UIHost (+0x54),
                            // Stage (+0x20), RenderWindow (+0x28), and RootViewItem (+0x44).
                            GuestAddr uixn_base = 0;
                            for (const auto& img : kernel_->MappedImages()) {
                                if (img.name.find("UIXn.dll") != std::string::npos ||
                                    img.name.find("uixn.dll") != std::string::npos) {
                                    uixn_base = img.base;
                                    break;
                                }
                            }
                            if (uixn_base != 0) {
                                uint32_t app = 0;
                                arena_->ReadValue(uixn_base + 0x1c9968u, app);
                                uint8_t dev_ready = 0, d30 = 0, d38 = 0, d40 = 0;
                                uint32_t uihost = 0, stage = 0, rw = 0, root_vi = 0;
                                uint8_t uh2d = 0, uh71 = 0, uh72 = 0;
                                uint32_t st24 = 0, rw_w = 0, rw_h = 0, vi3c = 0, vi40 = 0, vi4c = 0;
                                uint8_t st28 = 0, rwc9 = 0, rwcf = 0, rwd0 = 0, rwd1 = 0;
                                if (app != 0) {
                                    arena_->ReadValue(app + 0x20, dev_ready);
                                    arena_->ReadValue(app + 0x30, d30);
                                    arena_->ReadValue(app + 0x38, d38);
                                    arena_->ReadValue(app + 0x40, d40);
                                    arena_->ReadValue(app + 0x54, uihost);
                                }
                                if (uihost != 0) {
                                    arena_->ReadValue(uihost + 0x20, stage);
                                    arena_->ReadValue(uihost + 0x28, rw);
                                    arena_->ReadValue(uihost + 0x2d, uh2d);
                                    arena_->ReadValue(uihost + 0x71, uh71);
                                    arena_->ReadValue(uihost + 0x72, uh72);
                                }
                                if (stage != 0) {
                                    arena_->ReadValue(stage + 0x24, st24);
                                    arena_->ReadValue(stage + 0x28, st28);
                                    arena_->ReadValue(stage + 0x44, root_vi);
                                }
                                if (rw != 0) {
                                    arena_->ReadValue(rw + 0xa0, rw_w);
                                    arena_->ReadValue(rw + 0xa4, rw_h);
                                    arena_->ReadValue(rw + 0xc9, rwc9);
                                    arena_->ReadValue(rw + 0xcf, rwcf);
                                    arena_->ReadValue(rw + 0xd0, rwd0);
                                    arena_->ReadValue(rw + 0xd1, rwd1);
                                }
                                if (root_vi != 0) {
                                    arena_->ReadValue(root_vi + 0x3c, vi3c);
                                    arena_->ReadValue(root_vi + 0x40, vi40);
                                    arena_->ReadValue(root_vi + 0x4c, vi4c);
                                }
                                std::ostringstream uoss;
                                uoss << "[HLE-DISPATCH] Tick #500 UIXn app=0x" << std::hex << app
                                     << " devReady=" << std::dec << static_cast<uint32_t>(dev_ready)
                                     << " dirty(30/38/40)=" << static_cast<uint32_t>(d30) << "/"
                                     << static_cast<uint32_t>(d38) << "/" << static_cast<uint32_t>(d40)
                                     << " uihost=0x" << std::hex << uihost
                                     << " (2d/71/72=" << std::dec << static_cast<uint32_t>(uh2d) << "/"
                                     << static_cast<uint32_t>(uh71) << "/" << static_cast<uint32_t>(uh72) << ")"
                                     << " rw=0x" << std::hex << rw
                                     << " (" << std::dec << rw_w << "x" << rw_h
                                     << " c9/cf/d0/d1=" << static_cast<uint32_t>(rwc9) << "/"
                                     << static_cast<uint32_t>(rwcf) << "/" << static_cast<uint32_t>(rwd0)
                                     << "/" << static_cast<uint32_t>(rwd1) << ")"
                                     << " stage=0x" << std::hex << stage
                                     << " (24=0x" << st24 << " 28=" << std::dec << static_cast<uint32_t>(st28)
                                     << " rootVI=0x" << std::hex << root_vi
                                     << " vi3c/40/4c=0x" << vi3c << "/0x" << vi40 << "/0x" << vi4c << ")";
                                Logger::Instance().Log(LogTag::THUNK, uoss.str());
                                std::fprintf(stderr, "  %s\n", uoss.str().c_str());
                            }
                        }
                    }
                }
            }
            if (tick_num <= 5 || tick_num == 20 || tick_num == 21 || tick_num == 100 || tick_num == 135 || tick_num == 500 || tick_num == 1000) {
                uint32_t r6 = 0, c7c = 0, c78 = 0, r3_444 = 0, r1 = 0, r1_vt9 = 0, f434 = 0;
                uint32_t f240 = 0, f244 = 0;
                uint8_t f440 = 0, f442 = 0, fed = 0, r1_77 = 0, r1_11b = 0, f434_58 = 0, dirty4c = 0;
                arena_->ReadValue(tick_ctx + 148, r6);
                if (r6 != 0) {
                    arena_->ReadValue(r6 + 0x7c, c7c);
                    arena_->ReadValue(r6 + 0x78, c78);
                    arena_->ReadValue(r6 + 0x440, f440);
                    arena_->ReadValue(r6 + 0x442, f442);
                    arena_->ReadValue(r6 + 0xed, fed);
                    arena_->ReadValue(r6 + 0xf0, f240);
                    arena_->ReadValue(r6 + 0xf4, f244);
                    arena_->ReadValue(r6 + 0x434, f434);
                    if (f434 != 0) arena_->ReadValue(f434 + 0x58, f434_58);
                    if (c78 != 0) arena_->ReadValue(c78, r3_444);
                    if (r3_444 != 0) {
                        arena_->ReadValue(r3_444 + 4, r1);
                        arena_->ReadValue(r3_444 + 0x4c, dirty4c);
                    }
                    if (r1 != 0) {
                        arena_->ReadValue(r1 + 0x77, r1_77);
                        arena_->ReadValue(r1 + 0x11b, r1_11b);
                        uint32_t vt = 0;
                        arena_->ReadValue(r1, vt);
                        if (vt != 0) arena_->ReadValue(vt + 0x24, r1_vt9);
                    }
                }
                std::ostringstream oss;
                oss << "[HLE-DISPATCH] Tick #" << std::dec << tick_num
                    << " coreui=0x" << std::hex << coreui_va
                    << " fn=" << kernel_->SymbolizeAddress(tick_fn)
                    << " ctx=0x" << tick_ctx
                    << " r6=0x" << r6 << " c7c=" << std::dec << c7c
                    << " f440=0x" << std::hex << static_cast<uint32_t>(f440)
                    << " f442=" << static_cast<uint32_t>(f442)
                    << " fed=" << static_cast<uint32_t>(fed)
                    << " f240/244=0x" << f240 << "/0x" << f244
                    << " r1=0x" << r1 << " r1_77=0x" << static_cast<uint32_t>(r1_77)
                    << " r1_11b=" << static_cast<uint32_t>(r1_11b)
                    << " f434_58=" << static_cast<uint32_t>(f434_58)
                    << " d4c=0x" << static_cast<uint32_t>(dirty4c)
                    << " vt9=" << kernel_->SymbolizeAddress(r1_vt9);
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.Cpu().r[0] = tick_fn | 1u;
            tc.Cpu().r[1] = tick_ctx;
            tc.Cpu().r[2] = 0u; // fQueryOnly=FALSE -> UIXRender.dll+0x3ac68 sets r1=1 (execute render frame)
            tc.Cpu().r[3] = tick_deadline_va;
            return;
        }
    }

    tc.Cpu().r[0] = 0;
    tc.Cpu().r[1] = E_ABORT;
    tc.Cpu().r[2] = 0;
    tc.Cpu().r[3] = 0;
}

void CoreUiHle::HandleICoreUiSlot(const char* tag, uint32_t slot, ThunkCallContext& tc) {
    const bool is_coreui = (std::strcmp(tag, "ICoreUI") == 0);
    const GuestAddr this_va = tc.ReadArgU32(0);
    const uint32_t a1 = tc.ReadArgU32(1);
    const uint32_t a2 = tc.ReadArgU32(2);
    const uint32_t a3 = tc.ReadArgU32(3);
    const GuestAddr lr = tc.Cpu().Lr();

    const std::string log_key = std::string(tag) + ":" + std::to_string(slot);
    uint32_t count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        count = ++slot_log_counts_[log_key];
    }

    if (count <= 10) {
        std::ostringstream oss;
        oss << "[HLE-COM] " << tag << "::vtable[" << slot << "]("
            << "this=0x" << std::hex << this_va
            << ", a1=0x" << a1
            << ", a2=0x" << a2
            << ", a3=0x" << a3
            << ", lr=" << kernel_->SymbolizeAddress(lr) << ")";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
    }

    if (slot == 0) {
        if (std::strcmp(tag, "CoreUIConnection") == 0 ||
            std::strcmp(tag, "CoreUIClientWindow") == 0 ||
            std::strcmp(tag, "CoreUIHelper") == 0 ||
            std::strcmp(tag, "CoreUIPageClient") == 0 ||
            std::strcmp(tag, "CoreUISession") == 0 ||
            std::strcmp(tag, "IVEEventDispatcher") == 0 ||
            std::strcmp(tag, "TileDataModelSvc_4661") == 0 ||
            std::strcmp(tag, "TileDataModelSvc_4B6C") == 0 ||
            std::strcmp(tag, "TileDataModelObj") == 0 ||
            std::strcmp(tag, "TileDataModelSubObj") == 0 ||
            std::strcmp(tag, "TileDataModelItem") == 0 ||
            std::strcmp(tag, "TileDataModelChildItem") == 0 ||
            std::strcmp(tag, "TileDataModelItemEnum") == 0 ||
            std::strcmp(tag, "TileDataModelEmptyEnum") == 0 ||
            std::strcmp(tag, "TileDataModelStream") == 0 ||
            std::strcmp(tag, "StateRepoAppInfoStatics") == 0 ||
            std::strcmp(tag, "CoreUIAnonymousStream") == 0 ||
            std::strcmp(tag, "StartItemContainer") == 0 ||
            std::strcmp(tag, "IObjectCollection") == 0 ||
            std::strcmp(tag, "IAgileReference") == 0) {
            if (a2 != 0) tc.Arena().WriteValue(a2, this_va);
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(E_NOINTERFACE); // QueryInterface
        return;
    }
    if (slot == 1) {
        tc.SetReturnU32(2); // AddRef
        return;
    }
    if (slot == 2) {
        tc.SetReturnU32(1); // Release
        return;
    }

    if (std::strcmp(tag, "IAgileReference") == 0 && slot == 3) {
        // IAgileReference::Resolve(this [r0], riid [r1], ppv [r2])
        // Because our HLE RoGetAgileReference bypasses RPCSS cross-apartment STA proxies
        // and hands out the raw pUnk, a non-agile STA object (like StartMenu's
        // NotificationQueueManager, constructed on its STA worker thread) may later fail
        // its GetCurrentThreadId() == m_dwThreadId ([pUnk+0x14]) check on the resolving
        // UI thread. When resolving cross-thread, rebind m_dwThreadId to the resolving
        // thread if the object is NotificationQueueManager and its +0x14 matches owner_tid.
        GuestAddr p_unk = 0;
        uint32_t owner_tid = 0;
        tc.Arena().ReadValue(this_va + 4u, p_unk);
        tc.Arena().ReadValue(this_va + 8u, owner_tid);
        uint32_t caller_tid = 0;
        if (tc.Cpu().tpidrurw != 0) {
            tc.Arena().ReadValue(tc.Cpu().tpidrurw + 0x24u, caller_tid);
        }
        if (p_unk != 0 && owner_tid != 0 && caller_tid != 0 && caller_tid != owner_tid) {
            GuestAddr vtbl_va = 0;
            uint32_t stored_tid = 0;
            if (tc.Arena().ReadValue(p_unk, vtbl_va) &&
                tc.Arena().ReadValue(p_unk + 0x14u, stored_tid) &&
                stored_tid == owner_tid && vtbl_va != 0) {
                GuestAddr slot3_fn = 0;
                tc.Arena().ReadValue(vtbl_va + 0x0Cu, slot3_fn);
                const std::string vtbl_sym = kernel_->SymbolizeAddress(vtbl_va);
                const std::string slot3_sym = kernel_->SymbolizeAddress(slot3_fn & ~1u);
                if (vtbl_sym.rfind("StartMenu.dll+", 0) == 0 &&
                    slot3_sym == "StartMenu.dll+0x7aae0") {
                    tc.Arena().WriteValue(p_unk + 0x14u, caller_tid);
                    std::ostringstream oss;
                    oss << "[HLE-COM] IAgileReference::Resolve STA handoff pUnk=0x"
                        << std::hex << p_unk << " (" << vtbl_sym << ") tid "
                        << std::dec << owner_tid << " -> " << caller_tid;
                    Logger::Instance().Log(LogTag::THUNK, oss.str());
                    std::fprintf(stderr, "  %s\n", oss.str().c_str());
                }
            }
        }
        // Tail-call kAgileResolveVa with orig_lr in r3 so pUnk->QueryInterface(pUnk, riid, ppv)
        // returns directly to orig_lr.
        tc.Cpu().r[3] = tc.Cpu().Lr();
        tc.Cpu().SetLr(kAgileResolveVa | 1u);
        return;
    }

    if (is_coreui) {
        if (slot == 3) {
            // ICoreUI::vtable[3](this, &out_helper_obj)
            const GuestAddr fake = MakeFakeComObject("CoreUIHelper", 32);
            if (a1 != 0) tc.Arena().WriteValue(a1, fake);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 5) {
            // ICoreUI::vtable[5](this, &out_obj)
            // UIXRender.dll+0x4124e stores *a1 at [r5+0xb4] (== [r4+0xdc]) and calls
            // vtable[11](this, bool* pOut) on it at UIXRender.dll+0x3c198..+0x3c1a4.
            const GuestAddr fake = MakeFakeComObject("CoreUIHelper5", 32);
            if (a1 != 0) tc.Arena().WriteValue(a1, fake);
            std::fprintf(stderr, "    -> vtable[5] out_obj=0x%x\n", fake);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 9) {
            // ICoreUI::vtable[9](this, callback_fn, callback_ctx, a3, arg4, &out_timer_obj)
            // Returns a COM timer/registration object (UIXn.dll+0x1114c calls out_obj->vtable[...]).
            const GuestAddr out_ptr = tc.ReadArgU32(5);
            const GuestAddr fake_timer = MakeFakeComObject("ICoreUITimer", 16);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                timers_[fake_timer] = RegisteredTimer{this_va, a1, a2};
            }
            if (out_ptr != 0) tc.Arena().WriteValue(out_ptr, fake_timer);
            std::ostringstream oss;
            oss << "[HLE-COM]   -> vtable[9] created fake ICoreUITimer=0x" << std::hex << fake_timer
                << " owner=0x" << this_va
                << " fn=" << kernel_->SymbolizeAddress(a1)
                << " ctx=0x" << a2;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 10) {
            // ICoreUI::vtable[10](this, callback_fn, callback_ctx, flags, &out_id)
            const GuestAddr out_ptr = tc.ReadArgU32(4);
            uint32_t id = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                id = next_id_++;
                if (a1 != 0) {
                    handlers_[id] = RegisteredHandler{this_va, a1, a2, id};
                }
            }
            if (a1 != 0) {
                handlers_registered_.fetch_add(1, std::memory_order_release);
            }
            if (out_ptr != 0) tc.Arena().WriteValue(out_ptr, id);
            std::ostringstream oss;
            oss << "[HLE-COM]   -> vtable[10] registered handler_id=0x" << std::hex << id
                << " owner=0x" << this_va
                << " fn=" << kernel_->SymbolizeAddress(a1)
                << " ctx=0x" << a2;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 11) {
            // ICoreUI::vtable[11](this, callback_fn, callback_ctx, &out_handler_id)
            uint32_t handler_id = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                handler_id = next_id_++;
                handlers_[handler_id] = RegisteredHandler{this_va, a1, a2, handler_id};
            }
            handlers_registered_.fetch_add(1, std::memory_order_release);
            if (a3 != 0) tc.Arena().WriteValue(a3, handler_id);

            std::ostringstream oss;
            oss << "[HLE-COM]   -> registered handler_id=" << std::dec << handler_id
                << " owner=0x" << std::hex << this_va
                << " fn=" << kernel_->SymbolizeAddress(a1)
                << " ctx=0x" << a2;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());

            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 13) {
            // ICoreUI::vtable[13](this, id, &out_helper_obj)
            const GuestAddr fake = MakeFakeComObject("CoreUIHelper", 32);
            if (a2 != 0) tc.Arena().WriteValue(a2, fake);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 15) {
            // ICoreUI::vtable[15](this, callback_fn, callback_ctx, &out_timer_obj)
            // Returns a COM ICoreUITimer object:
            //   vtable[4](int64_t dueTime, int64_t period) = Start
            //   vtable[6]()                                = Cancel/Stop
            const GuestAddr fake_timer = MakeFakeComObject("ICoreUITimer", 16);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                RegisteredTimer rt{};
                rt.owner_coreui = this_va;
                rt.callback_fn = a1;
                rt.callback_ctx = a2;
                rt.is_v15_timer = true;
                timers_[fake_timer] = rt;
            }
            if (a3 != 0) tc.Arena().WriteValue(a3, fake_timer);
            std::ostringstream oss;
            oss << "[HLE-COM]   -> vtable[15] created fake ICoreUITimer=0x" << std::hex << fake_timer
                << " owner=0x" << this_va
                << " fn=" << kernel_->SymbolizeAddress(a1)
                << " ctx=0x" << a2;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 19) {
            // ICoreUI::vtable[19](this, target_id, flags, buf_va, msg_size) -> Send/Post message directly
            const uint32_t target_id = a1;
            const uint32_t flags = a2;
            const GuestAddr src_buf = a3;
            const uint32_t msg_size = tc.ReadArgU32(4);

            GuestAddr copy_va = src_buf;
            if (src_buf != 0 && msg_size > 0 && msg_size <= kMsgBufPoolSize) {
                copy_va = AllocMsgBuffer(msg_size);
                if (copy_va != 0) {
                    std::vector<uint8_t> tmp(msg_size, 0);
                    tc.Arena().Read(src_buf, tmp.data(), msg_size);
                    tc.Arena().WriteDirect(copy_va, tmp.data(), msg_size);
                }
            }

            uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
            if (copy_va != 0) {
                tc.Arena().ReadValue(copy_va + 0x00, w0);
                tc.Arena().ReadValue(copy_va + 0x04, w1);
                tc.Arena().ReadValue(copy_va + 0x08, w2);
                tc.Arena().ReadValue(copy_va + 0x0C, w3);
            }

            if (messages_enqueued_.load(std::memory_order_relaxed) < 120) {
                std::ostringstream oss;
                oss << "[HLE-DISPATCH] vtable[19] target_id=0x" << std::hex << target_id
                    << " flags=0x" << flags
                    << " src=0x" << src_buf << " copy=0x" << copy_va
                    << " sz=0x" << msg_size
                    << " lr=" << kernel_->SymbolizeAddress(lr)
                    << " hdr=[0x" << w0 << ",0x" << w1 << ",0x" << w2 << ",0x" << w3 << "] words=";
                for (uint32_t i = 0; i < msg_size / 4 && i < 16 && copy_va; ++i) {
                    uint32_t w = 0;
                    tc.Arena().ReadValue(copy_va + i * 4, w);
                    oss << std::hex << w << ' ';
                }
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }

            RegisteredHandler target{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto hit = handlers_.find(target_id);
                if (hit != handlers_.end()) {
                    target = hit->second;
                    found = true;
                }
            }
            if (found) {
                QueuedTask task;
                task.target_coreui = target.owner_coreui;
                task.target_handler_id = target.handler_id;
                task.callback_fn = target.callback_fn;
                task.callback_ctx = target.callback_ctx;
                task.buf_va = copy_va;
                task.msg_size = msg_size;
                EnqueueTask(task);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 21) {
            // ICoreUI::vtable[21](this, target_handler_id, flags, msg_size, &out_buf)
            // First commit any prior pending message from this calling thread (it has finished writing it).
            const uint64_t caller_key = CurrentCallerKey();
            CommitPendingForCaller(caller_key);

            const GuestAddr out_ptr = tc.ReadArgU32(4);
            const GuestAddr buf_va = AllocMsgBuffer(a3);
            if (buf_va != 0 && a3 > 0) {
                std::vector<uint8_t> zeros(a3, 0);
                tc.Arena().WriteDirect(buf_va, zeros.data(), a3);
            }
            if (out_ptr != 0) {
                tc.Arena().WriteValue(out_ptr, buf_va);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                pending_by_caller_[caller_key] = PendingMsg{
                    /*valid=*/buf_va != 0,
                    /*source_coreui=*/this_va,
                    /*target_handler_id=*/a1,
                    /*buf_va=*/buf_va,
                    /*msg_size=*/a3,
                    /*caller_lr=*/lr,
                    /*created_at=*/std::chrono::steady_clock::now(),
                };
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 22 || slot == 23) {
            // Possible explicit commit / flush slots: commit caller's pending message immediately.
            CommitPendingForCaller(CurrentCallerKey());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 24) {
            // ICoreUI::vtable[24](this, target_handler_id, src_buf, msg_size, arg4, arg5, &out_handle)
            // Allocates a shared buffer copy (used by UIXn to pass HLSL/DXBC blobs to UIXRender).
            CommitPendingForCaller(CurrentCallerKey());
            const GuestAddr src_buf = a2;
            const uint32_t msg_size = a3;
            const GuestAddr out_handle_ptr = tc.ReadArgU32(6);
            GuestAddr copy_va = 0;
            uint32_t handle = 0;
            if (src_buf != 0 && msg_size > 0 && msg_size <= kMsgBufPoolSize) {
                copy_va = AllocMsgBuffer(msg_size);
                if (copy_va != 0) {
                    std::vector<uint8_t> tmp(msg_size, 0);
                    tc.Arena().Read(src_buf, tmp.data(), msg_size);
                    tc.Arena().WriteDirect(copy_va, tmp.data(), msg_size);
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                handle = next_id_++;
                shared_bufs_[handle] = SharedBuf{copy_va, msg_size};
            }
            if (out_handle_ptr != 0) {
                tc.Arena().WriteValue(out_handle_ptr, handle);
            }
            if (count <= 20) {
                std::ostringstream oss;
                oss << "[HLE-COM]   -> vtable[24] shared_buf handle=0x" << std::hex << handle
                    << " src=0x" << src_buf << " copy=0x" << copy_va
                    << " sz=0x" << msg_size << " -> *0x" << out_handle_ptr;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 25) {
            // ICoreUI::vtable[25](this, handle, &out_buf_ptr, &out_size)
            SharedBuf sb{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = shared_bufs_.find(a1);
                if (it != shared_bufs_.end()) {
                    sb = it->second;
                    found = true;
                }
            }
            if (found) {
                if (a2 != 0) tc.Arena().WriteValue(a2, sb.buf_va);
                if (a3 != 0) tc.Arena().WriteValue(a3, sb.size);
                if (count <= 20) {
                    std::ostringstream oss;
                    oss << "[HLE-COM]   -> vtable[25] resolved handle=0x" << std::hex << a1
                        << " -> buf=0x" << sb.buf_va << " sz=0x" << sb.size;
                    Logger::Instance().Log(LogTag::THUNK, oss.str());
                    std::fprintf(stderr, "  %s\n", oss.str().c_str());
                }
                tc.SetReturnU32(S_OK);
            } else {
                if (a2 != 0) tc.Arena().WriteValue(a2, 0u);
                if (a3 != 0) tc.Arena().WriteValue(a3, 0u);
                tc.SetReturnU32(E_ABORT);
            }
            return;
        }
        if (slot == 29) {
            // ICoreUI::vtable[29](this) -> Stop / Quit the vtable[28] dispatch loop.
            auto q = GetOrCreateQueue(this_va);
            {
                std::lock_guard<std::mutex> qlock(q->mutex);
                q->quit_requested = true;
                q->cv.notify_all();
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 31) {
            // ICoreUI::vtable[31](this, tick_fn, tick_ctx) -> Register render/vsync tick callback.
            auto q = GetOrCreateQueue(this_va);
            GuestAddr deadline_va = 0;
            {
                std::lock_guard<std::mutex> qlock(q->mutex);
                deadline_va = q->tick_deadline_va;
            }
            if (deadline_va == 0) {
                deadline_va = AllocMsgBuffer(16);
                if (deadline_va != 0) {
                    const uint8_t zeros[16]{};
                    tc.Arena().WriteDirect(deadline_va, zeros, sizeof(zeros));
                }
            }
            {
                std::lock_guard<std::mutex> qlock(q->mutex);
                q->tick_fn = a1;
                q->tick_ctx = a2;
                q->tick_deadline_va = deadline_va;
                q->cv.notify_one();
            }
            std::ostringstream oss;
            oss << "[HLE-COM]   -> vtable[31] registered tick fn=" << kernel_->SymbolizeAddress(a1)
                << " ctx=0x" << std::hex << a2
                << " deadline=0x" << deadline_va;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 33) {
            // ICoreUI::vtable[33](this, handle, callback_fn, callback_ctx) -> Register waitable handle.
            auto q = GetOrCreateQueue(this_va);
            if (a1 != 0 && a2 != 0) {
                std::lock_guard<std::mutex> qlock(q->mutex);
                bool replaced = false;
                for (auto& wh : q->wait_handles) {
                    if (wh.handle == a1) {
                        wh.callback_fn = a2 & ~1u;
                        wh.callback_ctx = a3;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) {
                    q->wait_handles.push_back(RegisteredWaitHandle{a1, a2 & ~1u, a3});
                }
                q->cv.notify_one();
            }
            std::ostringstream oss;
            oss << "[HLE-COM]   -> vtable[33] registered wait handle=0x" << std::hex << a1
                << " fn=" << kernel_->SymbolizeAddress(a2)
                << " ctx=0x" << a3;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 34) {
            // ICoreUI::vtable[34](this, handle) -> Unregister waitable handle.
            auto q = GetOrCreateQueue(this_va);
            if (a1 != 0) {
                std::lock_guard<std::mutex> qlock(q->mutex);
                auto& whs = q->wait_handles;
                whs.erase(std::remove_if(whs.begin(), whs.end(),
                                         [a1](const RegisteredWaitHandle& wh) { return wh.handle == a1; }),
                          whs.end());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
    }

    if (std::strcmp(tag, "CoreUIClientCreate") == 0 && slot == 4) {
        // CoreUIClientCreate::vtable[4](this, callback_obj, window_id, a3, arg4, &out_client_window)
        const GuestAddr out_ptr = tc.ReadArgU32(5);
        const GuestAddr fake_win = MakeFakeComObject("CoreUIClientWindow", 32);
        if (out_ptr != 0) tc.Arena().WriteValue(out_ptr, fake_win);

        GuestAddr owner_coreui = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = coreui_by_thread_.find(CurrentCallerKey());
            if (it != coreui_by_thread_.end()) {
                owner_coreui = it->second;
            }
        }
        GuestAddr cb_vtbl = 0;
        GuestAddr cb_fn = 0;
        GuestAddr cb_fn4 = 0;
        if (a1 != 0) {
            tc.Arena().ReadValue(a1, cb_vtbl);
            if (cb_vtbl != 0) {
                tc.Arena().ReadValue(cb_vtbl + 12u, cb_fn);
                tc.Arena().ReadValue(cb_vtbl + 16u, cb_fn4);
            }
        }
        if (owner_coreui != 0 && cb_fn != 0) {
            QueuedTask task;
            task.target_coreui = owner_coreui;
            task.target_handler_id = 0;
            task.callback_fn = cb_fn & ~1u;
            task.callback_ctx = a1;
            task.buf_va = 0;
            task.msg_size = 0;
            EnqueueTask(task);
        }
        if (owner_coreui != 0 && cb_fn4 != 0) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                client_window_coreui_ = owner_coreui;
                client_window_cb_obj_ = a1;
                client_window_cb_fn4_ = cb_fn4;
            }
            QueuedTask task4;
            task4.target_coreui = owner_coreui;
            task4.target_handler_id = 0;
            task4.callback_fn = cb_fn4 & ~1u;
            task4.callback_ctx = a1;
            task4.buf_va = 1u; // event_type = 1 (unsuspend -> calls vtable[8])
            task4.msg_size = 0;
            EnqueueTask(task4);

            QueuedTask task4_sz = task4;
            task4_sz.buf_va = 8u; // event_type = 8 (size -> calls vtable[11] 1440x2560, sets +0x11f=1)
            EnqueueTask(task4_sz);

            QueuedTask task4_fg = task4;
            task4_fg.buf_va = 2u; // event_type = 2 (foreground/un-occluded -> calls vtable[9], checks +0x11f)
            EnqueueTask(task4_fg);

            QueuedTask task4_vis = task4;
            task4_vis.buf_va = 5u; // event_type = 5 (visible -> calls vtable[12] -> UIXRender+0x43128)
            EnqueueTask(task4_vis);
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIClientCreate::vtable[4] created CoreUIClientWindow=0x"
            << std::hex << fake_win << " -> *0x" << out_ptr
            << " cb_obj=0x" << a1 << " cb_fn=" << kernel_->SymbolizeAddress(cb_fn)
            << " owner=0x" << owner_coreui << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIConnection") == 0 && slot == 5) {
        // CoreUIConnection::vtable[5](this, &out_bool) (UIXMobile.dll+0x1e81c)
        if (a1 != 0) {
            const uint8_t val = 1;
            tc.Arena().WriteDirect(a1, &val, 1);
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "AppChrome") == 0) {
        if (slot == 4 && a1 != 0) {
            const GuestAddr child = MakeFakeComObject("AppChromeChild", 32);
            tc.Arena().WriteValue(a1, child);
        } else if (slot == 25) {
            // AppChrome::vtable[25] (called from UIXMobile.dll+0x156b8 inside OnNavigatingTo):
            // In real AppChromeAPI.dll this forwards to CoreUIPageClient::vtable[6] (NavigatingToReady).
            // Enqueue any pending page_clients_ cb_fn3 (OnNavigatedTo).
            GuestAddr listener = 0, cb_fn3 = 0, owner_coreui = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& kv : page_clients_) {
                    if (kv.second.cb_fn3 != 0 && kv.second.listener != 0 && kv.second.owner_coreui != 0) {
                        listener = kv.second.listener;
                        cb_fn3 = kv.second.cb_fn3;
                        owner_coreui = kv.second.owner_coreui;
                        kv.second.cb_fn3 = 0;
                        break;
                    }
                }
            }
            if (listener != 0 && cb_fn3 != 0 && owner_coreui != 0) {
                QueuedTask t;
                t.target_coreui = owner_coreui;
                t.target_handler_id = 0;
                t.callback_fn = cb_fn3 & ~1u;
                t.callback_ctx = listener;
                t.buf_va = 0;
                t.msg_size = 0;
                EnqueueTaskFront(t);
                std::ostringstream oss;
                oss << "[HLE-COM]   -> AppChrome::vtable[25] enqueued cb_fn3="
                    << kernel_->SymbolizeAddress(cb_fn3 & ~1u) << " listener=0x" << std::hex << listener;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
        } else if (slot == 30 && a1 == 0) {
            // AppChrome::vtable[30](0) (called from UIXMobile.dll+0x158d0 at the end of OnNavigatedTo):
            // Re-deliver CoreUIClientWindow events (8, 5, 2) with the 1440x2559 -> 1440x2560 size transition
            // AFTER OnNavigatedTo has finished initializing the page.
            GuestAddr cw_coreui = 0, cw_cb_obj = 0, cw_cb_fn4 = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!client_window_visible_redelivered_ &&
                    client_window_coreui_ != 0 && client_window_cb_obj_ != 0 && client_window_cb_fn4_ != 0) {
                    client_window_visible_redelivered_ = true;
                    cw_coreui = client_window_coreui_;
                    cw_cb_obj = client_window_cb_obj_;
                    cw_cb_fn4 = client_window_cb_fn4_;
                }
            }
            if (cw_coreui != 0) {
                QueuedTask t;
                t.target_coreui = cw_coreui;
                t.target_handler_id = 0;
                t.callback_fn = cw_cb_fn4 & ~1u;
                t.callback_ctx = cw_cb_obj;
                t.msg_size = 0;
                for (uint32_t ev : {8u, 5u, 2u}) {
                    t.buf_va = ev;
                    EnqueueTask(t);
                }
                std::ostringstream oss;
                oss << "[HLE-COM]   -> AppChrome::vtable[30](0) re-delivered CoreUIClientWindow events (8,5,2) to cb_obj=0x"
                    << std::hex << cw_cb_obj << " on coreui=0x" << cw_coreui;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
        } else if (slot == 33 && a1 != 0) {
            // AppChrome::vtable[33](this, bool* pOut) (called from UIXMobile.dll+0x32420):
            // Report active/visible=1 instead of 0.
            tc.Arena().WriteValue(a1, uint8_t{1});
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreWindowStatics") == 0) {
        if (slot == 6) {
            // ICoreWindowStatic::GetForCurrentThread(this, ICoreWindow** ppWindow)
            const GuestAddr win = MakeFakeComObject("CoreWindow", 64);
            if (a1 != 0) tc.Arena().WriteValue(a1, win);
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreWindow") == 0) {
        if (slot == 7 && a1 != 0) {
            // ICoreWindow::get_Bounds(this, Rect* value) -> {0, 0, 1440, 2560}
            const float rect[4] = {0.0f, 0.0f, 1440.0f, 2560.0f};
            tc.Arena().WriteDirect(a1, rect, sizeof(rect));
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIClientWindow") == 0) {
        if (slot == 3) {
            uint32_t id = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                id = next_id_++;
            }
            if (a1 != 0) tc.Arena().WriteValue(a1, id);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 8) {
            // GetActive/Unsuspended(this, &out_bool) -> 1
            if (a1 != 0) {
                const uint8_t active = 1;
                tc.Arena().WriteDirect(a1, &active, 1);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 9) {
            // IsOnScreen/IsForeground(this, &out_bool) -> 1
            if (a1 != 0) {
                const uint8_t fg = 1;
                tc.Arena().WriteDirect(a1, &fg, 1);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 10) {
            // GetHwnd(this, &out_hwnd)
            if (a1 != 0) tc.Arena().WriteValue(a1, 0x00010001u);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 11) {
            // GetSize(this, &out_size) -> transition 1440x2559 -> 1440x2560 on re-delivery
            // so UIXRender+0x42eaa enters +0x642dc (+0x42c78).
            uint32_t h = 2559u;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                h = client_window_visible_redelivered_ ? 2560u : 2559u;
            }
            if (a1 != 0) {
                tc.Arena().WriteValue(a1 + 0, 1440u);
                tc.Arena().WriteValue(a1 + 4, h);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 12) {
            // GetVisible(this, &out_visible):
            // Return 0 during initial CWindow creation (before UIXn connects [CWindow+0x9c/0xa0]),
            // then 1 when re-delivered after CoreUIPageClient::vtable[6] so UIXRender+0x43128
            // sees 0->1 transition and posts engine message 0xe (ShowHandler) to UIXn.
            uint8_t vis = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                vis = client_window_visible_redelivered_ ? 1 : 0;
            }
            if (a1 != 0) {
                tc.Arena().WriteDirect(a1, &vis, 1);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIHelper") == 0) {
        if (slot == 3) {
            uint32_t id = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                id = next_id_++;
            }
            if (a3 != 0) tc.Arena().WriteValue(a3, id);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 15) {
            uint32_t id = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                id = next_id_++;
            }
            if (a1 != 0) tc.Arena().WriteValue(a1, id);
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIHelper5") == 0) {
        if (slot == 11) {
            // UIXRender.dll+0x3c198..+0x3c1ac: vtable[11](this, bool* pOut)
            // When *pOut == 0, UIXRender branches to +0x3c41e, clears [r6+0x442]=0,
            // and re-enters the normal render loop at +0x3c1bc for Frame #2+.
            if (a1 != 0) tc.Arena().WriteValue(a1, uint8_t{0});
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIPageClient") == 0) {
        if (slot == 3) {
            // CoreUIPageClient::vtable[3](this, listener_ptr) (UIXMobile.dll+0x16c00)
            // Captures Page+0x20 COM callback interface (vtable 0x100021e4).
            {
                std::lock_guard<std::mutex> lock(mutex_);
                page_clients_[this_va].listener = a1;
            }
            std::ostringstream oss;
            oss << "[HLE-COM]   -> CoreUIPageClient::vtable[3] page_client=0x"
                << std::hex << this_va << " registered listener=0x" << a1 << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 6) {
            // CoreUIPageClient::vtable[6](this) (UIXMobile.dll+0x15156): NavigatingToReady.
            // Called synchronously from Frame->vtable[25] inside OnNavigatingTo (UIXMobile.dll+0x156b4),
            // BEFORE OnNavigatingTo calls Frame->vtable[30](1) at +0x156c4.
            // Do NOT tail-call OnNavigatedTo synchronously here (which would let Frame->vtable[30](1)
            // clobber OnNavigatedTo's Frame->vtable[30](0)); enqueue cb_fn3 to run next on ICoreUI.
            GuestAddr listener = 0;
            GuestAddr cb_fn3 = 0;
            GuestAddr owner_coreui = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = page_clients_.find(this_va);
                if (it != page_clients_.end() && it->second.cb_fn3 != 0) {
                    listener = it->second.listener;
                    cb_fn3 = it->second.cb_fn3;
                    owner_coreui = it->second.owner_coreui;
                    it->second.cb_fn3 = 0;
                }
            }
            if (listener != 0 && cb_fn3 != 0 && owner_coreui != 0) {
                QueuedTask t;
                t.target_coreui = owner_coreui;
                t.target_handler_id = 0;
                t.callback_fn = cb_fn3 & ~1u;
                t.callback_ctx = listener;
                t.buf_va = 0;
                t.msg_size = 0;
                EnqueueTaskFront(t);
                std::ostringstream oss;
                oss << "[HLE-COM]   -> CoreUIPageClient::vtable[6] enqueued cb_fn3="
                    << kernel_->SymbolizeAddress(cb_fn3 & ~1u) << " listener=0x" << std::hex << listener;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            // Phase 5C.51: Re-deliver CoreUIClientWindow size(8), visible(5), fg(2) now that
            // UIXn has attached its RemoteForm to UIXRender's CWindow (+0x9c/+0xa0).
            GuestAddr cw_coreui = 0, cw_cb_obj = 0, cw_cb_fn4 = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!client_window_visible_redelivered_ &&
                    client_window_coreui_ != 0 && client_window_cb_obj_ != 0 && client_window_cb_fn4_ != 0) {
                    client_window_visible_redelivered_ = true;
                    cw_coreui = client_window_coreui_;
                    cw_cb_obj = client_window_cb_obj_;
                    cw_cb_fn4 = client_window_cb_fn4_;
                }
            }
            if (cw_coreui != 0) {
                QueuedTask t;
                t.target_coreui = cw_coreui;
                t.target_handler_id = 0;
                t.callback_fn = cw_cb_fn4 & ~1u;
                t.callback_ctx = cw_cb_obj;
                t.msg_size = 0;
                for (uint32_t ev : {8u, 5u, 2u}) {
                    t.buf_va = ev;
                    EnqueueTask(t);
                }
                std::ostringstream oss;
                oss << "[HLE-COM]   -> Re-delivered CoreUIClientWindow events (8,5,2) to cb_obj=0x"
                    << std::hex << cw_cb_obj << " on coreui=0x" << cw_coreui;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 7) {
            // CoreUIPageClient::vtable[7](this) (UIXMobile.dll+0x151fe): PageLoadedReady after cb_fn5.
            // Phase 5C.35: Enqueue cb_fn4 (UIXMobile.dll+0x16268 -> OnNavigatingTo) onto owner_coreui
            // rather than tail-calling OnNavigatingTo synchronously inside Run #278, so Run #278
            // returns cleanly to ICoreUI::vtable[28] and drains all pending handler_id=260
            // CoreUIAnonymousStream property updates (and UIX deferred tasks) before StartPage runs.
            GuestAddr listener = 0;
            GuestAddr cb_fn4 = 0;
            GuestAddr owner_coreui = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = page_clients_.find(this_va);
                if (it != page_clients_.end() && it->second.cb_fn4 != 0) {
                    listener = it->second.listener;
                    cb_fn4 = it->second.cb_fn4;
                    owner_coreui = it->second.owner_coreui;
                    it->second.cb_fn4 = 0;
                }
            }
            if (listener != 0 && cb_fn4 != 0 && owner_coreui != 0) {
                QueuedTask t;
                t.target_coreui = owner_coreui;
                t.target_handler_id = 0;
                t.callback_fn = cb_fn4 & ~1u;
                t.callback_ctx = listener;
                t.buf_va = 0;
                t.msg_size = 0;
                EnqueueTask(t);
                std::ostringstream oss;
                oss << "[HLE-COM]   -> CoreUIPageClient::vtable[7] enqueued cb_fn4="
                    << kernel_->SymbolizeAddress(cb_fn4 & ~1u) << " listener=0x" << std::hex << listener;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 13) {
            // CoreUIPageClient::vtable[13](this, &out_user_data) (UIXMobile.dll+0x173fe)
            GuestAddr ud = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = page_clients_.find(this_va);
                if (it != page_clients_.end()) ud = it->second.user_data;
            }
            if (a1 != 0) tc.Arena().WriteValue(a1, ud);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 14) {
            // CoreUIPageClient::vtable[14](this, user_data) (UIXMobile.dll+0x16560)
            // Stores Page* (r5) on this page client.
            {
                std::lock_guard<std::mutex> lock(mutex_);
                page_clients_[this_va].user_data = a1;
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 15) {
            // CoreUIPageClient::vtable[15](this, &out_id) (UIXMobile.dll+0x1654e)
            uint32_t id = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto& st = page_clients_[this_va];
                if (st.page_id == 0) st.page_id = next_id_++;
                id = st.page_id;
            }
            if (a1 != 0) tc.Arena().WriteValue(a1, id);
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIClientCreate") == 0 && slot == 12) {
        // CoreUIClientCreate::vtable[12](this, a1, a2, &out_obj) (UIXMobile.dll+0x16532)
        const GuestAddr fake = MakeFakeComObject("CoreUIPageClient", 32);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            page_clients_[fake] = PageClientState{};
        }
        if (a3 != 0) tc.Arena().WriteValue(a3, fake);
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIClientCreate::vtable[12] created CoreUIPageClient=0x"
            << std::hex << fake << " -> *0x" << a3 << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIClientCreate") == 0 && slot == 11) {
        // CoreUIClientCreate::vtable[11](this, a1=session, a2=flags, a3=session_cb, [sp+0]=&out_session_client)
        // (UIXMobile.dll+0x187dc). Writes fake CoreUISessionClient to *out_ptr (Session+0x28), and enqueues
        // session_cb (UIXMobile.dll vtable 0x10002388) slot[4] = 0x100184f9(this, nav_type=1, uri=NULL, buf=NULL)
        // which posts UIXMobile.dll+0x18255 -> 0x1001836a..0x100183e4 (L"res://StartMenu!Main.uix#Frame").
        const GuestAddr out_ptr = tc.ReadArgU32(4);
        const GuestAddr fake_client = MakeFakeComObject("CoreUISessionClient", 64);
        if (out_ptr != 0) tc.Arena().WriteValue(out_ptr, fake_client);
        GuestAddr owner_coreui = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = coreui_by_thread_.find(CurrentCallerKey());
            if (it != coreui_by_thread_.end()) {
                owner_coreui = it->second;
            }
            session_clients_[fake_client].owner_coreui = owner_coreui;
        }
        GuestAddr cb_vtbl = 0;
        GuestAddr cb_fn4 = 0;
        GuestAddr cb_fn5 = 0;
        GuestAddr cb_fn7 = 0;
        if (a3 != 0 && tc.Arena().ReadValue(a3, cb_vtbl) && cb_vtbl != 0) {
            tc.Arena().ReadValue(cb_vtbl + 16u, cb_fn4);
            tc.Arena().ReadValue(cb_vtbl + 20u, cb_fn5);
            tc.Arena().ReadValue(cb_vtbl + 28u, cb_fn7);
        }
        // Stash Session* (a3 - 0x20) and session handle (a1) in fake_client+0x10..0x14
        // (fake_client+0x20 is used for the UTF-16LE URI in vtable[31]).
        if (fake_client != 0 && a3 >= 0x20u) {
            tc.Arena().WriteValue(fake_client + 0x10u, a3 - 0x20u);
            tc.Arena().WriteValue(fake_client + 0x14u, a1);
        }
        if (owner_coreui != 0 && cb_fn5 != 0) {
            // session_cb::vtable[5] (0x100185bd) posts 0x100185ad -> 0x10017cc0, which registers
            // Session in PageManager+0x3c via 0x1001e73c so ActivateSession (0x1001e6d4) finds it.
            QueuedTask reg_task;
            reg_task.target_coreui = owner_coreui;
            reg_task.target_handler_id = 0;
            reg_task.callback_fn = cb_fn5 & ~1u;
            reg_task.callback_ctx = a3;
            reg_task.buf_va = 0;
            reg_task.msg_size = 0;
            EnqueueTask(reg_task);
        }
        if (owner_coreui != 0 && cb_fn4 != 0) {
            QueuedTask task;
            task.target_coreui = owner_coreui;
            task.target_handler_id = 0;
            task.callback_fn = cb_fn4 & ~1u;
            task.callback_ctx = a3;
            task.buf_va = 1; // r1=1 (Launch/New) -> enters UIXMobile.dll+0x1836a..0x183e4
            task.msg_size = 0;
            EnqueueTask(task);
        }
        if (owner_coreui != 0 && cb_fn7 != 0) {
            // session_cb::vtable[7] (0x10018235) posts 0x100181cd, which checks Session+0xf0 & 0x80
            // (set by vtable[4]) and calls PageManager::ActivateSession (0x1001e6d4 -> 0x1001e7a0).
            QueuedTask act_task;
            act_task.target_coreui = owner_coreui;
            act_task.target_handler_id = 0;
            act_task.callback_fn = cb_fn7 & ~1u;
            act_task.callback_ctx = a3;
            act_task.buf_va = 0;
            act_task.msg_size = 0;
            EnqueueTask(act_task);
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIClientCreate::vtable[11] session=0x"
            << std::hex << a1 << " cb=0x" << a3
            << " client=0x" << fake_client << " -> *0x" << out_ptr
            << " cb_fn5=" << kernel_->SymbolizeAddress(cb_fn5)
            << " cb_fn4=" << kernel_->SymbolizeAddress(cb_fn4)
            << " cb_fn7=" << kernel_->SymbolizeAddress(cb_fn7)
            << " owner=0x" << owner_coreui << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUISessionClient") == 0 && slot == 4) {
        // CoreUISessionClient::vtable[4](this) (UIXMobile.dll+0x17030, called from session_cb::vtable[5])
        // Session::Init (0x100187ec) does `strd r10, r8, [Session, #0xc0]` leaving Session+0xc0=0
        // and Session+0xc4=session_id, whereas Session::OnActivate (0x10018216) loads Session+0xc0
        // and passes it to PageManager::ActivateSession -> FindSession (which compares Session+0xc4).
        const GuestAddr self_va = tc.ReadArgU32(0);
        GuestAddr session_va = 0;
        uint32_t session_id = 0;
        if (self_va != 0 &&
            tc.Arena().ReadValue(self_va + 0x10u, session_va) &&
            tc.Arena().ReadValue(self_va + 0x14u, session_id) &&
            session_va != 0 && session_id != 0) {
            uint32_t val_c0 = 0;
            uint32_t val_c4 = 0;
            tc.Arena().ReadValue(session_va + 0xc0u, val_c0);
            tc.Arena().ReadValue(session_va + 0xc4u, val_c4);
            if (val_c0 == 0 && val_c4 == session_id) {
                tc.Arena().WriteValue(session_va + 0xc0u, session_id);
            }
            std::ostringstream oss;
            oss << "[HLE-COM]   -> CoreUISessionClient::vtable[4] session_va=0x"
                << std::hex << session_va << " [+0xc0]=0x" << val_c0
                << " [+0xc4]=0x" << val_c4 << " id=0x" << session_id << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUISessionClient") == 0 && slot == 31) {
        // CoreUISessionClient::vtable[31](this, &out_uri) (UIXMobile.dll+0x183da)
        // Returns optional LPCWSTR override navigation destination URI. Returning NULL
        // causes UIXMobile.dll+0x183f2 -> +0x2664c to fall back to s_pInitialNavigationRequest
        // (L"Home" from StartHost.exe RunApplication), which resolves in DestinationToUIMap.
        if (a1 != 0) tc.Arena().WriteValue(a1, uint32_t{0});
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUISessionClient::vtable[31] uri=NULL -> *0x"
            << std::hex << a1 << " (S_OK, fallback to s_pInitialNavigationRequest)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUISessionClient") == 0 && slot == 28) {
        // CoreUISessionClient::vtable[28](this, &out_args_str) (UIXMobile.dll+0x18410)
        // Optional LPCWSTR launch args/entry string; NULL is safely handled by 0x10014e10.
        if (a1 != 0) tc.Arena().WriteValue(a1, uint32_t{0});
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUISessionClient") == 0 && slot == 38) {
        // CoreUISessionClient::vtable[38](this, bool* out_pause_on_lock) (UIXMobile.dll+0x17186)
        // Session property 0x15b (PauseOnLock); initialize *out_pause_on_lock = 0 instead of
        // leaving stack garbage in [sp] (which UIXMobile.dll+0x1718a reads via ldrb).
        if (a1 != 0) tc.Arena().WriteValue(a1, uint8_t{0});
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUISessionClient") == 0 && slot == 32) {
        // CoreUISessionClient::vtable[32](this, &out_top_page_client) (UIXMobile.dll+0x173ec)
        GuestAddr top_page = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = session_clients_.find(this_va);
            if (it != session_clients_.end()) {
                top_page = it->second.top_page_client;
            }
        }
        if (a1 != 0) tc.Arena().WriteValue(a1, top_page);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUISessionClient") == 0 && slot == 10) {
        // CoreUISessionClient::vtable[10](this, page_client) (UIXMobile.dll+0x17686)
        // Pushes a page client onto the session stack; activated on vtable[6] Commit.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto& sc = session_clients_[this_va];
            sc.top_page_client = a1;
            sc.pending_page_client = a1;
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUISessionClient::vtable[10] session_client=0x"
            << std::hex << this_va << " pushed page_client=0x" << a1 << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUISessionClient") == 0 && slot == 6) {
        // CoreUISessionClient::vtable[6](this) (UIXMobile.dll+0x17110)
        // Commits pending page navigation: invokes Page+0x20 listener callbacks
        // slot[5] (OnPageLoaded/Activate: 1->3->4, loads UI, sets Session->CurrentPage),
        // slot[4] (OnNavigatingTo: sets Session+0x48=PageId, Frame->vtable[25]/[30](1)),
        // slot[3] (OnNavigatedTo: sets Page+0x74=1, Frame->vtable[22]/[29]/[30](0)).
        GuestAddr pending_page = 0;
        GuestAddr listener = 0;
        GuestAddr owner_coreui = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto sit = session_clients_.find(this_va);
            if (sit != session_clients_.end()) {
                pending_page = sit->second.pending_page_client;
                sit->second.pending_page_client = 0;
                owner_coreui = sit->second.owner_coreui;
            }
            if (owner_coreui == 0) {
                auto cit = coreui_by_thread_.find(CurrentCallerKey());
                if (cit != coreui_by_thread_.end()) {
                    owner_coreui = cit->second;
                }
            }
            if (pending_page != 0) {
                auto pit = page_clients_.find(pending_page);
                if (pit != page_clients_.end()) {
                    listener = pit->second.listener;
                }
            }
        }
        GuestAddr cb_vtbl = 0;
        GuestAddr cb_fn5 = 0;
        GuestAddr cb_fn4 = 0;
        GuestAddr cb_fn3 = 0;
        if (listener != 0 && tc.Arena().ReadValue(listener, cb_vtbl) && cb_vtbl != 0) {
            tc.Arena().ReadValue(cb_vtbl + 20u, cb_fn5);
            tc.Arena().ReadValue(cb_vtbl + 16u, cb_fn4);
            tc.Arena().ReadValue(cb_vtbl + 12u, cb_fn3);
        }
        if (owner_coreui != 0 && listener != 0) {
            if (pending_page != 0) {
                std::lock_guard<std::mutex> lock(mutex_);
                auto& pst = page_clients_[pending_page];
                pst.owner_coreui = owner_coreui;
                pst.cb_fn4 = cb_fn4;
                pst.cb_fn3 = cb_fn3;
            }
            if (cb_fn5 != 0) {
                QueuedTask t;
                t.target_coreui = owner_coreui;
                t.target_handler_id = 0;
                t.callback_fn = cb_fn5 & ~1u;
                t.callback_ctx = listener;
                t.buf_va = 0;
                t.msg_size = 0;
                EnqueueTask(t);
            }
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUISessionClient::vtable[6] commit page_client=0x"
            << std::hex << pending_page << " listener=0x" << listener
            << " owner=0x" << owner_coreui
            << " cb_fn5=" << kernel_->SymbolizeAddress(cb_fn5)
            << " cb_fn4=" << kernel_->SymbolizeAddress(cb_fn4)
            << " cb_fn3=" << kernel_->SymbolizeAddress(cb_fn3) << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIClientCreate") == 0 && slot == 9) {
        // CoreUIClientCreate::vtable[9](this, a1=cb_obj, &out_obj) (UIXMobile.dll+0x1e3aa)
        const GuestAddr fake = MakeFakeComObject("CoreUIConnection", 64);
        if (a2 != 0) tc.Arena().WriteValue(a2, fake);
        GuestAddr owner_coreui = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = coreui_by_thread_.find(CurrentCallerKey());
            if (it != coreui_by_thread_.end()) {
                owner_coreui = it->second;
            }
        }
        GuestAddr cb_vtbl = 0;
        GuestAddr cb_fn4 = 0;
        if (a1 != 0 && tc.Arena().ReadValue(a1, cb_vtbl) && cb_vtbl != 0) {
            tc.Arena().ReadValue(cb_vtbl + 16u, cb_fn4);
        }
        GuestAddr fake_session = 0;
        if (owner_coreui != 0 && cb_fn4 != 0) {
            fake_session = MakeFakeComObject("CoreUISession", 64);
            QueuedTask task;
            task.target_coreui = owner_coreui;
            task.target_handler_id = 0;
            task.callback_fn = cb_fn4 & ~1u;
            task.callback_ctx = a1;
            task.buf_va = fake_session;
            task.msg_size = 0;
            EnqueueTask(task);
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIClientCreate::vtable[9] created fake=0x"
            << std::hex << fake << " -> *0x" << a2
            << " session=0x" << fake_session
            << " cb_fn4=" << kernel_->SymbolizeAddress(cb_fn4)
            << " owner=0x" << owner_coreui << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIClientCreate") == 0 && slot == 7) {
        const GuestAddr fake = MakeFakeComObject("CoreUISecurity", 16);
        if (a1 != 0) tc.Arena().WriteValue(a1, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    const bool is_factory = (std::strcmp(tag, "CoreUIFactoryCreate") == 0);
    if (is_factory && slot == 3) {
        // CoreUIFactoryCreate::vtable[3](this, iid_or_name, &out_id)
        uint32_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            id = next_id_++;
        }
        if (a2 != 0) tc.Arena().WriteValue(a2, id);
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIFactoryCreate::vtable[3] out_id=0x"
            << std::hex << id << " -> *0x" << a2 << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }
    if (is_factory && slot == 4) {
        // CoreUIFactoryCreate::vtable[4](this, a1, a2, a3, arg4, arg5, &out_obj)
        const GuestAddr out_ptr = tc.ReadArgU32(6);
        const GuestAddr fake = MakeFakeComObject("CoreUIConnection", 64);
        if (out_ptr != 0) tc.Arena().WriteValue(out_ptr, fake);
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIFactoryCreate::vtable[4] created fake=0x"
            << std::hex << fake << " -> *0x" << out_ptr << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }
    if (is_factory && slot == 5) {
        const GuestAddr fake = MakeFakeComObject("CoreUIConnection", 64);
        if (a3 != 0) tc.Arena().WriteValue(a3, fake);
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIFactoryCreate::vtable[5] created fake=0x"
            << std::hex << fake << " -> *0x" << a3 << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    const bool is_timer = (std::strcmp(tag, "ICoreUITimer") == 0);
    if (is_timer && slot == 4) {
        // Two interfaces share the "ICoreUITimer" tag:
        // 1) ICoreUI::vtable[15] timer (is_v15_timer == true):
        //    vtable[4](this, [r1 pad], int64_t dueTime [r2:r3], int64_t period [sp+0:sp+4]) = Start
        // 2) ICoreUI::vtable[9] deferred-work event (is_v15_timer == false):
        //    vtable[4](this, uint32_t priority) = SetPriority / Arm (UIXn.dll+0x1cd82 passes 1..4
        //    to arm the RenderSession DeviceReady work queue 0x40000402, 0 to disarm).
        bool is_v15 = false;
        bool found = false;
        RegisteredTimer snap{};
        int64_t delay_ms = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = timers_.find(this_va);
            if (it != timers_.end()) {
                found = true;
                is_v15 = it->second.is_v15_timer;
                if (is_v15) {
                    const uint64_t due_raw =
                        static_cast<uint64_t>(a2) | (static_cast<uint64_t>(a3) << 32);
                    const int64_t due_100ns = static_cast<int64_t>(due_raw);
                    const uint64_t period_raw =
                        static_cast<uint64_t>(tc.ReadArgU32(4)) |
                        (static_cast<uint64_t>(tc.ReadArgU32(5)) << 32);
                    const int64_t period_100ns = static_cast<int64_t>(period_raw);
                    int64_t abs_due = (due_100ns < 0) ? -due_100ns : due_100ns;
                    delay_ms = abs_due / 10000;
                    if (delay_ms < 1) delay_ms = 1;
                    if (delay_ms > 500) delay_ms = 500;
                    it->second.armed = true;
                    it->second.due_time =
                        std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
                    it->second.period_100ns = period_100ns;
                }
                snap = it->second;
            }
        }
        if (found && is_v15 && count <= 20) {
            std::ostringstream oss;
            oss << "[HLE-COM]   -> ICoreUITimer::vtable[4] Start timer=0x" << std::hex << this_va
                << " owner=0x" << snap.owner_coreui
                << " fn=" << kernel_->SymbolizeAddress(snap.callback_fn)
                << " ctx=0x" << snap.callback_ctx
                << " delay_ms=" << std::dec << delay_ms;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
        } else if (found && !is_v15 && a1 != 0 && snap.callback_fn != 0) {
            QueuedTask task;
            task.target_coreui = snap.owner_coreui;
            task.target_handler_id = 0;
            task.callback_fn = snap.callback_fn;
            task.callback_ctx = snap.callback_ctx;
            task.buf_va = 0;
            task.msg_size = 0;
            EnqueueTask(task);
            if (count <= 20) {
                std::ostringstream oss;
                oss << "[HLE-COM]   -> ICoreUITimer::vtable[4] armed v9-event=0x" << std::hex << this_va
                    << " prio=" << std::dec << a1
                    << " owner=0x" << std::hex << snap.owner_coreui
                    << " fn=" << kernel_->SymbolizeAddress(snap.callback_fn)
                    << " ctx=0x" << snap.callback_ctx;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
        }
        tc.SetReturnU32(S_OK);
        return;
    }
    if (is_timer && slot == 6) {
        // For vtable[15] timers: vtable[6]() is Cancel/Stop (disarm).
        // For vtable[9] events:  vtable[6](this, bool enable) arms the callback.
        RegisteredTimer t{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = timers_.find(this_va);
            if (it != timers_.end()) {
                if (it->second.is_v15_timer) {
                    it->second.armed = false;
                    tc.SetReturnU32(S_OK);
                    return;
                }
                t = it->second;
                found = true;
            }
        }
        if (a1 != 0) {
            if (found && t.callback_fn != 0) {
                QueuedTask task;
                task.target_coreui = t.owner_coreui;
                task.target_handler_id = 0;
                task.callback_fn = t.callback_fn;
                task.callback_ctx = t.callback_ctx;
                task.buf_va = 0;
                task.msg_size = 0;
                EnqueueTask(task);
                if (count <= 10) {
                    std::ostringstream oss;
                    oss << "[HLE-COM]   -> ICoreUITimer::vtable[6] armed timer=0x" << std::hex << this_va
                        << " owner=0x" << t.owner_coreui
                        << " fn=" << kernel_->SymbolizeAddress(t.callback_fn)
                        << " ctx=0x" << t.callback_ctx;
                    Logger::Instance().Log(LogTag::THUNK, oss.str());
                    std::fprintf(stderr, "  %s\n", oss.str().c_str());
                }
            }
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "TileDataModelSvc_4661") == 0 && slot == 5) {
        // TileDataModelSvc_4661::vtable[5](this, GUID by_value [r1,r2,r3,sp+0], IStream** ppStream [sp+4])
        // Called from VEEventDispatcher.dll!VE_GetAllTilesInViewFastMarshal (+0x16f70),
        // followed by SHCORE.dll!IStream_Read(pStream, &tileCount, 4) and per-tile deserializer (+0x230ac):
        //   16B GUID, 4B field_10, 4B field_14, 4x IStream_ReadStr (uint16_t cch + cch*2 WCHARs),
        //   3x (uint32_t blob_len + blob_len bytes).
        // Phase 5C.34: Serialize 1 valid MODERNAPP tile so StartPage.uix sees Tiles.Count >= 1
        // (EmptyQuickLaunch == false at 0x3fe4), paired with RoGetActivationFactory HLE for
        // Windows.Internal.StateRepository.TileDataLayer.AppInfo.
        const GuestAddr out_ptr = tc.ReadArgU32(5);
        const GuestAddr fake = MakeFakeComObject("TileDataModelStream", 16);
        {
            StreamState st;
            auto append_u16 = [&](uint16_t v) {
                st.data.push_back(static_cast<uint8_t>(v & 0xFFu));
                st.data.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            };
            auto append_u32 = [&](uint32_t v) {
                for (int i = 0; i < 4; ++i) st.data.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto append_wstr = [&](const char* s) {
                const uint16_t cch = static_cast<uint16_t>(std::strlen(s));
                append_u16(cch);
                for (uint16_t i = 0; i < cch; ++i) {
                    append_u16(static_cast<uint16_t>(static_cast<unsigned char>(s[i])));
                }
            };
            struct TileSpec {
                uint8_t guid_last;
                const char* guid_str;
                const char* aumid;
                const char* display_name;
                const char* bg_color;
                const char* logo_uri;
            };
            static constexpr TileSpec kTiles[] = {
                {0x51, "{11111111-2222-3333-4444-555555555551}",
                 "Microsoft.WindowsStore_8wekyb3d8bbwe!App", "Store", "#FF0078D7",
                 "file:///C:/Windows/SystemApps/Microsoft.LockApp_cw5n1h2txyewy/Assets/Logo.scale-100.png"},
                {0x52, "{11111111-2222-3333-4444-555555555552}",
                 "Microsoft.Windows.Cortana_cw5n1h2txyewy!CortanaUI", "Cortana", "#FF107C10",
                 "file:///C:/Windows/SystemApps/Microsoft.Windows.Cortana_cw5n1h2txyewy/Assets/Icons/MediumTile.scale-150.png"},
                {0x53, "{11111111-2222-3333-4444-555555555553}",
                 "Microsoft.Windows.FileExplorer_cw5n1h2txyewy!App", "File Explorer", "#FFE81123",
                 "file:///C:/Windows/SystemApps/Microsoft.Windows.FileExplorer_cw5n1h2txyewy/Assets/SquareTile150x150.scale-400.png"},
                {0x54, "{11111111-2222-3333-4444-555555555554}",
                 "Microsoft.WindowsCamera_8wekyb3d8bbwe!App", "Camera", "#FF881798",
                 "file:///C:/Windows/SystemApps/Microsoft.Windows.FileExplorer_cw5n1h2txyewy/Assets/PPIRemovableStorageDevicesSquareTile150x150.scale-400.png"},
            };
            auto append_tlv = [](std::vector<uint8_t>& blob, uint32_t prop_id, const char* val) {
                const uint32_t cch = static_cast<uint32_t>(std::strlen(val));
                const uint32_t rec_sz = 8u + (cch + 1u) * 2u;
                const uint32_t padded_sz = (rec_sz + 3u) & ~3u;
                for (int i = 0; i < 4; ++i) blob.push_back(static_cast<uint8_t>((padded_sz >> (i * 8)) & 0xFFu));
                for (int i = 0; i < 4; ++i) blob.push_back(static_cast<uint8_t>((prop_id >> (i * 8)) & 0xFFu));
                for (uint32_t i = 0; i <= cch; ++i) {
                    const uint16_t ch = (i < cch) ? static_cast<uint16_t>(static_cast<unsigned char>(val[i])) : 0u;
                    blob.push_back(static_cast<uint8_t>(ch & 0xFFu));
                    blob.push_back(static_cast<uint8_t>((ch >> 8) & 0xFFu));
                }
                while (blob.size() % 4u != 0) blob.push_back(0u);
            };
            append_u32(static_cast<uint32_t>(sizeof(kTiles) / sizeof(kTiles[0]))); // tileCount = 4
            for (const auto& t : kTiles) {
                uint8_t guid[16] = {
                    0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x33, 0x33,
                    0x44, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, t.guid_last,
                };
                st.data.insert(st.data.end(), guid, guid + 16);
                append_u32(1u); // field_10
                append_u32(0u); // field_14
                append_wstr(t.aumid); // str1
                append_wstr(t.aumid); // str2
                append_wstr(t.aumid); // str3
                // str4: 7-token colon-delimited activator string parsed by ApplicationActivator::Parse
                std::string act = std::string("MODERNAPP:") + t.aumid + ":App:0:0:" + t.guid_str + ":0";
                append_wstr(act.c_str());
                // blob1: packed TLV property bag parsed by VEEventDispatcher.dll+0x23290
                std::vector<uint8_t> blob1;
                append_tlv(blob1, 0x000f00bbu, t.display_name); // Template_Default_DisplayName
                append_tlv(blob1, 0x000f00bdu, t.display_name); // Template_Default_ShortName
                append_tlv(blob1, 0x000f003au, t.bg_color);     // Template_Default_BackgroundColor
                append_tlv(blob1, 0x000f0056u, "light");        // Template_Default_ForegroundText
                append_tlv(blob1, 0x020f0057u, "1");            // Template_Square150x150_Default_ShowName
                append_tlv(blob1, 0x020f0001u, t.logo_uri);     // Template_Square150x150_Default_BackgroundImageUri
                append_u32(static_cast<uint32_t>(blob1.size()));
                st.data.insert(st.data.end(), blob1.begin(), blob1.end());
                append_u32(0u); // blob2 len
                append_u32(0u); // blob3 len
            }
            std::lock_guard<std::mutex> lk(mutex_);
            streams_[fake] = std::move(st);
        }
        if (out_ptr != 0) {
            tc.Arena().WriteValue(out_ptr, fake);
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> TileDataModelSvc_4661::vtable[5] created fake TileDataModelStream=0x"
            << std::hex << fake << " (tileCount=4) -> *0x" << out_ptr << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIAnonymousStream") == 0 && slot == 3) {
        // CoreUIAnonymousStream::vtable[3](this [r0], target_id [r1], buf_va [r2], msg_size [r3])
        // Called from UIXRender.dll+0x486a0 when a non-UIX worker thread (e.g. TileDataModel worker)
        // sends a cross-thread UIX property/dispatch message to an ICoreUI handler.
        const uint32_t target_id = a1;
        const GuestAddr src_buf = a2;
        const uint32_t msg_size = a3;
        GuestAddr copy_va = src_buf;
        if (src_buf != 0 && msg_size > 0 && msg_size <= kMsgBufPoolSize) {
            copy_va = AllocMsgBuffer(msg_size);
            if (copy_va != 0) {
                std::vector<uint8_t> tmp(msg_size, 0);
                tc.Arena().Read(src_buf, tmp.data(), msg_size);
                tc.Arena().WriteDirect(copy_va, tmp.data(), msg_size);
            }
        }
        RegisteredHandler target{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto hit = handlers_.find(target_id);
            if (hit != handlers_.end()) {
                target = hit->second;
                found = true;
            }
        }
        if (found) {
            uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0, w4 = 0, w5 = 0;
            if (copy_va != 0 && msg_size >= 12) {
                tc.Arena().ReadValue(copy_va + 0, w0);
                tc.Arena().ReadValue(copy_va + 4, w1);
                tc.Arena().ReadValue(copy_va + 8, w2);
            }
            if (copy_va != 0 && msg_size >= 24) {
                tc.Arena().ReadValue(copy_va + 12, w3);
                tc.Arena().ReadValue(copy_va + 16, w4);
                tc.Arena().ReadValue(copy_va + 20, w5);
            }
            uint32_t pinned_cnt = 0xFFFFFFFFu;
            uint32_t apps_cnt = 0xFFFFFFFFu;
            if (start_menu_model_va_ != 0) {
                GuestAddr list_va = 0;
                if (tc.Arena().ReadValue(start_menu_model_va_ + 0x40u, list_va) && list_va != 0) {
                    tc.Arena().ReadValue(list_va + 0x20u, pinned_cnt);
                }
                list_va = 0;
                if (tc.Arena().ReadValue(start_menu_model_va_ + 0x3Cu, list_va) && list_va != 0) {
                    tc.Arena().ReadValue(list_va + 0x20u, apps_cnt);
                }
            }
            {
                std::ostringstream oss;
                oss << "[HLE-COM]   -> CoreUIAnonymousStream::vtable[3] enqueue target_id=0x"
                    << std::hex << target_id << " w0=0x" << w0 << " w1=0x" << w1
                    << " w2=" << kernel_->SymbolizeAddress(w2 & ~1u)
                    << " obj=0x" << w4 << " prop=0x" << w5
                    << " pinned=" << std::dec << pinned_cnt << " apps=" << apps_cnt;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            QueuedTask task;
            task.target_coreui = target.owner_coreui;
            task.target_handler_id = target.handler_id;
            task.callback_fn = target.callback_fn;
            task.callback_ctx = target.callback_ctx;
            task.buf_va = copy_va;
            task.msg_size = msg_size;
            EnqueueTask(task);
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "StateRepoAppInfoStatics") == 0 && slot == 6) {
        // Windows.Internal.StateRepository.TileDataLayer.AppInfo statics::vtable[6]
        // Called from VEEventDispatcher.dll+0x1c494:
        //   (this [r0], user1 [r1], user2 [r2], HSTRING aumid [r3],
        //    out0 [sp+0] (&r5+0x08, u32), outGuid [sp+4] (&r5+0x0c, 16B GUID),
        //    outHstr1 [sp+8] (&r5+0x38, HSTRING), out3 [sp+c] (&r5+0x20, u64),
        //    outHstr2 [sp+10] (&r5+0x30, HSTRING), out5 [sp+14] (&r5+0x3c, u32),
        //    out6 [sp+18] (&r5+0x28, u64), out7 [sp+1c] (&r5+0x40, u32))
        std::string aumid_ascii;
        if (a3 != 0) {
            uint32_t hlen = 0;
            GuestAddr hbuf = 0;
            if (tc.Arena().ReadValue(a3 + 4u, hlen) && tc.Arena().ReadValue(a3 + 16u, hbuf) &&
                hbuf != 0 && hlen > 0 && hlen < 256u) {
                aumid_ascii.reserve(hlen);
                for (uint32_t i = 0; i < hlen; ++i) {
                    uint16_t ch = 0;
                    tc.Arena().ReadValue(hbuf + i * 2u, ch);
                    aumid_ascii.push_back((ch >= 0x20 && ch < 0x7f) ? static_cast<char>(ch) : '?');
                }
            }
        }
        const char* display_name = "Store";
        const char* pkg_family = "Microsoft.WindowsStore_8wekyb3d8bbwe";
        uint8_t guid_last = 0x51;
        if (aumid_ascii.find("Phone") != std::string::npos) {
            display_name = "Phone";
            pkg_family = "Microsoft.WindowsPhone_8wekyb3d8bbwe";
            guid_last = 0x52;
        } else if (aumid_ascii.find("Messaging") != std::string::npos) {
            display_name = "Messaging";
            pkg_family = "Microsoft.Messaging_8wekyb3d8bbwe";
            guid_last = 0x53;
        } else if (aumid_ascii.find("Camera") != std::string::npos) {
            display_name = "Camera";
            pkg_family = "Microsoft.WindowsCamera_8wekyb3d8bbwe";
            guid_last = 0x54;
        }

        auto make_fast_hstring = [&](const char* s) -> GuestAddr {
            const uint32_t cch = static_cast<uint32_t>(std::strlen(s));
            const uint32_t header_sz = 24u;
            const uint32_t str_sz = (cch + 1u) * 2u;
            const GuestAddr va = AllocMsgBuffer(header_sz + str_sz);
            if (va == 0) return 0;
            const GuestAddr str_va = va + header_sz;
            // HSTRING_HEADER: flags=1 (HSTRING_REFERENCE_FLAG -> WindowsDeleteString is a no-op)
            tc.Arena().WriteValue(va + 0u, static_cast<uint32_t>(1u));
            tc.Arena().WriteValue(va + 4u, cch);
            tc.Arena().WriteValue(va + 8u, static_cast<uint32_t>(0u));
            tc.Arena().WriteValue(va + 12u, static_cast<uint32_t>(0u));
            tc.Arena().WriteValue(va + 16u, str_va);
            tc.Arena().WriteValue(va + 20u, static_cast<uint32_t>(0u));
            for (uint32_t i = 0; i <= cch; ++i) {
                const uint16_t ch = (i < cch) ? static_cast<uint16_t>(static_cast<unsigned char>(s[i])) : 0u;
                tc.Arena().WriteValue(str_va + i * 2u, ch);
            }
            return va;
        };

        const GuestAddr out0 = tc.ReadArgU32(4);
        const GuestAddr out_guid = tc.ReadArgU32(5);
        const GuestAddr out_hstr1 = tc.ReadArgU32(6);
        const GuestAddr out3 = tc.ReadArgU32(7);
        const GuestAddr out_hstr2 = tc.ReadArgU32(8);
        const GuestAddr out5 = tc.ReadArgU32(9);
        const GuestAddr out6 = tc.ReadArgU32(10);
        const GuestAddr out7 = tc.ReadArgU32(11);

        if (out0 != 0) tc.Arena().WriteValue(out0, static_cast<uint32_t>(1u));
        if (out_guid != 0) {
            const uint8_t guid[16] = {
                0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x33, 0x33,
                0x44, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, guid_last,
            };
            tc.Arena().WriteDirect(out_guid, guid, sizeof(guid));
        }
        if (out_hstr1 != 0) tc.Arena().WriteValue(out_hstr1, make_fast_hstring(display_name));
        if (out3 != 0) tc.Arena().WriteValue(out3, static_cast<uint64_t>(0u));
        if (out_hstr2 != 0) tc.Arena().WriteValue(out_hstr2, make_fast_hstring(pkg_family));
        if (out5 != 0) tc.Arena().WriteValue(out5, static_cast<uint32_t>(0u));
        if (out6 != 0) tc.Arena().WriteValue(out6, static_cast<uint64_t>(0u));
        if (out7 != 0) tc.Arena().WriteValue(out7, static_cast<uint32_t>(0u));

        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "TileDataModelStream") == 0 && slot == 3) {
        // ISequentialStream::Read(this [r0], void* pv [r1], ULONG cb [r2], ULONG* pcbRead [r3])
        const GuestAddr pv = a1;
        const uint32_t cb = a2;
        const GuestAddr pcb_read = a3;
        if (pv != 0 && cb > 0) {
            const uint32_t to_write = (cb > 65536u) ? 65536u : cb;
            std::vector<uint8_t> buf(to_write, 0);
            {
                std::lock_guard<std::mutex> lk(mutex_);
                auto it = streams_.find(this_va);
                if (it != streams_.end() && it->second.pos < it->second.data.size()) {
                    const size_t avail = it->second.data.size() - it->second.pos;
                    const size_t n = (to_write < avail) ? to_write : avail;
                    std::memcpy(buf.data(), it->second.data.data() + it->second.pos, n);
                    it->second.pos += n;
                }
            }
            tc.Arena().Write(pv, buf.data(), to_write);
        }
        if (pcb_read != 0) {
            tc.Arena().WriteValue(pcb_read, cb);
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "TileDataModelSvc_4661") == 0 && (slot == 6 || slot == 8)) {
        // TileDataModelSvc_4661::vtable[6/8](this, GUID by_value [r1,r2,r3,sp+0], IOut** ppOut [sp+4])
        const GuestAddr out_ptr = tc.ReadArgU32(5);
        const GuestAddr fake = MakeFakeComObject("TileDataModelObj", 32);
        if (out_ptr != 0) {
            tc.Arena().WriteValue(out_ptr, fake);
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> TileDataModelSvc_4661::vtable[" << slot << "] created fake TileDataModelObj=0x"
            << std::hex << fake << " -> *0x" << out_ptr << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "TileDataModelObj") == 0 && slot == 15) {
        // StartMenu.dll+0x5fd18: vtable[15](this, propId [r1], IOut** ppOut [r2])
        if (a2 != 0) tc.Arena().WriteValue(a2, static_cast<uint32_t>(0));
        tc.SetReturnU32(0x80004001u); // E_NOTIMPL
        return;
    }

    if (std::strcmp(tag, "TileDataModelObj") == 0 && slot == 10) {
        // TileDataModelObj::vtable[10](this, IOut** ppOut [r1])
        const GuestAddr out_ptr = a1;
        const GuestAddr fake = MakeFakeComObject("TileDataModelSubObj", 32);
        if (out_ptr != 0) {
            tc.Arena().WriteValue(out_ptr, fake);
        }
        std::ostringstream oss;
        oss << "[HLE-COM]   -> TileDataModelObj::vtable[10] created fake TileDataModelSubObj=0x"
            << std::hex << fake << " -> *0x" << out_ptr << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "TileDataModelSubObj") == 0 && slot == 3) {
        // TileDataModelSubObj::vtable[3](this, IOut** ppItem [r1])
        // Enumerator Next() at StartMenu.dll+0x82d10: yield 1 TileDataModelItem on first call,
        // then S_FALSE (1) to end enumeration cleanly.
        bool first_item = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            static std::unordered_set<GuestAddr> yielded_subobjs;
            first_item = yielded_subobjs.insert(this_va).second;
        }
        if (first_item) {
            const GuestAddr item = MakeFakeComObject("TileDataModelItem", 32);
            if (a1 != 0) tc.Arena().WriteValue(a1, item);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (a1 != 0) {
            tc.Arena().WriteValue(a1, static_cast<uint32_t>(0));
        }
        tc.SetReturnU32(S_FALSE);
        return;
    }

    if (std::strcmp(tag, "TileDataModelItem") == 0 ||
        std::strcmp(tag, "TileDataModelChildItem") == 0) {
        const bool is_child = (std::strcmp(tag, "TileDataModelChildItem") == 0);
        if (slot == 5) {
            // StartMenu.dll+0x82ec4: vtable[5](this, GUID/id* out [r1])
            if (a1 != 0) {
                const uint32_t id[4] = {is_child ? 2u : 1u, 0u, 0u, 0u};
                tc.Arena().Write(a1, id, sizeof(id));
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 6) {
            // StartMenu.dll+0x84b14: vtable[6](this, propId [r1], IStream** ppStream [r2])
            // Caller reads 4 bytes via SHCORE!IStream_Read and checks value == 3 at +0x82ef4.
            const GuestAddr stream = MakeFakeComObject("TileDataModelStream", 16);
            {
                std::lock_guard<std::mutex> lk(mutex_);
                auto& s = streams_[stream];
                s.data = {3u, 0u, 0u, 0u};
                s.pos = 0;
            }
            if (a2 != 0) tc.Arena().WriteValue(a2, stream);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 10 || slot == 14) {
            // StartMenu.dll+0x82cf0 / +0xe194e (slot 10) and +0xe130c (slot 14):
            // vtable[10/14](this, IEnum** ppEnum [r1])
            const GuestAddr sub_enum = MakeFakeComObject(
                is_child ? "TileDataModelEmptyEnum" : "TileDataModelItemEnum", 16);
            if (a1 != 0) tc.Arena().WriteValue(a1, sub_enum);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 15) {
            // StartMenu.dll+0x5fd12: vtable[15](this, r1, IOut** ppOut [r2])
            // Return E_NOTIMPL so caller takes blt #0x5fdca instead of dereferencing null *ppOut.
            if (a2 != 0) tc.Arena().WriteValue(a2, static_cast<uint32_t>(0));
            tc.SetReturnU32(0x80004001u); // E_NOTIMPL
            return;
        }
    }

    if (std::strcmp(tag, "TileDataModelItemEnum") == 0 && slot == 3) {
        // StartMenu.dll+0x82cf4: yield 1 TileDataModelChildItem per enumerator, then S_FALSE.
        bool first_child = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            static std::unordered_set<GuestAddr> yielded_enums;
            first_child = yielded_enums.insert(this_va).second;
        }
        if (first_child) {
            const GuestAddr child = MakeFakeComObject("TileDataModelChildItem", 32);
            if (a1 != 0) tc.Arena().WriteValue(a1, child);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (a1 != 0) tc.Arena().WriteValue(a1, static_cast<uint32_t>(0));
        tc.SetReturnU32(S_FALSE);
        return;
    }

    if (std::strcmp(tag, "TileDataModelEmptyEnum") == 0 && slot == 3) {
        if (a1 != 0) tc.Arena().WriteValue(a1, static_cast<uint32_t>(0));
        tc.SetReturnU32(S_FALSE);
        return;
    }

    if (std::strcmp(tag, "StartItemContainer") == 0) {
        if (slot == 6) {
            // IID {FCB7B76C-94E6-44E1-93D0-B9C8F3FD2CFF}::vtable[6](this, uint32_t* outType [r1])
            // Return type=3 (Group/QuickLaunch container) so entrypointprovider.cpp+0x51658
            // accepts it and stores it into [r3+0x4c] for StartMenu.dll+0xa600c.
            if (a1 != 0) tc.Arena().WriteValue(a1, static_cast<uint32_t>(3));
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 10) {
            // vtable[10] (+0x28): Advise(this, callback [r1], uint32_t* outCookie [r2])
            if (a2 != 0) {
                tc.Arena().WriteValue(a2, static_cast<uint32_t>(1));
                start_menu_model_va_ = a2 - 0x60u;
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 16) {
            // vtable[16] (+0x40): GetItems(this, IObjectArray** ppItems [r1])
            // Return the parent IObjectCollection (stored at this_va + 4) which holds our CTile.
            GuestAddr parent_coll = 0;
            tc.Arena().ReadValue(this_va + 4u, parent_coll);
            if (a1 != 0) tc.Arena().WriteValue(a1, parent_coll);
            tc.SetReturnU32(S_OK);
            return;
        }
    }

    if (std::strcmp(tag, "IObjectCollection") == 0) {
        // IObjectArray / IObjectCollection (CLSID_EnumerableObjectCollection):
        //   vtable[3]: GetCount(UINT* pcObjects [r1])
        //   vtable[4]: GetAt(UINT uiIndex [r1], REFIID riid [r2], void** ppv [r3])
        //   vtable[5]: AddObject(IUnknown* punk [r1])
        //   vtable[6]: AddFromArray(IObjectArray* poaSource [r1])
        //   vtable[7]: RemoveObjectAt(UINT uiIndex [r1])
        //   vtable[8]: Clear()
        if (slot == 3) {
            uint32_t count = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = object_collections_.find(this_va);
                if (it != object_collections_.end()) {
                    count = static_cast<uint32_t>(it->second.size());
                }
            }
            if (a1 != 0) {
                tc.Arena().WriteValue(a1, count);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 4) {
            GuestAddr item = 0;
            bool ok = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = object_collections_.find(this_va);
                if (it != object_collections_.end() && a1 < it->second.size()) {
                    item = it->second[a1];
                    ok = true;
                }
            }
            if (!ok || item == 0) {
                if (a3 != 0) tc.Arena().WriteValue(a3, static_cast<uint32_t>(0));
                tc.SetReturnU32(0x80070057u); // E_INVALIDARG
                return;
            }
            // QueryInterface(item, riid [a2], ppv [a3]) so the caller gets the requested interface
            uint32_t vtbl = 0;
            uint32_t qi_fn = 0;
            if (tc.Arena().Read(item, &vtbl, 4) == STATUS_SUCCESS && vtbl != 0 &&
                tc.Arena().Read(vtbl, &qi_fn, 4) == STATUS_SUCCESS && qi_fn != 0) {
                // Check if caller requests StartMenu's {FCB7B76C-94E6-44E1-93D0-B9C8F3FD2CFF}
                // on a leaf CTile (which doesn't implement it; entrypointprovider.cpp+0x51632
                // dereferences *ppv without checking GetAt's HRESULT).
                uint8_t riid[16]{};
                static constexpr uint8_t kIidStartItemContainer[16] = {
                    0x6C, 0xB7, 0xB7, 0xFC, 0xE6, 0x94, 0xE1, 0x44,
                    0x93, 0xD0, 0xB9, 0xC8, 0xF3, 0xFD, 0x2C, 0xFF,
                };
                if (a2 != 0 && tc.Arena().Read(a2, riid, 16) == STATUS_SUCCESS &&
                    std::memcmp(riid, kIidStartItemContainer, 16) == 0 &&
                    kernel_->SymbolizeAddress(qi_fn & ~1u) != "StartMenu.dll+0x76058") {
                    const GuestAddr fake = MakeFakeComObject("StartItemContainer", 24);
                    tc.Arena().WriteValue(fake + 4u, this_va); // store parent IObjectCollection
                    if (a3 != 0) tc.Arena().WriteValue(a3, fake);
                    std::ostringstream oss;
                    oss << "[HLE-COM]   -> IObjectCollection::GetAt(IID_FCB7B76C) item=0x"
                        << std::hex << item << " qi=" << kernel_->SymbolizeAddress(qi_fn & ~1u)
                        << " -> fake StartItemContainer=0x" << fake << " (S_OK)";
                    Logger::Instance().Log(LogTag::THUNK, oss.str());
                    std::fprintf(stderr, "  %s\n", oss.str().c_str());
                    tc.SetReturnU32(S_OK);
                    return;
                }
                tc.Cpu().r[0] = item;
                tc.Cpu().r[1] = a2;
                tc.Cpu().r[2] = a3;
                tc.Cpu().SetThumb((qi_fn & 1u) != 0);
                tc.Cpu().r[15] = qi_fn & ~1u;
                return;
            }
            if (a3 != 0) tc.Arena().WriteValue(a3, item);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 5) {
            if (a1 != 0) {
                std::lock_guard<std::mutex> lock(mutex_);
                object_collections_[this_va].push_back(a1);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 7) {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = object_collections_.find(this_va);
            if (it == object_collections_.end() || a1 >= it->second.size()) {
                tc.SetReturnU32(0x80070057u);
                return;
            }
            it->second.erase(it->second.begin() + a1);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 8) {
            std::lock_guard<std::mutex> lock(mutex_);
            object_collections_[this_va].clear();
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    tc.SetReturnU32(S_OK);
}

GuestAddr CoreUiHle::MakeFakeComObject(const char* tag, uint32_t num_slots) {
    if (num_slots < 64u) {
        num_slots = 64u;
    }
    GuestAddr obj_va = 0;
    GuestAddr vtbl_va = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (next_com_off_ + 0x400u > kComObjPoolEndOff) {
            next_com_off_ = 0x1000u;
        }
        obj_va = kFakeComPoolBase + next_com_off_;
        vtbl_va = obj_va + 0x100u;
        next_com_off_ += 0x400u;
    }

    arena_->WriteValue(obj_va, vtbl_va);
    const bool is_coreui = (std::strcmp(tag, "ICoreUI") == 0);
    if (is_coreui) {
        coreui_instances_.fetch_add(1, std::memory_order_release);
        GetOrCreateQueue(obj_va);
    }

    for (uint32_t slot = 0; slot < num_slots; ++slot) {
        if (is_coreui && slot == 28 && dispatch_loop_va_ != 0) {
            // Point directly at the Thumb-2 dispatch loop stub (with Thumb bit set).
            arena_->WriteValue(vtbl_va + slot * 4u, dispatch_loop_va_ | 1u);
            continue;
        }
        const std::string sym = std::string(tag) + "_slot" + std::to_string(slot);
        thunks_->RegisterThunkAndGetId(
            "hle_com.dll", sym, [this, tag, slot](ThunkCallContext& tc) {
                HandleICoreUiSlot(tag, slot, tc);
            });
        const GuestAddr stub = thunks_->GetOrCreateStub("hle_com.dll", sym);
        arena_->WriteValue(vtbl_va + slot * 4u, stub);
    }
    return obj_va;
}

bool CoreUiHle::Install(Nt32Kernel& kernel, GuestArena& arena, ThunkRegistry& thunks) {
    kernel_ = &kernel;
    arena_ = &arena;
    thunks_ = &thunks;
    stop_requested_.store(false, std::memory_order_release);

    if (arena.ReserveAndCommit(kFakeComPoolBase, kFakeComPoolSize,
                               kPageRead | kPageWrite | kPageExec) != STATUS_SUCCESS) {
        Logger::Instance().Log(LogTag::THUNK, "CoreUiHle: failed to reserve/commit fake COM pool");
        return false;
    }
    if (arena.ReserveAndCommit(kMsgBufPoolBase, kMsgBufPoolSize,
                               kPageRead | kPageWrite) != STATUS_SUCCESS) {
        Logger::Instance().Log(LogTag::THUNK, "CoreUiHle: failed to reserve/commit message buffer pool");
        return false;
    }

    thunks.EnableDll("hle_com.dll");
    const uint32_t pop_thunk_id = thunks.RegisterThunkAndGetId(
        "hle_com.dll", "ICoreUI_PopDispatchTask",
        [this](ThunkCallContext& tc) { HandlePopDispatchTask(tc); });

    if (!EmitDispatchLoopStub(kDispatchLoopVa, pop_thunk_id)) {
        Logger::Instance().Log(LogTag::THUNK, "CoreUiHle: failed to emit dispatch loop stub");
        return false;
    }
    dispatch_loop_va_ = kDispatchLoopVa;

    // Phase 5C.18/5C.30: Emit Thumb-2 stubs for IAgileReference::Resolve and RoGetAgileReference AddRef.
    // kAgileResolveVa: r3 = orig_lr, [r0+4] = pUnk; restores LR and tail-calls pUnk->QueryInterface(pUnk, riid, ppv).
    {
        const uint16_t resolve_hw[14] = {
            0x469Eu, // mov  lr, r3
            0x6840u, // ldr  r0, [r0, #4]
            0xB118u, // cbz  r0, +0x0C  (-> 0x0E)
            0x6803u, // ldr  r3, [r0, #0]
            0x681Bu, // ldr  r3, [r3, #0]
            0x4718u, // bx   r3
            0xBF00u, // nop
            0x2000u, // movs r0, #0
            0x6010u, // str  r0, [r2, #0]
            0x4801u, // ldr  r0, [pc, #4]  -> 0x18 (E_POINTER)
            0x4770u, // bx   lr
            0xBF00u, // nop
            0x4003u, // .word E_POINTER (low)
            0x8000u, // .word E_POINTER (high)
        };
        arena.WriteDirect(kAgileResolveVa, resolve_hw, sizeof(resolve_hw));

        // kAgileAddRefVa: r0 = pUnk, r1 = orig_lr; calls pUnk->AddRef(), returns S_OK to orig_lr.
        const uint16_t addref_hw[8] = {
            0xB40Au, // push {r1, r3}
            0x6803u, // ldr  r3, [r0, #0]
            0x685Bu, // ldr  r3, [r3, #4]
            0x4798u, // blx  r3
            0x2000u, // movs r0, #0
            0xBC0Au, // pop  {r1, r3}
            0x4708u, // bx   r1
            0xBF00u, // nop
        };
        arena.WriteDirect(kAgileAddRefVa, addref_hw, sizeof(addref_hw));

        // kTailCallTrampVa: [sp+0]=orig_lr, [sp+4]=target_fn|1; restores LR and jumps to target_fn.
        const uint16_t tailcall_hw[4] = {
            0xF85Du, 0xEB04u, // ldr.w lr, [sp], #4
            0xBD00u,          // pop   {pc}
            0xBF00u,          // nop
        };
        arena.WriteDirect(kTailCallTrampVa, tailcall_hw, sizeof(tailcall_hw));
    }

    if (auto* cpu = kernel.Cpu()) {
        cpu->InvalidateCache(dispatch_loop_va_, 0x100u);
    }

    auto& hle = kernel.HlePatcher();

    // Phase 5C.34: Intercept RoGetActivationFactory for
    // Windows.Internal.StateRepository.TileDataLayer.AppInfo so VEEventDispatcher.dll+0x1c3a8
    // can materialize synthetic MODERNAPP tiles without hitting sechost.dll RPC (0x6a6).
    hle.RegisterExportHook("combase.dll", "RoGetActivationFactory", [this](ThunkCallContext& tc) {
        const GuestAddr hstr_va = tc.ReadArgU32(0);
        const GuestAddr iid_va = tc.ReadArgU32(1);
        const GuestAddr factory_va = tc.ReadArgU32(2);

        std::string class_name;
        if (hstr_va != 0) {
            uint32_t len = 0;
            uint32_t buf_va = 0;
            if (tc.Arena().ReadValue(hstr_va + 4, len) &&
                tc.Arena().ReadValue(hstr_va + 0x10, buf_va) &&
                buf_va != 0 && len > 0 && len <= 256) {
                class_name.reserve(len);
                for (uint32_t i = 0; i < len; ++i) {
                    uint16_t ch = 0;
                    if (!tc.Arena().ReadValue(buf_va + i * 2, ch)) break;
                    class_name.push_back(ch < 128 ? static_cast<char>(ch) : '?');
                }
            }
        }

        if (class_name == "Windows.UI.Core.CoreWindow") {
            const GuestAddr fake = MakeFakeComObject("CoreWindowStatics", 16);
            if (factory_va != 0) {
                tc.Arena().WriteValue(factory_va, fake);
            }
            std::ostringstream oss;
            oss << "[HLE-COM] RoGetActivationFactory(\"" << class_name
                << "\", iid=0x" << std::hex << iid_va
                << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
                << ") -> 0x" << fake << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }

        if (class_name == "Windows.Internal.StateRepository.TileDataLayer.AppInfo") {
            const GuestAddr fake = MakeFakeComObject("StateRepoAppInfoStatics", 16);
            if (factory_va != 0) {
                tc.Arena().WriteValue(factory_va, fake);
            }
            std::ostringstream oss;
            oss << "[HLE-COM] RoGetActivationFactory(\"" << class_name
                << "\", iid=0x" << std::hex << iid_va
                << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
                << ") -> 0x" << fake << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }

        const GuestAddr orig_tramp =
            kernel_->HlePatcher().GetOriginalTrampoline("combase.dll", "RoGetActivationFactory");
        if (orig_tramp != 0) {
            if (!class_name.empty()) {
                std::ostringstream oss;
                oss << "[HLE-COM] RoGetActivationFactory(\"" << class_name
                    << "\", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
                    << ") -> fallthrough";
                Logger::Instance().Log(LogTag::THUNK, oss.str());
            }
            tc.Cpu().r[15] = orig_tramp & ~1u;
            return;
        }
        if (factory_va != 0) {
            tc.Arena().WriteValue(factory_va, static_cast<uint32_t>(0));
        }
        tc.SetReturnU32(0x80040154u); // REGDB_E_CLASSNOTREG
    });

    // Phase 5C.52: HLE AppChromeAPI.dll!CreateAppChrome(REFIID riid, void** ppv)
    // so UIXMobile.dll does not fall back to RPCShellChrome\Server RPC (0x8001000e)
    // and trigger 0xE0464645 / 0xF0464645 failfast on window size transition.
    hle.RegisterExportHook("AppChromeAPI.dll", "CreateAppChrome", [this](ThunkCallContext& tc) {
        const GuestAddr riid_va = tc.ReadArgU32(0);
        const GuestAddr out_va = tc.ReadArgU32(1);
        const GuestAddr fake = MakeFakeComObject("AppChrome", 64);
        if (out_va != 0) {
            tc.Arena().WriteValue(out_va, fake);
        }
        std::ostringstream oss;
        oss << "[HLE-COM] AppChromeAPI!CreateAppChrome(riid=0x" << std::hex << riid_va
            << ", out=0x" << out_va << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> 0x" << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    // Phase 5C.9: real combase CoInitializeSecurity fails with E_OUTOFMEMORY under emulation,
    // which StartMenu's FAIL_FAST path (entrypoint.cpp:0xf0) turns into __fastfail(7).
    hle.RegisterExportHook("combase.dll", "CoInitializeSecurity", [](ThunkCallContext& tc) {
        tc.SetReturnU32(0); // S_OK
    });

    // Phase 5C.18: real combase RoGetAgileReference initializes RPC/RPCSS (mapping rpcss.dll)
    // and fails with E_OUTOFMEMORY (0x8007000E), causing PhoneSharedModelInitialization
    // (sharedstartmodel.cpp:693 / StartMenu.dll+0x81b16) to __fastfail(7).
    hle.RegisterExportHook("combase.dll", "RoGetAgileReference", [this](ThunkCallContext& tc) {
        const uint32_t options = tc.ReadArgU32(0);
        const GuestAddr riid_va = tc.ReadArgU32(1);
        const GuestAddr p_unk = tc.ReadArgU32(2);
        const GuestAddr pp_agile = tc.ReadArgU32(3);
        const GuestAddr orig_lr = tc.Cpu().Lr();

        if (pp_agile == 0) {
            tc.SetReturnU32(E_POINTER);
            return;
        }
        if (p_unk == 0) {
            tc.Arena().WriteValue(pp_agile, static_cast<uint32_t>(0));
            tc.SetReturnU32(E_INVALIDARG);
            return;
        }

        const GuestAddr fake = MakeFakeComObject("IAgileReference", 4);
        tc.Arena().WriteValue(fake + 4u, p_unk);
        uint32_t owner_tid = 0;
        if (tc.Cpu().tpidrurw != 0) {
            tc.Arena().ReadValue(tc.Cpu().tpidrurw + 0x24u, owner_tid);
        }
        tc.Arena().WriteValue(fake + 8u, owner_tid);
        tc.Arena().WriteValue(pp_agile, fake);

        std::ostringstream oss;
        oss << "[HLE-COM] RoGetAgileReference(opts=0x" << std::hex << options
            << ", riid=0x" << riid_va << ", pUnk=0x" << p_unk
            << ", lr=" << kernel_->SymbolizeAddress(orig_lr)
            << ") -> 0x" << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());

        // AddRef pUnk via guest trampoline before returning S_OK to orig_lr.
        tc.Cpu().r[0] = p_unk;
        tc.Cpu().r[1] = orig_lr;
        tc.Cpu().SetLr(kAgileAddRefVa | 1u);
    });

    // Phase 5C.13: StartMenu's PhoneSharedModelInitialization (sharedstartmodel.cpp:0x2b0 ->
    // tiledatalayerfactories.cpp:0x36) calls CoCreateInstance(CLSID_VEEventDispatcher,
    // CLSCTX_INPROC_SERVER, IID_IVEEventDispatcher). Because VEEventDispatcher.dll is registered
    // with ThreadingModel=Free, combase tries to spin up cross-apartment RPC/RPCSS and fails with
    // E_OUTOFMEMORY (0x8007000E), triggering __fastfail(7).
    hle.RegisterExportHook("combase.dll", "CoCreateInstance", [this](ThunkCallContext& tc) {
        const GuestAddr rclsid_va = tc.ReadArgU32(0);
        const uint32_t dw_cls_ctx = tc.ReadArgU32(2);
        const GuestAddr riid_va = tc.ReadArgU32(3);
        const GuestAddr ppv_va = tc.ReadArgU32(4);

        uint8_t clsid[16]{};
        if (rclsid_va != 0) {
            tc.Arena().Read(rclsid_va, clsid, sizeof(clsid));
        }
        // {A6358B41-04B3-477F-B8E5-7EDB1A5D7ACD} = Visual Element Event Dispatcher
        static constexpr uint8_t kClsidVeEventDispatcher[16] = {
            0x41, 0x8B, 0x35, 0xA6, 0xB3, 0x04, 0x7F, 0x47,
            0xB8, 0xE5, 0x7E, 0xDB, 0x1A, 0x5D, 0x7A, 0xCD,
        };
        // Phase 5C.16: tiledatamodelsvc (AppId {65E2E13A-7110-4912-9F03-9A42E253D8F6})
        // {4661626C-9F41-40A9-B3F5-5580E80CB347} (StartMenu.dll+0x764b6, IID {93AF7F9C-2F24-4377-BE59-A3A109D0AC64})
        static constexpr uint8_t kClsidTileDataModelSvc4661[16] = {
            0x6C, 0x62, 0x61, 0x46, 0x41, 0x9F, 0xA9, 0x40,
            0xB3, 0xF5, 0x55, 0x80, 0xE8, 0x0C, 0xB3, 0x47,
        };
        // {4B6C85F1-A6D9-433A-9789-89EA153626ED} (StartMenu.dll+0x763a2, +0x850f6)
        static constexpr uint8_t kClsidTileDataModelSvc4B6C[16] = {
            0xF1, 0x85, 0x6C, 0x4B, 0xD9, 0xA6, 0x3A, 0x43,
            0x97, 0x89, 0x89, 0xEA, 0x15, 0x36, 0x26, 0xED,
        };
        // {2D3468C1-36A7-43B6-AC24-D3F02FD9607A} = CLSID_EnumerableObjectCollection (windows.storage.dll,
        // registered ThreadingModel=Apartment; fails cross-apartment marshaling on MTA workers without RPCSS)
        static constexpr uint8_t kClsidEnumerableObjectCollection[16] = {
            0xC1, 0x68, 0x34, 0x2D, 0xA7, 0x36, 0xB6, 0x43,
            0xAC, 0x24, 0xD3, 0xF0, 0x2F, 0xD9, 0x60, 0x7A,
        };
        auto format_guid = [](const uint8_t g[16]) {
            uint32_t d1 = 0;
            uint16_t d2 = 0, d3 = 0;
            std::memcpy(&d1, g + 0, 4);
            std::memcpy(&d2, g + 4, 2);
            std::memcpy(&d3, g + 6, 2);
            char buf[48];
            std::snprintf(buf, sizeof(buf),
                          "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                          d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
            return std::string(buf);
        };

        const char* fake_tag = nullptr;
        const char* clsid_name = nullptr;
        if (std::memcmp(clsid, kClsidVeEventDispatcher, sizeof(clsid)) == 0) {
            fake_tag = "IVEEventDispatcher";
            clsid_name = "CLSID_VEEventDispatcher";
        } else if (std::memcmp(clsid, kClsidTileDataModelSvc4661, sizeof(clsid)) == 0) {
            fake_tag = "TileDataModelSvc_4661";
            clsid_name = "CLSID_TileDataModelSvc_4661";
        } else if (std::memcmp(clsid, kClsidTileDataModelSvc4B6C, sizeof(clsid)) == 0) {
            fake_tag = "TileDataModelSvc_4B6C";
            clsid_name = "CLSID_TileDataModelSvc_4B6C";
        } else if (std::memcmp(clsid, kClsidEnumerableObjectCollection, sizeof(clsid)) == 0) {
            fake_tag = "IObjectCollection";
            clsid_name = "CLSID_EnumerableObjectCollection";
        }

        if (fake_tag != nullptr) {
            const GuestAddr fake = MakeFakeComObject(fake_tag, 32);
            if (ppv_va != 0) {
                tc.Arena().WriteValue(ppv_va, fake);
            }
            std::ostringstream oss;
            oss << "[HLE-COM] CoCreateInstance(" << clsid_name << ", ctx=0x" << std::hex
                << dw_cls_ctx << ", riid=0x" << riid_va
                << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
                << ") -> 0x" << fake << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }

        // Phase 5C.26: Any other CLSID with CLSCTX_INPROC_SERVER falls through
        // via orig_tramp to real combase.dll!CoCreateInstance.
        if ((dw_cls_ctx & 0x1u) != 0) {
            const GuestAddr orig_tramp =
                kernel_->HlePatcher().GetOriginalTrampoline("combase.dll", "CoCreateInstance");
            if (orig_tramp != 0) {
                std::ostringstream oss;
                oss << "[HLE-COM] CoCreateInstance(clsid=" << format_guid(clsid)
                    << ", ctx=0x" << std::hex << dw_cls_ctx
                    << ", riid=0x" << riid_va
                    << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
                    << ") -> fallthrough to real combase!CoCreateInstance (tramp=0x"
                    << orig_tramp << ")";
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
                tc.Cpu().r[15] = orig_tramp & ~1u;
                return;
            }
        }

        if (ppv_va != 0) {
            tc.Arena().WriteValue(ppv_va, static_cast<uint32_t>(0));
        }
        std::ostringstream oss;
        oss << "[HLE-COM] CoCreateInstance(clsid=" << format_guid(clsid)
            << ", ctx=0x" << std::hex << dw_cls_ctx
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> REGDB_E_CLASSNOTREG";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(0x80040154u); // REGDB_E_CLASSNOTREG
    });

    hle.RegisterExportHook("CoreMessaging.dll", "CoreUICreate", [this](ThunkCallContext& tc) {
        const uint32_t r0 = tc.ReadArgU32(0);
        const uint32_t r1 = tc.ReadArgU32(1);
        const uint32_t r2 = tc.ReadArgU32(2);
        const uint32_t r3 = tc.ReadArgU32(3);
        const uint64_t tid_key = CurrentCallerKey();
        GuestAddr fake = 0;
        bool reused = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = coreui_by_thread_.find(tid_key);
            if (it != coreui_by_thread_.end()) {
                fake = it->second;
                reused = true;
            }
        }
        if (fake == 0) {
            fake = MakeFakeComObject("ICoreUI", 48);
            std::lock_guard<std::mutex> lock(mutex_);
            coreui_by_thread_[tid_key] = fake;
        }
        if (r0 != 0) tc.Arena().WriteValue(r0, fake);
        std::ostringstream oss;
        oss << "[HLE] CoreMessaging.dll!CoreUICreate(out=0x" << std::hex << r0
            << ", a1=0x" << r1 << ", a2=0x" << r2 << ", a3=0x" << r3
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> fake=0x" << fake << (reused ? " (reused, S_OK)" : " (S_OK)");
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("CoreMessaging.dll", "CoreUICreateClientWindowIDManager", [this](ThunkCallContext& tc) {
        const uint32_t r0 = tc.ReadArgU32(0);
        const GuestAddr fake = MakeFakeComObject("IWindowIDMgr", 16);
        if (r0 != 0) tc.Arena().WriteValue(r0, fake);
        std::ostringstream oss;
        oss << "[HLE] CoreMessaging.dll!CoreUICreateClientWindowIDManager(out=0x"
            << std::hex << r0 << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> fake=0x" << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("CoreMessaging.dll", "CoreUICreateAnonymousStream", [this](ThunkCallContext& tc) {
        const uint32_t r0 = tc.ReadArgU32(0);
        const GuestAddr fake = MakeFakeComObject("CoreUIAnonymousStream", 16);
        if (r0 != 0) tc.Arena().WriteValue(r0, fake);
        std::ostringstream oss;
        oss << "[HLE] CoreMessaging.dll!CoreUICreateAnonymousStream(out=0x"
            << std::hex << r0 << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> fake=0x" << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    // Phase 5C.35: Avoid RPCShellChrome\Server RPC failures returning non-zero / S_OK
    // to StartMenu.dll!InKidZone / IsLockdownActive / InAppCorner (StartPage.uix Rule #10).
    for (const char* kz_fn : {"Shell_IsKidZoneActive", "Shell_IsKidZoneEnabled"}) {
        hle.RegisterExportHook("shellchromeapi.dll", kz_fn, [this, kz_fn](ThunkCallContext& tc) {
            const GuestAddr lr = tc.Cpu().Lr();
            const std::string lr_sym = kernel_->SymbolizeAddress(lr);
            // Phase 5C.36: Guard StartPage.uix (1380, 61) (StartPanoBackgroundPane rule at
            // StartMenu.dll+0x141f90+0x5753) against null PanoramaBackgroundModel.PageAnimationContext
            // when Panorama.uix (2324, 105) -> (363, 16) constructs StartPanoBackgroundPane during
            // <Panorama> construction before StartPage.uix <Rules> (Rule #17) run.
            if (lr_sym == "StartMenu.dll+0x50986") {
                const GuestAddr sm_base = (lr & ~1u) - 0x50986u;
                const GuestAddr uib_va = sm_base + 0x141f90u;
                const GuestAddr site_va = uib_va + 0x5753u;
                uint32_t uib_magic = 0;
                uint8_t sig[16] = {};
                static constexpr uint8_t kExpected[16] = {
                    0x08, 0x10, 0x00, 0x14, 0x0a, 0x01, 0x08, 0x02,
                    0x00, 0x14, 0xc0, 0x04, 0x10, 0xd2, 0x04, 0x29
                };
                const bool ok_magic = tc.Arena().ReadValue(uib_va, uib_magic) && uib_magic == 0x1a424955u;
                const bool ok_sig = ok_magic &&
                                    tc.Arena().Read(site_va, sig, sizeof(sig)) == STATUS_SUCCESS &&
                                    std::memcmp(sig, kExpected, sizeof(sig)) == 0;
                if (ok_sig) {
                    const uint8_t ret_op = 0x29u;
                    tc.Arena().WriteDirect(site_va, &ret_op, 1u);
                    std::ostringstream guard_oss;
                    guard_oss << "[HLE]   -> Guarded StartPage.uix (1380,61) at 0x"
                              << std::hex << site_va << " (0x08 -> 0x29 Return)";
                    Logger::Instance().Log(LogTag::THUNK, guard_oss.str());
                    std::fprintf(stderr, "  %s\n", guard_oss.str().c_str());
                }
            }
            std::ostringstream oss;
            oss << "[HLE] shellchromeapi.dll!" << kz_fn
                << "(lr=" << lr_sym << ") -> FALSE (0)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(0u);
        });
    }
    hle.RegisterExportHook("shellchromeapi.dll",
                           "?Shell_GetCurrentLockdownProfile@@YAJHPAU_GUID@@@Z",
                           [this](ThunkCallContext& tc) {
        std::ostringstream oss;
        oss << "[HLE] shellchromeapi.dll!Shell_GetCurrentLockdownProfile(a0=0x"
            << std::hex << tc.ReadArgU32(0) << ", out=0x" << tc.ReadArgU32(1)
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr()) << ") -> 0x80070002";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(0x80070002u); // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
    });

    for (const char* comp_fn : {"CoreUIClientCreate", "CoreUIFactoryCreate", "CoreUIServerCreate"}) {
        hle.RegisterExportHook("CoreUIComponents.dll", comp_fn, [this, comp_fn](ThunkCallContext& tc) {
            const uint32_t r0 = tc.ReadArgU32(0);
            const GuestAddr fake = MakeFakeComObject(comp_fn, 32);
            if (r0 != 0) tc.Arena().WriteValue(r0, fake);
            std::ostringstream oss;
            oss << "[HLE] CoreUIComponents.dll!" << comp_fn << "(out=0x"
                << std::hex << r0 << ", a1=0x" << tc.ReadArgU32(1)
                << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
                << ") -> fake=0x" << fake << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
        });
    }

    for (const char* dwm_fn : {
             "InitializeBridgedDWM",
             "RegisterToplevelVisual",
             "UnregisterToplevelVisual",
             "CreateRenderTargetForMonitor",
             "DestroyRenderTargetForMonitor",
             "UpdateMonitorHandle",
             "InitializeMinDWMEx",
             "UninitializeMinDWM",
             "UpdateVisualInputRoute",
         }) {
        hle.RegisterExportHook("dwmmobile.dll", dwm_fn, [this, dwm_fn](ThunkCallContext& tc) {
            dwm_calls_.fetch_add(1, std::memory_order_release);
            std::ostringstream oss;
            oss << "[HLE-GFX] dwmmobile.dll!" << dwm_fn << "("
                << "a0=0x" << std::hex << tc.ReadArgU32(0)
                << ", a1=0x" << tc.ReadArgU32(1)
                << ", a2=0x" << tc.ReadArgU32(2)
                << ", a3=0x" << tc.ReadArgU32(3)
                << ", a4=0x" << tc.ReadArgU32(4)
                << ", a5=0x" << tc.ReadArgU32(5)
                << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
        });
    }

    return true;
}

} // namespace ffubox::nt32
