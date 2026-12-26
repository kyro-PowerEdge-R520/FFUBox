#include "ffubox/cpu_backend.h"
#include "ffubox/guest_arena.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/nt_kernel.h"
#include "ffubox/nt32/pe_armnt.h"
#include "ffubox/nt32/pe_loader.h"
#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/nt32/teb_kuser.h"
#include "ffubox/prep/ffu_parser.h"
#include "ffubox/prep/profile_manifest.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/tier_detect.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#undef assert
#define assert(expr) do { \
    if (!(expr)) { \
        std::cerr << "ASSERT failed at line " << __LINE__ << ": " #expr "\n"; \
        std::exit(1); \
    } \
} while (0)

using namespace ffubox;
using namespace ffubox::nt32;
using namespace ffubox::prep;

namespace {

void WriteBytes(std::vector<uint8_t>& buf, size_t off, const void* src, size_t len) {
    if (off + len > buf.size()) {
        buf.resize(off + len, 0);
    }
    std::memcpy(buf.data() + off, src, len);
}

// Helper to write a 16-bit halfword into a Thumb-2 code buffer
void Emit16(std::vector<uint8_t>& code, uint16_t hw) {
    code.push_back(static_cast<uint8_t>(hw & 0xFFu));
    code.push_back(static_cast<uint8_t>(hw >> 8));
}

void Emit32(std::vector<uint8_t>& code, uint16_t hw1, uint16_t hw2) {
    Emit16(code, hw1);
    Emit16(code, hw2);
}

// Builds a valid minimal PE32 ARMNT ntdll.dll in memory with exported syscall stubs.
std::vector<uint8_t> BuildSyntheticNtdll() {
    std::vector<uint8_t> pe(0x3000, 0);

    ImageDosHeader dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = 0x80;
    WriteBytes(pe, 0, &dos, sizeof(dos));

    ImageNtHeaders32 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.Machine = IMAGE_FILE_MACHINE_ARMNT;
    nt.FileHeader.NumberOfSections = 2;
    nt.FileHeader.SizeOfOptionalHeader = sizeof(ImageOptionalHeader32);
    nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    nt.OptionalHeader.ImageBase = 0x77000000u;
    nt.OptionalHeader.SectionAlignment = 0x1000u;
    nt.OptionalHeader.FileAlignment = 0x1000u;
    nt.OptionalHeader.SizeOfImage = 0x3000u;
    nt.OptionalHeader.SizeOfHeaders = 0x1000u;
    nt.OptionalHeader.NumberOfRvaAndSizes = 16;
    nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT] = {0x2000u, 0x0400u};
    WriteBytes(pe, 0x80, &nt, sizeof(nt));

    ImageSectionHeader secs[2]{};
    std::memcpy(secs[0].Name, ".text\0\0\0", 8);
    secs[0].VirtualAddress = 0x1000u;
    secs[0].VirtualSize = 0x1000u;
    secs[0].PointerToRawData = 0x1000u;
    secs[0].SizeOfRawData = 0x1000u;
    secs[0].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE;

    std::memcpy(secs[1].Name, ".edata\0\0", 8);
    secs[1].VirtualAddress = 0x2000u;
    secs[1].VirtualSize = 0x1000u;
    secs[1].PointerToRawData = 0x2000u;
    secs[1].SizeOfRawData = 0x1000u;
    secs[1].Characteristics = IMAGE_SCN_MEM_READ;
    WriteBytes(pe, 0x80 + sizeof(nt), secs, sizeof(secs));

    struct StubSpec {
        const char* name;
        uint16_t ssn;
        uint32_t code_rva;
    };
    const StubSpec stubs[] = {
        {"NtWriteFile",              0x0008u, 0x1000u},
        {"ZwWriteFile",              0x0008u, 0x1000u}, // alias -> prefer NtWriteFile
        {"NtTerminateProcess",       0x002Cu, 0x1010u},
        {"NtQuerySystemInformation", 0x0036u, 0x1020u},
    };

