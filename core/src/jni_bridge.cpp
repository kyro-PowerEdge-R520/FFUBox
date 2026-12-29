#include "ffubox/guest_arena.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/apiset.h"
#include "ffubox/nt32/coreui_hle.h"
#include "ffubox/nt32/d3d11_hle.h"
#include "ffubox/nt32/nt_kernel.h"
#include "ffubox/nt32/pe_loader.h"
#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/prep/ffu_parser.h"
#include "ffubox/prep/fs_extract.h"
#include "ffubox/prep/profile_manifest.h"
#include "ffubox/prep/regf_reader.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/tier_detect.h"

#ifdef __ANDROID__
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <strings.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

std::mutex g_exec_mutex;
std::mutex g_surface_mutex;
ANativeWindow* g_native_window = nullptr;
uint32_t g_window_geom_w = 0;
uint32_t g_window_geom_h = 0;

std::mutex g_shell_ctl_mutex;
std::atomic<bool> g_shell_stop_requested{false};
std::atomic<bool> g_shell_running{false};
std::atomic<uint32_t> g_shell_frame_count{0};
std::atomic<uint32_t> g_shell_draw_indexed_count{0};
std::atomic<uint64_t> g_shell_last_nonzero_px{0};
std::atomic<int32_t> g_shell_last_blit_rc{-999};
std::atomic<uint32_t> g_shell_last_buf_w{0};
std::atomic<uint32_t> g_shell_last_buf_h{0};
std::atomic<uint64_t> g_extract_files_done{0};
std::atomic<uint64_t> g_extract_bytes_done{0};
ffubox::nt32::Nt32Kernel* g_active_shell_kernel = nullptr;
ffubox::nt32::CoreUiHle* g_active_shell_coreui = nullptr;

void BlitBgraToNativeWindow(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t pcnt) {
    if (!bgra || w == 0 || h == 0) {
        g_shell_last_blit_rc.store(-100, std::memory_order_release);
        return;
    }
    std::lock_guard<std::mutex> lk(g_surface_mutex);
    if (!g_native_window) {
        g_shell_last_blit_rc.store(-101, std::memory_order_release);
        if (pcnt == 1 || pcnt == 10) {
            ffubox::Logger::Instance().Log(ffubox::LogTag::LOADER, "[SURFACE] Blit skipped: g_native_window is null");
        }
        return;
    }
    if (g_window_geom_w != w || g_window_geom_h != h) {
        const int32_t geom_rc = ANativeWindow_setBuffersGeometry(
            g_native_window,
            static_cast<int32_t>(w),
            static_cast<int32_t>(h),
            WINDOW_FORMAT_RGBA_8888);
        if (geom_rc == 0) {
            g_window_geom_w = w;
            g_window_geom_h = h;
        } else {
            ffubox::Logger::Instance().Log(
                ffubox::LogTag::LOADER,
                "[SURFACE] ANativeWindow_setBuffersGeometry failed rc=" + std::to_string(geom_rc));
        }
    }
    ANativeWindow_Buffer buf{};
    const int32_t lock_rc = ANativeWindow_lock(g_native_window, &buf, nullptr);
    if (lock_rc != 0 || !buf.bits) {
        g_shell_last_blit_rc.store(lock_rc != 0 ? lock_rc : -102, std::memory_order_release);
        if (pcnt <= 3 || pcnt == 10 || pcnt == 28) {
            ffubox::Logger::Instance().Log(
                ffubox::LogTag::LOADER,
                "[SURFACE] ANativeWindow_lock failed rc=" + std::to_string(lock_rc));
        }
        return;
    }
    const uint32_t copy_w = std::min(w, static_cast<uint32_t>(buf.width > 0 ? buf.width : 0));
    const uint32_t copy_h = std::min(h, static_cast<uint32_t>(buf.height > 0 ? buf.height : 0));
    g_shell_last_buf_w.store(copy_w, std::memory_order_release);
    g_shell_last_buf_h.store(copy_h, std::memory_order_release);
    uint8_t* dst_base = static_cast<uint8_t*>(buf.bits);
    const size_t dst_stride_bytes = static_cast<size_t>(buf.stride) * 4u;
    for (uint32_t y = 0; y < copy_h; ++y) {
        const uint8_t* src_row = bgra + static_cast<size_t>(y) * w * 4u;
        uint8_t* dst_row = dst_base + static_cast<size_t>(y) * dst_stride_bytes;
        for (uint32_t x = 0; x < copy_w; ++x) {
            dst_row[x * 4u + 0u] = src_row[x * 4u + 2u]; // R <- B
            dst_row[x * 4u + 1u] = src_row[x * 4u + 1u]; // G <- G
            dst_row[x * 4u + 2u] = src_row[x * 4u + 0u]; // B <- R
            dst_row[x * 4u + 3u] = 0xFFu;                // A (opaque display)
        }
    }
    const int32_t post_rc = ANativeWindow_unlockAndPost(g_native_window);
    g_shell_last_blit_rc.store(post_rc, std::memory_order_release);
    if (pcnt == 1 || pcnt == 10 || post_rc != 0) {
        char sbuf[160];
        std::snprintf(sbuf, sizeof(sbuf),
                      "[SURFACE] Blit #%u: buf=%dx%d stride=%d fmt=%d post_rc=%d",
                      pcnt, buf.width, buf.height, buf.stride, buf.format, post_rc);
        ffubox::Logger::Instance().Log(ffubox::LogTag::LOADER, sbuf);
    }
}

std::string JStringToStdString(JNIEnv* env, jstring value) {
    if (!value) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (!chars) {
        return {};
    }
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}

std::string JsonEscape(const std::string& input) {
    std::ostringstream oss;
    for (unsigned char c : input) {
        switch (c) {
            case '"':  oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\b': oss << "\\b"; break;
            case '\f': oss << "\\f"; break;
            case '\n': oss << "\\n"; break;
            case '\r': oss << "\\r"; break;
            case '\t': oss << "\\t"; break;
            default:
                if (c < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    oss << "\\u00" << hex[(c >> 4) & 0xF] << hex[c & 0xF];
                } else {
                    oss << static_cast<char>(c);
                }
                break;
        }
    }
    return oss.str();
}

