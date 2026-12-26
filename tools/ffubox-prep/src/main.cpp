#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/prep/ffu_parser.h"
#include "ffubox/prep/fs_extract.h"
#include "ffubox/prep/profile_manifest.h"
#include "ffubox/prep/regf_reader.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool EndsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool MinimalMainOsFilter(const std::string& rel_path) {
    const std::string lc = ToLower(rel_path);
    if (lc.rfind("windows/system32/", 0) != 0) {
        return false;
    }
    const std::string sub = lc.substr(std::string("windows/system32/").size());
    if (sub.rfind("config/", 0) == 0) {
        return true;
    }
    // Only top-level System32 binaries for minimal bring-up
    if (sub.find('/') != std::string::npos) {
        return false;
    }
    return EndsWith(sub, ".dll") || EndsWith(sub, ".nls") || sub == "cmd.exe" || sub == "apisetschema.dll";
}

bool MinimalWithExesFilter(const std::string& rel_path) {
    if (MinimalMainOsFilter(rel_path)) return true;
    const std::string lc = ToLower(rel_path);
    if (lc.rfind("windows/system32/", 0) != 0) return false;
    const std::string sub = lc.substr(std::string("windows/system32/").size());
    if (sub.find('/') != std::string::npos) return false;
    return EndsWith(sub, ".exe");
}

bool ShellMainOsFilter(const std::string& rel_path) {
    const std::string lc = ToLower(rel_path);
    return lc.rfind("windows/system32/", 0) == 0 ||
           lc.rfind("windows/systemapps/", 0) == 0 ||
           lc.rfind("windows/systemresources/", 0) == 0 ||
           lc.rfind("windows/globalization/", 0) == 0 ||
           lc.rfind("windows/fonts/", 0) == 0 ||
           lc.rfind("programs/", 0) == 0 ||
           lc.rfind("program files/windowsapps/", 0) == 0;
}

enum class UnpackMode {
    Full,
    Minimal,
    Shell,
};

int CmdListSys32(const std::string& ffu_path, const std::string& ext_filter) {
    ffubox::prep::FfuDisk disk;
    std::string err;
    if (!disk.OpenFile(ffu_path, &err)) {
        std::cerr << "Error: " << err << "\n";
        return 2;
    }
    const auto* mainos_part = disk.FindPartition("MainOS");
    if (!mainos_part) {
        std::cerr << "Error: MainOS partition not found.\n";
        return 2;
    }
    ffubox::prep::NtfsVolume ntfs;
    if (!ntfs.Open(disk, *mainos_part, &err)) {
        std::cerr << "Error opening MainOS NTFS: " << err << "\n";
        return 3;
    }
    std::vector<ffubox::prep::DirEntry> entries;
    if (!ntfs.ListDirectory("Windows/System32", entries, &err)) {
        std::cerr << "Error listing System32: " << err << "\n";
        return 3;
    }
    const std::string filter_lc = ToLower(ext_filter);
    size_t count = 0;
    for (const auto& e : entries) {
        if (e.is_directory) continue;
        const std::string lc = ToLower(e.name);
        if (filter_lc.empty() || EndsWith(lc, filter_lc)) {
            std::cout << std::left << std::setw(42) << e.name << std::right
                      << std::setw(10) << e.size << " bytes\n";
            ++count;
        }
    }
    std::cout << "Total matching: " << count << "\n";
    return 0;
}

void PrintSampleSsn(const ffubox::nt32::SsnTable& table, const char* name) {
    if (auto ssn = table.LookupSsn(name)) {
        std::cout << "    " << name << " = 0x"
                  << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << *ssn
                  << std::dec << "\n";
    }
}

