#include "ffubox/guest_arena.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/apiset.h"
#include "ffubox/nt32/nt_kernel.h"
#include "ffubox/nt32/pe_loader.h"
#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/prep/ffu_parser.h"
#include "ffubox/prep/regf_reader.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/tier_detect.h"

#ifdef __ANDROID__
#include <jni.h>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <strings.h>
#include <unordered_map>
#include <vector>

namespace {

std::mutex g_exec_mutex;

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