    // Emit Thumb-2 syscall stubs into .text
    for (const auto& s : stubs) {
        std::vector<uint8_t> code;
        uint16_t hw1 = 0, hw2 = 0;
        thumb2::EncodeMovw(12, s.ssn, hw1, hw2);
        Emit32(code, hw1, hw2);
        Emit16(code, thumb2::EncodeSvc(kSvcNtSyscall));
        Emit16(code, thumb2::kBxLr);
        WriteBytes(pe, s.code_rva, code.data(), code.size());
    }

    // Build Export Directory in .edata (RVA 0x2000)
    const uint32_t num_exports = 4;
    ImageExportDirectory exp{};
    exp.Base = 1;
    exp.NumberOfFunctions = num_exports;
    exp.NumberOfNames = num_exports;
    exp.AddressOfFunctions    = 0x2040u;
    exp.AddressOfNames        = 0x2060u;
    exp.AddressOfNameOrdinals = 0x2080u;
    WriteBytes(pe, 0x2000, &exp, sizeof(exp));

    uint32_t str_cursor = 0x20A0u;
    for (uint32_t i = 0; i < num_exports; ++i) {
        const uint32_t func_rva = stubs[i].code_rva | 1u; // with Thumb bit
        WriteBytes(pe, 0x2040 + i * 4, &func_rva, 4);
        WriteBytes(pe, 0x2060 + i * 4, &str_cursor, 4);
        uint16_t ord = static_cast<uint16_t>(i);
        WriteBytes(pe, 0x2080 + i * 2, &ord, 2);

        const size_t slen = std::strlen(stubs[i].name) + 1;
        WriteBytes(pe, str_cursor, stubs[i].name, slen);
        str_cursor += static_cast<uint32_t>(slen);
    }

    return pe;
}