int CmdInspect(const std::string& ffu_path, bool deep) {
    ffubox::prep::FfuDisk disk;
    std::string err;
    if (!disk.OpenFile(ffu_path, &err)) {
        std::cerr << "Error: " << err << "\n";
        return 2;
    }

    const auto& info = disk.Info();
    std::cout << "=== FFUBox Firmware Inspection ===\n"
              << "FFU Store Version : v" << info.store_major_version << "." << info.store_minor_version
              << " (FullFlash v" << info.full_flash_major_version << "." << info.full_flash_minor_version << ")\n"
              << "Platform ID       : " << info.platform_id << "\n";
    if (!info.manifest_os_version.empty()) {
        std::cout << "Manifest OSVersion: " << info.manifest_os_version << "\n";
    }
    std::cout << "Chunk Size        : " << info.chunk_size_bytes << " bytes\n"
              << "Block Size        : " << info.block_size_bytes << " bytes\n"
              << "Write Descriptors : " << info.write_descriptor_count
              << " (mapped blocks: " << info.mapped_block_count << ")\n"
              << "GPT Partitions (" << info.partitions.size() << "):\n";

    for (const auto& p : info.partitions) {
        const double mb = static_cast<double>(p.size_bytes) / (1024.0 * 1024.0);
        std::cout << "  - " << std::left << std::setw(18) << p.name << std::right
                  << " [" << std::left << std::setw(5) << p.detected_fs << std::right << "] "
                  << "LBA " << p.first_lba << ".." << p.last_lba
                  << " (" << std::fixed << std::setprecision(1) << mb << " MiB)\n";
    }

    if (!deep) {
        return 0;
    }

    const auto* mainos_part = disk.FindPartition("MainOS");
    if (!mainos_part) {
        std::cerr << "Warning: MainOS partition not found.\n";
        return 0;
    }

    ffubox::prep::NtfsVolume ntfs;
    if (!ntfs.Open(disk, *mainos_part, &err)) {
        std::cerr << "Error opening MainOS NTFS: " << err << "\n";
        return 3;
    }

    // 1. Offline Registry inspection (SYSTEM & SOFTWARE)
    std::vector<uint8_t> sys_bytes;
    std::cout << "\n=== Offline Registry (SYSTEM / SOFTWARE) ===\n";
    if (ntfs.ReadFileByPath("Windows/System32/config/SYSTEM", sys_bytes, &err)) {
        ffubox::prep::RegfHive sys_hive;
        if (sys_hive.OpenBuffer(sys_bytes.data(), sys_bytes.size(), &err)) {
            const auto dti = ffubox::prep::RegfHive::ReadDeviceTargetingInfo(sys_hive);
            std::cout << "DeviceTargetingInfo:\n"
                      << "  PhoneManufacturer          : " << dti.phone_manufacturer << "\n"
                      << "  PhoneModelName             : " << dti.phone_model_name << "\n"
                      << "  PhoneHardwareVariant       : " << dti.phone_hardware_variant << "\n"
                      << "  PhoneManufacturerModelName : " << dti.phone_manufacturer_model_name << "\n"
                      << "  PhoneSOCVersion            : " << dti.phone_soc_version << "\n"
                      << "  PhoneMobileOperatorName    : " << dti.phone_mobile_operator_name << "\n";
        } else {
            std::cerr << "  SYSTEM hive parse error: " << err << "\n";
        }
    } else {
        std::cerr << "  Could not read SYSTEM hive: " << err << "\n";
    }

    std::vector<uint8_t> sw_bytes;
    if (ntfs.ReadFileByPath("Windows/System32/config/SOFTWARE", sw_bytes, &err)) {
        ffubox::prep::RegfHive sw_hive;
        if (sw_hive.OpenBuffer(sw_bytes.data(), sw_bytes.size(), &err)) {
            const auto cv = ffubox::prep::RegfHive::ReadCurrentVersion(sw_hive);
            std::cout << "CurrentVersion:\n"
                      << "  ProductName        : " << cv.product_name << "\n"
                      << "  CurrentBuild       : " << cv.current_build << "\n"
                      << "  CurrentBuildNumber : " << cv.current_build_number << "\n"
                      << "  BuildLabEx         : " << cv.build_lab_ex << "\n"
                      << "  EditionID          : " << cv.edition_id << "\n";
        } else {
            std::cerr << "  SOFTWARE hive parse error: " << err << "\n";
        }
    } else {
        std::cerr << "  Could not read SOFTWARE hive: " << err << "\n";
    }

    // 2. Dynamic ARMNT SSN extraction from guest ntdll.dll & win32u.dll
    std::cout << "\n=== Dynamic ARMNT Syscall Tables ===\n";
    std::vector<uint8_t> ntdll_bytes;
    if (ntfs.ReadFileByPath("Windows/System32/ntdll.dll", ntdll_bytes, &err)) {
        ffubox::nt32::SsnTable ntdll_ssn;
        if (ffubox::nt32::ExtractSsnTableFromBuffer(ntdll_bytes.data(), ntdll_bytes.size(),
                                                    "ntdll.dll", ntdll_ssn, &err)) {
            std::cout << "  ntdll.dll  : " << ntdll_ssn.ssn_to_name.size()
                      << " unique SSNs (" << ntdll_bytes.size() << " bytes)\n";
            PrintSampleSsn(ntdll_ssn, "NtCreateFile");
            PrintSampleSsn(ntdll_ssn, "NtWriteFile");
            PrintSampleSsn(ntdll_ssn, "NtTerminateProcess");
        } else {
            std::cerr << "  ntdll.dll SSN extraction error: " << err << "\n";
        }
    } else {
        std::cerr << "  Could not read ntdll.dll: " << err << "\n";
    }

    std::vector<uint8_t> win32u_bytes;
    if (ntfs.ReadFileByPath("Windows/System32/win32u.dll", win32u_bytes, &err)) {
        ffubox::nt32::SsnTable win32u_ssn;
        if (ffubox::nt32::ExtractSsnTableFromBuffer(win32u_bytes.data(), win32u_bytes.size(),
                                                    "win32u.dll", win32u_ssn, &err)) {
            std::cout << "  win32u.dll : " << win32u_ssn.ssn_to_name.size()
                      << " unique SSNs (" << win32u_bytes.size() << " bytes)\n";
        } else {
            std::cerr << "  win32u.dll SSN extraction error: " << err << "\n";
        }
    } else {
        std::cout << "  win32u.dll : not present in this OS build\n";
    }

    return 0;
}

