#pragma once

#include "ffubox/guest_arena.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ffubox::nt32 {

class Nt32Kernel;

// Dedicated DXGI / D3D11 HLE module with host-side resource & pipeline state
// tracking, DXBC shader capture, per-frame render-pass profiling, and a
// PresentCallback hook for attaching a Vulkan / ANativeWindow swapchain.
class D3D11Hle {
public:
    using PresentCallback = std::function<void(const uint8_t* bgra,
                                               uint32_t width,
                                               uint32_t height,
                                               uint32_t present_count)>;

    D3D11Hle() = default;
    ~D3D11Hle();

    D3D11Hle(const D3D11Hle&) = delete;
    D3D11Hle& operator=(const D3D11Hle&) = delete;

    bool Install(Nt32Kernel& kernel, GuestArena& arena, ThunkRegistry& thunks);
    void SetPresentCallback(PresentCallback cb);

    struct ShaderRecord {
        bool is_pixel = false;
        uint32_t byte_size = 0;
        uint64_t hash = 0;
        bool has_dxbc_magic = false;
    };

    struct TextureRecord {
        GuestAddr guest_va = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t mip_levels = 0;
        uint32_t format = 0;
        uint32_t bind_flags = 0;
        bool is_backbuffer = false;
        bool has_nonzero_data = false;
        uint32_t byte_size = 0;
        uint32_t nonzero_bytes = 0;
    };

    struct ClearColor {
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
        float a = 0.0f;
    };

    struct BoundTextureInfo {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t format = 0;
        bool has_nonzero_data = false;
    };

    struct FrameSummary {
        uint32_t present_index = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<ClearColor> clears;
        uint32_t draw_calls = 0;
        uint32_t draw_indexed_calls = 0;
        uint64_t total_vertices = 0;
        uint64_t total_indices = 0;
        std::vector<BoundTextureInfo> bound_textures;
        std::vector<uint64_t> vs_hashes;
        std::vector<uint64_t> ps_hashes;
    };

    struct Stats {
        uint32_t dxgi_calls = 0;
        uint32_t d3d11_calls = 0;
        uint32_t present_count = 0;
        uint32_t draw_calls = 0;
        uint32_t draw_indexed_calls = 0;
        uint32_t clear_rtv_calls = 0;
        uint32_t buffers_created = 0;
        uint32_t textures_created = 0;
        uint32_t rtvs_created = 0;
        uint32_t srvs_created = 0;
        uint32_t vs_created = 0;
        uint32_t ps_created = 0;
        uint32_t input_layouts_created = 0;
        uint32_t blend_states_created = 0;
        uint32_t depth_stencil_states_created = 0;
        uint32_t rasterizer_states_created = 0;
        uint32_t sampler_states_created = 0;
        uint32_t queries_created = 0;
        uint32_t finite_vb_draws = 0;
        uint32_t nonfinite_vb_draws = 0;
        std::vector<ShaderRecord> unique_shaders;
        std::vector<TextureRecord> textures;
        std::vector<FrameSummary> frames;
    };

    Stats GetStats() const;
    uint32_t DrawIndexedCount() const { return draw_indexed_calls_.load(std::memory_order_acquire); }

private:
    struct BufferResource {
        uint32_t byte_width = 0;
        uint32_t usage = 0;
        uint32_t bind_flags = 0;
        uint32_t cpu_access_flags = 0;
        uint32_t misc_flags = 0;
        uint32_t structure_byte_stride = 0;
        std::vector<uint8_t> data;
        bool has_nonzero_data = false;
    };

    struct Texture2DResource {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t mip_levels = 1;
        uint32_t array_size = 1;
        uint32_t format = 0;
        uint32_t sample_count = 1;
        uint32_t sample_quality = 0;
        uint32_t usage = 0;
        uint32_t bind_flags = 0;
        uint32_t cpu_access_flags = 0;
        uint32_t misc_flags = 0;
        bool is_backbuffer = false;
        std::vector<uint8_t> pixels;
        bool has_nonzero_data = false;
        uint32_t nonzero_bytes = 0;
    };