// Builds a valid minimal PE32 ARMNT hello_armnt.exe in memory that:
// 1. Reads TEB via MRC p15, 0, R0, c13, c0, 2 and loads TEB->Self into R1
// 2. Calls imported d3d11.dll!D3D11CreateDevice via IAT -> native HLE thunk stub
// 3. Invokes NtWriteFile (SSN 0x0008) to print "Hello from FFUBox ARMNT!\n"
// 4. Invokes unimplemented SSN 0x0099 (verifies UNIMPL log format)
// 5. Invokes NtTerminateProcess (SSN 0x002C) with exit_code = 0
std::vector<uint8_t> BuildSyntheticHelloArmnt(const char* message, uint32_t image_base = 0x00400000u) {
    std::vector<uint8_t> pe(0x3000, 0);

    ImageDosHeader dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = 0x80;
    WriteBytes(pe, 0, &dos, sizeof(dos));

    ImageNtHeaders32 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.Machine = IMAGE_FILE_MACHINE_ARMNT;
    nt.FileHeader.NumberOfSections = 2;
    nt.FileHeader.SizeOfOptionalHeader = sizeof(ImageOptionalHeader32);
    nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    nt.OptionalHeader.ImageBase = image_base;
    nt.OptionalHeader.AddressOfEntryPoint = 0x1000u;
    nt.OptionalHeader.SectionAlignment = 0x1000u;
    nt.OptionalHeader.FileAlignment = 0x1000u;
    nt.OptionalHeader.SizeOfImage = 0x3000u;
    nt.OptionalHeader.SizeOfHeaders = 0x1000u;
    nt.OptionalHeader.NumberOfRvaAndSizes = 16;
    nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT] = {0x2100u, 0x40u};
    WriteBytes(pe, 0x80, &nt, sizeof(nt));

    ImageSectionHeader secs[2]{};
    std::memcpy(secs[0].Name, ".text\0\0\0", 8);
    secs[0].VirtualAddress = 0x1000u;
    secs[0].VirtualSize = 0x1000u;
    secs[0].PointerToRawData = 0x1000u;
    secs[0].SizeOfRawData = 0x1000u;
    secs[0].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE;

    std::memcpy(secs[1].Name, ".rdata\0\0", 8);
    secs[1].VirtualAddress = 0x2000u;
    secs[1].VirtualSize = 0x1000u;
    secs[1].PointerToRawData = 0x2000u;
    secs[1].SizeOfRawData = 0x1000u;
    secs[1].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
    WriteBytes(pe, 0x80 + sizeof(nt), secs, sizeof(secs));

    // Data in .rdata (RVA 0x2000)
    const uint32_t msg_len = static_cast<uint32_t>(std::strlen(message));
    const GuestAddr msg_va = image_base + 0x2000u;
    WriteBytes(pe, 0x2000, message, msg_len + 1);

    // Import Directory at 0x2100: imports d3d11.dll!D3D11CreateDevice
    const uint32_t iat_rva = 0x2180u;
    const uint32_t ilt_rva = 0x2190u;
    const uint32_t dll_name_rva = 0x21A0u;
    const uint32_t sym_hint_name_rva = 0x21B0u;

    ImageImportDescriptor desc{};
    desc.OriginalFirstThunk = ilt_rva;
    desc.Name = dll_name_rva;
    desc.FirstThunk = iat_rva;
    WriteBytes(pe, 0x2100, &desc, sizeof(desc));

    const uint32_t ilt_entry = sym_hint_name_rva;
    WriteBytes(pe, ilt_rva, &ilt_entry, 4);
    WriteBytes(pe, iat_rva, &ilt_entry, 4);

    const char* dll_name = "d3d11.dll";
    WriteBytes(pe, dll_name_rva, dll_name, std::strlen(dll_name) + 1);

    uint16_t hint = 0;
    const char* sym_name = "D3D11CreateDevice";
    WriteBytes(pe, sym_hint_name_rva, &hint, 2);
    WriteBytes(pe, sym_hint_name_rva + 2, sym_name, std::strlen(sym_name) + 1);

    // Emit Thumb-2 entry point code at .text (RVA 0x1000)
    std::vector<uint8_t> code;
    uint16_t hw1 = 0, hw2 = 0;

    // 1. MRC p15, 0, R0, c13, c0, 2  (R0 = TEB)
    thumb2::EncodeMrcTpidrurw(0, hw1, hw2);
    Emit32(code, hw1, hw2);
    // LDR R1, [R0, #0x18] (R1 = TEB->NtTib.Self)
    Emit16(code, static_cast<uint16_t>(0x6800u | ((0x18u / 4u) << 6) | (0u << 3) | 1u));
    // CMP R0, R1
    Emit16(code, 0x4288u);

    // 2. Call imported d3d11.dll!D3D11CreateDevice via IAT
    const GuestAddr iat_va = image_base + iat_rva;
    thumb2::EncodeMovw(0, static_cast<uint16_t>(iat_va & 0xFFFFu), hw1, hw2);
    Emit32(code, hw1, hw2);
    thumb2::EncodeMovt(0, static_cast<uint16_t>(iat_va >> 16), hw1, hw2);
    Emit32(code, hw1, hw2);
    // LDR R0, [R0, #0]
    Emit16(code, 0x6800u);
    // MOVW R1, #0x1234 (pass magic arg to HLE thunk)
    thumb2::EncodeMovw(1, 0x1234u, hw1, hw2);
    Emit32(code, hw1, hw2);
    // BLX R0
    Emit16(code, 0x4780u);
    // MOV R4, R0 (stash thunk return value 0xDEADBEEF in R4)
    Emit16(code, 0x4604u);

    // 3. Call NtWriteFile (SSN 0x0008): R0=1 (stdout), R1=msg_va, R2=msg_len
    Emit16(code, 0x2001u); // MOVS R0, #1
    thumb2::EncodeMovw(1, static_cast<uint16_t>(msg_va & 0xFFFFu), hw1, hw2);
    Emit32(code, hw1, hw2);
    thumb2::EncodeMovt(1, static_cast<uint16_t>(msg_va >> 16), hw1, hw2);
    Emit32(code, hw1, hw2);
    Emit16(code, static_cast<uint16_t>(0x2200u | (msg_len & 0xFFu))); // MOVS R2, #msg_len
    thumb2::EncodeMovw(12, 0x0008u, hw1, hw2);
    Emit32(code, hw1, hw2);
    Emit16(code, thumb2::EncodeSvc(kSvcNtSyscall));

    // 4. Invoke unimplemented syscall SSN 0x0099
    thumb2::EncodeMovw(12, 0x0099u, hw1, hw2);
    Emit32(code, hw1, hw2);
    Emit16(code, thumb2::EncodeSvc(kSvcNtSyscall));

    // 5. NtTerminateProcess (SSN 0x002C): R0=0, R1=0
    Emit16(code, 0x2000u); // MOVS R0, #0
    Emit16(code, 0x2100u); // MOVS R1, #0
    thumb2::EncodeMovw(12, 0x002Cu, hw1, hw2);
    Emit32(code, hw1, hw2);
    Emit16(code, thumb2::EncodeSvc(kSvcNtSyscall));

    WriteBytes(pe, 0x1000, code.data(), code.size());
    return pe;
}

