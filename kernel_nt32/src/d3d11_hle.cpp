#include "ffubox/nt32/d3d11_hle.h"
#include "ffubox/cpu_backend.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/nt_kernel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace ffubox::nt32 {

namespace {

// 2 MB window strictly between kThunkStubRegion (0x7F000000..0x7F800000)
// and kGdiSharedTableVa (0x7FA00000..0x7FB10000).
constexpr GuestAddr kD3D11ComPoolBase      = 0x7F800000u;
constexpr uint32_t  kD3D11ComPoolSize      = 0x00200000u; // 2 MB
constexpr uint32_t  kObjRegionStartOff     = 0x00010000u; // 0x7F810000..0x7F87FFFF (448 KB for COM objects, 16 B each)
constexpr uint32_t  kObjRegionEndOff       = 0x00080000u;
constexpr GuestAddr kStagingPoolBase       = kD3D11ComPoolBase + kObjRegionEndOff; // 0x7F880000..0x7F9FFFFF
constexpr uint32_t  kStagingPoolSize       = kD3D11ComPoolSize - kObjRegionEndOff; // 1.5 MB

constexpr uint32_t S_OK                    = 0x00000000u;
constexpr uint32_t E_FAIL                  = 0x80004005u;
constexpr uint32_t DXGI_ERROR_NOT_FOUND    = 0x887A0002u;
constexpr uint32_t D3D_FL_11_0             = 0x0000B000u;
constexpr uint32_t D3D11_MAP_WRITE_DISCARD = 4u;
constexpr int64_t  kRefreshPeriodTicks     = 166667LL; // ~60 Hz at 10 MHz QPC

constexpr uint32_t D3D11_FORMAT_SUPPORT_FULL = 0x0003FFFFu;

std::string ReadGuestCStr(const GuestArena& arena, GuestAddr va, size_t max_len = 64) {
    if (va == 0) return {};
    std::string out;
    out.reserve(32);
    for (size_t i = 0; i < max_len; ++i) {
        uint8_t c = 0;
        if (arena.Read(va + static_cast<uint32_t>(i), &c, 1) != STATUS_SUCCESS || c == 0) {
            break;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

uint8_t FloatToU8(float v) {
    if (std::isnan(v) || v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return static_cast<uint8_t>(std::lround(v * 255.0f));
}

std::string FormatGuid(const GuestArena& arena, GuestAddr riid_va) {
    if (riid_va == 0) return "<null>";
    uint8_t g[16]{};
    if (arena.Read(riid_va, g, sizeof(g)) != STATUS_SUCCESS) return "<unreadable>";
    uint32_t d1 = 0;
    uint16_t d2 = 0, d3 = 0;
    std::memcpy(&d1, g + 0, 4);
    std::memcpy(&d2, g + 4, 2);
    std::memcpy(&d3, g + 6, 2);
    char buf[64];
    std::snprintf(buf, sizeof(buf),
                  "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                  d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return std::string(buf);
}

bool IsDxgiDeviceGuid(const GuestArena& arena, GuestAddr riid_va) {
    if (riid_va == 0) return false;
    uint8_t g[16]{};
    if (arena.Read(riid_va, g, sizeof(g)) != STATUS_SUCCESS) return false;
    // IDXGIDevice:  {54EC77FA-1377-44E6-8C32-88FD5F44C84C}
    // IDXGIDevice1: {77DB970F-6276-48BA-BA28-070143B4392C}
    // IDXGIDevice2: {05008617-FBFD-4051-A790-144884B4F6A9}
    // IDXGIDevice3: {6007896C-3244-4AFD-BF18-A6D3BEDA5023}
    uint32_t d1 = 0;
    std::memcpy(&d1, g, 4);
    return d1 == 0x54EC77FAu || d1 == 0x77DB970Fu ||
           d1 == 0x05008617u || d1 == 0x6007896Cu;
}

bool IsMultithreadGuid(const GuestArena& arena, GuestAddr riid_va) {
    if (riid_va == 0) return false;
    uint32_t d1 = 0;
    if (!arena.ReadValue(riid_va, d1)) return false;
    // ID3D10Multithread: {9B7E4E00-342C-4106-A19F-4F2704F689F0}
    // W10M UIXRender QI GUID: {F898B024-B5C8-42CD-A14F-AC5ADBF4BE22} (ID3D11Multithread / internal)
    return d1 == 0x9B7E4E00u || d1 == 0xF898B024u;
}

} // namespace

D3D11Hle::~D3D11Hle() = default;

void D3D11Hle::SetPresentCallback(PresentCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    present_cb_ = std::move(cb);
}

uint64_t D3D11Hle::Fnv1a64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

uint32_t D3D11Hle::BytesPerPixel(uint32_t dxgi_format) {
    switch (dxgi_format) {
        case 2: case 3: case 4: return 16; // R32G32B32A32
        case 10: case 11: case 12: case 13: case 14: return 8; // R16G16B16A16
        case 16: case 17: case 18: return 8; // R32G32
        case 28: case 29: case 30: case 31: case 32: // R8G8B8A8
        case 87: case 88: case 91: case 93:          // B8G8R8A8 / B8G8R8X8
        case 24: case 41: case 42: case 43: case 45: // R10G10B10A2 / R32 / D32
            return 4;
        case 49: case 50: case 51: case 54: case 56: case 57: case 85: case 86: // R8G8 / R16 / B5G6R5
            return 2;
        case 61: case 62: case 63: case 64: case 65: // R8 / A8
            return 1;
        case 71: case 72: case 74: case 75: case 77: case 78: // BC1..BC3 (approx)
            return 1;
        default:
            return 4;
    }
}

void D3D11Hle::CountNonZero(const std::vector<uint8_t>& buf, bool& out_has_nonzero, uint32_t& out_nonzero_bytes) {
    uint32_t nz = 0;
    for (uint8_t b : buf) {
        if (b != 0) ++nz;
    }
    out_nonzero_bytes = nz;
    out_has_nonzero = (nz != 0);
}

GuestAddr D3D11Hle::GetOrCreateVtable(const char* tag, uint32_t num_slots) {
    const std::string key(tag);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = shared_vtbls_.find(key);
        if (it != shared_vtbls_.end()) {
            return it->second;
        }
    }

    const uint32_t byte_size = (num_slots * 4u + 15u) & ~15u;
    GuestAddr vtbl_va = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = shared_vtbls_.find(key);
        if (it != shared_vtbls_.end()) {
            return it->second;
        }
        if (next_vtbl_off_ + byte_size > kObjRegionStartOff) {
            Logger::Instance().Log(LogTag::THUNK, "D3D11Hle: vtable pool exhausted");
            return 0;
        }
        vtbl_va = kD3D11ComPoolBase + next_vtbl_off_;
        next_vtbl_off_ += byte_size;
        shared_vtbls_[key] = vtbl_va;
    }

    const char* stable_tag = key.c_str();
    {
        // Keep tag string alive via static storage map (avoid dangling c_str across rehash)
        static std::mutex s_tag_mtx;
        static std::unordered_map<std::string, std::string> s_tags;
        std::lock_guard<std::mutex> tlock(s_tag_mtx);
        auto [tit, _] = s_tags.emplace(key, key);
        stable_tag = tit->second.c_str();
    }

    for (uint32_t slot = 0; slot < num_slots; ++slot) {
        const std::string sym = key + "_slot" + std::to_string(slot);
        thunks_->RegisterThunkAndGetId(
            "hle_d3d11.dll", sym, [this, stable_tag, slot](ThunkCallContext& tc) {
                HandleSlot(stable_tag, slot, tc);
            });
        const GuestAddr stub = thunks_->GetOrCreateStub("hle_d3d11.dll", sym);
        arena_->WriteValue(vtbl_va + slot * 4u, stub);
    }
    return vtbl_va;
}

GuestAddr D3D11Hle::AllocComObject(const char* tag, uint32_t num_slots) {
    const GuestAddr vtbl_va = GetOrCreateVtable(tag, num_slots);
    if (vtbl_va == 0) return 0;

    GuestAddr obj_va = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (next_obj_off_ + 16u > kObjRegionEndOff) {
            Logger::Instance().Log(LogTag::THUNK, "D3D11Hle: COM object pool exhausted");
            return 0;
        }
        obj_va = kD3D11ComPoolBase + next_obj_off_;
        next_obj_off_ += 16u;
    }
    arena_->WriteValue(obj_va, vtbl_va);
    return obj_va;
}

GuestAddr D3D11Hle::AllocStaging(uint32_t byte_size, bool& out_arena_allocated) {
    const uint32_t aligned = std::max(16u, (byte_size + 15u) & ~15u);
    if (aligned > kStagingPoolSize / 2u) {
        GuestAddr base = 0;
        const uint32_t page_sz = (aligned + kGuestPageMask) & ~kGuestPageMask;
        if (arena_->Reserve(base, page_sz) == STATUS_SUCCESS &&
            arena_->Commit(base, page_sz, kPageRead | kPageWrite) == STATUS_SUCCESS) {
            out_arena_allocated = true;
            return base;
        }
        out_arena_allocated = false;
        return 0;
    }
    out_arena_allocated = false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (next_staging_off_ + aligned > kStagingPoolSize) {
        next_staging_off_ = 0;
    }
    const GuestAddr va = kStagingPoolBase + next_staging_off_;
    next_staging_off_ += aligned;
    return va;
}

void D3D11Hle::FreeStaging(GuestAddr va, uint32_t byte_size, bool arena_allocated) {
    if (!arena_allocated || va == 0) return;
    const uint32_t page_sz = (byte_size + kGuestPageMask) & ~kGuestPageMask;
    arena_->Release(va, page_sz);
}

GuestAddr D3D11Hle::EnsureDeviceObjects(uint32_t creation_flags, GuestAddr& out_ctx) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (primary_device_va_ != 0) {
        out_ctx = immediate_context_va_;
        return primary_device_va_;
    }
    creation_flags_ = creation_flags;
    // Unlock while allocating vtables/thunks to avoid recursive locking.
    mutex_.unlock();
    const GuestAddr dev = AllocComObject("ID3D11Device", 48);
    const GuestAddr ctx = AllocComObject("ID3D11DeviceContext", 144);
    mutex_.lock();
    primary_device_va_ = dev;
    immediate_context_va_ = ctx;
    out_ctx = ctx;
    return dev;
}

GuestAddr D3D11Hle::CreateSwapChainObject(GuestAddr device_va,
                                          uint32_t w, uint32_t h, uint32_t fmt,
                                          uint32_t buf_cnt, uint32_t hwnd,
                                          uint32_t swap_eff, uint32_t flags) {
    if (w == 0) w = 1440u;
    if (h == 0) h = 2560u;
    if (fmt == 0) fmt = 87u; // DXGI_FORMAT_B8G8R8A8_UNORM
    if (buf_cnt == 0) buf_cnt = 3u;

    const GuestAddr sc_va = AllocComObject("IDXGISwapChain", 48);
    const GuestAddr bb_va = AllocComObject("ID3D11Texture2D", 48);
    const uint32_t wait_event = kernel_->CreateSyntheticEvent(/*manual_reset=*/true, /*initial_state=*/true);

    Texture2DResource bb;
    bb.width = w;
    bb.height = h;
    bb.mip_levels = 1;
    bb.array_size = 1;
    bb.format = fmt;
    bb.sample_count = 1;
    bb.bind_flags = 0x20u | 0x08u; // RENDER_TARGET | SHADER_RESOURCE
    bb.is_backbuffer = true;
    const size_t pixel_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * BytesPerPixel(fmt);
    bb.pixels.assign(pixel_bytes, 0u);

    SwapChainState sc;
    sc.swapchain_va = sc_va;
    sc.device_va = device_va;
    sc.width = w;
    sc.height = h;
    sc.format = fmt;
    sc.buffer_count = buf_cnt;
    sc.swap_effect = swap_eff;
    sc.flags = flags;
    sc.hwnd = hwnd;
    sc.backbuffer_tex_va = bb_va;
    sc.waitable_event_handle = wait_event;
    sc.last_present_qpc = kernel_->QueryQpcTicks();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        textures_[bb_va] = std::move(bb);
        swapchains_[sc_va] = sc;
    }
    return sc_va;
}