    struct ViewResource {
        GuestAddr resource_va = 0;
        uint32_t format = 0;
        uint32_t view_dimension = 0;
        bool is_rtv = false;
        bool is_srv = false;
        bool is_dsv = false;
    };

    struct ShaderResource {
        bool is_pixel = false;
        std::vector<uint8_t> dxbc;
        uint64_t hash = 0;
        bool has_dxbc_magic = false;
    };

    struct InputElement {
        std::string semantic_name;
        uint32_t semantic_index = 0;
        uint32_t format = 0;
        uint32_t input_slot = 0;
        uint32_t aligned_byte_offset = 0;
        uint32_t input_slot_class = 0;
        uint32_t instance_data_step_rate = 0;
    };

    struct InputLayoutResource {
        std::vector<InputElement> elements;
    };

    struct StateBlob {
        std::vector<uint8_t> raw_desc;
    };

    struct Viewport {
        float top_left_x = 0.0f;
        float top_left_y = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
        float min_depth = 0.0f;
        float max_depth = 1.0f;
    };

    struct ScissorRect {
        int32_t left = 0;
        int32_t top = 0;
        int32_t right = 0;
        int32_t bottom = 0;
    };

    struct PipelineState {
        std::array<GuestAddr, 8> rtvs{};
        GuestAddr dsv = 0;
        std::array<GuestAddr, 16> ps_srvs{};
        std::array<GuestAddr, 16> vs_srvs{};
        std::array<GuestAddr, 16> vs_cbs{};
        std::array<GuestAddr, 16> ps_cbs{};
        std::array<GuestAddr, 8> vbs{};
        std::array<uint32_t, 8> vb_strides{};
        std::array<uint32_t, 8> vb_offsets{};
        GuestAddr ib = 0;
        uint32_t ib_format = 0;
        uint32_t ib_offset = 0;
        GuestAddr input_layout = 0;
        uint32_t topology = 0;
        GuestAddr vs = 0;
        GuestAddr ps = 0;
        GuestAddr blend_state = 0;
        GuestAddr rasterizer_state = 0;
        GuestAddr depth_stencil_state = 0;
        std::array<GuestAddr, 16> ps_samplers{};
        std::vector<Viewport> viewports;
        std::vector<ScissorRect> scissors;
    };

    struct ActiveMap {
        GuestAddr resource_va = 0;
        uint32_t subresource = 0;
        GuestAddr guest_va = 0;
        uint32_t row_pitch = 0;
        uint32_t depth_pitch = 0;
        uint32_t byte_size = 0;
        uint32_t map_type = 0;
        bool arena_allocated = false;
    };

    struct SwapChainState {
        GuestAddr swapchain_va = 0;
        GuestAddr device_va = 0;
        uint32_t width = 1440;
        uint32_t height = 2560;
        uint32_t format = 87; // DXGI_FORMAT_B8G8R8A8_UNORM
        uint32_t buffer_count = 3;
        uint32_t swap_effect = 4; // DXGI_SWAP_EFFECT_FLIP_DISCARD
        uint32_t flags = 0;
        uint32_t hwnd = 0;
        GuestAddr backbuffer_tex_va = 0;
        uint32_t waitable_event_handle = 0;
        uint32_t present_count = 0;
        uint32_t last_present_refresh = 0;
        uint32_t sync_refresh_count = 0;
        int64_t last_present_qpc = 0;
    };

    struct PendingFrame {
        std::vector<ClearColor> clears;
        uint32_t draw_calls = 0;
        uint32_t draw_indexed_calls = 0;
        uint64_t total_vertices = 0;
        uint64_t total_indices = 0;
        std::unordered_set<GuestAddr> bound_tex_vas;
        std::unordered_set<uint64_t> vs_hashes;
        std::unordered_set<uint64_t> ps_hashes;
    };

    GuestAddr GetOrCreateVtable(const char* tag, uint32_t num_slots);
    GuestAddr AllocComObject(const char* tag, uint32_t num_slots);
    GuestAddr AllocStaging(uint32_t byte_size, bool& out_arena_allocated);
    void FreeStaging(GuestAddr va, uint32_t byte_size, bool arena_allocated);