std::string AppendRecentLogsJson(const std::vector<std::string>& lines, size_t max_lines) {
    std::ostringstream oss;
    oss << "[";
    const size_t start = (lines.size() > max_lines) ? (lines.size() - max_lines) : 0;
    for (size_t i = start; i < lines.size(); ++i) {
        if (i > start) {
            oss << ",";
        }
        oss << "\"" << JsonEscape(lines[i]) << "\"";
    }
    oss << "]";
    return oss.str();
}

class RegfRegistryAdapter final : public ffubox::nt32::IRegistryReader {
public:
    bool Mount(const std::string& name, const std::string& path) {
        ffubox::prep::RegfHive hive;
        if (!hive.OpenFile(path)) {
            return false;
        }
        hives_[name] = std::move(hive);
        return true;
    }

    bool KeyExists(const std::string& hive, const std::string& subkey) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) {
            return false;
        }
        std::vector<std::string> sk;
        return it->second.EnumSubkeys(subkey, sk);
    }

    bool QueryValue(const std::string& hive,
                    const std::string& subkey,
                    const std::string& value_name,
                    uint32_t& out_type,
                    std::vector<uint8_t>& out_data) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) {
            return false;
        }
        std::vector<ffubox::prep::RegValueEntry> vals;
        if (!it->second.EnumValues(subkey, vals)) {
            return false;
        }
        for (const auto& v : vals) {
            if (strcasecmp(v.name.c_str(), value_name.c_str()) == 0) {
                out_type = v.type;
                out_data = v.data;
                return true;
            }
        }
        return false;
    }

    bool EnumSubkeys(const std::string& hive,
                     const std::string& subkey,
                     std::vector<std::string>& out_subkeys) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) {
            return false;
        }
        return it->second.EnumSubkeys(subkey, out_subkeys);
    }

    bool EnumValues(const std::string& hive,
                    const std::string& subkey,
                    std::vector<ValueEntry>& out_values) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) {
            return false;
        }
        std::vector<ffubox::prep::RegValueEntry> vals;
        if (!it->second.EnumValues(subkey, vals)) {
            return false;
        }
        out_values.clear();
        out_values.reserve(vals.size());
        for (auto& v : vals) {
            out_values.push_back(ValueEntry{std::move(v.name), v.type, std::move(v.data)});
        }
        return true;
    }

private:
    std::unordered_map<std::string, ffubox::prep::RegfHive> hives_;
};

class CasefoldIndex {
public:
    CasefoldIndex(const std::string& rootfs_dir, const std::string& casefold_path)
        : rootfs_dir_(rootfs_dir) {
        if (!casefold_path.empty()) {
            std::ifstream f(casefold_path);
            std::string line;
            while (std::getline(f, line)) {
                const auto tab = line.find('\t');
                if (tab == std::string::npos) continue;
                std::string key = line.substr(0, tab);
                std::string val = line.substr(tab + 1);
                if (!val.empty() && val.back() == '\r') val.pop_back();
                map_[std::move(key)] = std::move(val);
            }
        }
    }

    static std::string ToLower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    std::string Resolve(const std::string& rel_path) const {
        if (rootfs_dir_.empty() || rel_path.empty()) return {};
        std::string norm = rel_path;
        std::replace(norm.begin(), norm.end(), '\\', '/');
        while (!norm.empty() && norm.front() == '/') norm.erase(norm.begin());
        while (!norm.empty() && norm.back() == '/') norm.pop_back();
        if (norm.empty()) return {};

        std::error_code ec;
        const std::string lc = ToLower(norm);
        auto it = map_.find(lc);
        if (it != map_.end()) {
            const auto p = std::filesystem::path(rootfs_dir_) / it->second;
            if (std::filesystem::exists(p, ec)) {
                return p.string();
            }
        }

        const auto direct = std::filesystem::path(rootfs_dir_) / norm;
        if (std::filesystem::exists(direct, ec)) {
            return direct.string();
        }

        // Fallback: component-by-component case-insensitive directory walk
        std::filesystem::path cur = rootfs_dir_;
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
            if (!matched) return {};
        }
        return std::filesystem::exists(cur, ec) ? cur.string() : std::string{};
    }

    std::string FindStartHost(std::string& out_guest_path) const {
        const std::pair<const char*, const char*> candidates[] = {
            {"Programs/Start/StartHost.exe", "C:\\Programs\\Start\\StartHost.exe"},
            {"Windows/System32/StartHost.exe", "C:\\Windows\\System32\\StartHost.exe"},
        };
        for (const auto& c : candidates) {
            const std::string p = Resolve(c.first);
            if (!p.empty()) {
                out_guest_path = c.second;
                return p;
            }
        }
        // Scan casefold map for any */starthost.exe
        std::error_code ec;
        for (const auto& kv : map_) {
            const std::string& k = kv.first;
            if (k == "starthost.exe" ||
                (k.size() > 14 && k.compare(k.size() - 14, 14, "/starthost.exe") == 0)) {
                const auto p = std::filesystem::path(rootfs_dir_) / kv.second;
                if (std::filesystem::exists(p, ec)) {
                    std::string win_rel = kv.second;
                    std::replace(win_rel.begin(), win_rel.end(), '/', '\\');
                    out_guest_path = "C:\\" + win_rel;
                    return p.string();
                }
            }
        }
        return {};
    }

private:
    std::string rootfs_dir_;
    std::unordered_map<std::string, std::string> map_;
};