// Builds a minimal valid FFU v1 image in memory containing:
// Security Header -> Image Header -> Store Header v1 -> WriteDescriptors -> Protective MBR + GPT + NTFS/FAT32 boot sectors
std::vector<uint8_t> BuildSyntheticFfuV1() {
    const uint32_t chunk_bytes = 4096u; // 4KB chunk for compact test fixture
    const uint32_t block_bytes = 4096u;
    std::vector<uint8_t> ffu;

    // 1. Security Header at 0x0000
    FfuSecurityHeader sec{};
    sec.Size = sizeof(FfuSecurityHeader);
    std::memcpy(sec.Signature, "SignedImage ", 12);
    sec.ChunkSizeInKb = chunk_bytes / 1024u;
    sec.AlgId = 0x0000800Cu;
    WriteBytes(ffu, 0, &sec, sizeof(sec));
    ffu.resize(chunk_bytes, 0);

    // 2. Image Header at 0x1000
    const size_t img_off = chunk_bytes;
    const std::string manifest = "[FullFlash]\nDescription=FFUBox Test Lumia 950 XL\n";
    FfuImageHeader img{};
    img.Size = sizeof(FfuImageHeader);
    std::memcpy(img.Signature, "ImageFlash  ", 12);
    img.ManifestLength = static_cast<uint32_t>(manifest.size());
    img.ChunkSize = chunk_bytes / 1024u;
    WriteBytes(ffu, img_off, &img, sizeof(img));
    WriteBytes(ffu, img_off + sizeof(img), manifest.data(), manifest.size());
    ffu.resize(chunk_bytes * 2, 0);

    // 3. Store Header v1 at 0x2000
    const size_t store_off = chunk_bytes * 2;
    FfuStoreHeaderV1 store{};
    store.UpdateType = 0;
    store.MajorVersion = 1;
    store.MinorVersion = 0;
    store.FullFlashMajorVersion = 2;
    store.FullFlashMinorVersion = 0;
    std::strncpy(store.PlatformId, "Microsoft.MSM8994.P6211", sizeof(store.PlatformId) - 1);
    store.BlockSizeInBytes = block_bytes;
    store.WriteDescriptorCount = 1;
    store.WriteDescriptorLength = 16; // 1 entry with 1 disk location
    store.ValidateDescriptorCount = 0;
    store.ValidateDescriptorLength = 0;
    WriteBytes(ffu, store_off, &store, sizeof(store));

    // WriteDescriptor: 1 location, 4 contiguous blocks starting at block 0
    const uint32_t desc[4] = {1, 4, 0, 0};
    WriteBytes(ffu, store_off + sizeof(store), desc, sizeof(desc));

    // Payload starts at next chunk boundary (0x3000)
    const size_t payload_off = chunk_bytes * 3;
    ffu.resize(payload_off + block_bytes * 4, 0);

    // LBA 1 (offset 512): GPT Header
    GptHeader gpt{};
    std::memcpy(gpt.Signature, "EFI PART", 8);
    gpt.Revision = 0x00010000u;
    gpt.HeaderSize = 92;
    gpt.CurrentLBA = 1;
    gpt.PartitionEntryLBA = 2;
    gpt.NumPartitionEntries = 2;
    gpt.SizeOfPartitionEntry = sizeof(GptPartitionEntry);
    WriteBytes(ffu, payload_off + 512, &gpt, sizeof(gpt));

    // LBA 2 (offset 1024): Partition 0 = EFIESP (LBA 8..15, FAT32)
    GptPartitionEntry p0{};
    p0.TypeGUID[0] = 0x28;
    p0.FirstLBA = 8;
    p0.LastLBA = 15;
    const char* name0 = "EFIESP";
    for (size_t i = 0; name0[i]; ++i) p0.NameUtf16[i] = static_cast<uint16_t>(name0[i]);
    WriteBytes(ffu, payload_off + 1024, &p0, sizeof(p0));

    // LBA 2 (offset 1024 + 128): Partition 1 = MainOS (LBA 16..31, NTFS)
    GptPartitionEntry p1{};
    p1.TypeGUID[0] = 0xA2;
    p1.FirstLBA = 16;
    p1.LastLBA = 31;
    const char* name1 = "MainOS";
    for (size_t i = 0; name1[i]; ++i) p1.NameUtf16[i] = static_cast<uint16_t>(name1[i]);
    WriteBytes(ffu, payload_off + 1024 + sizeof(GptPartitionEntry), &p1, sizeof(p1));

    // Boot sector for EFIESP (LBA 8 -> offset 4096)
    WriteBytes(ffu, payload_off + 8 * 512 + 82, "FAT32   ", 8);
    // Boot sector for MainOS (LBA 16 -> offset 8192)
    WriteBytes(ffu, payload_off + 16 * 512 + 3, "NTFS    ", 8);

    return ffu;
}