D3D11Hle::Stats D3D11Hle::GetStats() const {
    Stats s;
    s.dxgi_calls = dxgi_calls_.load(std::memory_order_acquire);
    s.d3d11_calls = d3d11_calls_.load(std::memory_order_acquire);
    s.present_count = present_count_.load(std::memory_order_acquire);
    s.draw_calls = draw_calls_.load(std::memory_order_acquire);
    s.draw_indexed_calls = draw_indexed_calls_.load(std::memory_order_acquire);
    s.clear_rtv_calls = clear_rtv_calls_.load(std::memory_order_acquire);

    std::lock_guard<std::mutex> lock(mutex_);
    s.buffers_created = static_cast<uint32_t>(buffers_.size());
    s.textures_created = static_cast<uint32_t>(textures_.size());
    for (const auto& kv : views_) {
        if (kv.second.is_rtv) ++s.rtvs_created;
        if (kv.second.is_srv) ++s.srvs_created;
    }
    for (const auto& kv : shaders_) {
        if (kv.second.is_pixel) ++s.ps_created;
        else ++s.vs_created;
    }
    s.input_layouts_created = static_cast<uint32_t>(input_layouts_.size());
    s.blend_states_created = static_cast<uint32_t>(blend_states_.size());
    s.depth_stencil_states_created = static_cast<uint32_t>(depth_stencil_states_.size());
    s.rasterizer_states_created = static_cast<uint32_t>(rasterizer_states_.size());
    s.sampler_states_created = static_cast<uint32_t>(sampler_states_.size());
    s.queries_created = static_cast<uint32_t>(queries_.size());
    s.unique_shaders = unique_shader_records_;
    s.frames = completed_frames_;

    s.textures.reserve(textures_.size());
    for (const auto& kv : textures_) {
        const auto& t = kv.second;
        s.textures.push_back(TextureRecord{
            kv.first,
            t.width,
            t.height,
            t.mip_levels,
            t.format,
            t.bind_flags,
            t.is_backbuffer,
            t.has_nonzero_data,
            static_cast<uint32_t>(t.pixels.size()),
            t.nonzero_bytes,
        });
    }
    std::sort(s.textures.begin(), s.textures.end(),
              [](const TextureRecord& a, const TextureRecord& b) { return a.guest_va < b.guest_va; });
    return s;
}

void D3D11Hle::RasterizeDrawLocked(bool indexed, uint32_t count, uint32_t start, int32_t base_vertex) {
    if (count < 3) return;
    const GuestAddr rtv_va = pipeline_.rtvs[0];
    if (rtv_va == 0) return;
    auto vit = views_.find(rtv_va);
    if (vit == views_.end()) return;
    auto tit = textures_.find(vit->second.resource_va);
    if (tit == textures_.end()) return;
    Texture2DResource& rt = tit->second;
    if (rt.pixels.empty() || rt.width == 0 || rt.height == 0) return;
    const bool is_bgra = (rt.format == 87 || rt.format == 88 || rt.format == 91);
    const bool is_rgba = (rt.format == 28 || rt.format == 29);
    if (!is_bgra && !is_rgba) return;

    const GuestAddr vb_va = pipeline_.vbs[0];
    auto vbit = buffers_.find(vb_va);
    if (vbit == buffers_.end() || vbit->second.data.empty()) return;
    const auto& vb = vbit->second.data;
    const uint32_t stride = pipeline_.vb_strides[0] ? pipeline_.vb_strides[0] : 16u;
    const uint32_t vb_off = pipeline_.vb_offsets[0];

    const std::vector<uint8_t>* ib = nullptr;
    uint32_t ib_stride = 2;
    if (indexed) {
        auto ibit = buffers_.find(pipeline_.ib);
        if (ibit == buffers_.end() || ibit->second.data.empty()) return;
        ib = &ibit->second.data;
        ib_stride = (pipeline_.ib_format == 42) ? 4u : 2u;
    }

    uint32_t pos_off = 0, pos_fmt = 6;
    bool has_color = false;
    uint32_t col_off = 0, col_fmt = 0;
    bool has_uv = false;
    uint32_t uv_off = 0;
    auto ilit = input_layouts_.find(pipeline_.input_layout);
    if (ilit != input_layouts_.end()) {
        uint32_t running_off = 0;
        for (const auto& el : ilit->second.elements) {
            if (el.input_slot != 0) continue;
            const uint32_t off = (el.aligned_byte_offset == 0xFFFFFFFFu) ? running_off : el.aligned_byte_offset;
            if (el.semantic_name == "POSITION" || el.semantic_name == "SV_POSITION" || el.semantic_name == "SV_Position") {
                pos_off = off;
                pos_fmt = el.format;
            } else if (el.semantic_name == "COLOR" && !has_color) {
                has_color = true;
                col_off = off;
                col_fmt = el.format;
            } else if (el.semantic_name == "TEXCOORD" && !has_uv) {
                has_uv = true;
                uv_off = off;
            }
            uint32_t el_sz = 16;
            if (el.format == 2) el_sz = 16;
            else if (el.format == 6) el_sz = 12;
            else if (el.format == 16) el_sz = 8;
            else if (el.format == 28 || el.format == 87 || el.format == 41) el_sz = 4;
            running_off = off + el_sz;
        }
    }

    float vp_x = 0.0f, vp_y = 0.0f;
    float vp_w = static_cast<float>(rt.width);
    float vp_h = static_cast<float>(rt.height);
    if (!pipeline_.viewports.empty() && pipeline_.viewports[0].width > 0.0f && pipeline_.viewports[0].height > 0.0f) {
        vp_x = pipeline_.viewports[0].top_left_x;
        vp_y = pipeline_.viewports[0].top_left_y;
        vp_w = pipeline_.viewports[0].width;
        vp_h = pipeline_.viewports[0].height;
    }

    bool has_mat = false;
    float mat[16]{};
    if (pipeline_.vs_cbs[0] != 0) {
        auto cbit = buffers_.find(pipeline_.vs_cbs[0]);
        if (cbit != buffers_.end() && cbit->second.data.size() >= 64) {
            // UIXRender VS CB0 packs g_matWorldView (bytes 0..63) + g_matAccumulated (bytes 64..127).
            // Prefer g_matAccumulated when present and finite (full world*view*proj), else bytes 0..63.
            auto try_load_mat = [&](size_t byte_off) -> bool {
                if (cbit->second.data.size() < byte_off + 64) return false;
                float tmp[16]{};
                std::memcpy(tmp, cbit->second.data.data() + byte_off, 64);
                bool all_finite = true;
                bool any_nonzero = false;
                for (float v : tmp) {
                    if (!std::isfinite(v)) { all_finite = false; break; }
                    if (v != 0.0f) any_nonzero = true;
                }
                if (all_finite && any_nonzero) {
                    std::memcpy(mat, tmp, 64);
                    return true;
                }
                return false;
            };
            has_mat = try_load_mat(64) || try_load_mat(0);
        }
    }

    const Texture2DResource* srv_tex = nullptr;
    if (pipeline_.ps_srvs[0] != 0) {
        auto svit = views_.find(pipeline_.ps_srvs[0]);
        if (svit != views_.end()) {
            auto stit = textures_.find(svit->second.resource_va);
            if (stit != textures_.end() && !stit->second.pixels.empty() &&
                stit->second.width > 0 && stit->second.height > 0 &&
                stit->second.has_nonzero_data) {
                srv_tex = &stit->second;
            }
        }
    }

    struct SoftVert {
        float sx, sy;
        float r, g, b, a;
        float u, v;
    };

    auto read_f32_raw = [](const std::vector<uint8_t>& buf, uint32_t off) -> float {
        if (off + 4 > buf.size()) return 0.0f;
        float f = 0.0f;
        std::memcpy(&f, buf.data() + off, 4);
        return f;
    };

    auto read_f32 = [](const std::vector<uint8_t>& buf, uint32_t off) -> float {
        if (off + 4 > buf.size()) return 0.0f;
        float f = 0.0f;
        std::memcpy(&f, buf.data() + off, 4);
        return std::isfinite(f) ? f : 0.0f;
    };

    static uint32_t s_diag_log = 0;
    if (++s_diag_log == 1 && indexed) {
        std::ostringstream doss;
        doss << "[HLE-GFX] DrawIdx#1 diag: vp=(" << vp_x << "," << vp_y << "," << vp_w << "," << vp_h << ")";
        if (pipeline_.vs_cbs[0] != 0) {
            auto cbit = buffers_.find(pipeline_.vs_cbs[0]);
            if (cbit != buffers_.end()) {
                doss << " CB0(" << cbit->second.data.size() << "B)=[";
                const size_t nf = std::min<size_t>(32, cbit->second.data.size() / 4);
                for (size_t i = 0; i < nf; ++i) {
                    float f = 0.0f;
                    std::memcpy(&f, cbit->second.data.data() + i * 4, 4);
                    if (i) doss << ",";
                    doss << f;
                }
                doss << "]";
            }
        }
        doss << " VB(" << vb.size() << "B,stride=" << stride << ")=[";
        for (uint32_t vi = 0; vi < 4 && vb_off + (vi + 1) * stride <= vb.size(); ++vi) {
            const uint32_t b = vb_off + vi * stride;
            float x = read_f32_raw(vb, b + pos_off);
            float y = read_f32_raw(vb, b + pos_off + 4);
            float z = read_f32_raw(vb, b + pos_off + 8);
            uint32_t c = 0;
            if (has_color && b + col_off + 4 <= vb.size()) std::memcpy(&c, vb.data() + b + col_off, 4);
            float u = has_uv ? read_f32_raw(vb, b + uv_off) : 0.0f;
            float v = has_uv ? read_f32_raw(vb, b + uv_off + 4) : 0.0f;
            if (vi) doss << "; ";
            doss << "v" << vi << "=(" << x << "," << y << "," << z << ",c=0x" << std::hex << c << std::dec << ",uv=" << u << "," << v << ")";
        }
        doss << "]";
        if (pipeline_.ps_srvs[0] != 0) {
            auto svit = views_.find(pipeline_.ps_srvs[0]);
            if (svit != views_.end()) {
                auto stit = textures_.find(svit->second.resource_va);
                if (stit != textures_.end()) {
                    doss << " SRV0=0x" << std::hex << svit->second.resource_va << std::dec
                         << "(" << stit->second.width << "x" << stit->second.height
                         << " nz=" << (stit->second.has_nonzero_data ? 1 : 0) << ")";
                }
            }
        }
        Logger::Instance().Log(LogTag::THUNK, doss.str());
        std::fprintf(stderr, "  %s\n", doss.str().c_str());
    }

    bool nan_pos_fallback = false;
    auto fetch_vert = [&](uint32_t i) -> SoftVert {
        uint32_t vi = start + i;
        if (indexed) {
            const uint32_t idx_byte = pipeline_.ib_offset + (start + i) * ib_stride;
            if (idx_byte + ib_stride <= ib->size()) {
                if (ib_stride == 4) {
                    uint32_t idx32 = 0;
                    std::memcpy(&idx32, ib->data() + idx_byte, 4);
                    vi = static_cast<uint32_t>(static_cast<int32_t>(idx32) + base_vertex);
                } else {
                    uint16_t idx16 = 0;
                    std::memcpy(&idx16, ib->data() + idx_byte, 2);
                    vi = static_cast<uint32_t>(static_cast<int32_t>(idx16) + base_vertex);
                }
            }
        }
        const uint32_t base = vb_off + vi * stride;
        const float raw_px = read_f32_raw(vb, base + pos_off);
        const float raw_py = read_f32_raw(vb, base + pos_off + 4);
        const bool pos_nonfinite = !std::isfinite(raw_px) || !std::isfinite(raw_py);
        const float px = pos_nonfinite ? 0.0f : raw_px;
        const float py = pos_nonfinite ? 0.0f : raw_py;
        const float pz = (pos_fmt == 16) ? 0.0f : read_f32(vb, base + pos_off + 8);
        const float pw = (pos_fmt == 2) ? read_f32(vb, base + pos_off + 12) : 1.0f;

        float sx = px, sy = py;
        if (pos_nonfinite) {
            nan_pos_fallback = true;
        } else if (has_mat) {
            const float cx = px * mat[0] + py * mat[4] + pz * mat[8]  + pw * mat[12];
            const float cy = px * mat[1] + py * mat[5] + pz * mat[9]  + pw * mat[13];
            const float cw = px * mat[3] + py * mat[7] + pz * mat[11] + pw * mat[15];
            const float cx2 = mat[0] * px + mat[1] * py + mat[2] * pz + mat[3] * pw;
            const float cy2 = mat[4] * px + mat[5] * py + mat[6] * pz + mat[7] * pw;
            const float cw2 = mat[12] * px + mat[13] * py + mat[14] * pz + mat[15] * pw;
            if (std::fabs(cw2) > 1e-5f && std::fabs(cx2 / cw2) <= 2.5f && std::fabs(cy2 / cw2) <= 2.5f) {
                sx = vp_x + ((cx2 / cw2) * 0.5f + 0.5f) * vp_w;
                sy = vp_y + (0.5f - (cy2 / cw2) * 0.5f) * vp_h;
            } else if (std::fabs(cw) > 1e-5f && std::fabs(cx / cw) <= 2.5f && std::fabs(cy / cw) <= 2.5f) {
                sx = vp_x + ((cx / cw) * 0.5f + 0.5f) * vp_w;
                sy = vp_y + (0.5f - (cy / cw) * 0.5f) * vp_h;
            } else if (std::fabs(px) <= 1.5f && std::fabs(py) <= 1.5f) {
                sx = vp_x + (px * 0.5f + 0.5f) * vp_w;
                sy = vp_y + (0.5f - py * 0.5f) * vp_h;
            }
        } else if (std::fabs(px) <= 1.5f && std::fabs(py) <= 1.5f) {
            sx = vp_x + (px * 0.5f + 0.5f) * vp_w;
            sy = vp_y + (0.5f - py * 0.5f) * vp_h;
        }

        SoftVert sv{sx, sy, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f};
        if (has_color && base + col_off + 4 <= vb.size()) {
            if (col_fmt == 2 && base + col_off + 16 <= vb.size()) {
                sv.r = read_f32(vb, base + col_off + 0);
                sv.g = read_f32(vb, base + col_off + 4);
                sv.b = read_f32(vb, base + col_off + 8);
                sv.a = read_f32(vb, base + col_off + 12);
            } else if (col_fmt == 87 || col_fmt == 88 || col_fmt == 91) {
                sv.b = vb[base + col_off + 0] / 255.0f;
                sv.g = vb[base + col_off + 1] / 255.0f;
                sv.r = vb[base + col_off + 2] / 255.0f;
                sv.a = vb[base + col_off + 3] / 255.0f;
            } else {
                sv.r = vb[base + col_off + 0] / 255.0f;
                sv.g = vb[base + col_off + 1] / 255.0f;
                sv.b = vb[base + col_off + 2] / 255.0f;
                sv.a = vb[base + col_off + 3] / 255.0f;
            }
        }
        if (has_uv) {
            sv.u = read_f32(vb, base + uv_off);
            sv.v = read_f32(vb, base + uv_off + 4);
        }
        return sv;
    };

    const uint32_t tris = count / 3;
    uint32_t pixels_written = 0;
    const SoftVert v0_dbg = fetch_vert(0);
    const SoftVert v1_dbg = fetch_vert(1);
    const SoftVert v2_dbg = fetch_vert(2);

    for (uint32_t t = 0; t < tris && t < 4096; ++t) {
        const SoftVert v0 = fetch_vert(t * 3 + 0);
        const SoftVert v1 = fetch_vert(t * 3 + 1);
        const SoftVert v2 = fetch_vert(t * 3 + 2);

        const int32_t min_x = std::max<int32_t>(0, static_cast<int32_t>(std::floor(std::min({v0.sx, v1.sx, v2.sx}))));
        const int32_t max_x = std::min<int32_t>(static_cast<int32_t>(rt.width) - 1, static_cast<int32_t>(std::ceil(std::max({v0.sx, v1.sx, v2.sx}))));
        const int32_t min_y = std::max<int32_t>(0, static_cast<int32_t>(std::floor(std::min({v0.sy, v1.sy, v2.sy}))));
        const int32_t max_y = std::min<int32_t>(static_cast<int32_t>(rt.height) - 1, static_cast<int32_t>(std::ceil(std::max({v0.sy, v1.sy, v2.sy}))));
        if (min_x > max_x || min_y > max_y) continue;

        const float area = (v1.sx - v0.sx) * (v2.sy - v0.sy) - (v2.sx - v0.sx) * (v1.sy - v0.sy);
        if (std::fabs(area) < 1e-4f) continue;
        const float inv_area = 1.0f / area;

        for (int32_t y = min_y; y <= max_y; ++y) {
            const float py = static_cast<float>(y) + 0.5f;
            uint8_t* row = rt.pixels.data() + static_cast<size_t>(y) * rt.width * 4u;
            for (int32_t x = min_x; x <= max_x; ++x) {
                const float px = static_cast<float>(x) + 0.5f;
                const float w0 = ((v1.sx - px) * (v2.sy - py) - (v2.sx - px) * (v1.sy - py)) * inv_area;
                const float w1 = ((v2.sx - px) * (v0.sy - py) - (v0.sx - px) * (v2.sy - py)) * inv_area;
                const float w2 = 1.0f - w0 - w1;
                if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;

                float r = w0 * v0.r + w1 * v1.r + w2 * v2.r;
                float g = w0 * v0.g + w1 * v1.g + w2 * v2.g;
                float b = w0 * v0.b + w1 * v1.b + w2 * v2.b;
                float a = w0 * v0.a + w1 * v1.a + w2 * v2.a;

                if (srv_tex != nullptr && has_uv) {
                    const float u = std::clamp(w0 * v0.u + w1 * v1.u + w2 * v2.u, 0.0f, 1.0f);
                    const float v = std::clamp(w0 * v0.v + w1 * v1.v + w2 * v2.v, 0.0f, 1.0f);
                    const uint32_t tx = std::min(srv_tex->width - 1, static_cast<uint32_t>(u * (srv_tex->width - 1)));
                    const uint32_t ty = std::min(srv_tex->height - 1, static_cast<uint32_t>(v * (srv_tex->height - 1)));
                    const size_t toff = (static_cast<size_t>(ty) * srv_tex->width + tx) * 4u;
                    if (toff + 4 <= srv_tex->pixels.size()) {
                        const bool srv_bgra = (srv_tex->format == 87 || srv_tex->format == 88 || srv_tex->format == 91);
                        const float sr = srv_tex->pixels[toff + (srv_bgra ? 2 : 0)] / 255.0f;
                        const float sg = srv_tex->pixels[toff + 1] / 255.0f;
                        const float sb = srv_tex->pixels[toff + (srv_bgra ? 0 : 2)] / 255.0f;
                        const float sa = srv_tex->pixels[toff + 3] / 255.0f;
                        if (sa > 0.0f || sr > 0.0f || sg > 0.0f || sb > 0.0f) {
                            r *= sr; g *= sg; b *= sb; a *= sa;
                        }
                    }
                }

                uint8_t* dst = row + static_cast<size_t>(x) * 4u;
                const uint8_t b0 = FloatToU8(is_bgra ? b : r);
                const uint8_t b1 = FloatToU8(g);
                const uint8_t b2 = FloatToU8(is_bgra ? r : b);
                const uint8_t b3 = FloatToU8(a);
                if (b0 || b1 || b2 || b3) {
                    dst[0] = b0;
                    dst[1] = b1;
                    dst[2] = b2;
                    dst[3] = b3;
                    ++pixels_written;
                }
            }
        }
    }

    if (pixels_written > 0) {
        rt.has_nonzero_data = true;
        rt.nonzero_bytes += pixels_written * 4u;
    }

    static uint32_t s_draw_log = 0;
    if (++s_draw_log <= 10) {
        std::ostringstream oss;
        oss << "[HLE-GFX] Rasterize(" << (indexed ? "DrawIndexed" : "Draw")
            << " count=" << count << " stride=" << stride
            << " has_mat=" << (has_mat ? "yes" : "no")
            << " nan_fb=" << (nan_pos_fallback ? "yes" : "no")
            << " has_col=" << (has_color ? "yes" : "no")
            << " has_uv=" << (has_uv ? "yes" : "no")
            << " v0=(" << v0_dbg.sx << "," << v0_dbg.sy << ")"
            << " v1=(" << v1_dbg.sx << "," << v1_dbg.sy << ")"
            << " v2=(" << v2_dbg.sx << "," << v2_dbg.sy << ")"
            << " rgba0=(" << v0_dbg.r << "," << v0_dbg.g << "," << v0_dbg.b << "," << v0_dbg.a << ")"
            << " px_written=" << pixels_written << ")";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
    }
}

