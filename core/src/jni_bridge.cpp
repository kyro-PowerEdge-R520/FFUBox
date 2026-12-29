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
std::atomic<uint64_t> g_extract_files_done{0};
std::atomic<uint64_t> g_extract_bytes_done{0};
ffubox::nt32::Nt32Kernel* g_active_shell_kernel = nullptr;
ffubox::nt32::CoreUiHle* g_active_shell_coreui = nullptr;

void BlitBgraToNativeWindow(const uint8_t* bgra, uint32_t w, uint32_t h) {
    if (!bgra || w == 0 || h == 0) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_surface_mutex);
    if (!g_native_window) {
        return;
    }
    if (g_window_geom_w != w || g_window_geom_h != h) {
        if (ANativeWindow_setBuffersGeometry(
                g_native_window,
                static_cast<int32_t>(w),
                static_cast<int32_t>(h),
                WINDOW_FORMAT_RGBA_8888) == 0) {
            g_window_geom_w = w;
            g_window_geom_h = h;
        }
    }
    ANativeWindow_Buffer buf{};
    if (ANativeWindow_lock(g_native_window, &buf, nullptr) != 0 || !buf.bits) {
        return;
    }
    const uint32_t copy_w = std::min(w, static_cast<uint32_t>(buf.width > 0 ? buf.width : 0));
    const uint32_t copy_h = std::min(h, static_cast<uint32_t>(buf.height > 0 ? buf.height : 0));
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
    ANativeWindow_unlockAndPost(g_native_window);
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