int CmdUnpack(const std::string& ffu_path, const std::string& out_dir, UnpackMode mode, bool include_exes) {
    ffubox::prep::FfuDisk disk;
    std::string err;
    if (!disk.OpenFile(ffu_path, &err)) {
        std::cerr << "Error: " << err << "\n";
        return 2;
    }

    const auto* mainos_part = disk.FindPartition("MainOS");
    if (!mainos_part) {
        std::cerr << "Error: MainOS partition not found.\n";
        return 2;
    }

    ffubox::prep::NtfsVolume ntfs;
    if (!ntfs.Open(disk, *mainos_part, &err)) {
        std::cerr << "Error opening MainOS NTFS: " << err << "\n";
        return 3;
    }

    const std::string rootfs_dir = (std::filesystem::path(out_dir) / "rootfs").string();
    std::error_code ec;
    std::filesystem::create_directories(rootfs_dir, ec);

    std::vector<std::pair<std::string, std::string>> casefold_entries;
    ffubox::prep::ExtractStats stats;
    ffubox::prep::ExtractFilter filter;
    const char* mode_name = "full";
    if (mode == UnpackMode::Minimal) {
        mode_name = "minimal";
        filter = include_exes ? ffubox::prep::ExtractFilter(MinimalWithExesFilter)
                              : ffubox::prep::ExtractFilter(MinimalMainOsFilter);
    } else if (mode == UnpackMode::Shell) {
        mode_name = "shell";
        filter = ffubox::prep::ExtractFilter(ShellMainOsFilter);
    }

    std::cout << "Extracting MainOS (" << mode_name << ") -> " << rootfs_dir << "...\n";
    if (!ntfs.ExtractTree(rootfs_dir, filter, casefold_entries, stats, &err)) {
        std::cerr << "Error extracting MainOS: " << err << "\n";
        return 3;
    }
    std::cout << "  MainOS: extracted=" << stats.files_extracted
              << " skipped=" << stats.files_skipped
              << " failed=" << stats.files_failed
              << " bytes=" << stats.bytes_written << "\n";

    // Extract FAT32 boot/device partitions on full unpack
    if (mode == UnpackMode::Full) {
        for (const char* pname : {"EFIESP", "PLAT", "DPP"}) {
            const auto* part = disk.FindPartition(pname);
            if (!part || part->detected_fs != "FAT32") continue;
            ffubox::prep::Fat32Volume fat;
            if (!fat.Open(disk, *part, &err)) continue;
            const std::string sub_dir = (std::filesystem::path(rootfs_dir) / pname).string();
            ffubox::prep::ExtractStats fstats;
            std::vector<std::pair<std::string, std::string>> fcf;
            fat.ExtractTree(sub_dir, {}, fcf, fstats, &err);
            for (auto& kv : fcf) {
                const std::string prefix = std::string(pname) + "/";
                casefold_entries.emplace_back(ToLower(prefix) + kv.first, prefix + kv.second);
            }
            std::cout << "  " << pname << ": extracted=" << fstats.files_extracted
                      << " bytes=" << fstats.bytes_written << "\n";
        }
    }

    // Write casefold_index.txt
    std::sort(casefold_entries.begin(), casefold_entries.end());
    {
        std::ofstream cf(std::filesystem::path(out_dir) / "casefold_index.txt", std::ios::trunc);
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
        std::ofstream sf(std::filesystem::path(out_dir) / "ssns.json", std::ios::trunc);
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

    std::cout << "Wrote casefold_index.txt (" << casefold_entries.size() << " entries), "
              << "ssns.json (ntdll=" << ntdll_ssn.ssn_to_name.size()
              << ", win32u=" << win32u_ssn.ssn_to_name.size() << "), "
              << "and profile.json in " << out_dir << "\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage:\n"
                  << "  ffubox-prep inspect <firmware.ffu>\n"
                  << "  ffubox-prep list-sys32 <firmware.ffu> [ext_filter]\n"
                  << "  ffubox-prep unpack <firmware.ffu> <out_profile_dir> [--minimal] [--extract-exes] [--shell]\n"
                  << "  ffubox-prep inspect-ffu <firmware.ffu>\n"
                  << "  ffubox-prep extract-ssn <ntdll.dll|win32u.dll>\n"
                  << "  ffubox-prep init-profile <RM-1085|RM-875|RM-937|RM-801|1030> <out_dir>\n";
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "inspect" && argc >= 3) {
        return CmdInspect(argv[2], true);
    }
    if (cmd == "list-sys32" && argc >= 3) {
        return CmdListSys32(argv[2], argc >= 4 ? argv[3] : "");
    }
    if (cmd == "inspect-ffu" && argc >= 3) {
        return CmdInspect(argv[2], false);
    }
    if (cmd == "unpack" && argc >= 4) {
        UnpackMode mode = UnpackMode::Full;
        bool include_exes = false;
        for (int i = 4; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--minimal") mode = UnpackMode::Minimal;
            if (arg == "--shell") mode = UnpackMode::Shell;
            if (arg == "--extract-exes") include_exes = true;
        }
        return CmdUnpack(argv[2], argv[3], mode, include_exes);
    }
    if (cmd == "extract-ssn" && argc >= 3) {
        ffubox::nt32::SsnTable table;
        std::string err;
        if (!ffubox::nt32::ExtractSsnTableFromFile(argv[2], table, &err)) {
            std::cerr << "Error: " << err << "\n";
            return 2;
        }
        std::cout << table.ToJson();
        return 0;
    }
    if (cmd == "init-profile" && argc >= 4) {
        auto profile = ffubox::prep::FindDeviceProfile(argv[2]);
        if (!profile) {
            std::cerr << "Unknown device profile ID: " << argv[2] << "\n";
            return 2;
        }
        std::string err;
        if (!ffubox::prep::WriteProfileManifest(*profile, argv[3], "unknown", &err)) {
            std::cerr << "Error: " << err << "\n";
            return 2;
        }
        std::cout << "Created profile.json for " << profile->model_name << " in " << argv[3] << "\n";
        return 0;
    }

    std::cerr << "Invalid command or missing arguments.\n";
    return 1;
}