void D3D11Hle::RecordDrawBindingsLocked() {
    if (pipeline_.vs != 0) {
        auto it = shaders_.find(pipeline_.vs);
        if (it != shaders_.end()) {
            pending_frame_.vs_hashes.insert(it->second.hash);
        }
    }
    if (pipeline_.ps != 0) {
        auto it = shaders_.find(pipeline_.ps);
        if (it != shaders_.end()) {
            pending_frame_.ps_hashes.insert(it->second.hash);
        }
    }
    for (GuestAddr srv_va : pipeline_.ps_srvs) {
        if (srv_va == 0) continue;
        auto vit = views_.find(srv_va);
        if (vit != views_.end() && vit->second.resource_va != 0) {
            if (textures_.find(vit->second.resource_va) != textures_.end()) {
                pending_frame_.bound_tex_vas.insert(vit->second.resource_va);
            }
        }
    }
    for (GuestAddr srv_va : pipeline_.vs_srvs) {
        if (srv_va == 0) continue;
        auto vit = views_.find(srv_va);
        if (vit != views_.end() && vit->second.resource_va != 0) {
            if (textures_.find(vit->second.resource_va) != textures_.end()) {
                pending_frame_.bound_tex_vas.insert(vit->second.resource_va);
            }
        }
    }
}

void D3D11Hle::PerformPresent(SwapChainState& sc,
                              uint32_t sync_interval,
                              uint32_t flags,
                              bool is_present1,
                              GuestAddr lr) {
    const int64_t now_qpc = kernel_->QueryQpcTicks();
    const uint32_t cur_refresh = static_cast<uint32_t>(now_qpc / kRefreshPeriodTicks) + 1u;

    FrameSummary summary;
    PresentCallback cb_copy;
    const uint8_t* bb_data = nullptr;
    uint32_t bb_w = sc.width;
    uint32_t bb_h = sc.height;
    std::vector<uint8_t> bb_snapshot;
    size_t unique_vs_count = 0;
    size_t unique_ps_count = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        sc.present_count++;
        sc.sync_refresh_count = std::max(sc.sync_refresh_count + 1u, cur_refresh);
        sc.last_present_refresh = sc.sync_refresh_count;
        sc.last_present_qpc = now_qpc;
        present_count_.store(sc.present_count, std::memory_order_release);

        summary.present_index = sc.present_count;
        summary.width = sc.width;
        summary.height = sc.height;
        summary.clears = std::move(pending_frame_.clears);
        summary.draw_calls = pending_frame_.draw_calls;
        summary.draw_indexed_calls = pending_frame_.draw_indexed_calls;
        summary.total_vertices = pending_frame_.total_vertices;
        summary.total_indices = pending_frame_.total_indices;

        for (GuestAddr tex_va : pending_frame_.bound_tex_vas) {
            auto tit = textures_.find(tex_va);
            if (tit != textures_.end()) {
                summary.bound_textures.push_back(BoundTextureInfo{
                    tit->second.width,
                    tit->second.height,
                    tit->second.format,
                    tit->second.has_nonzero_data,
                });
            }
        }
        summary.vs_hashes.assign(pending_frame_.vs_hashes.begin(), pending_frame_.vs_hashes.end());
        summary.ps_hashes.assign(pending_frame_.ps_hashes.begin(), pending_frame_.ps_hashes.end());
        std::sort(summary.vs_hashes.begin(), summary.vs_hashes.end());
        std::sort(summary.ps_hashes.begin(), summary.ps_hashes.end());

        pending_frame_ = PendingFrame{};
        if (completed_frames_.size() < 64) {
            completed_frames_.push_back(summary);
        }

        for (const auto& sr : unique_shader_records_) {
            if (sr.is_pixel) ++unique_ps_count;
            else ++unique_vs_count;
        }

        cb_copy = present_cb_;
        if (cb_copy) {
            auto tit = textures_.find(sc.backbuffer_tex_va);
            if (tit != textures_.end() && !tit->second.pixels.empty()) {
                bb_snapshot = tit->second.pixels;
                bb_data = bb_snapshot.data();
                bb_w = tit->second.width;
                bb_h = tit->second.height;
            }
        }
    }

    if (summary.present_index <= 10 || (summary.present_index % 60) == 0) {
        std::ostringstream oss;
        oss << "[HLE-GFX] Present" << (is_present1 ? "1" : "")
            << " #" << std::dec << summary.present_index
            << " (" << summary.width << "x" << summary.height
            << ", sync=" << sync_interval << ", flags=0x" << std::hex << flags
            << ", lr=" << kernel_->SymbolizeAddress(lr) << ") "
            << "clears=" << std::dec << summary.clears.size();
        if (!summary.clears.empty()) {
            oss << " [";
            for (size_t i = 0; i < summary.clears.size() && i < 4; ++i) {
                if (i) oss << ", ";
                const auto& c = summary.clears[i];
                char cbuf[48];
                std::snprintf(cbuf, sizeof(cbuf), "(%.2f,%.2f,%.2f,%.2f)", c.r, c.g, c.b, c.a);
                oss << cbuf;
            }
            oss << "]";
        }
        oss << " Draw=" << summary.draw_calls
            << " DrawIdx=" << summary.draw_indexed_calls
            << " verts=" << summary.total_vertices
            << " indices=" << summary.total_indices
            << " boundTex=" << summary.bound_textures.size()
            << " uniqueVS=" << unique_vs_count
            << " uniquePS=" << unique_ps_count;
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
    }

    if (cb_copy && bb_data != nullptr) {
        cb_copy(bb_data, bb_w, bb_h, summary.present_index);
    }
}