void TestGuestArena() {
    std::cout << "[TEST 1] GuestArena 4GB reservation + 4KB-on-16KB tracking + guard page...\n";
    GuestArena arena;
    assert(arena.Initialize(kFullGuestArenaSize));
    assert(arena.ArenaSize() >= 0x80000000ULL);

    // Commit two adjacent 4KB guest pages inside the same 16KB host page
    const GuestAddr p0 = 0x00200000u;
    const GuestAddr p1 = 0x00201000u;
    assert(arena.ReserveAndCommit(p0, kGuestPageSize, kPageRead | kPageWrite) == STATUS_SUCCESS);
    assert(arena.ReserveAndCommit(p1, kGuestPageSize, kPageRead | kPageWrite | kPageGuard) == STATUS_SUCCESS);

    uint32_t v = 0xCAFEBABEu;
    assert(arena.WriteValue(p0, v));
    uint32_t out = 0;
    assert(arena.ReadValue(p0, out) && out == 0xCAFEBABEu);

    // Software guard page must reject access even when sharing a 16KB host page with p0
    NtStatus fault = STATUS_SUCCESS;
    assert(!arena.CheckAccess(p1, 4, kPageRead, &fault));
    assert(fault == STATUS_GUARD_PAGE_VIOLATION);

    std::cout << "  PASS (host_page_size=" << arena.HostPageSize() << ")\n";
}

void TestFfuParser() {
    std::cout << "[TEST 2] FfuParser v1 + GPT + NTFS/FAT32 detection...\n";
    const auto ffu = BuildSyntheticFfuV1();
    FfuImageInfo info;
    std::string err;
    assert(FfuParser::ParseBuffer(ffu.data(), ffu.size(), info, &err));
    assert(info.store_major_version == 1);
    assert(info.platform_id == "Microsoft.MSM8994.P6211");
    assert(info.partitions.size() == 2);
    assert(info.partitions[0].name == "EFIESP");
    assert(info.partitions[0].detected_fs == "FAT32");
    assert(info.partitions[1].name == "MainOS");
    assert(info.partitions[1].detected_fs == "NTFS");
    std::cout << "  PASS (platform=" << info.platform_id << ", MainOS=NTFS, EFIESP=FAT32)\n";
}

