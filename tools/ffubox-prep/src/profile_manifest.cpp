#include "ffubox/prep/profile_manifest.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace ffubox::prep {

namespace {
std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
} // namespace

std::string DeviceProfile::ToJson(const std::string& os_build) const {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"id\": \"" << id << "\",\n"
        << "  \"model_name\": \"" << model_name << "\",\n"
        << "  \"personality\": \"" << personality << "\",\n"
        << "  \"os_build\": \"" << os_build << "\",\n"
        << "  \"display\": { \"width\": " << width << ", \"height\": " << height << " },\n"
        << "  \"ram_mb\": " << ram_mb << ",\n"
        << "  \"features\": {\n"
        << "    \"capacitive_bar\": " << (capacitive_bar ? "true" : "false") << ",\n"
        << "    \"continuum_support\": " << (continuum_support ? "true" : "false") << ",\n"
        << "    \"pureview_camera2_bridge\": " << (pureview_camera2_bridge ? "true" : "false") << ",\n"
        << "    \"mclaren_3d_touch_hover\": " << (mclaren_3d_touch_hover ? "true" : "false") << "\n"
        << "  },\n"
        << "  \"native_thunks\": [";
    for (size_t i = 0; i < default_native_thunks.size(); ++i) {
        oss << "\"" << default_native_thunks[i] << "\""
            << (i + 1 < default_native_thunks.size() ? ", " : "");
    }
    oss << "]\n}\n";
    return oss.str();
}

std::vector<DeviceProfile> BuiltinDeviceProfiles() {
    return {
        {"RM-1085", "Lumia 950 XL", "nt32", 1440, 2560, 3072, false, true, false, false,
         {"d3d11", "dxgi", "dcomp", "d2d1", "mfplat", "bcrypt"}},
        {"RM-875", "Lumia 1020", "nt32", 768, 1280, 2048, true, false, true, false,
         {"d3d11", "dxgi", "dcomp", "mfplat", "bcrypt"}},
        {"RM-937", "Lumia 1520", "nt32", 1080, 1920, 2048, true, false, false, false,
         {"d3d11", "dxgi", "dcomp", "mfplat", "bcrypt"}},
        {"RM-801", "Lumia 800", "ce7", 480, 800, 512, true, false, false, false,
         {"d3d11", "dxgi"}},
        {"1030", "Lumia McLaren (Prototype)", "nt32", 1080, 1920, 2048, true, false, false, true,
         {"d3d11", "dxgi", "dcomp", "mfplat", "bcrypt"}},
    };
}

std::optional<DeviceProfile> FindDeviceProfile(const std::string& id) {
    const std::string needle = ToLower(id);
    for (const auto& p : BuiltinDeviceProfiles()) {
        if (ToLower(p.id) == needle) {
            return p;
        }
    }
    return std::nullopt;
}

bool WriteProfileManifest(const DeviceProfile& profile,
                          const std::string& out_dir,
                          const std::string& os_build,
                          std::string* error_out) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(out_dir) / "rootfs", ec);
    const auto manifest_path = std::filesystem::path(out_dir) / "profile.json";
    std::ofstream out(manifest_path, std::ios::out | std::ios::trunc);
    if (!out.is_open()) {
        if (error_out) *error_out = "Failed to write " + manifest_path.string();
        return false;
    }
    out << profile.ToJson(os_build);
    return true;
}

} // namespace ffubox::prep