private:
    std::unordered_map<std::string, ffubox::prep::RegfHive> hives_;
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
    const std::string sys32_dir = rootfs_dir + "/Windows/System32";
    const std::string overlay_dir = profile_dir + "/overlay";
    const std::string casefold_path = profile_dir + "/casefold_index.txt";

    if (!std::filesystem::exists(sys32_dir + "/ntdll.dll")) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing ntdll.dll at " + sys32_dir + "/ntdll.dll").c_str());
    }
    if (!std::filesystem::exists(sys32_dir + "/" + exe_name)) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing executable at " + sys32_dir + "/" + exe_name).c_str());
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
    if (!apiset.LoadFromFile(sys32_dir + "/ApiSetSchema.dll", &err)) {
        return env->NewStringUTF(MakeRunErrorJson("ApiSetSchema load failed: " + err).c_str());
    }

    RegfRegistryAdapter reg;
    const bool has_sys = reg.Mount("SYSTEM", sys32_dir + "/config/SYSTEM");
    const bool has_sw = reg.Mount("SOFTWARE", sys32_dir + "/config/SOFTWARE");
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
    if (!ffubox::nt32::ExtractSsnTableFromFile(sys32_dir + "/ntdll.dll", ssn_table, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("SSN extraction failed: " + err).c_str());
    }
    kernel.SetSsnTable(std::move(ssn_table));

    ffubox::nt32::LoadedModule ntdll_mod, kbase_mod, exe_mod;
    if (!loader.LoadImageFromFile(sys32_dir + "/ntdll.dll", ntdll_mod, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to load ntdll.dll: " + err).c_str());
    }
    if (!loader.LoadImageFromFile(sys32_dir + "/kernelbase.dll", kbase_mod, &err)) {
        return env->NewStringUTF(MakeRunErrorJson("Failed to load kernelbase.dll: " + err).c_str());
    }
    if (!loader.LoadImageFromFile(sys32_dir + "/" + exe_name, exe_mod, &err)) {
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
    }
    if (profile) {
        ffubox::prep::WriteProfileManifest(*profile, out_dir, os_build, &err);
    }

    ffubox::Logger::Instance().Log(
        ffubox::LogTag::PREP,
        "Extracted profile " + profile_id + " (" + os_build + "): files=" +
        std::to_string(stats.files_extracted) + " bytes=" + std::to_string(stats.bytes_written));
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
        << "\"osVersion\":\"" << JsonEscape(os_build) << "\""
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
Java_org_ffubox_app_NativeBridge_nativeStartW10mShell(JNIEnv* env,
                                                      jobject /*thiz*/,
                                                      jstring profile_dir_j,
                                                      jboolean enable_fastmem_j) {
    std::lock_guard<std::mutex> lock(g_exec_mutex);

    const std::string profile_dir = JStringToStdString(env, profile_dir_j);
    const bool enable_fastmem = (enable_fastmem_j == JNI_TRUE);
    if (profile_dir.empty()) {
        return env->NewStringUTF(MakeRunErrorJson("profileDir is required.").c_str());
    }

    const std::string rootfs_dir = profile_dir + "/rootfs";
    const std::string sys32_dir = rootfs_dir + "/Windows/System32";
    const std::string casefold_path = profile_dir + "/casefold_index.txt";

    if (!std::filesystem::exists(sys32_dir + "/ntdll.dll")) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing ntdll.dll at " + sys32_dir + "/ntdll.dll").c_str());
    }

    std::string starthost_host = rootfs_dir + "/Programs/Start/starthost.exe";
    if (!std::filesystem::exists(starthost_host)) {
        starthost_host = rootfs_dir + "/Programs/Start/StartHost.exe";
    }
    if (!std::filesystem::exists(starthost_host)) {
        return env->NewStringUTF(
            MakeRunErrorJson("Missing StartHost.exe under " + rootfs_dir + "/Programs/Start/").c_str());
    }

    ffubox::nt32::ApiSetResolver apiset;
    std::string err;
    if (!apiset.LoadFromFile(sys32_dir + "/ApiSetSchema.dll", &err)) {
        return env->NewStringUTF(MakeRunErrorJson("ApiSetSchema load failed: " + err).c_str());
    }

    RegfRegistryAdapter reg;
    reg.Mount("SYSTEM", sys32_dir + "/config/SYSTEM");
    reg.Mount("SOFTWARE", sys32_dir + "/config/SOFTWARE");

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
        if (!kernel.Initialize("RM-1085_10586", 10, 0, 10586, enable_fastmem)) {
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
                [](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t pcnt) {
                    g_shell_frame_count.store(pcnt, std::memory_order_release);
                    BlitBgraToNativeWindow(bgra, w, h);
                });
        }

        ffubox::nt32::SsnTable ntdll_ssn;
        std::string stage_err;
        if (!ffubox::nt32::ExtractSsnTableFromFile(sys32_dir + "/ntdll.dll", ntdll_ssn, &stage_err)) {
            return {false, "SSN extraction failed: " + stage_err};
        }
        kernel.SetSsnTable(std::move(ntdll_ssn));
        for (const char* w32_mod : {"MinUser.dll", "GDI32.dll", "dcomp.dll"}) {
            ffubox::nt32::SsnTable extra;
            if (ffubox::nt32::ExtractSsnTableFromFile(sys32_dir + "/" + w32_mod, extra, &stage_err)) {
                kernel.MergeSsnTable(extra);
            }
        }

        ffubox::nt32::LoadedModule ntdll_mod, kbase_mod, exe_mod;
        if (!loader.LoadImageFromFile(sys32_dir + "/ntdll.dll", ntdll_mod, &stage_err)) {
            return {false, "Failed to load ntdll.dll: " + stage_err};
        }
        if (!loader.LoadImageFromFile(sys32_dir + "/kernelbase.dll", kbase_mod, &stage_err)) {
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
        return {ok, last_err};
    };

    const std::string sihost_host = sys32_dir + "/sihost.exe";
    if (!g_shell_stop_requested.load(std::memory_order_acquire) &&
        std::filesystem::exists(sihost_host)) {
        ffubox::Logger::Instance().Log(ffubox::LogTag::LOADER, "W10M Shell: launching sihost.exe");
        run_shell_stage("sihost", sihost_host, "C:\\Windows\\System32\\sihost.exe", false, 8);
    }

    std::pair<bool, std::string> start_res{false, "Stopped before StartHost.exe"};
    if (!g_shell_stop_requested.load(std::memory_order_acquire)) {
        ffubox::Logger::Instance().Log(ffubox::LogTag::LOADER, "W10M Shell: launching StartHost.exe");
        start_res = run_shell_stage(
            "starthost", starthost_host, "C:\\Programs\\Start\\StartHost.exe", true, 0);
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