void TestSsnExtractor() {
    std::cout << "[TEST 3] Dynamic ARMNT ntdll.dll SSN extraction...\n";
    const auto ntdll_buf = BuildSyntheticNtdll();
    SsnTable table;
    std::string err;
    assert(ExtractSsnTableFromBuffer(ntdll_buf.data(), ntdll_buf.size(), "ntdll.dll", table, &err));
    assert(table.LookupName(0x0008u) == "NtWriteFile");
    assert(table.LookupName(0x002Cu) == "NtTerminateProcess");
    assert(table.LookupName(0x0036u) == "NtQuerySystemInformation");
    assert(table.LookupSsn("NtWriteFile") == 0x0008u);
    std::cout << "  PASS (discovered " << table.ssn_to_name.size() << " dynamic SSNs)\n";
}

void TestNt32ExecutionAndThunk() {
    std::cout << "[TEST 4] Nt32Kernel + PeLoader + Thumb-2 CPU + Native Thunk + UNIMPL log...\n";
    const std::string log_path = "/tmp/ffubox_test_logs.log";
    std::filesystem::remove(log_path);
    Logger::Instance().Configure(log_path, 256, 1024 * 1024, false);
    Logger::Instance().ClearRingBuffer();

    const auto caps = DetectHostCapabilities();
    std::cout << "  Host: " << caps.summary << "\n";

    GuestArena arena;
    assert(arena.Initialize(kFullGuestArenaSize));

    ThunkRegistry thunks;
    thunks.Initialize(arena);
    thunks.ParseToggleList("--native-thunk=d3d11,dxgi,mfplat");
    bool thunk_called = false;
    thunks.RegisterThunk("d3d11.dll", "D3D11CreateDevice", [&](ThunkCallContext& call) {
        assert(call.ReadArgU32(1) == 0x1234u);
        thunk_called = true;
        call.SetReturnU32(0xDEADBEEFu);
    });

    PeLoader loader(arena, thunks);
    Nt32Kernel kernel(arena, thunks, loader);
    assert(kernel.Initialize("RM-1085_15254", 10, 0, 15254));

    // Dynamically extract SSN table from synthetic ntdll.dll
    const auto ntdll_buf = BuildSyntheticNtdll();
    SsnTable ssn_table;
    std::string err;
    assert(ExtractSsnTableFromBuffer(ntdll_buf.data(), ntdll_buf.size(), "ntdll.dll", ssn_table, &err));
    kernel.SetSsnTable(std::move(ssn_table));

    // Load & execute hello_armnt.exe
    const char* msg = "Hello from FFUBox ARMNT!\n";
    const auto exe_buf = BuildSyntheticHelloArmnt(msg);
    LoadedModule mod;
    assert(loader.LoadImageFromBuffer(exe_buf.data(), exe_buf.size(), "hello_armnt.exe", mod, &err));

    std::string captured_stdout;
    kernel.SetStdoutCallback([&](const std::string& s) { captured_stdout += s; });

    uint32_t exit_code = 999;
    assert(kernel.ExecuteModule(mod, 10000, &exit_code));
    assert(kernel.DidTerminate());
    assert(exit_code == 0);
    assert(thunk_called);
    assert(kernel.Cpu()->Context().r[4] == 0xDEADBEEFu);
    assert(captured_stdout == msg);

    // Verify UNIMPL diagnostic format in logs.log
    Logger::Instance().Flush();
    std::ifstream lf(log_path);
    std::string all_logs((std::istreambuf_iterator<char>(lf)), std::istreambuf_iterator<char>());
    assert(all_logs.find("[RM-1085_15254][100:104] UNIMPL SSN=0x0099") != std::string::npos);
    assert(all_logs.find("Caller=hello_armnt.exe+") != std::string::npos);
    std::cout << "  PASS (stdout=\"" << "Hello from FFUBox ARMNT!\\n"
              << "\", thunk_ret=0xDEADBEEF, UNIMPL log verified)\n";
}

} // namespace

int main() {
    TestGuestArena();
    TestFfuParser();
    TestSsnExtractor();
    TestNt32ExecutionAndThunk();
    std::cout << "\nALL PHASE 0 & PHASE 1 TESTS PASSED.\n";
    return 0;
}