std::string MakeRunErrorJson(const std::string& error,
                             bool terminated = false,
                             uint32_t exit_code = 1,
                             bool hit_unimpl = false,
                             const std::string& captured_stdout = "") {
    const auto recent = ffubox::Logger::Instance().GetRecentLines();
    std::ostringstream oss;
    oss << "{"
        << "\"ok\":false,"
        << "\"terminated\":" << (terminated ? "true" : "false") << ","
        << "\"exitCode\":" << exit_code << ","
        << "\"hitUnimpl\":" << (hit_unimpl ? "true" : "false") << ","
        << "\"stdout\":\"" << JsonEscape(captured_stdout) << "\","
        << "\"lastError\":\"" << JsonEscape(error) << "\","
        << "\"logs\":" << AppendRecentLogsJson(recent, 80)
        << "}";
    return oss.str();
}

} // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_org_ffubox_app_NativeBridge_nativeConfigureLogger(JNIEnv* env, jobject /*thiz*/, jstring log_path) {
    const std::string path = JStringToStdString(env, log_path);
    if (!path.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        ffubox::Logger::Instance().Configure(path, 2048, 8ULL * 1024ULL * 1024ULL, false);
    }
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeDetectHost(JNIEnv* env, jobject /*thiz*/) {
    const auto caps = ffubox::DetectHostCapabilities();
    ffubox::Logger::Instance().Log(ffubox::LogTag::CPU_JIT, caps.summary);
    return env->NewStringUTF(caps.summary.c_str());
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeGetLogTail(JNIEnv* env, jobject /*thiz*/, jint max_lines) {
    const auto lines = ffubox::Logger::Instance().GetRecentLines();
    const size_t limit = max_lines > 0 ? static_cast<size_t>(max_lines) : 120u;
    const size_t start = (lines.size() > limit) ? (lines.size() - limit) : 0;
    std::ostringstream oss;
    for (size_t i = start; i < lines.size(); ++i) {
        if (i > start) {
            oss << "\n";
        }
        oss << lines[i];
    }
    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT void JNICALL
Java_org_ffubox_app_NativeBridge_nativeClearLogs(JNIEnv* /*env*/, jobject /*thiz*/) {
    ffubox::Logger::Instance().ClearRingBuffer();
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeRunGuestExe(JNIEnv* env,
                                                   jobject /*thiz*/,
                                                   jstring profile_dir_j,
                                                   jstring exe_name_j,
                                                   jstring args_j,
                                                   jint subsystem_j,
                                                   jboolean enable_fastmem_j) {
    std::lock_guard<std::mutex> lock(g_exec_mutex);

    const std::string profile_dir = JStringToStdString(env, profile_dir_j);
    const std::string exe_name = JStringToStdString(env, exe_name_j);
    const std::string args = JStringToStdString(env, args_j);
    const uint32_t subsystem = subsystem_j > 0 ? static_cast<uint32_t>(subsystem_j) : 3u;
    const bool enable_fastmem = (enable_fastmem_j == JNI_TRUE);

    if (profile_dir.empty() || exe_name.empty()) {
        return env->NewStringUTF(MakeRunErrorJson("profileDir and exeName are required.").c_str());
    }

    const std::string rootfs_dir = profile_dir + "/rootfs";
    const std::string overlay_dir = profile_dir + "/overlay";
    const std::string casefold_path = profile_dir + "/casefold_index.txt";
    CasefoldIndex cf(rootfs_dir, casefold_path);

    const std::string ntdll_path = cf.Resolve("Windows/System32/ntdll.dll");
    if (ntdll_path.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing ntdll.dll under " + rootfs_dir + "/Windows/System32").c_str());
    }
    const std::string exe_path = cf.Resolve("Windows/System32/" + exe_name);
    if (exe_path.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing executable " + exe_name + " under " + rootfs_dir + "/Windows/System32").c_str());
    }
    const std::string apiset_path = cf.Resolve("Windows/System32/ApiSetSchema.dll");
    if (apiset_path.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing ApiSetSchema.dll under " + rootfs_dir + "/Windows/System32").c_str());
    }
    const std::string kbase_path = cf.Resolve("Windows/System32/kernelbase.dll");
    if (kbase_path.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing kernelbase.dll under " + rootfs_dir + "/Windows/System32").c_str());
    }

    std::error_code ec;
    std::filesystem::create_directories(overlay_dir, ec);

    ffubox::Logger::Instance().Log(
        ffubox::LogTag::LOADER,
        "Starting guest exe=" + exe_name + " subsys=" + std::to_string(subsystem) +
        " fastmem=" + (enable_fastmem ? "true" : "false") +
        " args=\"" + args + "\"");

    ffubox::nt32::ApiSetResolver apiset;
    std::string err;
    if (!apiset.LoadFromFile(apiset_path, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("ApiSetSchema load failed: " + err).c_str());
    }

    RegfRegistryAdapter reg;
    const std::string sys_hive_path = cf.Resolve("Windows/System32/config/SYSTEM");
    const std::string sw_hive_path = cf.Resolve("Windows/System32/config/SOFTWARE");
    const bool has_sys = !sys_hive_path.empty() && reg.Mount("SYSTEM", sys_hive_path);
    const bool has_sw = !sw_hive_path.empty() && reg.Mount("SOFTWARE", sw_hive_path);
    if (!has_sys || !has_sw) {
        ffubox::Logger::Instance().Log(
            ffubox::LogTag::REG,
            "Warning: registry hive mount incomplete (SYSTEM=" +
            std::string(has_sys ? "ok" : "missing") + ", SOFTWARE=" +
            std::string(has_sw ? "ok" : "missing") + ")");
    }

    ffubox::GuestArena arena;
    if (!arena.Initialize(ffubox::kFullGuestArenaSize)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to initialize 4GB GuestArena.").c_str());
    }

    ffubox::ThunkRegistry thunks;
    thunks.Initialize(arena);

    ffubox::nt32::PeLoader loader(arena, thunks);
    loader.SetApiSetResolver(&apiset);
    if (!loader.SetRootfs(rootfs_dir, casefold_path)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to set rootfs: " + rootfs_dir).c_str());
    }

    ffubox::nt32::Nt32Kernel kernel(arena, thunks, loader);
    kernel.SetRootfsDir(rootfs_dir);
    kernel.SetOverlayDir(overlay_dir);
    const std::string profile_label = std::filesystem::path(profile_dir).filename().string();
    if (!kernel.Initialize(profile_label.empty() ? "android" : profile_label, 10, 0, 10586, enable_fastmem)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to initialize Nt32Kernel.").c_str());
    }
    kernel.SetApiSetMap(apiset.RawSectionBytes());
    kernel.SetRegistryReader(&reg);
    kernel.SetTraceSyscalls(true);
    kernel.SetStopOnUnimpl(true);

    std::string captured_stdout;
    kernel.SetStdoutCallback([&captured_stdout](const std::string& text) {
        captured_stdout += text;
    });

    ffubox::nt32::SsnTable ssn_table;
    if (!ffubox::nt32::ExtractSsnTableFromFile(ntdll_path, ssn_table, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("SSN extraction failed: " + err).c_str());
    }
    kernel.SetSsnTable(std::move(ssn_table));

    ffubox::nt32::LoadedModule ntdll_mod, kbase_mod, exe_mod;
    if (!loader.LoadImageFromFile(ntdll_path, ntdll_mod, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to load ntdll.dll: " + err).c_str());
    }
    if (!loader.LoadImageFromFile(kbase_path, kbase_mod, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to load kernelbase.dll: " + err).c_str());
    }
    if (!loader.LoadImageFromFile(exe_path, exe_mod, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to load " + exe_name + ": " + err).c_str());
    }

    kernel.SetImageSubsystem(subsystem);
    kernel.SetConsoleHandle(subsystem == 3u ? 0x1Cu : 0u);
    const std::string full_cmd = args.empty() ? ("C:\\Windows\\System32\\" + exe_name) : (exe_name + " " + args);
    kernel.SetProcessCommandLine("C:\\Windows\\System32\\" + exe_name, full_cmd);

    const bool ok = kernel.ExecuteLdrInitializeThunk(ntdll_mod, exe_mod.base, exe_mod.entry_point, 20000000);
    std::string last_error;
    if (kernel.HitUnimpl()) {
        last_error = kernel.LastUnimplLine();
    } else if (kernel.Cpu() && !kernel.Cpu()->LastError().empty()) {
        last_error = kernel.Cpu()->LastError();
    }

    ffubox::Logger::Instance().Log(
        ffubox::LogTag::LOADER,
        "Finished guest exe=" + exe_name +
        " ok=" + (ok ? "true" : "false") +
        " terminated=" + (kernel.DidTerminate() ? "true" : "false") +
        " exitCode=" + std::to_string(kernel.ExitCode()) +
        " hitUnimpl=" + (kernel.HitUnimpl() ? "true" : "false") +
        " stdoutBytes=" + std::to_string(captured_stdout.size()));
    ffubox::Logger::Instance().Flush();

    const auto recent = ffubox::Logger::Instance().GetRecentLines();
    std::ostringstream oss;
    oss << "{"
        << "\"ok\":" << (ok ? "true" : "false") << ","
        << "\"terminated\":" << (kernel.DidTerminate() ? "true" : "false") << ","
        << "\"exitCode\":" << kernel.ExitCode() << ","
        << "\"hitUnimpl\":" << (kernel.HitUnimpl() ? "true" : "false") << ","
        << "\"stdout\":\"" << JsonEscape(captured_stdout) << "\","
        << "\"lastError\":\"" << JsonEscape(last_error) << "\","
        << "\"logs\":" << AppendRecentLogsJson(recent, 80)
        << "}";
    return env->NewStringUTF(oss.str().c_str());
}

std::string FormatFfuInfoJson(const ffubox::prep::FfuImageInfo& info) {
    std::ostringstream oss;
    oss << "{"
        << "\"ok\":true,"
        << "\"platformId\":\"" << JsonEscape(info.platform_id) << "\","
        << "\"osVersion\":\"" << JsonEscape(info.manifest_os_version) << "\","
        << "\"storeVersion\":\"" << info.store_major_version << "." << info.store_minor_version << "\","
        << "\"blockSizeBytes\":" << info.block_size_bytes << ","
        << "\"chunkSizeBytes\":" << info.chunk_size_bytes << ","
        << "\"mappedBlockCount\":" << info.mapped_block_count << ","
        << "\"partitions\":[";
    for (size_t i = 0; i < info.partitions.size(); ++i) {
        if (i > 0) {
            oss << ",";
        }
        const auto& p = info.partitions[i];
        oss << "{"
            << "\"name\":\"" << JsonEscape(p.name) << "\","
            << "\"fs\":\"" << JsonEscape(p.detected_fs) << "\","
            << "\"sizeBytes\":" << p.size_bytes << ","
            << "\"firstLba\":" << p.first_lba << ","
            << "\"lastLba\":" << p.last_lba
            << "}";
    }
    oss << "]}";
    return oss.str();
}

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool ShellMainOsFilter(const std::string& rel_path) {
    const std::string lc = ToLowerAscii(rel_path);
    return lc.rfind("windows/system32/", 0) == 0 ||
           lc.rfind("windows/systemapps/", 0) == 0 ||
           lc.rfind("windows/systemresources/", 0) == 0 ||
           lc.rfind("windows/globalization/", 0) == 0 ||
           lc.rfind("windows/fonts/", 0) == 0 ||
           lc.rfind("programs/", 0) == 0 ||
           lc.rfind("program files/windowsapps/", 0) == 0;
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeInspectFfu(JNIEnv* env, jobject /*thiz*/, jstring ffu_path_j) {
    const std::string ffu_path = JStringToStdString(env, ffu_path_j);
    if (ffu_path.empty()) {
        return env->NewStringUTF("{\"ok\":false,\"error\":\"Empty FFU path\"}");
    }

    ffubox::prep::FfuImageInfo info;
    std::string err;
    if (!ffubox::prep::FfuParser::ParseFile(ffu_path, info, &err)) {
        std::ostringstream oss;
        oss << "{\"ok\":false,\"error\":\"" << JsonEscape(err.empty() ? "Failed to parse FFU" : err) << "\"}";
        return env->NewStringUTF(oss.str().c_str());
    }

    return env->NewStringUTF(FormatFfuInfoJson(info).c_str());
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeInspectFfuFd(JNIEnv* env, jobject /*thiz*/, jint fd) {
    if (fd < 0) {
        return env->NewStringUTF("{\"ok\":false,\"error\":\"Invalid FFU file descriptor\"}");
    }

    ffubox::prep::FfuImageInfo info;
    std::string err;
    if (!ffubox::prep::FfuParser::ParseFd(static_cast<int>(fd), info, &err)) {
        std::ostringstream oss;
        oss << "{\"ok\":false,\"error\":\"" << JsonEscape(err.empty() ? "Failed to parse FFU from fd" : err) << "\"}";
        return env->NewStringUTF(oss.str().c_str());
    }

    return env->NewStringUTF(FormatFfuInfoJson(info).c_str());
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeGetExtractProgress(JNIEnv* env, jobject /*thiz*/) {
    std::ostringstream oss;
    oss << g_extract_files_done.load(std::memory_order_acquire)
        << "|" << g_extract_bytes_done.load(std::memory_order_acquire);
    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeExtractFfuProfileFd(JNIEnv* env,
                                                           jobject /*thiz*/,
                                                           jint fd,
                                                           jstring out_profile_dir_j) {
    const std::string out_dir = JStringToStdString(env, out_profile_dir_j);
    if (fd < 0 || out_dir.empty()) {
        return env->NewStringUTF("{\"ok\":false,\"error\":\"Invalid fd or output profile directory\"}");
    }

    g_extract_files_done.store(0, std::memory_order_release);
    g_extract_bytes_done.store(0, std::memory_order_release);

    ffubox::prep::FfuDisk disk;
    std::string err;
    if (!disk.OpenFd(static_cast<int>(fd), &err)) {
        std::ostringstream oss;
        oss << "{\"ok\":false,\"error\":\"" << JsonEscape(err.empty() ? "Failed to open FFU fd" : err) << "\"}";
        return env->NewStringUTF(oss.str().c_str());
    }

    const auto* mainos_part = disk.FindPartition("MainOS");
    if (!mainos_part) {
        return env->NewStringUTF("{\"ok\":false,\"error\":\"MainOS partition not found in FFU\"}");
    }

    ffubox::prep::NtfsVolume ntfs;
    if (!ntfs.Open(disk, *mainos_part, &err)) {
        std::ostringstream oss;
        oss << "{\"ok\":false,\"error\":\"" << JsonEscape("Failed to mount MainOS NTFS: " + err) << "\"}";
        return env->NewStringUTF(oss.str().c_str());
    }

    const std::string rootfs_dir = out_dir + "/rootfs";
    std::error_code ec;
    std::filesystem::create_directories(rootfs_dir, ec);

    std::vector<std::pair<std::string, std::string>> casefold_entries;
    ffubox::prep::ExtractStats stats;
    ffubox::prep::ExtractFilter filter = [](const std::string& rel_path) -> bool {
        const bool keep = ShellMainOsFilter(rel_path);
        if (keep) {
            g_extract_files_done.fetch_add(1, std::memory_order_relaxed);
        }
        return keep;
    };

    ffubox::Logger::Instance().Log(
        ffubox::LogTag::PREP,
        "Extracting MainOS shell rootfs -> " + rootfs_dir);

    if (!ntfs.ExtractTree(rootfs_dir, filter, casefold_entries, stats, &err)) {
        std::ostringstream oss;
        oss << "{\"ok\":false,\"error\":\"" << JsonEscape("MainOS extraction failed: " + err) << "\"}";
        return env->NewStringUTF(oss.str().c_str());
    }
    g_extract_files_done.store(stats.files_extracted, std::memory_order_release);
    g_extract_bytes_done.store(stats.bytes_written, std::memory_order_release);

    // Write casefold_index.txt
    std::sort(casefold_entries.begin(), casefold_entries.end());
    {
        std::ofstream cf(out_dir + "/casefold_index.txt", std::ios::trunc);
        for (const auto& kv : casefold_entries) {
            cf << kv.first << "\t" << kv.second << "\n";
        }
    }

    // Extract SSNs -> ssns.json
    ffubox::nt32::SsnTable ntdll_ssn;
    ntdll_ssn.module_name = "ntdll.dll";
    ffubox::nt32::SsnTable win32u_ssn;
    win32u_ssn.module_name = "win32u.dll";
    std::vector<uint8_t> tmp;
    if (ntfs.ReadFileByPath("Windows/System32/ntdll.dll", tmp, &err)) {
        ffubox::nt32::ExtractSsnTableFromBuffer(tmp.data(), tmp.size(), "ntdll.dll", ntdll_ssn, &err);
    }
    if (ntfs.ReadFileByPath("Windows/System32/win32u.dll", tmp, &err)) {
        ffubox::nt32::ExtractSsnTableFromBuffer(tmp.data(), tmp.size(), "win32u.dll", win32u_ssn, &err);
    }
    {
        std::ofstream sf(out_dir + "/ssns.json", std::ios::trunc);
        sf << ffubox::nt32::CombinedSsnTablesToJson(ntdll_ssn, win32u_ssn);
    }

    // Read Registry metadata -> profile.json
    std::string os_build = disk.Info().manifest_os_version;
    std::string profile_id = "RM-1085";
    if (ntfs.ReadFileByPath("Windows/System32/config/SYSTEM", tmp, &err)) {
        ffubox::prep::RegfHive sys_hive;
        if (sys_hive.OpenBuffer(tmp.data(), tmp.size(), &err)) {
            const auto dti = ffubox::prep::RegfHive::ReadDeviceTargetingInfo(sys_hive);
            if (!dti.phone_hardware_variant.empty()) {
                profile_id = dti.phone_hardware_variant;
            }
        }
    }
    if (ntfs.ReadFileByPath("Windows/System32/config/SOFTWARE", tmp, &err)) {
        ffubox::prep::RegfHive sw_hive;
        if (sw_hive.OpenBuffer(tmp.data(), tmp.size(), &err)) {
            const auto cv = ffubox::prep::RegfHive::ReadCurrentVersion(sw_hive);
            if (!cv.build_lab_ex.empty()) {
                os_build = cv.build_lab_ex;
            } else if (!cv.current_build.empty()) {
                os_build = cv.current_build;
            }
        }
    }
    auto profile = ffubox::prep::FindDeviceProfile(profile_id);
    if (!profile) {
        profile = ffubox::prep::FindDeviceProfile("RM-1085");
        if (profile && !profile_id.empty()) {
            profile->id = profile_id;
        }
    }
    if (profile) {
        ffubox::prep::WriteProfileManifest(*profile, out_dir, os_build, &err);
    }

    // Verify extracted core binaries case-insensitively
    CasefoldIndex verify_cf(rootfs_dir, out_dir + "/casefold_index.txt");
    std::string verified_starthost_guest;
    const std::string verified_starthost = verify_cf.FindStartHost(verified_starthost_guest);
    const std::string verified_apiset = verify_cf.Resolve("Windows/System32/ApiSetSchema.dll");
    const std::string verified_ntdll = verify_cf.Resolve("Windows/System32/ntdll.dll");

    ffubox::Logger::Instance().Log(
        ffubox::LogTag::PREP,
        "Extracted profile " + profile_id + " (" + os_build + "): files=" +
        std::to_string(stats.files_extracted) + " bytes=" + std::to_string(stats.bytes_written) +
        " ntdll=" + (verified_ntdll.empty() ? "MISSING" : verified_ntdll) +
        " apiset=" + (verified_apiset.empty() ? "MISSING" : verified_apiset) +
        " starthost=" + (verified_starthost.empty() ? "MISSING" : verified_starthost));
    ffubox::Logger::Instance().Flush();

    std::ostringstream oss;
    oss << "{"
        << "\"ok\":true,"
        << "\"filesExtracted\":" << stats.files_extracted << ","
        << "\"filesSkipped\":" << stats.files_skipped << ","
        << "\"filesFailed\":" << stats.files_failed << ","
        << "\"bytesWritten\":" << stats.bytes_written << ","
        << "\"profileDir\":\"" << JsonEscape(out_dir) << "\","
        << "\"platformId\":\"" << JsonEscape(disk.Info().platform_id) << "\","
        << "\"osVersion\":\"" << JsonEscape(os_build) << "\","
        << "\"hasNtdll\":" << (!verified_ntdll.empty() ? "true" : "false") << ","
        << "\"hasApiSet\":" << (!verified_apiset.empty() ? "true" : "false") << ","
        << "\"hasStartHost\":" << (!verified_starthost.empty() ? "true" : "false")
        << "}";
    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeCheckProfile(JNIEnv* env, jobject /*thiz*/, jstring profile_dir_j) {
    const std::string profile_dir = JStringToStdString(env, profile_dir_j);
    if (profile_dir.empty()) {
        return env->NewStringUTF("{\"ready\":false}");
    }
    const std::string rootfs_dir = profile_dir + "/rootfs";
    const std::string casefold_path = profile_dir + "/casefold_index.txt";
    CasefoldIndex cf(rootfs_dir, casefold_path);

    const bool has_ntdll = !cf.Resolve("Windows/System32/ntdll.dll").empty();
    const bool has_apiset = !cf.Resolve("Windows/System32/ApiSetSchema.dll").empty();
    std::string starthost_guest;
    const std::string starthost_host = cf.FindStartHost(starthost_guest);
    const bool has_starthost = !starthost_host.empty();
    const bool has_fltmc = !cf.Resolve("Windows/System32/fltMC.exe").empty();
    const bool has_bootprep = !cf.Resolve("Windows/System32/BootPrep.exe").empty();
    const bool ready = has_ntdll && has_apiset && has_starthost;

    std::ostringstream oss;
    oss << "{"
        << "\"ready\":" << (ready ? "true" : "false") << ","
        << "\"hasNtdll\":" << (has_ntdll ? "true" : "false") << ","
        << "\"hasApiSet\":" << (has_apiset ? "true" : "false") << ","
        << "\"hasStartHost\":" << (has_starthost ? "true" : "false") << ","
        << "\"hasFltMc\":" << (has_fltmc ? "true" : "false") << ","
        << "\"hasBootPrep\":" << (has_bootprep ? "true" : "false") << ","
        << "\"startHostPath\":\"" << JsonEscape(starthost_guest) << "\""
        << "}";
    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT void JNICALL
Java_org_ffubox_app_NativeBridge_nativeSetSurface(JNIEnv* env, jobject /*thiz*/, jobject surface) {
    std::lock_guard<std::mutex> lk(g_surface_mutex);
    if (g_native_window) {
        ANativeWindow_release(g_native_window);
        g_native_window = nullptr;
    }
    g_window_geom_w = 0;
    g_window_geom_h = 0;
    if (surface) {
        g_native_window = ANativeWindow_fromSurface(env, surface);
    }
}

JNIEXPORT void JNICALL
Java_org_ffubox_app_NativeBridge_nativeStopShell(JNIEnv* /*env*/, jobject /*thiz*/) {
    g_shell_stop_requested.store(true, std::memory_order_release);
    g_shell_frame_count.store(0, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_shell_ctl_mutex);
    if (g_active_shell_coreui) {
        g_active_shell_coreui->RequestStop();
    }
    if (g_active_shell_kernel) {
        g_active_shell_kernel->RequestStopAll();
    }
}

JNIEXPORT jint JNICALL
Java_org_ffubox_app_NativeBridge_nativeGetShellFrameCount(JNIEnv* /*env*/, jobject /*thiz*/) {
    return static_cast<jint>(g_shell_frame_count.load(std::memory_order_acquire));
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeGetShellStats(JNIEnv* env, jobject /*thiz*/) {
    const uint32_t frames = g_shell_frame_count.load(std::memory_order_acquire);
    const uint64_t nz = g_shell_last_nonzero_px.load(std::memory_order_acquire);
    const int32_t rc = g_shell_last_blit_rc.load(std::memory_order_acquire);
    const uint32_t bw = g_shell_last_buf_w.load(std::memory_order_acquire);
    const uint32_t bh = g_shell_last_buf_h.load(std::memory_order_acquire);
    const uint32_t draws = g_shell_draw_indexed_count.load(std::memory_order_acquire);
    std::ostringstream oss;
    oss << frames << "|" << nz << "|" << (rc == 0 ? "OK" : ("ERR(" + std::to_string(rc) + ")"))
        << "|" << bw << "|" << bh << "|" << draws;
    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT jstring JNICALL
Java_org_ffubox_app_NativeBridge_nativeStartW10mShell(JNIEnv* env,
                                                      jobject /*thiz*/,
                                                      jstring profile_dir_j,
                                                      jboolean enable_fastmem_j) {
    // Reset frame/HUD counters immediately before acquiring g_exec_mutex so UI never sees stale counts
    auto reset_hud_stats = []() {
        g_shell_frame_count.store(0, std::memory_order_release);
        g_shell_draw_indexed_count.store(0, std::memory_order_release);
        g_shell_last_nonzero_px.store(0, std::memory_order_release);
        g_shell_last_blit_rc.store(-999, std::memory_order_release);
        g_shell_last_buf_w.store(0, std::memory_order_release);
        g_shell_last_buf_h.store(0, std::memory_order_release);
    };
    reset_hud_stats();
    std::lock_guard<std::mutex> lock(g_exec_mutex);
    reset_hud_stats();

    const std::string profile_dir = JStringToStdString(env, profile_dir_j);
    const bool enable_fastmem = (enable_fastmem_j == JNI_TRUE);
    if (profile_dir.empty()) {
        return env->NewStringUTF(MakeRunErrorJson("profileDir is required.").c_str());
    }

    const std::string rootfs_dir = profile_dir + "/rootfs";
    const std::string casefold_path = profile_dir + "/casefold_index.txt";
    CasefoldIndex cf(rootfs_dir, casefold_path);

    const std::string ntdll_host = cf.Resolve("Windows/System32/ntdll.dll");
    if (ntdll_host.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing ntdll.dll under " + rootfs_dir + "/Windows/System32").c_str());
    }

    const std::string kbase_host = cf.Resolve("Windows/System32/kernelbase.dll");
    if (kbase_host.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing kernelbase.dll under " + rootfs_dir + "/Windows/System32").c_str());
    }

    std::string starthost_guest;
    const std::string starthost_host = cf.FindStartHost(starthost_guest);
    if (starthost_host.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing StartHost.exe under " + rootfs_dir + " (checked Programs/Start and Windows/System32)").c_str());
    }

    const std::string apiset_host = cf.Resolve("Windows/System32/ApiSetSchema.dll");
    if (apiset_host.empty()) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing ApiSetSchema.dll under " + rootfs_dir + "/Windows/System32").c_str());
    }

    ffubox::nt32::ApiSetResolver apiset;
    std::string err;
    if (!apiset.LoadFromFile(apiset_host, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("ApiSetSchema load failed: " + err).c_str());
    }

    RegfRegistryAdapter reg;
    const std::string sys_hive_host = cf.Resolve("Windows/System32/config/SYSTEM");
    const std::string sw_hive_host = cf.Resolve("Windows/System32/config/SOFTWARE");
    if (!sys_hive_host.empty()) reg.Mount("SYSTEM", sys_hive_host);
    if (!sw_hive_host.empty()) reg.Mount("SOFTWARE", sw_hive_host);

    g_shell_stop_requested.store(false, std::memory_order_release);
    g_shell_frame_count.store(0, std::memory_order_release);
    g_shell_running.store(true, std::memory_order_release);

    auto run_shell_stage = [&](const char* label,
                               const std::string& host_exe,
                               const std::string& guest_exe,
                               bool use_coreui_hle,
                               int max_secs) -> std::pair<bool, std::string> {
        const std::string overlay_dir = profile_dir + "/overlay_" + label;
        std::error_code ec;
        std::filesystem::remove_all(overlay_dir, ec);
        std::filesystem::create_directories(overlay_dir, ec);

        ffubox::GuestArena arena;
        if (!arena.Initialize(ffubox::kFullGuestArenaSize)) {
            return {false, "Failed to initialize 4GB GuestArena."};
        }
        ffubox::ThunkRegistry thunks;
        thunks.Initialize(arena);

        ffubox::nt32::PeLoader loader(arena, thunks);
        loader.SetApiSetResolver(&apiset);
        if (!loader.SetRootfs(rootfs_dir, casefold_path)) {
            return {false, "PeLoader::SetRootfs failed."};
        }

        ffubox::nt32::Nt32Kernel kernel(arena, thunks, loader);
        kernel.SetRootfsDir(rootfs_dir);
        kernel.SetOverlayDir(overlay_dir);
        const std::string profile_label = std::filesystem::path(profile_dir).filename().string();
        if (!kernel.Initialize(profile_label.empty() ? "w10m_10586" : profile_label, 10, 0, 10586, enable_fastmem)) {
            return {false, "Nt32Kernel::Initialize failed."};
        }
        kernel.SetApiSetMap(apiset.RawSectionBytes());
        kernel.SetRegistryReader(&reg);
        kernel.SetTraceSyscalls(false);
        kernel.SetStopOnUnimpl(false);

        ffubox::nt32::CoreUiHle coreui_hle;
        ffubox::nt32::D3D11Hle d3d11_hle;
        if (use_coreui_hle) {
            if (!coreui_hle.Install(kernel, arena, thunks)) {
                return {false, "CoreUiHle::Install failed."};
            }
            if (!d3d11_hle.Install(kernel, arena, thunks)) {
                return {false, "D3D11Hle::Install failed."};
            }
            d3d11_hle.SetPresentCallback(
                [&d3d11_hle](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t pcnt) {
                    g_shell_frame_count.store(pcnt, std::memory_order_release);
                    g_shell_draw_indexed_count.store(
                        d3d11_hle.DrawIndexedCount(), std::memory_order_release);
                    if (bgra && w > 0 && h > 0) {
                        uint64_t nz = 0;
                        const uint32_t* p32 = reinterpret_cast<const uint32_t*>(bgra);
                        const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
                        for (size_t i = 0; i < total; i += 64) {
                            if ((p32[i] & 0x00FFFFFFu) != 0) ++nz;
                        }
                        g_shell_last_nonzero_px.store(nz * 64, std::memory_order_release);
                        if (pcnt == 1 || pcnt == 10 || pcnt == 28) {
                            const uint32_t sx = std::min(w - 1, 250u);
                            const uint32_t sy = std::min(h - 1, 250u);
                            const uint8_t* sp = bgra + (static_cast<size_t>(sy) * w + sx) * 4u;
                            char buf[160];
                            std::snprintf(buf, sizeof(buf),
                                          "Present #%u: %ux%u nonzero_sample=%llu tile_rgb=(%u,%u,%u) a=%u",
                                          pcnt, w, h, static_cast<unsigned long long>(nz * 64),
                                          sp[2], sp[1], sp[0], sp[3]);
                            ffubox::Logger::Instance().Log(ffubox::LogTag::LOADER, buf);
                        }
                    }
                    BlitBgraToNativeWindow(bgra, w, h, pcnt);
                });
        }

        ffubox::nt32::SsnTable ntdll_ssn;
        std::string stage_err;
        if (!ffubox::nt32::ExtractSsnTableFromFile(ntdll_host, ntdll_ssn, &stage_err)) {
            return {false, "SSN extraction failed: " + stage_err};
        }
        kernel.SetSsnTable(std::move(ntdll_ssn));
        for (const char* w32_mod : {"MinUser.dll", "GDI32.dll", "dcomp.dll"}) {
            const std::string mod_host = cf.Resolve(std::string("Windows/System32/") + w32_mod);
            ffubox::nt32::SsnTable extra;
            if (!mod_host.empty() && ffubox::nt32::ExtractSsnTableFromFile(mod_host, extra, &stage_err)) {
                kernel.MergeSsnTable(extra);
            }
        }

        ffubox::nt32::LoadedModule ntdll_mod, kbase_mod, exe_mod;
        if (!loader.LoadImageFromFile(ntdll_host, ntdll_mod, &stage_err)) {
            return {false, "Failed to load ntdll.dll: " + stage_err};
        }
        if (!loader.LoadImageFromFile(kbase_host, kbase_mod, &stage_err)) {
            return {false, "Failed to load kernelbase.dll: " + stage_err};
        }
        if (!loader.LoadImageFromFile(host_exe, exe_mod, &stage_err)) {
            return {false, "Failed to load " + host_exe + ": " + stage_err};
        }

        kernel.SetImageSubsystem(2); // IMAGE_SUBSYSTEM_WINDOWS_GUI
        kernel.SetConsoleHandle(0);
        kernel.SetProcessCommandLine(guest_exe, guest_exe);

        {
            std::lock_guard<std::mutex> ctl(g_shell_ctl_mutex);
            g_active_shell_kernel = &kernel;
            g_active_shell_coreui = use_coreui_hle ? &coreui_hle : nullptr;
            if (g_shell_stop_requested.load(std::memory_order_acquire)) {
                if (use_coreui_hle) coreui_hle.RequestStop();
                kernel.RequestStopAll();
            }
        }

        std::atomic<bool> stage_done{false};
        std::thread watchdog;
        if (max_secs > 0) {
            watchdog = std::thread([&]() {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::seconds(max_secs);
                while (!stage_done.load(std::memory_order_acquire)) {
                    if (g_shell_stop_requested.load(std::memory_order_acquire) ||
                        std::chrono::steady_clock::now() >= deadline) {
                        if (use_coreui_hle) coreui_hle.RequestStop();
                        kernel.RequestStopAll();
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            });
        }

        const bool ok = kernel.ExecuteLdrInitializeThunk(
            ntdll_mod, exe_mod.base, exe_mod.entry_point, 10000000000ULL);

        stage_done.store(true, std::memory_order_release);
        if (use_coreui_hle) {
            coreui_hle.RequestStop();
        }
        kernel.RequestStopAll();
        if (watchdog.joinable()) {
            watchdog.join();
        }

        {
            std::lock_guard<std::mutex> ctl(g_shell_ctl_mutex);
            g_active_shell_kernel = nullptr;
            g_active_shell_coreui = nullptr;
        }

        std::string last_err;
        if (kernel.Cpu() && !kernel.Cpu()->LastError().empty()) {
            last_err = kernel.Cpu()->LastError();
        }
        const std::string hard_err = kernel.LastHardErrorSummary();
        if (use_coreui_hle) {
            const auto d3d = d3d11_hle.GetStats();
            g_shell_draw_indexed_count.store(d3d.draw_indexed_calls, std::memory_order_release);
            if (!hard_err.empty()) {
                ffubox::Logger::Instance().Log(
                    ffubox::LogTag::LOADER, "[SUMMARY] HardError: " + hard_err);
                if (last_err.empty()) {
                    last_err = hard_err;
                }
            }
            const bool finite_vb = (d3d.finite_vb_draws > 0 && d3d.nonfinite_vb_draws == 0);
            std::ostringstream doss;
            doss << "[SUMMARY] D3D11Hle: Present=" << d3d.present_count
                 << " DrawIndexed=" << d3d.draw_indexed_calls
                 << " RTVs/SRVs=" << d3d.rtvs_created << "/" << d3d.srvs_created
                 << " VS/PS=" << d3d.vs_created << "/" << d3d.ps_created
                 << " finite_vb=" << (finite_vb ? "yes" : "no")
                 << " (" << d3d.finite_vb_draws << "/"
                 << (d3d.finite_vb_draws + d3d.nonfinite_vb_draws) << ")"
                 << " exit=0x" << std::hex << kernel.ExitCode();
            ffubox::Logger::Instance().Log(ffubox::LogTag::LOADER, doss.str());
        }
        return {ok, last_err};
    };

    const std::string sihost_host = cf.Resolve("Windows/System32/sihost.exe");
    if (!g_shell_stop_requested.load(std::memory_order_acquire) &&
        !sihost_host.empty()) {
        ffubox::Logger::Instance().Log(ffubox::LogTag::LOADER, "W10M Shell: launching sihost.exe");
        run_shell_stage("sihost", sihost_host, "C:\\Windows\\System32\\sihost.exe", false, 8);
    }

    std::pair<bool, std::string> start_res{false, "Stopped before StartHost.exe"};
    if (!g_shell_stop_requested.load(std::memory_order_acquire)) {
        ffubox::Logger::Instance().Log(
            ffubox::LogTag::LOADER, "W10M Shell: launching " + starthost_guest);
        start_res = run_shell_stage(
            "starthost", starthost_host, starthost_guest, true, 0);
    }

    g_shell_running.store(false, std::memory_order_release);
    ffubox::Logger::Instance().Flush();

    const auto recent = ffubox::Logger::Instance().GetRecentLines();
    std::ostringstream oss;
    oss << "{"
        << "\"ok\":" << (start_res.first ? "true" : "false") << ","
        << "\"frames\":" << g_shell_frame_count.load(std::memory_order_acquire) << ","
        << "\"lastError\":\"" << JsonEscape(start_res.second) << "\","
        << "\"logs\":" << AppendRecentLogsJson(recent, 80)
        << "}";
    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT jlong JNICALL
Java_org_ffubox_app_NativeBridge_nativeCreateSession(JNIEnv* /*env*/, jobject /*thiz*/, jstring /*profile_dir*/) {
    return 0;
}

JNIEXPORT jint JNICALL
Java_org_ffubox_app_NativeBridge_nativeBootProfile(JNIEnv* /*env*/, jobject /*thiz*/, jlong /*session_handle*/) {
    return 0;
}

} // extern "C"
#endif
