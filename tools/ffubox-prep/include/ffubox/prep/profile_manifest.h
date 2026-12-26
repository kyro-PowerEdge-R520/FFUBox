#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ffubox::prep {

struct DeviceProfile {
    std::string id;                // e.g. "RM-1085"
    std::string model_name;        // e.g. "Lumia 950 XL"
    std::string personality;       // "nt32" or "ce7"
    uint32_t width = 1080;
    uint32_t height = 1920;
    uint32_t ram_mb = 2048;
    bool capacitive_bar = false;
    bool continuum_support = false;
    bool pureview_camera2_bridge = false;
    bool mclaren_3d_touch_hover = false;
    std::vector<std::string> default_native_thunks;

    std::string ToJson(const std::string& os_build = "unknown") const;
};

std::vector<DeviceProfile> BuiltinDeviceProfiles();
std::optional<DeviceProfile> FindDeviceProfile(const std::string& id);
bool WriteProfileManifest(const DeviceProfile& profile,
                          const std::string& out_dir,
                          const std::string& os_build = "unknown",
                          std::string* error_out = nullptr);

} // namespace ffubox::prep