    GuestAddr CreateSwapChainObject(GuestAddr device_va,
                                    uint32_t w, uint32_t h, uint32_t fmt,
                                    uint32_t buf_cnt, uint32_t hwnd,
                                    uint32_t swap_eff, uint32_t flags);
    GuestAddr EnsureDeviceObjects(uint32_t creation_flags, GuestAddr& out_ctx);

    void HandleSlot(const char* tag, uint32_t slot, ThunkCallContext& tc);
    void HandleDeviceSlot(GuestAddr this_va, uint32_t slot, ThunkCallContext& tc);
    void HandleContextSlot(GuestAddr this_va, uint32_t slot, ThunkCallContext& tc);
    void HandleSwapChainSlot(const char* tag, GuestAddr this_va, uint32_t slot, ThunkCallContext& tc);
    void HandleFactorySlot(const char* tag, GuestAddr this_va, uint32_t slot, ThunkCallContext& tc);
    void HandleResourceSlot(const char* tag, GuestAddr this_va, uint32_t slot, ThunkCallContext& tc);
    void RecordDrawBindingsLocked();
    void RasterizeDrawLocked(bool indexed, uint32_t count, uint32_t start, int32_t base_vertex);
    void PerformPresent(SwapChainState& sc, uint32_t sync_interval, uint32_t flags, bool is_present1, GuestAddr lr);

    static uint64_t Fnv1a64(const uint8_t* data, size_t len);
    static uint32_t BytesPerPixel(uint32_t dxgi_format);
    static void CountNonZero(const std::vector<uint8_t>& buf, bool& out_has_nonzero, uint32_t& out_nonzero_bytes);

    Nt32Kernel* kernel_ = nullptr;
    GuestArena* arena_ = nullptr;
    ThunkRegistry* thunks_ = nullptr;

    uint32_t next_vtbl_off_ = 0x1000u;
    uint32_t next_obj_off_ = 0x10000u;
    uint32_t next_staging_off_ = 0;

    GuestAddr primary_device_va_ = 0;
    GuestAddr immediate_context_va_ = 0;
    uint32_t creation_flags_ = 0;
    uint32_t max_frame_latency_ = 1;

    std::atomic<uint32_t> dxgi_calls_{0};
    std::atomic<uint32_t> d3d11_calls_{0};
    std::atomic<uint32_t> present_count_{0};
    std::atomic<uint32_t> draw_calls_{0};
    std::atomic<uint32_t> draw_indexed_calls_{0};
    std::atomic<uint32_t> clear_rtv_calls_{0};
    std::atomic<uint32_t> finite_vb_draws_{0};
    std::atomic<uint32_t> nonfinite_vb_draws_{0};

    mutable std::mutex mutex_;
    PresentCallback present_cb_;

    std::unordered_map<std::string, GuestAddr> shared_vtbls_;
    std::unordered_map<std::string, uint32_t> slot_log_counts_;

    std::unordered_map<GuestAddr, BufferResource> buffers_;
    std::unordered_map<GuestAddr, Texture2DResource> textures_;
    std::unordered_map<GuestAddr, ViewResource> views_;
    std::unordered_map<GuestAddr, ShaderResource> shaders_;
    std::unordered_map<GuestAddr, InputLayoutResource> input_layouts_;
    std::unordered_map<GuestAddr, StateBlob> blend_states_;
    std::unordered_map<GuestAddr, StateBlob> depth_stencil_states_;
    std::unordered_map<GuestAddr, StateBlob> rasterizer_states_;
    std::unordered_map<GuestAddr, StateBlob> sampler_states_;
    std::unordered_map<GuestAddr, StateBlob> queries_;
    std::unordered_map<GuestAddr, SwapChainState> swapchains_;
    std::unordered_map<uint64_t, ActiveMap> active_maps_; // (res_va << 32) | subresource

    PipelineState pipeline_;
    PendingFrame pending_frame_;
    std::vector<FrameSummary> completed_frames_;
    std::vector<ShaderRecord> unique_shader_records_;
    std::unordered_set<uint64_t> seen_shader_hashes_;
};

} // namespace ffubox::nt32
