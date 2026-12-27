// boot/pe_loader.c
#include "pe_loader.h"

#pragma pack(push, 1)
typedef struct {
    UINT16 e_magic;      // 'MZ' = 0x5A4D
    UINT8  pad[58];
    UINT32 e_lfanew;     // Offset to PE signature
} DOS_HEADER;

typedef struct {
    UINT32 Signature;    // 'PE\0\0' = 0x00004550
    UINT16 Machine;      // 0x8664 (AMD64)
    UINT16 NumberOfSections;
    UINT32 TimeDateStamp;
    UINT32 PointerToSymbolTable;
    UINT32 NumberOfSymbols;
    UINT16 SizeOfOptionalHeader;
    UINT16 Characteristics;
} COFF_HEADER;

typedef struct {
    UINT32 VirtualAddress;
    UINT32 Size;
} DATA_DIRECTORY;

typedef struct {
    UINT16 Magic;        // 0x020B (PE32+)
    UINT8  MajorLinkerVersion;
    UINT8  MinorLinkerVersion;
    UINT32 SizeOfCode;
    UINT32 SizeOfInitializedData;
    UINT32 SizeOfUninitializedData;
    UINT32 AddressOfEntryPoint;
    UINT32 BaseOfCode;
    UINT64 ImageBase;
    UINT32 SectionAlignment;
    UINT32 FileAlignment;
    UINT16 MajorOperatingSystemVersion;
    UINT16 MinorOperatingSystemVersion;
    UINT16 MajorImageVersion;
    UINT16 MinorImageVersion;
    UINT16 MajorSubsystemVersion;
    UINT16 MinorSubsystemVersion;
    UINT32 Win32VersionValue;
    UINT32 SizeOfImage;
    UINT32 SizeOfHeaders;
    UINT32 CheckSum;
    UINT16 Subsystem;
    UINT16 DllCharacteristics;
    UINT64 SizeOfStackReserve;
    UINT64 SizeOfStackCommit;
    UINT64 SizeOfHeapReserve;
    UINT64 SizeOfHeapCommit;
    UINT32 LoaderFlags;
    UINT32 NumberOfRvaAndSizes;
    DATA_DIRECTORY DataDirectory[16];
} OPTIONAL_HEADER64;

typedef struct {
    CHAR8  Name[8];
    UINT32 VirtualSize;
    UINT32 VirtualAddress;
    UINT32 SizeOfRawData;
    UINT32 PointerToRawData;
    UINT32 PointerToRelocations;
    UINT32 PointerToLinenumbers;
    UINT16 NumberOfRelocations;
    UINT16 NumberOfLinenumbers;
    UINT32 Characteristics;
} SECTION_HEADER;

typedef struct {
    UINT32 VirtualAddress;
    UINT32 SizeOfBlock;
} BASE_RELOC_BLOCK;
#pragma pack(pop)

#define DIR_BASERELOC 5
#define REL_BASED_DIR64 10

static void MemZero(void *dst, UINTN n) {
    UINT8 *p = (UINT8 *)dst;
    while (n--) *p++ = 0;
}

static void MemCopy(void *dst, const void *src, UINTN n) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    while (n--) *d++ = *s++;
}

