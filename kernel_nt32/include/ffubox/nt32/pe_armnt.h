#pragma once

#include <cstdint>

namespace ffubox::nt32 {

constexpr uint16_t IMAGE_DOS_SIGNATURE      = 0x5A4Du; // "MZ"
constexpr uint32_t IMAGE_NT_SIGNATURE       = 0x00004550u; // "PE\0\0"
constexpr uint16_t IMAGE_FILE_MACHINE_ARMNT = 0x01C4u; // Thumb-2 only Windows RT/WP8/W10M
constexpr uint16_t IMAGE_NT_OPTIONAL_HDR32_MAGIC = 0x010Bu;

constexpr uint32_t IMAGE_DIRECTORY_ENTRY_EXPORT    = 0;
constexpr uint32_t IMAGE_DIRECTORY_ENTRY_IMPORT    = 1;
constexpr uint32_t IMAGE_DIRECTORY_ENTRY_EXCEPTION = 3;
constexpr uint32_t IMAGE_DIRECTORY_ENTRY_BASERELOC = 5;
constexpr uint32_t IMAGE_DIRECTORY_ENTRY_TLS       = 9;
constexpr uint32_t IMAGE_DIRECTORY_ENTRY_IAT       = 12;

constexpr uint32_t IMAGE_SCN_MEM_EXECUTE = 0x20000000u;
constexpr uint32_t IMAGE_SCN_MEM_READ    = 0x40000000u;
constexpr uint32_t IMAGE_SCN_MEM_WRITE   = 0x80000000u;

constexpr uint16_t IMAGE_REL_BASED_ABSOLUTE    = 0;
constexpr uint16_t IMAGE_REL_BASED_HIGHLOW     = 3;
constexpr uint16_t IMAGE_REL_BASED_ARM_MOV32T  = 7;

#pragma pack(push, 1)

struct ImageDosHeader {
    uint16_t e_magic;
    uint16_t e_cblp;
    uint16_t e_cp;
    uint16_t e_crlc;
    uint16_t e_cparhdr;
    uint16_t e_minalloc;
    uint16_t e_maxalloc;
    uint16_t e_ss;
    uint16_t e_sp;
    uint16_t e_csum;
    uint16_t e_ip;
    uint16_t e_cs;
    uint16_t e_lfarlc;
    uint16_t e_ovno;
    uint16_t e_res[4];
    uint16_t e_oemid;
    uint16_t e_oeminfo;
    uint16_t e_res2[10];
    uint32_t e_lfanew;
};

struct ImageFileHeader {
    uint16_t Machine;
    uint16_t NumberOfSections;
    uint32_t TimeDateStamp;
    uint32_t PointerToSymbolTable;
    uint32_t NumberOfSymbols;
    uint16_t SizeOfOptionalHeader;
    uint16_t Characteristics;
};

struct ImageDataDirectory {
    uint32_t VirtualAddress;
    uint32_t Size;
};

struct ImageOptionalHeader32 {
    uint16_t Magic;
    uint8_t  MajorLinkerVersion;
    uint8_t  MinorLinkerVersion;
    uint32_t SizeOfCode;
    uint32_t SizeOfInitializedData;
    uint32_t SizeOfUninitializedData;
    uint32_t AddressOfEntryPoint;
    uint32_t BaseOfCode;
    uint32_t BaseOfData;
    uint32_t ImageBase;
    uint32_t SectionAlignment;
    uint32_t FileAlignment;
    uint16_t MajorOperatingSystemVersion;
    uint16_t MinorOperatingSystemVersion;
    uint16_t MajorImageVersion;
    uint16_t MinorImageVersion;
    uint16_t MajorSubsystemVersion;
    uint16_t MinorSubsystemVersion;
    uint32_t Win32VersionValue;
    uint32_t SizeOfImage;
    uint32_t SizeOfHeaders;
    uint32_t CheckSum;
    uint16_t Subsystem;
    uint16_t DllCharacteristics;
    uint32_t SizeOfStackReserve;
    uint32_t SizeOfStackCommit;
    uint32_t SizeOfHeapReserve;
    uint32_t SizeOfHeapCommit;
    uint32_t LoaderFlags;
    uint32_t NumberOfRvaAndSizes;
    ImageDataDirectory DataDirectory[16];
};

struct ImageNtHeaders32 {
    uint32_t Signature;
    ImageFileHeader FileHeader;
    ImageOptionalHeader32 OptionalHeader;
};

struct ImageSectionHeader {
    char     Name[8];
    uint32_t VirtualSize;
    uint32_t VirtualAddress;
    uint32_t SizeOfRawData;
    uint32_t PointerToRawData;
    uint32_t PointerToRelocations;
    uint32_t PointerToLinenumbers;
    uint16_t NumberOfRelocations;
    uint16_t NumberOfLinenumbers;
    uint32_t Characteristics;
};

struct ImageExportDirectory {
    uint32_t Characteristics;
    uint32_t TimeDateStamp;
    uint16_t MajorVersion;
    uint16_t MinorVersion;
    uint32_t Name;
    uint32_t Base;
    uint32_t NumberOfFunctions;
    uint32_t NumberOfNames;
    uint32_t AddressOfFunctions;
    uint32_t AddressOfNames;
    uint32_t AddressOfNameOrdinals;
};

struct ImageImportDescriptor {
    uint32_t OriginalFirstThunk;
    uint32_t TimeDateStamp;
    uint32_t ForwarderChain;
    uint32_t Name;
    uint32_t FirstThunk;
};

struct ImageBaseRelocation {
    uint32_t VirtualAddress;
    uint32_t SizeOfBlock;
};

#pragma pack(pop)

} // namespace ffubox::nt32
