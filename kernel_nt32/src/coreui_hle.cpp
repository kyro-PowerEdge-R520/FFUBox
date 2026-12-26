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
constexpr uint32_t  kComObjPoolEndOff  = 0x00040000u; // 0x7FB21000..0x7FB5FFFF
constexpr GuestAddr kMsgBufPoolBase    = kFakeComPoolBase + kComObjPoolEndOff;
constexpr uint32_t  kMsgBufPoolSize    = kFakeComPoolSize - kComObjPoolEndOff; // 384 KB ring (0x7FB60000..0x7FBBFFFF)

constexpr uint32_t S_OK                 = 0x00000000u;
constexpr uint32_t E_NOINTERFACE        = 0x80004002u;
constexpr uint32_t E_ABORT              = 0x80004004u;
constexpr uint32_t DXGI_ERROR_NOT_FOUND = 0x887A0002u;
constexpr uint32_t D3D_FL_11_0          = 0x0000B000u;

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
    s.dxgi_calls = dxgi_calls_.load(std::memory_order_acquire);
    s.d3d11_calls = d3d11_calls_.load(std::memory_order_acquire);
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
            if (disp <= 120 || (disp % 10000) == 0) {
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
            if (tick_num <= 5) {
                std::ostringstream oss;
                oss << "[HLE-DISPATCH] Tick #" << std::dec << tick_num
                    << " coreui=0x" << std::hex << coreui_va
                    << " fn=" << kernel_->SymbolizeAddress(tick_fn)
                    << " ctx=0x" << tick_ctx
                    << " deadline=0x" << tick_deadline_va;
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.Cpu().r[0] = tick_fn | 1u;
            tc.Cpu().r[1] = tick_ctx;
            tc.Cpu().r[2] = 1u;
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
        if (std::strcmp(tag, "ID3D11DeviceContext") == 0 && slot == 14) {
        // ID3D11DeviceContext::Map(this, pResource, Subresource, MapType, MapFlags, pMappedResource)
        const GuestAddr p_mapped = tc.ReadArgU32(5);
        if (p_mapped != 0) {
            const GuestAddr data_va = AllocMsgBuffer(0x4000u);
            const uint32_t mapped[3] = {data_va, 0x1000u, 0x4000u};
            tc.Arena().WriteDirect(p_mapped, mapped, sizeof(mapped));
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "ID3D11Device") == 0) {
            // Return an IDXGIDevice-capable fake object (supports slot 6 = GetParent)
            // or self for other interfaces (e.g. ID3D11Device1).
            const GuestAddr ret_obj = MakeFakeComObject("IDXGIDevice", 32);
            if (a2 != 0) tc.Arena().WriteValue(a2, ret_obj);
            std::ostringstream oss;
            oss << "[HLE-GFX] ID3D11Device::QueryInterface(riid=0x" << std::hex << a1
                << ", ppv=0x" << a2 << ", lr=" << kernel_->SymbolizeAddress(lr)
                << ") -> fake=0x" << ret_obj << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (std::strcmp(tag, "ID3D11DeviceContext") == 0 ||
            std::strcmp(tag, "ID3D11Texture2D") == 0 ||
            std::strcmp(tag, "ID3D11Resource") == 0 ||
            std::strcmp(tag, "IDXGIDevice") == 0 ||
            std::strcmp(tag, "IDXGIAdapter1") == 0 ||
            std::strcmp(tag, "IDXGIOutput") == 0 ||
            std::strncmp(tag, "IDXGISwapChain", 14) == 0 ||
            std::strncmp(tag, "IDXGIFactory", 12) == 0) {
            if (a2 != 0) tc.Arena().WriteValue(a2, this_va);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (std::strcmp(tag, "CoreUIConnection") == 0 ||
            std::strcmp(tag, "CoreUIClientWindow") == 0 ||
            std::strcmp(tag, "CoreUIHelper") == 0) {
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

    if (is_coreui) {
        if (slot == 3) {
            // ICoreUI::vtable[3](this, &out_helper_obj)
            const GuestAddr fake = MakeFakeComObject("CoreUIHelper", 32);
            if (a1 != 0) tc.Arena().WriteValue(a1, fake);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 5) {
            // ICoreUI::vtable[5](this, &out_endpoint_id)
            uint32_t id = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                id = next_id_++;
            }
            if (a1 != 0) tc.Arena().WriteValue(a1, id);
            std::fprintf(stderr, "    -> vtable[5] out_id=0x%x\n", id);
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
            // Returns a COM timer/registration object (UIXn.dll+0x1c506 calls out_obj->vtable[6]).
            const GuestAddr fake_timer = MakeFakeComObject("ICoreUITimer", 16);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                timers_[fake_timer] = RegisteredTimer{this_va, a1, a2};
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
            QueuedTask task4;
            task4.target_coreui = owner_coreui;
            task4.target_handler_id = 0;
            task4.callback_fn = cb_fn4 & ~1u;
            task4.callback_ctx = a1;
            task4.buf_va = 1u; // event_type = 1 (unsuspend -> calls vtable[8])
            task4.msg_size = 0;
            EnqueueTask(task4);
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
        if (slot == 10) {
            // GetHwnd(this, &out_hwnd)
            if (a1 != 0) tc.Arena().WriteValue(a1, 0x00010001u);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 11) {
            // GetSize(this, &out_size) -> {width=1440, height=2560}
            if (a1 != 0) {
                tc.Arena().WriteValue(a1 + 0, 1440u);
                tc.Arena().WriteValue(a1 + 4, 2560u);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 12) {
            // GetVisible(this, &out_visible)
            if (a1 != 0) {
                const uint8_t vis = 1;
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

    if (std::strcmp(tag, "CoreUIClientCreate") == 0 && slot == 12) {
        // CoreUIClientCreate::vtable[12](this, a1, a2, &out_obj) (UIXMobile.dll+0x16532)
        const GuestAddr fake = MakeFakeComObject("CoreUIHelper", 32);
        if (a3 != 0) tc.Arena().WriteValue(a3, fake);
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIClientCreate::vtable[12] created fake=0x"
            << std::hex << fake << " -> *0x" << a3 << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "CoreUIClientCreate") == 0 && slot == 9) {
        // CoreUIClientCreate::vtable[9](this, a1, &out_obj) (UIXMobile.dll+0x1e3a8)
        const GuestAddr fake = MakeFakeComObject("CoreUIConnection", 64);
        if (a2 != 0) tc.Arena().WriteValue(a2, fake);
        std::ostringstream oss;
        oss << "[HLE-COM]   -> CoreUIClientCreate::vtable[9] created fake=0x"
            << std::hex << fake << " -> *0x" << a2 << " (S_OK)";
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
    if (is_timer && slot == 6) {
        // ICoreUITimer::vtable[6](this, bool enable)
        if (a1 != 0) {
            RegisteredTimer t{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = timers_.find(this_va);
                if (it != timers_.end()) {
                    t = it->second;
                    found = true;
                }
            }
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

    if (std::strcmp(tag, "ID3D11DeviceContext") == 0 && slot == 14) {
        // ID3D11DeviceContext::Map(this, pResource, Subresource, MapType, MapFlags, pMappedResource)
        const GuestAddr p_mapped = tc.ReadArgU32(5);
        if (p_mapped != 0) {
            const GuestAddr data_va = AllocMsgBuffer(0x4000u);
            const uint32_t mapped[3] = {data_va, 0x1000u, 0x4000u};
            tc.Arena().WriteDirect(p_mapped, mapped, sizeof(mapped));
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "ID3D11Device") == 0) {
        if (slot >= 3 && slot <= 10) {
            // CreateBuffer/Texture1D/2D/3D/SRV/UAV/RTV/DSV(..., ppOut at arg3)
            const GuestAddr fake_res = MakeFakeComObject("ID3D11Resource", 32);
            if (a3 != 0) tc.Arena().WriteValue(a3, fake_res);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 11) {
            // CreateInputLayout(descs, num, bytecode, len, ppInputLayout at arg5)
            const GuestAddr pp_out = tc.ReadArgU32(5);
            const GuestAddr fake_res = MakeFakeComObject("ID3D11Resource", 16);
            if (pp_out != 0) tc.Arena().WriteValue(pp_out, fake_res);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 12 || slot == 13 || slot == 15 || slot == 16 || slot == 17) {
            // CreateVertex/Geometry/Pixel/Hull/DomainShader(bytecode, len, linkage, ppShader at arg4)
            const GuestAddr pp_out = tc.ReadArgU32(4);
            const GuestAddr fake_res = MakeFakeComObject("ID3D11Resource", 16);
            if (pp_out != 0) tc.Arena().WriteValue(pp_out, fake_res);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot >= 18 && slot <= 22) {
            // CreateBlend/DepthStencil/Rasterizer/SamplerState/Query(pDesc, ppOut at arg2)
            const GuestAddr fake_res = MakeFakeComObject("ID3D11Resource", 16);
            if (a2 != 0) tc.Arena().WriteValue(a2, fake_res);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 29) {
            // CheckFormatSupport(this, Format, pFormatSupport)
            if (a2 != 0) tc.Arena().WriteValue(a2, 0x00000020u);
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 38) {
            // GetFeatureLevel(this)
            tc.SetReturnU32(D3D_FL_11_0);
            return;
        }
        if (slot == 40) {
            // GetImmediateContext(this, ppImmediateContext)
            const GuestAddr ctx = MakeFakeComObject("ID3D11DeviceContext", 144);
            if (a1 != 0) tc.Arena().WriteValue(a1, ctx);
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "IDXGIDevice") == 0 && slot == 6) {
        // GetParent(this, riid, ppParent) -> IDXGIAdapter1
        const GuestAddr fake_adapter = MakeFakeComObject("IDXGIAdapter1", 16);
        if (a2 != 0) tc.Arena().WriteValue(a2, fake_adapter);
        std::ostringstream oss;
        oss << "[HLE-GFX] IDXGIDevice::GetParent(riid=0x" << std::hex << a1
            << ", ppParent=0x" << a2 << ", lr=" << kernel_->SymbolizeAddress(lr)
            << ") -> IDXGIAdapter1=0x" << fake_adapter << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "IDXGIAdapter1") == 0 && slot == 6) {
        // GetParent(this, riid, ppParent) -> IDXGIFactory2
        const GuestAddr fake_fac = MakeFakeComObject("IDXGIFactory2", 28);
        if (a2 != 0) tc.Arena().WriteValue(a2, fake_fac);
        std::ostringstream oss;
        oss << "[HLE-GFX] IDXGIAdapter1::GetParent(riid=0x" << std::hex << a1
            << ", ppParent=0x" << a2 << ", lr=" << kernel_->SymbolizeAddress(lr)
            << ") -> IDXGIFactory2=0x" << fake_fac << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "IDXGIAdapter1") == 0 && slot == 7) {
        // IDXGIAdapter::EnumOutputs(this, Output, ppOutput)
        if (a1 == 0) {
            const GuestAddr fake_out = MakeFakeComObject("IDXGIOutput", 24);
            if (a2 != 0) tc.Arena().WriteValue(a2, fake_out);
            std::ostringstream oss;
            oss << "[HLE-GFX] IDXGIAdapter1::EnumOutputs(idx=0, ppOutput=0x" << std::hex << a2
                << ", lr=" << kernel_->SymbolizeAddress(lr)
                << ") -> fake=0x" << fake_out << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
        } else {
            tc.SetReturnU32(DXGI_ERROR_NOT_FOUND);
        }
        return;
    }

    if (std::strcmp(tag, "IDXGIOutput") == 0 && slot == 8) {
        // IDXGIOutput::GetDisplayModeList(this, EnumFormat, Flags, pNumModes, pDesc)
        const GuestAddr p_num_modes = a3;
        const GuestAddr p_desc = tc.ReadArgU32(4);
        if (p_num_modes != 0) tc.Arena().WriteValue(p_num_modes, 1u);
        if (p_desc != 0) {
            // DXGI_MODE_DESC (28 bytes)
            const uint32_t mode[7] = {
                1440u, // Width
                2560u, // Height
                60u,   // RefreshRate.Numerator
                1u,    // RefreshRate.Denominator
                a1,    // Format
                0u,    // ScanlineOrdering
                0u,    // Scaling
            };
            tc.Arena().WriteDirect(p_desc, mode, sizeof(mode));
        }
        std::ostringstream oss;
        oss << "[HLE-GFX] IDXGIOutput::GetDisplayModeList(fmt=" << std::dec << a1
            << ", flags=0x" << std::hex << a2
            << ", pNumModes=0x" << p_num_modes
            << ", pDesc=0x" << p_desc
            << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> 1 mode (1440x2560@60, S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strncmp(tag, "IDXGISwapChain", 14) == 0) {
        if (slot == 8 || slot == 22) {
            // Present / Present1
            if (count <= 5) {
                std::ostringstream oss;
                oss << "[HLE-GFX] " << tag << "::Present" << (slot == 22 ? "1" : "")
                    << "(syncInterval=" << std::dec << a1
                    << ", flags=0x" << std::hex << a2
                    << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> S_OK";
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 9) {
            // GetBuffer(this, Buffer, riid, ppSurface)
            const GuestAddr fake_tex = MakeFakeComObject("ID3D11Texture2D", 48);
            if (a3 != 0) tc.Arena().WriteValue(a3, fake_tex);
            if (count <= 5) {
                std::ostringstream oss;
                oss << "[HLE-GFX] " << tag << "::GetBuffer(idx=" << std::dec << a1
                    << ", riid=0x" << std::hex << a2 << ", ppSurf=0x" << a3
                    << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> ID3D11Texture2D=0x"
                    << fake_tex << " (S_OK)";
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 33) {
            // IDXGISwapChain2::GetFrameLatencyWaitableObject(this) -> real signaled Event handle
            uint32_t h = kernel_->CreateSyntheticEvent(/*manual_reset=*/true, /*initial_state=*/true);
            std::ostringstream oss;
            oss << "[HLE-GFX] " << tag << "::GetFrameLatencyWaitableObject(this=0x"
                << std::hex << this_va << ", lr=" << kernel_->SymbolizeAddress(lr)
                << ") -> handle=0x" << h;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(h);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    const bool is_dxgi_factory = (std::strncmp(tag, "IDXGIFactory", 12) == 0);
    if (is_dxgi_factory) {
        if (slot == 7 || slot == 12) {
            // EnumAdapters / EnumAdapters1(this, index, ppAdapter)
            if (a1 == 0) {
                const GuestAddr fake_adapter = MakeFakeComObject("IDXGIAdapter1", 16);
                if (a2 != 0) tc.Arena().WriteValue(a2, fake_adapter);
                std::ostringstream oss;
                oss << "[HLE-GFX] " << tag << "::EnumAdapters" << (slot == 12 ? "1" : "")
                    << "(idx=0, ppAdapter=0x" << std::hex << a2
                    << ", lr=" << kernel_->SymbolizeAddress(lr)
                    << ") -> fake=0x" << fake_adapter << " (S_OK)";
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
                tc.SetReturnU32(S_OK);
            } else {
                tc.SetReturnU32(DXGI_ERROR_NOT_FOUND);
            }
            return;
        }
        auto log_desc1 = [&](GuestAddr desc_ptr, std::ostringstream& oss) {
            if (desc_ptr == 0) return;
            uint32_t w = 0, h = 0, fmt = 0, stereo = 0, sc_cnt = 0, sc_qual = 0;
            uint32_t usage = 0, buf_cnt = 0, scaling = 0, swap_eff = 0, alpha = 0, flags = 0;
            tc.Arena().ReadValue(desc_ptr + 0x00, w);
            tc.Arena().ReadValue(desc_ptr + 0x04, h);
            tc.Arena().ReadValue(desc_ptr + 0x08, fmt);
            tc.Arena().ReadValue(desc_ptr + 0x0C, stereo);
            tc.Arena().ReadValue(desc_ptr + 0x10, sc_cnt);
            tc.Arena().ReadValue(desc_ptr + 0x14, sc_qual);
            tc.Arena().ReadValue(desc_ptr + 0x18, usage);
            tc.Arena().ReadValue(desc_ptr + 0x1C, buf_cnt);
            tc.Arena().ReadValue(desc_ptr + 0x20, scaling);
            tc.Arena().ReadValue(desc_ptr + 0x24, swap_eff);
            tc.Arena().ReadValue(desc_ptr + 0x28, alpha);
            tc.Arena().ReadValue(desc_ptr + 0x2C, flags);
            oss << " desc1={w=" << std::dec << w << ", h=" << h
                << ", fmt=" << fmt << ", stereo=" << stereo
                << ", sample=" << sc_cnt << "x" << sc_qual
                << ", usage=0x" << std::hex << usage
                << ", bufCnt=" << std::dec << buf_cnt
                << ", scaling=" << scaling
                << ", swapEffect=" << swap_eff
                << ", alpha=" << alpha
                << ", flags=0x" << std::hex << flags << "}";
        };
        if (slot == 10) {
            // CreateSwapChain(this, pDevice, pDesc, ppSwapChain)
            dxgi_calls_.fetch_add(1, std::memory_order_release);
            const GuestAddr fake_sc = MakeFakeComObject("IDXGISwapChain", 48);
            if (a3 != 0) tc.Arena().WriteValue(a3, fake_sc);
            std::ostringstream oss;
            oss << "[HLE-GFX] " << tag << "::CreateSwapChain(dev=0x" << std::hex << a1
                << ", pDesc=0x" << a2 << ", ppSC=0x" << a3;
            if (a2 != 0) {
                uint32_t w = 0, h = 0, fmt = 0, buf_cnt = 0, hwnd = 0, windowed = 0, swap_eff = 0, flags = 0;
                tc.Arena().ReadValue(a2 + 0x00, w);
                tc.Arena().ReadValue(a2 + 0x04, h);
                tc.Arena().ReadValue(a2 + 0x10, fmt);
                tc.Arena().ReadValue(a2 + 0x28, buf_cnt);
                tc.Arena().ReadValue(a2 + 0x2C, hwnd);
                tc.Arena().ReadValue(a2 + 0x30, windowed);
                tc.Arena().ReadValue(a2 + 0x34, swap_eff);
                tc.Arena().ReadValue(a2 + 0x38, flags);
                oss << " desc={w=" << std::dec << w << ", h=" << h
                    << ", fmt=" << fmt << ", bufCnt=" << buf_cnt
                    << ", hwnd=0x" << std::hex << hwnd
                    << ", windowed=" << std::dec << windowed
                    << ", swapEffect=" << swap_eff
                    << ", flags=0x" << std::hex << flags << "}";
            }
            oss << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> fake=0x" << fake_sc << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 15) {
            // CreateSwapChainForHwnd(this, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain)
            dxgi_calls_.fetch_add(1, std::memory_order_release);
            const GuestAddr pp_sc = tc.ReadArgU32(6);
            const GuestAddr fake_sc = MakeFakeComObject("IDXGISwapChain1", 32);
            if (pp_sc != 0) tc.Arena().WriteValue(pp_sc, fake_sc);
            std::ostringstream oss;
            oss << "[HLE-GFX] " << tag << "::CreateSwapChainForHwnd(dev=0x" << std::hex << a1
                << ", hwnd=0x" << a2 << ", pDesc=0x" << a3;
            log_desc1(a3, oss);
            oss << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> fake=0x" << fake_sc << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 16) {
            // CreateSwapChainForCoreWindow(this, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain)
            dxgi_calls_.fetch_add(1, std::memory_order_release);
            const GuestAddr pp_sc = tc.ReadArgU32(5);
            const GuestAddr fake_sc = MakeFakeComObject("IDXGISwapChain1", 32);
            if (pp_sc != 0) tc.Arena().WriteValue(pp_sc, fake_sc);
            std::ostringstream oss;
            oss << "[HLE-GFX] " << tag << "::CreateSwapChainForCoreWindow(dev=0x" << std::hex << a1
                << ", pWindow=0x" << a2 << ", pDesc=0x" << a3;
            log_desc1(a3, oss);
            oss << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> fake=0x" << fake_sc << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 24) {
            // CreateSwapChainForComposition(this, pDevice, pDesc, pRestrictToOutput, ppSwapChain)
            dxgi_calls_.fetch_add(1, std::memory_order_release);
            const GuestAddr pp_sc = tc.ReadArgU32(4);
            const GuestAddr fake_sc = MakeFakeComObject("IDXGISwapChain1", 32);
            if (pp_sc != 0) tc.Arena().WriteValue(pp_sc, fake_sc);
            std::ostringstream oss;
            oss << "[HLE-GFX] " << tag << "::CreateSwapChainForComposition(dev=0x" << std::hex << a1
                << ", pDesc=0x" << a2;
            log_desc1(a2, oss);
            oss << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> fake=0x" << fake_sc << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
    }

    tc.SetReturnU32(S_OK);
}

GuestAddr CoreUiHle::MakeFakeComObject(const char* tag, uint32_t num_slots) {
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

    thunks.EnableDll("hle_com.dll");
    const uint32_t pop_thunk_id = thunks.RegisterThunkAndGetId(
        "hle_com.dll", "ICoreUI_PopDispatchTask",
        [this](ThunkCallContext& tc) { HandlePopDispatchTask(tc); });

    if (!EmitDispatchLoopStub(kDispatchLoopVa, pop_thunk_id)) {
        Logger::Instance().Log(LogTag::THUNK, "CoreUiHle: failed to emit dispatch loop stub");
        return false;
    }
    dispatch_loop_va_ = kDispatchLoopVa;
    if (auto* cpu = kernel.Cpu()) {
        cpu->InvalidateCache(dispatch_loop_va_, 32);
    }

    auto& hle = kernel.HlePatcher();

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

    hle.RegisterExportHook("dxgi.dll", "CreateDXGIFactory", [this](ThunkCallContext& tc) {
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        const GuestAddr riid_ptr = tc.ReadArgU32(0);
        const GuestAddr pp_factory = tc.ReadArgU32(1);
        const GuestAddr fake = MakeFakeComObject("IDXGIFactory", 20);
        if (pp_factory != 0) tc.Arena().WriteValue(pp_factory, fake);
        std::ostringstream oss;
        oss << "[HLE-GFX] dxgi.dll!CreateDXGIFactory(riid=0x" << std::hex << riid_ptr
            << ", ppFactory=0x" << pp_factory
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> fake=0x" << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("dxgi.dll", "CreateDXGIFactory1", [this](ThunkCallContext& tc) {
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        const GuestAddr riid_ptr = tc.ReadArgU32(0);
        const GuestAddr pp_factory = tc.ReadArgU32(1);
        const GuestAddr fake = MakeFakeComObject("IDXGIFactory1", 20);
        if (pp_factory != 0) tc.Arena().WriteValue(pp_factory, fake);
        std::ostringstream oss;
        oss << "[HLE-GFX] dxgi.dll!CreateDXGIFactory1(riid=0x" << std::hex << riid_ptr
            << ", ppFactory=0x" << pp_factory
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> fake=0x" << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("dxgi.dll", "CreateDXGIFactory2", [this](ThunkCallContext& tc) {
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        const uint32_t flags = tc.ReadArgU32(0);
        const GuestAddr riid_ptr = tc.ReadArgU32(1);
        const GuestAddr pp_factory = tc.ReadArgU32(2);
        const GuestAddr fake = MakeFakeComObject("IDXGIFactory2", 28);
        if (pp_factory != 0) tc.Arena().WriteValue(pp_factory, fake);
        std::ostringstream oss;
        oss << "[HLE-GFX] dxgi.dll!CreateDXGIFactory2(flags=0x" << std::hex << flags
            << ", riid=0x" << riid_ptr
            << ", ppFactory=0x" << pp_factory
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> fake=0x" << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("d3d11.dll", "D3D11CoreCreateDevice", [this](ThunkCallContext& tc) {
        d3d11_calls_.fetch_add(1, std::memory_order_release);
        std::ostringstream oss;
        oss << "[HLE-GFX] d3d11.dll!D3D11CoreCreateDevice(";
        for (uint32_t i = 0; i < 10; ++i) {
            if (i) oss << ", ";
            oss << "a" << std::dec << i << "=0x" << std::hex << tc.ReadArgU32(i);
        }
        oss << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("d3d11.dll", "D3D11CreateDevice", [this](ThunkCallContext& tc) {
        d3d11_calls_.fetch_add(1, std::memory_order_release);
        const uint32_t adapter = tc.ReadArgU32(0);
        const uint32_t driver_type = tc.ReadArgU32(1);
        const uint32_t software = tc.ReadArgU32(2);
        const uint32_t flags = tc.ReadArgU32(3);
        const uint32_t fl_ptr = tc.ReadArgU32(4);
        const uint32_t fl_count = tc.ReadArgU32(5);
        const uint32_t sdk_ver = tc.ReadArgU32(6);
        const uint32_t pp_dev = tc.ReadArgU32(7);
        const uint32_t p_fl = tc.ReadArgU32(8);
        const uint32_t pp_ctx = tc.ReadArgU32(9);
        std::ostringstream oss;
        oss << "[HLE-GFX] d3d11.dll!D3D11CreateDevice(adapter=0x" << std::hex << adapter
            << ", driverType=" << std::dec << driver_type
            << ", sw=0x" << std::hex << software
            << ", flags=0x" << flags
            << ", sdkVer=" << std::dec << sdk_ver
            << ", flCount=" << fl_count;
        if (fl_ptr != 0 && fl_count > 0 && fl_count <= 16) {
            oss << " levels=[";
            for (uint32_t i = 0; i < fl_count; ++i) {
                uint32_t fl = 0;
                tc.Arena().ReadValue(fl_ptr + i * 4u, fl);
                if (i) oss << ",";
                oss << "0x" << std::hex << fl;
            }
            oss << "]";
        }
        const GuestAddr fake_dev = MakeFakeComObject("ID3D11Device", 48);
        const GuestAddr fake_ctx = MakeFakeComObject("ID3D11DeviceContext", 144);
        if (pp_dev != 0) tc.Arena().WriteValue(pp_dev, fake_dev);
        if (pp_ctx != 0) tc.Arena().WriteValue(pp_ctx, fake_ctx);
        if (p_fl != 0) tc.Arena().WriteValue(p_fl, D3D_FL_11_0);
        oss << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("d3d11.dll", "D3D11CreateDeviceAndSwapChain", [this](ThunkCallContext& tc) {
        d3d11_calls_.fetch_add(1, std::memory_order_release);
        const uint32_t adapter = tc.ReadArgU32(0);
        const uint32_t driver_type = tc.ReadArgU32(1);
        const uint32_t software = tc.ReadArgU32(2);
        const uint32_t flags = tc.ReadArgU32(3);
        const uint32_t fl_ptr = tc.ReadArgU32(4);
        const uint32_t fl_count = tc.ReadArgU32(5);
        const uint32_t sdk_ver = tc.ReadArgU32(6);
        const uint32_t sc_desc_ptr = tc.ReadArgU32(7);
        const uint32_t pp_sc = tc.ReadArgU32(8);
        const uint32_t pp_dev = tc.ReadArgU32(9);
        const uint32_t p_fl = tc.ReadArgU32(10);
        const uint32_t pp_ctx = tc.ReadArgU32(11);
        std::ostringstream oss;
        oss << "[HLE-GFX] d3d11.dll!D3D11CreateDeviceAndSwapChain(adapter=0x" << std::hex << adapter
            << ", driverType=" << std::dec << driver_type
            << ", sw=0x" << std::hex << software
            << ", flags=0x" << flags
            << ", sdkVer=" << std::dec << sdk_ver
            << ", flCount=" << fl_count;
        if (fl_ptr != 0 && fl_count > 0 && fl_count <= 16) {
            oss << " levels=[";
            for (uint32_t i = 0; i < fl_count; ++i) {
                uint32_t fl = 0;
                tc.Arena().ReadValue(fl_ptr + i * 4u, fl);
                if (i) oss << ",";
                oss << "0x" << std::hex << fl;
            }
            oss << "]";
        }
        if (sc_desc_ptr != 0) {
            uint32_t w = 0, h = 0, rr_num = 0, rr_den = 0, fmt = 0;
            uint32_t scanline = 0, scaling = 0, sc_cnt = 0, sc_qual = 0;
            uint32_t usage = 0, buf_cnt = 0, hwnd = 0, windowed = 0, swap_eff = 0, sc_flags = 0;
            tc.Arena().ReadValue(sc_desc_ptr + 0x00, w);
            tc.Arena().ReadValue(sc_desc_ptr + 0x04, h);
            tc.Arena().ReadValue(sc_desc_ptr + 0x08, rr_num);
            tc.Arena().ReadValue(sc_desc_ptr + 0x0C, rr_den);
            tc.Arena().ReadValue(sc_desc_ptr + 0x10, fmt);
            tc.Arena().ReadValue(sc_desc_ptr + 0x14, scanline);
            tc.Arena().ReadValue(sc_desc_ptr + 0x18, scaling);
            tc.Arena().ReadValue(sc_desc_ptr + 0x1C, sc_cnt);
            tc.Arena().ReadValue(sc_desc_ptr + 0x20, sc_qual);
            tc.Arena().ReadValue(sc_desc_ptr + 0x24, usage);
            tc.Arena().ReadValue(sc_desc_ptr + 0x28, buf_cnt);
            tc.Arena().ReadValue(sc_desc_ptr + 0x2C, hwnd);
            tc.Arena().ReadValue(sc_desc_ptr + 0x30, windowed);
            tc.Arena().ReadValue(sc_desc_ptr + 0x34, swap_eff);
            tc.Arena().ReadValue(sc_desc_ptr + 0x38, sc_flags);
            oss << " swapChain={w=" << std::dec << w << ", h=" << h
                << ", refresh=" << rr_num << "/" << rr_den
                << ", fmt=" << fmt
                << ", scanline=" << scanline << ", scaling=" << scaling
                << ", sample=" << sc_cnt << "x" << sc_qual
                << ", usage=0x" << std::hex << usage
                << ", bufCnt=" << std::dec << buf_cnt
                << ", hwnd=0x" << std::hex << hwnd
                << ", windowed=" << std::dec << windowed
                << ", swapEffect=" << swap_eff
                << ", scFlags=0x" << std::hex << sc_flags << "}";
        }
        const GuestAddr fake_sc = MakeFakeComObject("IDXGISwapChain", 48);
        const GuestAddr fake_dev = MakeFakeComObject("ID3D11Device", 48);
        const GuestAddr fake_ctx = MakeFakeComObject("ID3D11DeviceContext", 144);
        if (pp_sc != 0) tc.Arena().WriteValue(pp_sc, fake_sc);
        if (pp_dev != 0) tc.Arena().WriteValue(pp_dev, fake_dev);
        if (pp_ctx != 0) tc.Arena().WriteValue(pp_ctx, fake_ctx);
        if (p_fl != 0) tc.Arena().WriteValue(p_fl, D3D_FL_11_0);
        oss << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    return true;
}

} // namespace ffubox::nt32