EFI_STATUS LoadPeKernel(
    EFI_BOOT_SERVICES *BS,
    const VOID *FileBuffer,
    UINTN FileSize,
    UINT64 *OutKernelBase,
    UINT64 *OutKernelSize,
    KernelEntryFn *OutEntryPoint
) {
    const UINT8 *base = (const UINT8 *)FileBuffer;
    const DOS_HEADER *dos = (const DOS_HEADER *)base;
    if (FileSize < sizeof(*dos) || dos->e_magic != 0x5A4D ||
        dos->e_lfanew > FileSize - sizeof(COFF_HEADER)) return EFI_LOAD_ERROR;

    const COFF_HEADER *coff = (const COFF_HEADER *)(base + dos->e_lfanew);
    if (coff->Signature != 0x00004550 || coff->Machine != 0x8664) return EFI_UNSUPPORTED;

    UINTN offset = dos->e_lfanew + sizeof(*coff);
    if (coff->SizeOfOptionalHeader < sizeof(OPTIONAL_HEADER64) ||
        coff->SizeOfOptionalHeader > FileSize - offset) return EFI_LOAD_ERROR;
    const OPTIONAL_HEADER64 *opt = (const OPTIONAL_HEADER64 *)((const UINT8 *)(coff + 1));
    if (opt->Magic != 0x020B) return EFI_UNSUPPORTED;

    offset += coff->SizeOfOptionalHeader;
    if (!coff->NumberOfSections ||
        coff->NumberOfSections > (FileSize - offset) / sizeof(SECTION_HEADER) ||
        opt->SizeOfHeaders > FileSize || opt->SizeOfHeaders > opt->SizeOfImage ||
        opt->AddressOfEntryPoint >= opt->SizeOfImage) return EFI_LOAD_ERROR;
    const SECTION_HEADER *sec = (const SECTION_HEADER *)(base + offset);
    for (UINT16 i = 0; i < coff->NumberOfSections; i++) {
        if (sec[i].PointerToRawData > FileSize ||
            sec[i].SizeOfRawData > FileSize - sec[i].PointerToRawData ||
            sec[i].VirtualAddress > opt->SizeOfImage ||
            sec[i].SizeOfRawData > opt->SizeOfImage - sec[i].VirtualAddress ||
            sec[i].VirtualSize > opt->SizeOfImage - sec[i].VirtualAddress)
            return EFI_LOAD_ERROR;
    }

    // Allocate EfiLoaderCode pages so NX/DEP protection permits execution
    UINTN pages = ((UINTN)opt->SizeOfImage + 0xFFF) / 0x1000;
    EFI_PHYSICAL_ADDRESS allocAddr = opt->ImageBase;
    EFI_STATUS status = BS->AllocatePages(AllocateAddress, EfiLoaderCode, pages, &allocAddr);
    if (EFI_ERROR(status)) {
        // Fallback: allocate anywhere if preferred ImageBase is occupied
        status = BS->AllocatePages(AllocateAnyPages, EfiLoaderCode, pages, &allocAddr);
        if (EFI_ERROR(status)) return status;
    }

    UINT8 *image = (UINT8 *)(UINTN)allocAddr;
    MemZero(image, pages * 0x1000);

    // Copy PE headers and map each section to its VirtualAddress
    MemCopy(image, base, opt->SizeOfHeaders);
    for (UINT16 i = 0; i < coff->NumberOfSections; i++) {
        if (sec[i].SizeOfRawData > 0) {
            MemCopy(image + sec[i].VirtualAddress, base + sec[i].PointerToRawData, sec[i].SizeOfRawData);
        }
    }

    // Apply .reloc delta if loaded at a different base address
    INT64 delta = (INT64)allocAddr - (INT64)opt->ImageBase;
    if (delta != 0) {
        DATA_DIRECTORY reloc = opt->DataDirectory[DIR_BASERELOC];
        if (opt->NumberOfRvaAndSizes <= DIR_BASERELOC || !reloc.Size ||
            reloc.VirtualAddress >= opt->SizeOfImage ||
            reloc.Size > opt->SizeOfImage - reloc.VirtualAddress) goto invalid;

        UINT8 *ptr = image + reloc.VirtualAddress;
        UINTN left = reloc.Size;
        while (left) {
            if (left < sizeof(BASE_RELOC_BLOCK)) goto invalid;
            BASE_RELOC_BLOCK block = *(BASE_RELOC_BLOCK *)ptr;
            if (block.SizeOfBlock < sizeof(block) || block.SizeOfBlock > left ||
                (block.SizeOfBlock & 1)) goto invalid;
            UINT16 *entries = (UINT16 *)(ptr + sizeof(block));
            UINTN count = (block.SizeOfBlock - sizeof(block)) / sizeof(UINT16);
            for (UINTN j = 0; j < count; j++) {
                UINT16 type = entries[j] >> 12;
                if (!type) continue;
                UINTN rva = (UINTN)block.VirtualAddress + (entries[j] & 0xfff);
                if (type != REL_BASED_DIR64 || rva + sizeof(UINT64) > opt->SizeOfImage)
                    goto invalid;
                UINT64 value;
                MemCopy(&value, image + rva, sizeof(value));
                value += delta;
                MemCopy(image + rva, &value, sizeof(value));
            }
            ptr += block.SizeOfBlock;
            left -= block.SizeOfBlock;
        }
    }

    *OutKernelBase = (UINT64)allocAddr;
    *OutKernelSize = opt->SizeOfImage;
    *OutEntryPoint = (KernelEntryFn)(UINTN)(allocAddr + opt->AddressOfEntryPoint);
    return EFI_SUCCESS;
invalid:
    BS->FreePages(allocAddr, pages);
    return EFI_LOAD_ERROR;
}