void D3D11Hle::HandleSlot(const char* tag, uint32_t slot, ThunkCallContext& tc) {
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

    const bool suppress_noisy =
        (std::strcmp(tag, "IDXGISwapChain") == 0 && (slot == 16 || slot == 17) && count > 5);
    if (!suppress_noisy && count <= 10) {
        std::ostringstream oss;
        oss << "[HLE-D3D] " << tag << "::vtable[" << std::dec << slot << "]("
            << "this=0x" << std::hex << this_va
            << ", a1=0x" << a1
            << ", a2=0x" << a2
            << ", a3=0x" << a3
            << ", lr=" << kernel_->SymbolizeAddress(lr) << ")";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
    }

    if (slot == 1) {
        tc.SetReturnU32(2); // AddRef
        return;
    }
    if (slot == 2) {
        tc.SetReturnU32(1); // Release
        return;
    }

    if (std::strcmp(tag, "ID3D11Device") == 0) {
        HandleDeviceSlot(this_va, slot, tc);
        return;
    }
    if (std::strcmp(tag, "ID3D11DeviceContext") == 0) {
        HandleContextSlot(this_va, slot, tc);
        return;
    }
    if (std::strncmp(tag, "IDXGISwapChain", 14) == 0) {
        HandleSwapChainSlot(tag, this_va, slot, tc);
        return;
    }
    if (std::strncmp(tag, "IDXGIFactory", 12) == 0) {
        HandleFactorySlot(tag, this_va, slot, tc);
        return;
    }

    if (slot == 0) {
        if (a2 != 0) tc.Arena().WriteValue(a2, this_va);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "IDXGIDevice") == 0) {
        if (slot == 6) {
            // GetParent(this, riid, ppParent) -> IDXGIAdapter1
            const GuestAddr fake_adapter = AllocComObject("IDXGIAdapter1", 16);
            if (a2 != 0) tc.Arena().WriteValue(a2, fake_adapter);
            std::ostringstream oss;
            oss << "[HLE-GFX] IDXGIDevice::GetParent(riid=" << FormatGuid(tc.Arena(), a1)
                << ", lr=" << kernel_->SymbolizeAddress(lr)
                << ") -> IDXGIAdapter1=0x" << std::hex << fake_adapter << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 12) {
            // IDXGIDevice1::SetMaximumFrameLatency(this, MaxLatency)
            max_frame_latency_ = a1;
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 13) {
            // IDXGIDevice1::GetMaximumFrameLatency(this, pMaxLatency)
            if (a1 != 0) tc.Arena().WriteValue(a1, max_frame_latency_);
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "IDXGIAdapter1") == 0) {
        if (slot == 6) {
            // GetParent(this, riid, ppParent) -> IDXGIFactory2
            const GuestAddr fake_fac = AllocComObject("IDXGIFactory2", 28);
            if (a2 != 0) tc.Arena().WriteValue(a2, fake_fac);
            std::ostringstream oss;
            oss << "[HLE-GFX] IDXGIAdapter1::GetParent(riid=" << FormatGuid(tc.Arena(), a1)
                << ", lr=" << kernel_->SymbolizeAddress(lr)
                << ") -> IDXGIFactory2=0x" << std::hex << fake_fac << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 7) {
            // EnumOutputs(this, Output, ppOutput)
            if (a1 == 0) {
                const GuestAddr fake_out = AllocComObject("IDXGIOutput", 24);
                if (a2 != 0) tc.Arena().WriteValue(a2, fake_out);
                tc.SetReturnU32(S_OK);
            } else {
                tc.SetReturnU32(DXGI_ERROR_NOT_FOUND);
            }
            return;
        }
        if (slot == 8 || slot == 10) {
            // GetDesc (292 bytes) / GetDesc1 (300 bytes)
            if (a1 != 0) {
                std::vector<uint8_t> desc(slot == 10 ? 300 : 292, 0);
                const char16_t name[] = u"FFUBox Virtual D3D11 Adapter";
                std::memcpy(desc.data(), name, sizeof(name));
                const uint32_t vendor = 0x5143u; // Qualcomm
                const uint32_t devid = 0x0430u;  // Adreno 430
                std::memcpy(desc.data() + 256, &vendor, 4);
                std::memcpy(desc.data() + 260, &devid, 4);
                const uint32_t vram = 256u * 1024u * 1024u;
                std::memcpy(desc.data() + 272, &vram, 4);
                tc.Arena().WriteDirect(a1, desc.data(), desc.size());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "IDXGIOutput") == 0) {
        if (slot == 7) {
            // GetDesc(this, pDesc) - 92 bytes DXGI_OUTPUT_DESC
            if (a1 != 0) {
                std::vector<uint8_t> desc(92, 0);
                const char16_t name[] = u"\\\\.\\DISPLAY1";
                std::memcpy(desc.data(), name, sizeof(name));
                const int32_t rect[4] = {0, 0, 1440, 2560};
                std::memcpy(desc.data() + 64, rect, sizeof(rect));
                const uint32_t attached = 1u;
                std::memcpy(desc.data() + 80, &attached, 4);
                const uint32_t rot = 1u; // DXGI_MODE_ROTATION_IDENTITY
                std::memcpy(desc.data() + 84, &rot, 4);
                const uint32_t hmon = 0x00010001u;
                std::memcpy(desc.data() + 88, &hmon, 4);
                tc.Arena().WriteDirect(a1, desc.data(), desc.size());
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        if (slot == 8) {
            // GetDisplayModeList(this, EnumFormat, Flags, pNumModes, pDesc)
            const GuestAddr p_num_modes = a3;
            const GuestAddr p_desc = tc.ReadArgU32(4);
            if (p_num_modes != 0) tc.Arena().WriteValue(p_num_modes, 1u);
            if (p_desc != 0) {
                const uint32_t mode[7] = {1440u, 2560u, 60u, 1u, a1, 0u, 0u};
                tc.Arena().WriteDirect(p_desc, mode, sizeof(mode));
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        tc.SetReturnU32(S_OK);
        return;
    }

    HandleResourceSlot(tag, this_va, slot, tc);
}

void D3D11Hle::HandleResourceSlot(const char* tag, GuestAddr this_va, uint32_t slot, ThunkCallContext& tc) {
    const uint32_t a1 = tc.ReadArgU32(1);
    if (slot == 3) {
        // ID3D11DeviceChild::GetDevice(this, ppDevice)
        if (a1 != 0) tc.Arena().WriteValue(a1, primary_device_va_);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (std::strcmp(tag, "ID3D11Buffer") == 0) {
        if (slot == 7) { // GetType
            if (a1 != 0) tc.Arena().WriteValue(a1, 1u); // D3D11_RESOURCE_DIMENSION_BUFFER
            return;
        }
        if (slot == 10) { // GetDesc(24 bytes)
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = buffers_.find(this_va);
            if (it != buffers_.end() && a1 != 0) {
                const uint32_t d[6] = {
                    it->second.byte_width,
                    it->second.usage,
                    it->second.bind_flags,
                    it->second.cpu_access_flags,
                    it->second.misc_flags,
                    it->second.structure_byte_stride,
                };
                tc.Arena().WriteDirect(a1, d, sizeof(d));
            }
            return;
        }
    }

    if (std::strcmp(tag, "ID3D11Texture2D") == 0) {
        if (slot == 7) { // GetType
            if (a1 != 0) tc.Arena().WriteValue(a1, 3u); // D3D11_RESOURCE_DIMENSION_TEXTURE2D
            return;
        }
        if (slot == 10) { // GetDesc(44 bytes)
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = textures_.find(this_va);
            if (it != textures_.end() && a1 != 0) {
                const uint32_t d[11] = {
                    it->second.width,
                    it->second.height,
                    it->second.mip_levels,
                    it->second.array_size,
                    it->second.format,
                    it->second.sample_count,
                    it->second.sample_quality,
                    it->second.usage,
                    it->second.bind_flags,
                    it->second.cpu_access_flags,
                    it->second.misc_flags,
                };
                tc.Arena().WriteDirect(a1, d, sizeof(d));
            }
            return;
        }
    }

    if (std::strcmp(tag, "ID3D11RenderTargetView") == 0 ||
        std::strcmp(tag, "ID3D11ShaderResourceView") == 0 ||
        std::strcmp(tag, "ID3D11DepthStencilView") == 0) {
        if (slot == 7) { // ID3D11View::GetResource(ppResource)
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = views_.find(this_va);
            if (it != views_.end() && a1 != 0) {
                tc.Arena().WriteValue(a1, it->second.resource_va);
            }
            return;
        }
    }

    tc.SetReturnU32(S_OK);
}

void D3D11Hle::HandleDeviceSlot(GuestAddr this_va, uint32_t slot, ThunkCallContext& tc) {
    const uint32_t a1 = tc.ReadArgU32(1);
    const uint32_t a2 = tc.ReadArgU32(2);
    const uint32_t a3 = tc.ReadArgU32(3);
    const GuestAddr lr = tc.Cpu().Lr();

    if (slot == 0) {
        // QueryInterface(this, riid, ppv)
        const bool want_dxgi = IsDxgiDeviceGuid(tc.Arena(), a1);
        const bool want_mt = IsMultithreadGuid(tc.Arena(), a1);
        GuestAddr ret_obj = want_dxgi ? AllocComObject("IDXGIDevice", 16)
                          : want_mt   ? AllocComObject("ID3D10Multithread", 8)
                                      : this_va;
        const char* ret_label = want_dxgi ? "IDXGIDevice"
                              : want_mt   ? "ID3D10Multithread"
                                          : "self";
        if (a2 != 0) tc.Arena().WriteValue(a2, ret_obj);
        std::ostringstream oss;
        oss << "[HLE-GFX] ID3D11Device::QueryInterface(riid=" << FormatGuid(tc.Arena(), a1)
            << ", lr=" << kernel_->SymbolizeAddress(lr)
            << ") -> " << ret_label << "=0x" << std::hex << ret_obj << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 3) {
        // CreateBuffer(this, pDesc, pInitialData, ppBuffer)
        const GuestAddr p_desc = a1;
        const GuestAddr p_init = a2;
        const GuestAddr pp_out = a3;
        BufferResource buf;
        if (p_desc != 0) {
            uint32_t d[6]{};
            tc.Arena().Read(p_desc, d, sizeof(d));
            buf.byte_width = d[0];
            buf.usage = d[1];
            buf.bind_flags = d[2];
            buf.cpu_access_flags = d[3];
            buf.misc_flags = d[4];
            buf.structure_byte_stride = d[5];
        }
        buf.data.assign(buf.byte_width, 0u);
        if (p_init != 0 && buf.byte_width > 0) {
            GuestAddr sys_mem = 0;
            tc.Arena().ReadValue(p_init, sys_mem);
            if (sys_mem != 0) {
                tc.Arena().Read(sys_mem, buf.data.data(), buf.byte_width);
                uint32_t nz = 0;
                CountNonZero(buf.data, buf.has_nonzero_data, nz);
            }
        }
        const GuestAddr fake = AllocComObject("ID3D11Buffer", 16);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            buffers_[fake] = std::move(buf);
        }
        if (pp_out != 0) tc.Arena().WriteValue(pp_out, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 4) {
        // CreateTexture1D
        const GuestAddr fake = AllocComObject("ID3D11Texture1D", 16);
        if (a3 != 0) tc.Arena().WriteValue(a3, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 5) {
        // CreateTexture2D(this, pDesc, pInitialData, ppTexture2D)
        const GuestAddr p_desc = a1;
        const GuestAddr p_init = a2;
        const GuestAddr pp_out = a3;
        Texture2DResource tex;
        if (p_desc != 0) {
            uint32_t d[11]{};
            tc.Arena().Read(p_desc, d, sizeof(d));
            tex.width = d[0];
            tex.height = d[1];
            tex.mip_levels = d[2] ? d[2] : 1u;
            tex.array_size = d[3] ? d[3] : 1u;
            tex.format = d[4];
            tex.sample_count = d[5] ? d[5] : 1u;
            tex.sample_quality = d[6];
            tex.usage = d[7];
            tex.bind_flags = d[8];
            tex.cpu_access_flags = d[9];
            tex.misc_flags = d[10];
        }
        const uint32_t bpp = BytesPerPixel(tex.format);
        const uint64_t expected_sz = static_cast<uint64_t>(tex.width) * static_cast<uint64_t>(tex.height) * bpp;
        if (expected_sz > 0 && expected_sz <= 64u * 1024u * 1024u) {
            tex.pixels.assign(static_cast<size_t>(expected_sz), 0u);
        }
        if (p_init != 0 && !tex.pixels.empty()) {
            GuestAddr sys_mem = 0;
            uint32_t sys_pitch = 0;
            tc.Arena().ReadValue(p_init + 0, sys_mem);
            tc.Arena().ReadValue(p_init + 4, sys_pitch);
            if (sys_mem != 0) {
                const uint32_t row_bytes = tex.width * bpp;
                const uint32_t src_pitch = sys_pitch ? sys_pitch : row_bytes;
                for (uint32_t y = 0; y < tex.height; ++y) {
                    const uint32_t copy_n = std::min(row_bytes, src_pitch);
                    tc.Arena().Read(sys_mem + y * src_pitch, tex.pixels.data() + y * row_bytes, copy_n);
                }
                CountNonZero(tex.pixels, tex.has_nonzero_data, tex.nonzero_bytes);
            }
        }
        const GuestAddr fake = AllocComObject("ID3D11Texture2D", 16);
        {
            std::ostringstream oss;
            oss << "[HLE-GFX] CreateTexture2D(" << std::dec << tex.width << "x" << tex.height
                << ", fmt=" << tex.format << ", mips=" << tex.mip_levels
                << ", bind=0x" << std::hex << tex.bind_flags
                << ", usage=" << std::dec << tex.usage
                << ", initData=" << (p_init != 0 ? "yes" : "no")
                << ", nonZero=" << (tex.has_nonzero_data ? "yes" : "no")
                << ", lr=" << kernel_->SymbolizeAddress(lr)
                << ") -> 0x" << std::hex << fake;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());

            std::lock_guard<std::mutex> lock(mutex_);
            textures_[fake] = std::move(tex);
        }
        if (pp_out != 0) tc.Arena().WriteValue(pp_out, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 6) {
        // CreateTexture3D
        const GuestAddr fake = AllocComObject("ID3D11Texture3D", 16);
        if (a3 != 0) tc.Arena().WriteValue(a3, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 7 || slot == 9 || slot == 10) {
        // CreateShaderResourceView (7), CreateRenderTargetView (9), CreateDepthStencilView (10)
        const char* view_tag = (slot == 7) ? "ID3D11ShaderResourceView"
                              : (slot == 9) ? "ID3D11RenderTargetView"
                                            : "ID3D11DepthStencilView";
        ViewResource vr;
        vr.resource_va = a1;
        vr.is_srv = (slot == 7);
        vr.is_rtv = (slot == 9);
        vr.is_dsv = (slot == 10);
        if (a2 != 0) {
            tc.Arena().ReadValue(a2 + 0, vr.format);
            tc.Arena().ReadValue(a2 + 4, vr.view_dimension);
        }
        const GuestAddr fake = AllocComObject(view_tag, 16);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            views_[fake] = vr;
        }
        if (a3 != 0) tc.Arena().WriteValue(a3, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 8) {
        // CreateUnorderedAccessView
        const GuestAddr fake = AllocComObject("ID3D11UnorderedAccessView", 16);
        if (a3 != 0) tc.Arena().WriteValue(a3, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 11) {
        // CreateInputLayout(descs, numElements, pBytecode, bytecodeLen, ppInputLayout)
        const GuestAddr p_descs = a1;
        const uint32_t num = a2;
        const GuestAddr pp_out = tc.ReadArgU32(5);
        InputLayoutResource il;
        for (uint32_t i = 0; i < num && i < 32 && p_descs != 0; ++i) {
            // D3D11_INPUT_ELEMENT_DESC = 28 bytes on 32-bit
            const GuestAddr base = p_descs + i * 28u;
            GuestAddr name_va = 0;
            uint32_t words[6]{};
            tc.Arena().ReadValue(base, name_va);
            tc.Arena().Read(base + 4u, words, sizeof(words));
            InputElement e;
            e.semantic_name = ReadGuestCStr(tc.Arena(), name_va);
            e.semantic_index = words[0];
            e.format = words[1];
            e.input_slot = words[2];
            e.aligned_byte_offset = words[3];
            e.input_slot_class = words[4];
            e.instance_data_step_rate = words[5];
            il.elements.push_back(std::move(e));
        }
        const GuestAddr fake = AllocComObject("ID3D11InputLayout", 16);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            input_layouts_[fake] = std::move(il);
        }
        if (pp_out != 0) tc.Arena().WriteValue(pp_out, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 12 || slot == 15 || slot == 13 || slot == 16 || slot == 17 || slot == 18) {
        // CreateVertex(12)/Geometry(13)/Pixel(15)/Hull(16)/Domain(17)/Compute(18)Shader
        // (this, pShaderBytecode, BytecodeLength, pClassLinkage, ppShader)
        const bool is_vs = (slot == 12);
        const bool is_ps = (slot == 15);
        const GuestAddr bytecode_va = a1;
        const uint32_t bytecode_len = a2;
        const GuestAddr pp_out = tc.ReadArgU32(4);

        ShaderResource sr;
        sr.is_pixel = is_ps;
        if (bytecode_va != 0 && bytecode_len > 0 && bytecode_len <= 1024u * 1024u) {
            sr.dxbc.resize(bytecode_len);
            tc.Arena().Read(bytecode_va, sr.dxbc.data(), bytecode_len);
            sr.hash = Fnv1a64(sr.dxbc.data(), sr.dxbc.size());
            sr.has_dxbc_magic = (bytecode_len >= 4 &&
                                 sr.dxbc[0] == 'D' && sr.dxbc[1] == 'X' &&
                                 sr.dxbc[2] == 'B' && sr.dxbc[3] == 'C');
        }

        const char* sh_tag = is_vs ? "ID3D11VertexShader"
                            : is_ps ? "ID3D11PixelShader"
                                    : "ID3D11Shader";
        const GuestAddr fake = AllocComObject(sh_tag, 16);
        {
            std::ostringstream oss;
            oss << "[HLE-GFX] Create" << (is_vs ? "Vertex" : (is_ps ? "Pixel" : "Other"))
                << "Shader(size=" << std::dec << bytecode_len
                << ", hash=0x" << std::hex << sr.hash
                << ", dxbc=" << (sr.has_dxbc_magic ? "yes" : "no")
                << ", lr=" << kernel_->SymbolizeAddress(lr)
                << ") -> 0x" << fake;
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());

            std::lock_guard<std::mutex> lock(mutex_);
            if (sr.hash != 0 && seen_shader_hashes_.insert(sr.hash).second) {
                unique_shader_records_.push_back(ShaderRecord{
                    is_ps,
                    bytecode_len,
                    sr.hash,
                    sr.has_dxbc_magic,
                });
            }
            shaders_[fake] = std::move(sr);
        }
        if (pp_out != 0) tc.Arena().WriteValue(pp_out, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 14) {
        // CreateGeometryShaderWithStreamOutput(..., ppGS at arg 9)
        const GuestAddr pp_out = tc.ReadArgU32(9);
        const GuestAddr fake = AllocComObject("ID3D11GeometryShader", 16);
        if (pp_out != 0) tc.Arena().WriteValue(pp_out, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 19) {
        // CreateClassLinkage(this, ppLinkage)
        const GuestAddr fake = AllocComObject("ID3D11ClassLinkage", 16);
        if (a1 != 0) tc.Arena().WriteValue(a1, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot >= 20 && slot <= 26) {
        // 20: CreateBlendState (264 B)
        // 21: CreateDepthStencilState (52 B)
        // 22: CreateRasterizerState (40 B)
        // 23: CreateSamplerState (52 B)
        // 24: CreateQuery (8 B)
        // 25: CreatePredicate (8 B)
        // 26: CreateCounter (8 B)
        const char* tag = "ID3D11State";
        uint32_t desc_sz = 0;
        switch (slot) {
            case 20: tag = "ID3D11BlendState";        desc_sz = 0x108u; break;
            case 21: tag = "ID3D11DepthStencilState"; desc_sz = 0x34u;  break;
            case 22: tag = "ID3D11RasterizerState";   desc_sz = 0x28u;  break;
            case 23: tag = "ID3D11SamplerState";      desc_sz = 0x34u;  break;
            case 24: tag = "ID3D11Query";             desc_sz = 8u;     break;
            case 25: tag = "ID3D11Predicate";         desc_sz = 8u;     break;
            case 26: tag = "ID3D11Counter";           desc_sz = 8u;     break;
        }
        StateBlob blob;
        if (a1 != 0 && desc_sz > 0) {
            blob.raw_desc.resize(desc_sz);
            tc.Arena().Read(a1, blob.raw_desc.data(), desc_sz);
        }
        const GuestAddr fake = AllocComObject(tag, 16);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (slot == 20) blend_states_[fake] = std::move(blob);
            else if (slot == 21) depth_stencil_states_[fake] = std::move(blob);
            else if (slot == 22) rasterizer_states_[fake] = std::move(blob);
            else if (slot == 23) sampler_states_[fake] = std::move(blob);
            else queries_[fake] = std::move(blob);
        }
        if (a2 != 0) tc.Arena().WriteValue(a2, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 27) {
        // CreateDeferredContext(this, Flags, ppCtx)
        const GuestAddr fake = AllocComObject("ID3D11DeviceContext", 144);
        if (a2 != 0) tc.Arena().WriteValue(a2, fake);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 29) {
        // CheckFormatSupport(this, Format, pFormatSupport)
        if (a2 != 0) tc.Arena().WriteValue(a2, D3D11_FORMAT_SUPPORT_FULL);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 30) {
        // CheckMultisampleQualityLevels(this, Format, SampleCount, pNumQualityLevels)
        if (a3 != 0) tc.Arena().WriteValue(a3, 1u);
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 33) {
        // CheckFeatureSupport(this, Feature, pData, Size)
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 37) {
        // GetFeatureLevel(this)
        tc.SetReturnU32(D3D_FL_11_0);
        return;
    }

    if (slot == 38) {
        // GetCreationFlags(this)
        tc.SetReturnU32(creation_flags_);
        return;
    }

    if (slot == 39) {
        // GetDeviceRemovedReason(this)
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 40) {
        // GetImmediateContext(this, ppImmediateContext)
        GuestAddr ctx = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ctx = immediate_context_va_;
        }
        if (ctx == 0) {
            ctx = AllocComObject("ID3D11DeviceContext", 144);
            std::lock_guard<std::mutex> lock(mutex_);
            immediate_context_va_ = ctx;
        }
        if (a1 != 0) tc.Arena().WriteValue(a1, ctx);
        return; // void return
    }

    tc.SetReturnU32(S_OK);
}

void D3D11Hle::HandleContextSlot(GuestAddr this_va, uint32_t slot, ThunkCallContext& tc) {
    const uint32_t a1 = tc.ReadArgU32(1);
    const uint32_t a2 = tc.ReadArgU32(2);
    const uint32_t a3 = tc.ReadArgU32(3);

    if (slot == 0) {
        if (a2 != 0) tc.Arena().WriteValue(a2, this_va);
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 3) {
        // GetDevice(ppDevice)
        if (a1 != 0) tc.Arena().WriteValue(a1, primary_device_va_);
        return;
    }

    auto read_obj_array = [&](GuestAddr pp_arr, uint32_t start, uint32_t num, auto& dst_arr) {
        for (uint32_t i = 0; i < num && (start + i) < dst_arr.size(); ++i) {
            GuestAddr obj = 0;
            if (pp_arr != 0) tc.Arena().ReadValue(pp_arr + i * 4u, obj);
            dst_arr[start + i] = obj;
        }
    };

    switch (slot) {
        case 7: // VSSetConstantBuffers
        case 119: { // VSSetConstantBuffers1
            std::lock_guard<std::mutex> lock(mutex_);
            read_obj_array(a3, a1, a2, pipeline_.vs_cbs);
            return;
        }
        case 8: { // PSSetShaderResources
            std::lock_guard<std::mutex> lock(mutex_);
            read_obj_array(a3, a1, a2, pipeline_.ps_srvs);
            return;
        }
        case 9: { // PSSetShader
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.ps = a1;
            return;
        }
        case 10: { // PSSetSamplers
            std::lock_guard<std::mutex> lock(mutex_);
            read_obj_array(a3, a1, a2, pipeline_.ps_samplers);
            return;
        }
        case 11: { // VSSetShader
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.vs = a1;
            return;
        }
        case 12: { // DrawIndexed(IndexCount, StartIndex, BaseVertex)
            draw_indexed_calls_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(mutex_);
            pending_frame_.draw_indexed_calls++;
            pending_frame_.total_indices += a1;
            RecordDrawBindingsLocked();
            RasterizeDrawLocked(true, a1, a2, static_cast<int32_t>(a3));
            return;
        }
        case 13: { // Draw(VertexCount, StartVertex)
            draw_calls_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(mutex_);
            pending_frame_.draw_calls++;
            pending_frame_.total_vertices += a1;
            RecordDrawBindingsLocked();
            RasterizeDrawLocked(false, a1, a2, 0);
            return;
        }
        case 14: {
            // Map(pResource, Subresource, MapType, MapFlags, pMappedResource)
            const GuestAddr res_va = a1;
            const uint32_t subres = a2;
            const uint32_t map_type = a3;
            const GuestAddr p_mapped = tc.ReadArgU32(5);
            if (p_mapped == 0) {
                tc.SetReturnU32(E_FAIL);
                return;
            }

            uint32_t byte_size = 0x4000u;
            uint32_t row_pitch = 0x1000u;
            uint32_t depth_pitch = 0x4000u;
            std::vector<uint8_t> prefill;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto bit = buffers_.find(res_va);
                if (bit != buffers_.end()) {
                    byte_size = std::max(16u, bit->second.byte_width);
                    row_pitch = byte_size;
                    depth_pitch = byte_size;
                    if (map_type != D3D11_MAP_WRITE_DISCARD) {
                        prefill = bit->second.data;
                    }
                } else {
                    auto tit = textures_.find(res_va);
                    if (tit != textures_.end()) {
                        const uint32_t bpp = BytesPerPixel(tit->second.format);
                        row_pitch = tit->second.width * bpp;
                        depth_pitch = row_pitch * tit->second.height;
                        byte_size = std::max(16u, depth_pitch);
                        if (map_type != D3D11_MAP_WRITE_DISCARD) {
                            prefill = tit->second.pixels;
                        }
                    }
                }
            }

            bool arena_alloc = false;
            const GuestAddr data_va = AllocStaging(byte_size, arena_alloc);
            if (data_va == 0) {
                tc.SetReturnU32(E_FAIL);
                return;
            }
            if (!prefill.empty()) {
                const size_t copy_n = std::min(prefill.size(), static_cast<size_t>(byte_size));
                tc.Arena().WriteDirect(data_va, prefill.data(), copy_n);
            }
            const uint32_t mapped[3] = {data_va, row_pitch, depth_pitch};
            tc.Arena().WriteDirect(p_mapped, mapped, sizeof(mapped));

            const uint64_t map_key = (static_cast<uint64_t>(res_va) << 32) | subres;
            std::lock_guard<std::mutex> lock(mutex_);
            active_maps_[map_key] = ActiveMap{
                res_va, subres, data_va, row_pitch, depth_pitch, byte_size, map_type, arena_alloc
            };
            tc.SetReturnU32(S_OK);
            return;
        }
        case 15: {
            // Unmap(pResource, Subresource)
            const uint64_t map_key = (static_cast<uint64_t>(a1) << 32) | a2;
            ActiveMap am{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = active_maps_.find(map_key);
                if (it != active_maps_.end()) {
                    am = it->second;
                    active_maps_.erase(it);
                    found = true;
                }
            }
            if (found) {
                std::vector<uint8_t> tmp(am.byte_size, 0u);
                tc.Arena().Read(am.guest_va, tmp.data(), am.byte_size);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto bit = buffers_.find(am.resource_va);
                    if (bit != buffers_.end()) {
                        const size_t n = std::min(bit->second.data.size(), tmp.size());
                        std::memcpy(bit->second.data.data(), tmp.data(), n);
                        uint32_t nz = 0;
                        CountNonZero(bit->second.data, bit->second.has_nonzero_data, nz);
                    } else {
                        auto tit = textures_.find(am.resource_va);
                        if (tit != textures_.end()) {
                            const size_t n = std::min(tit->second.pixels.size(), tmp.size());
                            std::memcpy(tit->second.pixels.data(), tmp.data(), n);
                            CountNonZero(tit->second.pixels, tit->second.has_nonzero_data, tit->second.nonzero_bytes);
                        }
                    }
                }
                FreeStaging(am.guest_va, am.byte_size, am.arena_allocated);
            }
            return;
        }
        case 16: // PSSetConstantBuffers
        case 123: { // PSSetConstantBuffers1
            std::lock_guard<std::mutex> lock(mutex_);
            read_obj_array(a3, a1, a2, pipeline_.ps_cbs);
            return;
        }
        case 17: { // IASetInputLayout
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.input_layout = a1;
            return;
        }
        case 18: { // IASetVertexBuffers(start, num, ppVBs, pStrides, pOffsets)
            const GuestAddr p_strides = tc.ReadArgU32(4);
            const GuestAddr p_offsets = tc.ReadArgU32(5);
            std::lock_guard<std::mutex> lock(mutex_);
            for (uint32_t i = 0; i < a2 && (a1 + i) < pipeline_.vbs.size(); ++i) {
                uint32_t vb = 0, stride = 0, off = 0;
                if (a3 != 0) tc.Arena().ReadValue(a3 + i * 4u, vb);
                if (p_strides != 0) tc.Arena().ReadValue(p_strides + i * 4u, stride);
                if (p_offsets != 0) tc.Arena().ReadValue(p_offsets + i * 4u, off);
                pipeline_.vbs[a1 + i] = vb;
                pipeline_.vb_strides[a1 + i] = stride;
                pipeline_.vb_offsets[a1 + i] = off;
            }
            return;
        }
        case 19: { // IASetIndexBuffer(pIB, Format, Offset)
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.ib = a1;
            pipeline_.ib_format = a2;
            pipeline_.ib_offset = a3;
            return;
        }
        case 20: { // DrawIndexedInstanced(IndexCountPerInst, InstCount, ...)
            draw_indexed_calls_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(mutex_);
            pending_frame_.draw_indexed_calls++;
            pending_frame_.total_indices += static_cast<uint64_t>(a1) * std::max(1u, a2);
            RecordDrawBindingsLocked();
            return;
        }
        case 21: { // DrawInstanced(VertCountPerInst, InstCount, ...)
            draw_calls_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(mutex_);
            pending_frame_.draw_calls++;
            pending_frame_.total_vertices += static_cast<uint64_t>(a1) * std::max(1u, a2);
            RecordDrawBindingsLocked();
            return;
        }
        case 24: { // IASetPrimitiveTopology
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.topology = a1;
            return;
        }
        case 25: { // VSSetShaderResources
            std::lock_guard<std::mutex> lock(mutex_);
            read_obj_array(a3, a1, a2, pipeline_.vs_srvs);
            return;
        }
        case 29: { // GetData(pAsync, pData, DataSize, Flags)
            if (a2 != 0 && a3 >= 4) {
                const uint32_t done = 1u;
                tc.Arena().WriteValue(a2, done);
            }
            tc.SetReturnU32(S_OK);
            return;
        }
        case 33: { // OMSetRenderTargets(numViews, ppRTVs, pDSV)
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.rtvs.fill(0);
            read_obj_array(a2, 0, a1, pipeline_.rtvs);
            pipeline_.dsv = a3;
            return;
        }
        case 35: { // OMSetBlendState
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.blend_state = a1;
            return;
        }
        case 36: { // OMSetDepthStencilState
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.depth_stencil_state = a1;
            return;
        }
        case 43: { // RSSetState
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.rasterizer_state = a1;
            return;
        }
        case 44: { // RSSetViewports(num, pViewports)
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.viewports.clear();
            for (uint32_t i = 0; i < a1 && i < 16 && a2 != 0; ++i) {
                Viewport vp;
                tc.Arena().Read(a2 + i * sizeof(Viewport), &vp, sizeof(Viewport));
                pipeline_.viewports.push_back(vp);
            }
            return;
        }
        case 45: { // RSSetScissorRects(num, pRects)
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_.scissors.clear();
            for (uint32_t i = 0; i < a1 && i < 16 && a2 != 0; ++i) {
                ScissorRect rc;
                tc.Arena().Read(a2 + i * sizeof(ScissorRect), &rc, sizeof(ScissorRect));
                pipeline_.scissors.push_back(rc);
            }
            return;
        }
        case 46: { // CopySubresourceRegion(pDst, DstSubres, DstX, DstY, DstZ, pSrc, SrcSubres, pSrcBox)
            const GuestAddr dst_va = a1;
            const uint32_t dst_x = a3;
            const uint32_t dst_y = tc.ReadArgU32(4);
            const GuestAddr src_va = tc.ReadArgU32(6);
            const GuestAddr p_src_box = tc.ReadArgU32(8);
            std::lock_guard<std::mutex> lock(mutex_);
            auto st = textures_.find(src_va);
            auto dt = textures_.find(dst_va);
            if (st != textures_.end() && dt != textures_.end() &&
                !st->second.pixels.empty() && !dt->second.pixels.empty()) {
                uint32_t sx0 = 0, sy0 = 0;
                uint32_t sx1 = st->second.width, sy1 = st->second.height;
                if (p_src_box != 0) {
                    uint32_t box[6]{};
                    tc.Arena().Read(p_src_box, box, sizeof(box));
                    sx0 = std::min(box[0], st->second.width);
                    sy0 = std::min(box[1], st->second.height);
                    sx1 = std::min(box[3], st->second.width);
                    sy1 = std::min(box[4], st->second.height);
                }
                const uint32_t bpp = BytesPerPixel(dt->second.format);
                const uint32_t copy_w = (sx1 > sx0) ? std::min(sx1 - sx0, (dst_x < dt->second.width) ? (dt->second.width - dst_x) : 0u) : 0u;
                const uint32_t copy_h = (sy1 > sy0) ? std::min(sy1 - sy0, (dst_y < dt->second.height) ? (dt->second.height - dst_y) : 0u) : 0u;
                const size_t src_pitch = static_cast<size_t>(st->second.width) * bpp;
                const size_t dst_pitch = static_cast<size_t>(dt->second.width) * bpp;
                for (uint32_t row = 0; row < copy_h; ++row) {
                    const size_t src_off = static_cast<size_t>(sy0 + row) * src_pitch + static_cast<size_t>(sx0) * bpp;
                    const size_t dst_off = static_cast<size_t>(dst_y + row) * dst_pitch + static_cast<size_t>(dst_x) * bpp;
                    const size_t row_bytes = static_cast<size_t>(copy_w) * bpp;
                    if (src_off + row_bytes <= st->second.pixels.size() &&
                        dst_off + row_bytes <= dt->second.pixels.size()) {
                        std::memcpy(dt->second.pixels.data() + dst_off, st->second.pixels.data() + src_off, row_bytes);
                    }
                }
                CountNonZero(dt->second.pixels, dt->second.has_nonzero_data, dt->second.nonzero_bytes);
                return;
            }
            auto sb = buffers_.find(src_va);
            auto db = buffers_.find(dst_va);
            if (sb != buffers_.end() && db != buffers_.end()) {
                uint32_t sx0 = 0, sx1 = static_cast<uint32_t>(sb->second.data.size());
                if (p_src_box != 0) {
                    uint32_t box[6]{};
                    tc.Arena().Read(p_src_box, box, sizeof(box));
                    sx0 = std::min<uint32_t>(box[0], static_cast<uint32_t>(sb->second.data.size()));
                    sx1 = std::min<uint32_t>(box[3], static_cast<uint32_t>(sb->second.data.size()));
                }
                if (sx1 > sx0 && dst_x < db->second.data.size()) {
                    const size_t n = std::min<size_t>(sx1 - sx0, db->second.data.size() - dst_x);
                    std::memcpy(db->second.data.data() + dst_x, sb->second.data.data() + sx0, n);
                    uint32_t nz = 0;
                    CountNonZero(db->second.data, db->second.has_nonzero_data, nz);
                }
            }
            return;
        }
        case 47: { // CopyResource(pDst, pSrc)
            std::lock_guard<std::mutex> lock(mutex_);
            auto st = textures_.find(a2);
            auto dt = textures_.find(a1);
            if (st != textures_.end() && dt != textures_.end()) {
                const size_t n = std::min(st->second.pixels.size(), dt->second.pixels.size());
                std::memcpy(dt->second.pixels.data(), st->second.pixels.data(), n);
                CountNonZero(dt->second.pixels, dt->second.has_nonzero_data, dt->second.nonzero_bytes);
                return;
            }
            auto sb = buffers_.find(a2);
            auto db = buffers_.find(a1);
            if (sb != buffers_.end() && db != buffers_.end()) {
                const size_t n = std::min(sb->second.data.size(), db->second.data.size());
                std::memcpy(db->second.data.data(), sb->second.data.data(), n);
                uint32_t nz = 0;
                CountNonZero(db->second.data, db->second.has_nonzero_data, nz);
            }
            return;
        }
        case 48: {
            // UpdateSubresource(pDst, Subres, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch)
            const GuestAddr dst_va = a1;
            const GuestAddr p_box = a3;
            const GuestAddr p_src = tc.ReadArgU32(4);
            const uint32_t src_row_pitch = tc.ReadArgU32(5);
            if (p_src == 0) return;

            std::lock_guard<std::mutex> lock(mutex_);
            auto bit = buffers_.find(dst_va);
            if (bit != buffers_.end()) {
                uint32_t left = 0, right = bit->second.byte_width;
                if (p_box != 0) {
                    tc.Arena().ReadValue(p_box + 0, left);
                    tc.Arena().ReadValue(p_box + 12, right);
                }
                if (left < right && right <= bit->second.data.size()) {
                    tc.Arena().Read(p_src, bit->second.data.data() + left, right - left);
                    uint32_t nz = 0;
                    CountNonZero(bit->second.data, bit->second.has_nonzero_data, nz);
                }
                return;
            }
            auto tit = textures_.find(dst_va);
            if (tit != textures_.end() && !tit->second.pixels.empty()) {
                const uint32_t bpp = BytesPerPixel(tit->second.format);
                uint32_t left = 0, top = 0, right = tit->second.width, bottom = tit->second.height;
                if (p_box != 0) {
                    tc.Arena().ReadValue(p_box + 0, left);
                    tc.Arena().ReadValue(p_box + 4, top);
                    tc.Arena().ReadValue(p_box + 12, right);
                    tc.Arena().ReadValue(p_box + 16, bottom);
                }
                right = std::min(right, tit->second.width);
                bottom = std::min(bottom, tit->second.height);
                const uint32_t dst_pitch = tit->second.width * bpp;
                const uint32_t copy_w = (right > left) ? (right - left) * bpp : 0u;
                const uint32_t pitch = src_row_pitch ? src_row_pitch : copy_w;
                if (copy_w > 0) {
                    for (uint32_t y = top; y < bottom; ++y) {
                        const uint32_t src_off = (y - top) * pitch;
                        const uint32_t dst_off = y * dst_pitch + left * bpp;
                        if (dst_off + copy_w <= tit->second.pixels.size()) {
                            tc.Arena().Read(p_src + src_off, tit->second.pixels.data() + dst_off, copy_w);
                        }
                    }
                    CountNonZero(tit->second.pixels, tit->second.has_nonzero_data, tit->second.nonzero_bytes);
                }
            }
            return;
        }
        case 50: {
            // ClearRenderTargetView(pRTV, ColorRGBA[4])
            float rgba[4]{};
            if (a2 != 0) {
                tc.Arena().Read(a2, rgba, sizeof(rgba));
            }
            clear_rtv_calls_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(mutex_);
            pending_frame_.clears.push_back(ClearColor{rgba[0], rgba[1], rgba[2], rgba[3]});
            auto vit = views_.find(a1);
            if (vit != views_.end()) {
                auto tit = textures_.find(vit->second.resource_va);
                if (tit != textures_.end() && !tit->second.pixels.empty() &&
                    (tit->second.format == 87 || tit->second.format == 88 ||
                     tit->second.format == 91 || tit->second.format == 28 ||
                     tit->second.format == 29)) {
                    const bool is_bgra = (tit->second.format == 87 || tit->second.format == 88 ||
                                          tit->second.format == 91);
                    const uint8_t b0 = FloatToU8(is_bgra ? rgba[2] : rgba[0]);
                    const uint8_t b1 = FloatToU8(rgba[1]);
                    const uint8_t b2 = FloatToU8(is_bgra ? rgba[0] : rgba[2]);
                    const uint8_t b3 = FloatToU8(rgba[3]);
                    const uint32_t px = static_cast<uint32_t>(b0) |
                                        (static_cast<uint32_t>(b1) << 8) |
                                        (static_cast<uint32_t>(b2) << 16) |
                                        (static_cast<uint32_t>(b3) << 24);
                    uint32_t* p32 = reinterpret_cast<uint32_t*>(tit->second.pixels.data());
                    const size_t count = tit->second.pixels.size() / 4;
                    std::fill(p32, p32 + count, px);
                    tit->second.has_nonzero_data = (px != 0);
                    tit->second.nonzero_bytes = px != 0 ? static_cast<uint32_t>(tit->second.pixels.size()) : 0u;
                }
            }
            return;
        }
        case 110: { // ClearState
            std::lock_guard<std::mutex> lock(mutex_);
            pipeline_ = PipelineState{};
            return;
        }
        case 111: // Flush
            return;
        case 112: // GetType -> D3D11_DEVICE_CONTEXT_IMMEDIATE (0)
            tc.SetReturnU32(0u);
            return;
        case 113: // GetContextFlags
            tc.SetReturnU32(0u);
            return;
        default:
            tc.SetReturnU32(S_OK);
            return;
    }
}

void D3D11Hle::HandleSwapChainSlot(const char* /*tag*/, GuestAddr this_va, uint32_t slot, ThunkCallContext& tc) {
    const uint32_t a1 = tc.ReadArgU32(1);
    const uint32_t a2 = tc.ReadArgU32(2);
    const uint32_t a3 = tc.ReadArgU32(3);
    const GuestAddr lr = tc.Cpu().Lr();

    if (slot == 0) {
        if (a2 != 0) tc.Arena().WriteValue(a2, this_va);
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 7) {
        // GetDevice(this, riid, ppDevice)
        if (a2 != 0) tc.Arena().WriteValue(a2, primary_device_va_);
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 8 || slot == 22) {
        // Present(SyncInterval, Flags) / Present1(SyncInterval, Flags, pPresentParams)
        SwapChainState sc_copy{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = swapchains_.find(this_va);
            if (it != swapchains_.end()) {
                sc_copy = it->second;
            }
        }
        PerformPresent(sc_copy, a1, a2, slot == 22, lr);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = swapchains_.find(this_va);
            if (it != swapchains_.end()) {
                it->second.present_count = sc_copy.present_count;
                it->second.sync_refresh_count = sc_copy.sync_refresh_count;
                it->second.last_present_refresh = sc_copy.last_present_refresh;
                it->second.last_present_qpc = sc_copy.last_present_qpc;
            }
        }
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 9) {
        // GetBuffer(this, Buffer, riid, ppSurface)
        GuestAddr bb_va = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = swapchains_.find(this_va);
            if (it != swapchains_.end()) {
                bb_va = it->second.backbuffer_tex_va;
            }
        }
        if (bb_va == 0) {
            bb_va = AllocComObject("ID3D11Texture2D", 16);
        }
        if (a3 != 0) tc.Arena().WriteValue(a3, bb_va);
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 12) {
        // GetDesc(this, pDesc) - 60 bytes
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = swapchains_.find(this_va);
        if (it != swapchains_.end() && a1 != 0) {
            const auto& sc = it->second;
            const uint32_t d[15] = {
                sc.width, sc.height, 60u, 1u, sc.format, 0u, 0u,
                1u, 0u, 0x20u, sc.buffer_count, sc.hwnd, 1u, sc.swap_effect, sc.flags
            };
            tc.Arena().WriteDirect(a1, d, sizeof(d));
        }
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 13) {
        // ResizeBuffers(this, BufCount, W, H, NewFmt, Flags)
        const uint32_t flags = tc.ReadArgU32(5);
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = swapchains_.find(this_va);
        if (it != swapchains_.end()) {
            if (a1 != 0) it->second.buffer_count = a1;
            if (a2 != 0) it->second.width = a2;
            if (a3 != 0) it->second.height = a3;
            const uint32_t new_fmt = tc.ReadArgU32(4);
            if (new_fmt != 0) it->second.format = new_fmt;
            it->second.flags = flags;
            auto tit = textures_.find(it->second.backbuffer_tex_va);
            if (tit != textures_.end()) {
                tit->second.width = it->second.width;
                tit->second.height = it->second.height;
                tit->second.format = it->second.format;
                tit->second.pixels.assign(
                    static_cast<size_t>(it->second.width) * it->second.height * BytesPerPixel(it->second.format), 0u);
            }
        }
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 15) {
        // GetContainingOutput(ppOutput)
        const GuestAddr fake_out = AllocComObject("IDXGIOutput", 24);
        if (a1 != 0) tc.Arena().WriteValue(a1, fake_out);
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 16) {
        // GetFrameStatistics(this, pStats) - 32 bytes aligned on ARM32
        const int64_t now_qpc = kernel_->QueryQpcTicks();
        const uint32_t cur_refresh = static_cast<uint32_t>(now_qpc / kRefreshPeriodTicks) + 1u;
        uint32_t present_cnt = 0;
        uint32_t present_refresh = cur_refresh;
        uint32_t sync_refresh = cur_refresh;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = swapchains_.find(this_va);
            if (it != swapchains_.end()) {
                it->second.sync_refresh_count = std::max(it->second.sync_refresh_count, cur_refresh);
                present_cnt = it->second.present_count;
                sync_refresh = it->second.sync_refresh_count;
                present_refresh = (present_cnt > 0) ? it->second.last_present_refresh : sync_refresh;
            }
        }
        if (a1 != 0) {
            struct DxgiFrameStatistics {
                uint32_t present_count;
                uint32_t present_refresh_count;
                uint32_t sync_refresh_count;
                uint32_t pad;
                int64_t sync_qpc_time;
                int64_t sync_gpu_time;
            } stats{present_cnt, present_refresh, sync_refresh, 0u, now_qpc, now_qpc};
            tc.Arena().WriteDirect(a1, &stats, sizeof(stats));
        }
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 17) {
        // GetLastPresentCount(this, pLastPresentCount)
        uint32_t last = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = swapchains_.find(this_va);
            if (it != swapchains_.end()) {
                last = it->second.present_count;
            }
        }
        if (a1 != 0) tc.Arena().WriteValue(a1, last);
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 18) {
        // GetDesc1(this, pDesc1) - 48 bytes
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = swapchains_.find(this_va);
        if (it != swapchains_.end() && a1 != 0) {
            const auto& sc = it->second;
            const uint32_t d[12] = {
                sc.width, sc.height, sc.format, 0u, 1u, 0u,
                0x20u, sc.buffer_count, 0u, sc.swap_effect, 0u, sc.flags
            };
            tc.Arena().WriteDirect(a1, d, sizeof(d));
        }
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 33) {
        // IDXGISwapChain2::GetFrameLatencyWaitableObject(this)
        uint32_t h = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = swapchains_.find(this_va);
            if (it != swapchains_.end()) {
                if (it->second.waitable_event_handle == 0) {
                    it->second.waitable_event_handle = kernel_->CreateSyntheticEvent(true, true);
                }
                h = it->second.waitable_event_handle;
            }
        }
        if (h == 0) {
            h = kernel_->CreateSyntheticEvent(true, true);
        }
        tc.SetReturnU32(h);
        return;
    }

    tc.SetReturnU32(S_OK);
}

void D3D11Hle::HandleFactorySlot(const char* tag, GuestAddr this_va, uint32_t slot, ThunkCallContext& tc) {
    const uint32_t a1 = tc.ReadArgU32(1);
    const uint32_t a2 = tc.ReadArgU32(2);
    const uint32_t a3 = tc.ReadArgU32(3);
    const GuestAddr lr = tc.Cpu().Lr();

    if (slot == 0) {
        if (a2 != 0) tc.Arena().WriteValue(a2, this_va);
        tc.SetReturnU32(S_OK);
        return;
    }
    if (slot == 7 || slot == 12) {
        // EnumAdapters / EnumAdapters1
        if (a1 == 0) {
            const GuestAddr fake_adapter = AllocComObject("IDXGIAdapter1", 16);
            if (a2 != 0) tc.Arena().WriteValue(a2, fake_adapter);
            tc.SetReturnU32(S_OK);
        } else {
            tc.SetReturnU32(DXGI_ERROR_NOT_FOUND);
        }
        return;
    }

    auto read_desc1 = [&](GuestAddr desc_ptr, uint32_t& w, uint32_t& h, uint32_t& fmt,
                          uint32_t& buf_cnt, uint32_t& swap_eff, uint32_t& flags) {
        if (desc_ptr == 0) return;
        tc.Arena().ReadValue(desc_ptr + 0x00, w);
        tc.Arena().ReadValue(desc_ptr + 0x04, h);
        tc.Arena().ReadValue(desc_ptr + 0x08, fmt);
        tc.Arena().ReadValue(desc_ptr + 0x1C, buf_cnt);
        tc.Arena().ReadValue(desc_ptr + 0x24, swap_eff);
        tc.Arena().ReadValue(desc_ptr + 0x2C, flags);
    };

    if (slot == 10) {
        // CreateSwapChain(this, pDevice, pDesc, ppSwapChain)
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        uint32_t w = 0, h = 0, fmt = 0, buf_cnt = 0, hwnd = 0, windowed = 0, swap_eff = 0, flags = 0;
        if (a2 != 0) {
            tc.Arena().ReadValue(a2 + 0x00, w);
            tc.Arena().ReadValue(a2 + 0x04, h);
            tc.Arena().ReadValue(a2 + 0x10, fmt);
            tc.Arena().ReadValue(a2 + 0x28, buf_cnt);
            tc.Arena().ReadValue(a2 + 0x2C, hwnd);
            tc.Arena().ReadValue(a2 + 0x30, windowed);
            tc.Arena().ReadValue(a2 + 0x34, swap_eff);
            tc.Arena().ReadValue(a2 + 0x38, flags);
        }
        const GuestAddr sc_va = CreateSwapChainObject(a1, w, h, fmt, buf_cnt, hwnd, swap_eff, flags);
        if (a3 != 0) tc.Arena().WriteValue(a3, sc_va);
        std::ostringstream oss;
        oss << "[HLE-GFX] " << tag << "::CreateSwapChain(dev=0x" << std::hex << a1
            << " desc={w=" << std::dec << w << ", h=" << h
            << ", fmt=" << fmt << ", bufCnt=" << buf_cnt
            << ", hwnd=0x" << std::hex << hwnd
            << ", windowed=" << std::dec << windowed
            << ", swapEffect=" << swap_eff
            << ", flags=0x" << std::hex << flags << "}"
            << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> 0x" << sc_va << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    if (slot == 15 || slot == 16 || slot == 24) {
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        const char* fn_name = (slot == 15) ? "CreateSwapChainForHwnd"
                             : (slot == 16) ? "CreateSwapChainForCoreWindow"
                                            : "CreateSwapChainForComposition";
        const GuestAddr desc_ptr = (slot == 24) ? a2 : a3;
        const GuestAddr pp_sc = (slot == 15) ? tc.ReadArgU32(6)
                               : (slot == 16) ? tc.ReadArgU32(5)
                                              : tc.ReadArgU32(4);
        const uint32_t hwnd = (slot == 15) ? a2 : 0u;
        uint32_t w = 0, h = 0, fmt = 0, buf_cnt = 0, swap_eff = 0, flags = 0;
        read_desc1(desc_ptr, w, h, fmt, buf_cnt, swap_eff, flags);
        const GuestAddr sc_va = CreateSwapChainObject(a1, w, h, fmt, buf_cnt, hwnd, swap_eff, flags);
        if (pp_sc != 0) tc.Arena().WriteValue(pp_sc, sc_va);
        std::ostringstream oss;
        oss << "[HLE-GFX] " << tag << "::" << fn_name << "(dev=0x" << std::hex << a1
            << " desc1={w=" << std::dec << w << ", h=" << h
            << ", fmt=" << fmt << ", bufCnt=" << buf_cnt
            << ", swapEffect=" << swap_eff
            << ", flags=0x" << std::hex << flags << "}"
            << ", lr=" << kernel_->SymbolizeAddress(lr) << ") -> 0x" << sc_va << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
        return;
    }

    tc.SetReturnU32(S_OK);
}

bool D3D11Hle::Install(Nt32Kernel& kernel, GuestArena& arena, ThunkRegistry& thunks) {
    kernel_ = &kernel;
    arena_ = &arena;
    thunks_ = &thunks;

    if (arena.ReserveAndCommit(kD3D11ComPoolBase, kD3D11ComPoolSize,
                               kPageRead | kPageWrite) != STATUS_SUCCESS) {
        Logger::Instance().Log(LogTag::THUNK, "D3D11Hle: failed to reserve/commit D3D11 COM pool");
        return false;
    }

    thunks.EnableDll("hle_d3d11.dll");
    auto& hle = kernel.HlePatcher();

    hle.RegisterExportHook("dxgi.dll", "CreateDXGIFactory", [this](ThunkCallContext& tc) {
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        const GuestAddr pp_factory = tc.ReadArgU32(1);
        const GuestAddr fake = AllocComObject("IDXGIFactory", 20);
        if (pp_factory != 0) tc.Arena().WriteValue(pp_factory, fake);
        std::ostringstream oss;
        oss << "[HLE-GFX] dxgi.dll!CreateDXGIFactory(riid=" << FormatGuid(tc.Arena(), tc.ReadArgU32(0))
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> 0x" << std::hex << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("dxgi.dll", "CreateDXGIFactory1", [this](ThunkCallContext& tc) {
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        const GuestAddr pp_factory = tc.ReadArgU32(1);
        const GuestAddr fake = AllocComObject("IDXGIFactory1", 20);
        if (pp_factory != 0) tc.Arena().WriteValue(pp_factory, fake);
        std::ostringstream oss;
        oss << "[HLE-GFX] dxgi.dll!CreateDXGIFactory1(riid=" << FormatGuid(tc.Arena(), tc.ReadArgU32(0))
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> 0x" << std::hex << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("dxgi.dll", "CreateDXGIFactory2", [this](ThunkCallContext& tc) {
        dxgi_calls_.fetch_add(1, std::memory_order_release);
        const uint32_t flags = tc.ReadArgU32(0);
        const GuestAddr pp_factory = tc.ReadArgU32(2);
        const GuestAddr fake = AllocComObject("IDXGIFactory2", 28);
        if (pp_factory != 0) tc.Arena().WriteValue(pp_factory, fake);
        std::ostringstream oss;
        oss << "[HLE-GFX] dxgi.dll!CreateDXGIFactory2(flags=0x" << std::hex << flags
            << ", riid=" << FormatGuid(tc.Arena(), tc.ReadArgU32(1))
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> 0x" << std::hex << fake << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("d3d11.dll", "D3D11CoreCreateDevice", [this](ThunkCallContext& tc) {
        d3d11_calls_.fetch_add(1, std::memory_order_release);
        std::ostringstream oss;
        oss << "[HLE-GFX] d3d11.dll!D3D11CoreCreateDevice(lr="
            << kernel_->SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("d3d11.dll", "D3D11CreateDevice", [this](ThunkCallContext& tc) {
        d3d11_calls_.fetch_add(1, std::memory_order_release);
        const uint32_t driver_type = tc.ReadArgU32(1);
        const uint32_t flags = tc.ReadArgU32(3);
        const uint32_t sdk_ver = tc.ReadArgU32(6);
        const uint32_t pp_dev = tc.ReadArgU32(7);
        const uint32_t p_fl = tc.ReadArgU32(8);
        const uint32_t pp_ctx = tc.ReadArgU32(9);

        GuestAddr fake_ctx = 0;
        const GuestAddr fake_dev = EnsureDeviceObjects(flags, fake_ctx);
        if (pp_dev != 0) tc.Arena().WriteValue(pp_dev, fake_dev);
        if (pp_ctx != 0) tc.Arena().WriteValue(pp_ctx, fake_ctx);
        if (p_fl != 0) tc.Arena().WriteValue(p_fl, D3D_FL_11_0);

        std::ostringstream oss;
        oss << "[HLE-GFX] d3d11.dll!D3D11CreateDevice(driverType=" << std::dec << driver_type
            << ", flags=0x" << std::hex << flags
            << ", sdkVer=" << std::dec << sdk_ver
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> dev=0x" << std::hex << fake_dev
            << " ctx=0x" << fake_ctx << " (FL_11_0, S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    hle.RegisterExportHook("d3d11.dll", "D3D11CreateDeviceAndSwapChain", [this](ThunkCallContext& tc) {
        d3d11_calls_.fetch_add(1, std::memory_order_release);
        const uint32_t flags = tc.ReadArgU32(3);
        const uint32_t sc_desc_ptr = tc.ReadArgU32(7);
        const uint32_t pp_sc = tc.ReadArgU32(8);
        const uint32_t pp_dev = tc.ReadArgU32(9);
        const uint32_t p_fl = tc.ReadArgU32(10);
        const uint32_t pp_ctx = tc.ReadArgU32(11);

        uint32_t w = 1440, h = 2560, fmt = 87, buf_cnt = 3, hwnd = 0, swap_eff = 4, sc_flags = 0;
        if (sc_desc_ptr != 0) {
            tc.Arena().ReadValue(sc_desc_ptr + 0x00, w);
            tc.Arena().ReadValue(sc_desc_ptr + 0x04, h);
            tc.Arena().ReadValue(sc_desc_ptr + 0x10, fmt);
            tc.Arena().ReadValue(sc_desc_ptr + 0x28, buf_cnt);
            tc.Arena().ReadValue(sc_desc_ptr + 0x2C, hwnd);
            tc.Arena().ReadValue(sc_desc_ptr + 0x34, swap_eff);
            tc.Arena().ReadValue(sc_desc_ptr + 0x38, sc_flags);
        }

        GuestAddr fake_ctx = 0;
        const GuestAddr fake_dev = EnsureDeviceObjects(flags, fake_ctx);
        const GuestAddr fake_sc = CreateSwapChainObject(fake_dev, w, h, fmt, buf_cnt, hwnd, swap_eff, sc_flags);
        if (pp_sc != 0) tc.Arena().WriteValue(pp_sc, fake_sc);
        if (pp_dev != 0) tc.Arena().WriteValue(pp_dev, fake_dev);
        if (pp_ctx != 0) tc.Arena().WriteValue(pp_ctx, fake_ctx);
        if (p_fl != 0) tc.Arena().WriteValue(p_fl, D3D_FL_11_0);

        std::ostringstream oss;
        oss << "[HLE-GFX] d3d11.dll!D3D11CreateDeviceAndSwapChain(" << std::dec << w << "x" << h
            << ", fmt=" << fmt << ", bufCnt=" << buf_cnt
            << ", lr=" << kernel_->SymbolizeAddress(tc.Cpu().Lr())
            << ") -> sc=0x" << std::hex << fake_sc << " dev=0x" << fake_dev
            << " ctx=0x" << fake_ctx << " (S_OK)";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        std::fprintf(stderr, "  %s\n", oss.str().c_str());
        tc.SetReturnU32(S_OK);
    });

    return true;
}

bool IsMultithreadGuid(const GuestArena& arena, GuestAddr riid_va) {
    if (riid_va == 0) return false;
    uint32_t d1 = 0;
    if (!arena.ReadValue(riid_va, d1)) return false;
    // ID3D10Multithread: {9B7E4E00-342C-4106-A19F-4F2704F689F0}
    // W10M UIXRender QI GUID: {F898B024-B5C8-42CD-A14F-AC5ADBF4BE22} (ID3D11Multithread / internal)
    return d1 == 0x9B7E4E00u || d1 == 0xF898B024u;
}

} // namespace ffubox::nt32
