#include <efi/efi.h>
#include "bootinfo.h"
#include "ohci_keyboard.h"
#include "pe_loader.h"

#include "blcfg.h"
#include "efs_boot.h"
#include "desktop_preferences.h"
static UINT32 preferredMode;

static EFI_SYSTEM_TABLE *console;
static BootInfo bootInfo;
static BOOLEAN menuOhci;
static EFI_EVENT menuTick;

static void openMenuInput(EFI_BOOT_SERVICES *bs, EFI_HANDLE image) {
    menuOhci = OhciKeyboardOpen(bs,image);
    if (!menuOhci) return;
    EFI_EVENT tick;
    if (!EFI_ERROR(bs->CreateEvent(EVT_TIMER,0,NULL,NULL,&tick))) {
        // Wait for either firmware input or a 10 ms HID poll.
        if (EFI_ERROR(bs->SetTimer(tick,TimerPeriodic,100000))) bs->CloseEvent(tick);
        else menuTick = tick;
    }
}

static void closeMenuInput(EFI_BOOT_SERVICES *bs) {
    if (menuTick) bs->CloseEvent(menuTick);
    menuTick = NULL;
    OhciKeyboardClose();
    menuOhci = FALSE;
}

static void menuClear(void) {
    console->ConOut->ClearScreen(console->ConOut);
}

static void menuPrint(const char *s) {
    CHAR16 text[128];
    unsigned n = 0;
    while (*s && n < 127) text[n++] = *s++;
    text[n] = 0;
    console->ConOut->OutputString(console->ConOut, text);
}

static int menuKey(void) {
    EFI_INPUT_KEY key;
    UINTN index;
    EFI_SIMPLE_TEXT_IN_PROTOCOL *in = console->ConIn;
    EFI_EVENT events[2];
    UINTN count = 0;
    if (in && in->WaitForKey) events[count++] = in->WaitForKey;
    if (menuTick) events[count++] = menuTick;
    for (;;) {
        if ((!in || EFI_ERROR(in->ReadKeyStroke(in, &key))) && !OhciKeyboardRead(&key)) {
            if (!count || (menuOhci && !menuTick) ||
                EFI_ERROR(console->BootServices->WaitForEvent(count,events,&index)))
                console->BootServices->Stall(10000);
            continue;
        }
        if (key.ScanCode == SCAN_UP) return MENU_UP;
        if (key.ScanCode == SCAN_DOWN) return MENU_DOWN;
        if (key.UnicodeChar <= 127) return key.UnicodeChar;
    }
}

static BOOLEAN CompareGuid(const EFI_GUID *a, const EFI_GUID *b) {
    const UINT64 *pa = (const UINT64 *)a;
    const UINT64 *pb = (const UINT64 *)b;
    return (pa[0] == pb[0]) && (pa[1] == pb[1]);
}

static VOID *FindAcpiRsdp(EFI_SYSTEM_TABLE *SystemTable) {
    EFI_GUID acpi20Guid = ACPI_20_TABLE_GUID;
    EFI_GUID acpi10Guid = ACPI_TABLE_GUID;
    VOID *rsdp10 = NULL;

    for (UINTN i = 0; i < SystemTable->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE *cfg = &SystemTable->ConfigurationTable[i];
        if (CompareGuid(&cfg->VendorGuid, &acpi20Guid)) {
            return cfg->VendorTable; // Prefer ACPI 2.0+ XSDT
        }
        if (CompareGuid(&cfg->VendorGuid, &acpi10Guid)) {
            rsdp10 = cfg->VendorTable;
        }
    }
    return rsdp10;
}

typedef struct {
    EFI_BOOT_SERVICES *bs;
    EFI_BLOCK_IO *io;
    UINT64 start;
    VOID *kernel;
    UINT8 *buf;
} BootDisk;

static int readEfs(void *context, uint32_t block) {
    BootDisk *d = context;
    EFI_BLOCK_IO_MEDIA *m = d->io->Media;
    UINT64 lba = d->start + (UINT64)block * (4096 / m->BlockSize);
    if (lba > m->LastBlock || m->LastBlock-lba+1 < 4096/m->BlockSize) return 0;
    return !EFI_ERROR(d->io->ReadBlocks(d->io, m->MediaId, lba, 4096, d->buf));
}

static int emitKernel(void *context, uint32_t pos, uint32_t bytes, uint32_t size) {
    BootDisk *d = context;
    if (!pos && EFI_ERROR(d->bs->AllocatePool(EfiLoaderData, size, &d->kernel))) return 0;
    d->bs->CopyMem((UINT8 *)d->kernel + pos, d->buf, bytes);
    return 1;
}

// Only consider partitions on the physical device that supplied the ESP.
static int sibling(EFI_DEVICE_PATH_PROTOCOL *a, EFI_DEVICE_PATH_PROTOCOL *b) {
    while (!IsDevicePathEnd(a) && !IsDevicePathEnd(b)) {
        if (DevicePathType(a)==MEDIA_DEVICE_PATH && a->SubType==MEDIA_HARDDRIVE_DP)
            return DevicePathType(b)==MEDIA_DEVICE_PATH && b->SubType==MEDIA_HARDDRIVE_DP;
        UINTN n = DevicePathNodeLength(a);
        if (n < sizeof(*a) || DevicePathNodeLength(b)!=n) return 0;
        for (UINTN i=0; i<n; ++i) if (((UINT8 *)a)[i]!=((UINT8 *)b)[i]) return 0;
        a=NextDevicePathNode(a);
        b=NextDevicePathNode(b);
    }
    return 0;
}

static EFI_STATUS loadEfs(EFI_BOOT_SERVICES *bs, EFI_HANDLE device, const char *path,
                          VOID **buffer, UINTN *size) {
    EFI_GUID blockGuid = EFI_BLOCK_IO_PROTOCOL_GUID, pathGuid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_DEVICE_PATH_PROTOCOL *origin, *candidate;
    EFI_HANDLE *handles;
    UINTN count;
    EFI_STATUS status = bs->HandleProtocol(device,&pathGuid,(VOID **)&origin);
    if (EFI_ERROR(status)) return status;
    status = bs->LocateHandleBuffer(ByProtocol,&blockGuid,NULL,&count,&handles);
    if (EFI_ERROR(status)) return status;
    static UINT8 block[4096] __attribute__((aligned(4096)));
    BootDisk disk = {bs, NULL, 0, NULL, block};
    EfsBoot reader;
    reader.context = &disk;
    reader.buf = block;
    reader.read = readEfs;
    reader.emit = emitKernel;
    status = EFI_NOT_FOUND;
    for (UINTN i=0; i<count; ++i) {
        BOOLEAN cd = bootInfo.BootDrivePartitionLba == BOOT_FROM_CDROM;
        if (cd && handles[i]!=device) continue;
        if (EFI_ERROR(bs->HandleProtocol(handles[i],&pathGuid,(VOID **)&candidate)) ||
            (handles[i]!=device && !sibling(origin,candidate)) ||
            EFI_ERROR(bs->HandleProtocol(handles[i],&blockGuid,(VOID **)&disk.io))) continue;
        EFI_BLOCK_IO_MEDIA *m = disk.io->Media;
        if (!m->MediaPresent || !m->BlockSize || 4096%m->BlockSize || m->IoAlign>4096) continue;
        UINT64 blocks = (m->LastBlock+1)/(4096/m->BlockSize);
        disk.start=0;
        if (handles[i]==device) {
            if (!readEfs(&disk,0)) continue;
            UINT32 locator[3];
            bs->CopyMem(locator,block+446,sizeof locator);
            if (locator[0]!=EFS_MAGIC || locator[1]%8 || (UINT64)locator[1]/8+locator[2]>blocks) continue;
            // Some virtual CD drivers expose the FAT as a hard-drive path.
            UINT32 hidden;
            bs->CopyMem(&hidden,block+28,4);
            if (!cd && hidden) continue;
            bootInfo.BootDrivePartitionLba=BOOT_FROM_CDROM;
            disk.start=(UINT64)locator[1]*512/m->BlockSize;
            blocks=locator[2];
        }
        if (!blocks || blocks>UINT32_MAX) continue;
        reader.blocks=(UINT32)blocks;
        *size=bootEfsKernel(&reader,path,KERNEL_LIMIT);
        if (*size) {
            if (handles[i]==device) {
                UINT64 bytes=disk.start*m->BlockSize+blocks*4096;
                EFI_PHYSICAL_ADDRESS addr=0xffffffff;
                if (bytes>32*1024*1024 ||
                    EFI_ERROR(bs->AllocatePages(AllocateMaxAddress,EfiLoaderData,bytes/4096,&addr))) {
                    bs->FreePool(disk.kernel);
                    status=EFI_OUT_OF_RESOURCES;
                    break;
                }
                UINTN pos=0;
                while (pos<bytes) {
                    UINTN n=bytes-pos>65536 ? 65536 : bytes-pos;
                    if (EFI_ERROR(disk.io->ReadBlocks(disk.io,m->MediaId,pos/m->BlockSize,n,
                                                       (VOID *)(addr+pos)))) break;
                    pos+=n;
                }
                if (pos!=bytes) {
                    bs->FreePages(addr,bytes/4096);
                    bs->FreePool(disk.kernel);
                    status=EFI_DEVICE_ERROR;
                    break;
                }
                bootInfo.Startup.mediaLow=(UINT32)addr;
                bootInfo.Startup.mediaHigh=(UINT32)(addr>>32);
                bootInfo.Startup.mediaSectors=bytes/512;
            }
            bootInfo.Startup.volumeId=reader.volume_id;
            unsigned len=bootEfsConfig(&reader,PREF_PATH,PREF_LIMIT);
            preferredMode=prefResolution((const char *)reader.buf,len);
            *buffer=disk.kernel;
            status=EFI_SUCCESS;
            break;
        }
        if (disk.kernel) { bs->FreePool(disk.kernel); disk.kernel=NULL; }
    }
    bs->FreePool(handles);
    return status;
}

// The firmware can start either the vendor path or the new ESP fallback.
// Resolve the saved loader by GPT partition GUID on the same physical disk.
static EFI_DEVICE_PATH_PROTOCOL *grubPartition(EFI_BOOT_SERVICES *bs,
        EFI_DEVICE_PATH_PROTOCOL *origin, const char *id) {
    EFI_GUID fs=EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID, path=EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_HANDLE *handles;
    UINTN count;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol,&fs,NULL,&count,&handles))) return NULL;
    EFI_DEVICE_PATH_PROTOCOL *found=NULL;
    for (UINTN i=0;i<count;i++) {
        EFI_DEVICE_PATH_PROTOCOL *candidate;
        if (EFI_ERROR(bs->HandleProtocol(handles[i],&path,(VOID **)&candidate)) ||
            !sibling(origin,candidate)) continue;
        EFI_DEVICE_PATH_PROTOCOL *node=candidate;
        while (DevicePathType(node)!=MEDIA_DEVICE_PATH) node=NextDevicePathNode(node);
        HARDDRIVE_DEVICE_PATH *hd=(VOID *)node;
        if (node->SubType!=MEDIA_HARDDRIVE_DP || DevicePathNodeLength(node)<42 ||
            hd->SignatureType!=SIGNATURE_TYPE_GUID) continue;
        const char *hex="0123456789ABCDEF";
        unsigned j=0;
        while (j<16 && id[2*j]==hex[hd->Signature[j]>>4] &&
               id[2*j+1]==hex[hd->Signature[j]&15]) ++j;
        if (j==16 && !id[32]) { found=candidate; break; }
    }
    bs->FreePool(handles);
    return found;
}

static EFI_STATUS chainGrub(EFI_BOOT_SERVICES *bs, EFI_HANDLE image, EFI_HANDLE device,
                            const char *path, const char *id) {
    EFI_GUID protocol=EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_DEVICE_PATH_PROTOCOL *origin;
    if (*path!='/' || EFI_ERROR(bs->HandleProtocol(device,&protocol,(VOID **)&origin)))
        return EFI_INVALID_PARAMETER;
    origin=grubPartition(bs,origin,id);
    if (!origin) return EFI_NOT_FOUND;
    UINT8 full[2048];
    UINTN prefix=0;
    while (!IsDevicePathEnd(origin)) {
        UINTN bytes=DevicePathNodeLength(origin);
        if (bytes<4 || prefix+bytes>sizeof full-8-2*BOOT_LINE_SIZE) return EFI_INVALID_PARAMETER;
        bs->CopyMem(full+prefix,origin,bytes);
        prefix+=bytes;
        origin=NextDevicePathNode(origin);
    }
    FILEPATH_DEVICE_PATH *file=(VOID *)(full+prefix);
    file->Header.Type=MEDIA_DEVICE_PATH;
    file->Header.SubType=MEDIA_FILEPATH_DP;
    UINTN n=0;
    do {
        file->PathName[n]=path[n]=='/' ? '\\' : path[n];
    } while (path[n++]);
    SetDevicePathNodeLength(&file->Header,4+2*n);
    EFI_DEVICE_PATH_PROTOCOL *end=(VOID *)(full+prefix+4+2*n);
    SetDevicePathEndNode(end);
    EFI_HANDLE child;
    EFI_STATUS status=bs->LoadImage(FALSE,image,(VOID *)full,NULL,0,&child);
    if (EFI_ERROR(status)) return status;
    return bs->StartImage(child,NULL,NULL);
}

static EFI_STATUS ReadKernelFromEfs(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
                                    VOID **buffer, UINTN *size) {
    EFI_BOOT_SERVICES *bs = st->BootServices;
    EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_GUID fsGuid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *loaded;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *file = NULL;
    EFI_STATUS status = bs->HandleProtocol(image, &loadedGuid, (VOID **)&loaded);
    if (EFI_ERROR(status)) return status;
    EFI_GUID pathGuid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_DEVICE_PATH_PROTOCOL *node;
    if (!EFI_ERROR(bs->HandleProtocol(loaded->DeviceHandle, &pathGuid, (VOID **)&node))) {
        while (!IsDevicePathEnd(node) && DevicePathNodeLength(node) >= sizeof(*node)) {
            if (DevicePathType(node) == MEDIA_DEVICE_PATH && node->SubType == MEDIA_CDROM_DP) {
                bootInfo.BootDrivePartitionLba = BOOT_FROM_CDROM;
                break;
            }
            node = NextDevicePathNode(node);
        }
    }
    status = bs->HandleProtocol(loaded->DeviceHandle, &fsGuid, (VOID **)&fs);
    if (EFI_ERROR(status)) return status;
    status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status)) return status;

    static char config[CONFIG_LIMIT+1];
    static BootMenu menu;
    const char *path = DEFAULT_KERNEL;
    CHAR16 name[PATH_CAP];
    status = root->Open(root, &file, L"\\E64BOOT.CFG", EFI_FILE_MODE_READ, 0);
    if (status==EFI_NOT_FOUND)
        status = root->Open(root, &file, L"\\blcfg.plist", EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(status)) {
        UINTN bytes = sizeof config;
        status = file->Read(file, &bytes, config);
        file->Close(file);
        if (EFI_ERROR(status)) goto done;
        if (bytes <= CONFIG_LIMIT) config[bytes] = 0;
        if (bytes > CONFIG_LIMIT || !parseConfig(config, bytes, &menu)) {
            st->ConOut->OutputString(st->ConOut, L"Invalid /blcfg.plist\r\n");
            status = EFI_INVALID_PARAMETER;
            goto done;
        }
        console = st;
        bs->SetWatchdogTimer(0, 0, 0, NULL);
        if (menu.count) openMenuInput(bs,image);
        for (;;) {
            path = selectKernel(&menu, &bootInfo.Startup);
            closeMenuInput(bs);
            const char *cmd=bootInfo.Startup.line[0];
            if (bootInfo.Startup.count!=3 || !consume(&cmd,"chain-grub") || *cmd) break;
            chainGrub(bs,image,loaded->DeviceHandle,bootInfo.Startup.line[1],bootInfo.Startup.line[2]);
            openMenuInput(bs,image);
            menuPrint("Linux loader returned or failed. Press a key.");
            menuKey();
        }
    } else if (status != EFI_NOT_FOUND) goto done;
    for (unsigned i = 0; ; ++i) {
        name[i] = path[i] == '/' ? '\\' : path[i];
        if (!path[i]) break;
    }
    st->ConOut->OutputString(st->ConOut, L"Loading from EFS ");
    st->ConOut->OutputString(st->ConOut, name);
    st->ConOut->OutputString(st->ConOut, L"\r\n");
    status = loadEfs(bs, loaded->DeviceHandle, path, buffer, size);
done:
    root->Close(root);
    return status;
}

static void SetPreferredGopResolution(
    EFI_BOOT_SERVICES *BS,
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
    UINT32 maxWidth,
    UINT32 maxHeight
) {
    if (!gop || !gop->Mode) return;

    UINT32 requested=gop->Mode->MaxMode;
    UINT32 bestMode   = gop->Mode->Mode;
    UINT64 bestPixels = 0;

    for (UINT32 mode = 0; mode < gop->Mode->MaxMode; mode++) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
        UINTN sizeOfInfo = 0;

        if (EFI_ERROR(gop->QueryMode(gop, mode, &sizeOfInfo, &info)) || !info) {
            continue;
        }

        BOOLEAN is32BitLinear =
            (info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) ||
            (info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor);

        if (is32BitLinear && preferredMode && info->HorizontalResolution==(preferredMode&65535)
            && info->VerticalResolution==(preferredMode>>16)) requested=mode;
        if (is32BitLinear &&
            info->HorizontalResolution <= maxWidth &&
            info->VerticalResolution <= maxHeight) {
            UINT64 pixels = (UINT64)info->HorizontalResolution * (UINT64)info->VerticalResolution;
            if (pixels > bestPixels) {
                bestPixels = pixels;
                bestMode   = mode;
            }
        }

        BS->FreePool(info);
    }

    if (requested<gop->Mode->MaxMode && (requested==gop->Mode->Mode ||
        !EFI_ERROR(gop->SetMode(gop,requested)))) return;
    if (bestMode != gop->Mode->Mode) {
        gop->SetMode(gop, bestMode);
    }
}


EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;
    EFI_STATUS status;

    SystemTable->ConOut->ClearScreen(SystemTable->ConOut);
    SystemTable->ConOut->OutputString(SystemTable->ConOut, L"EFI64-DOS Bootloader\r\n");

    // 1. Read boot configuration from FAT and KERNEL.EXE from EFS
    VOID *kernelFileBuf = NULL;
    UINTN kernelFileSize = 0;
    status = ReadKernelFromEfs(ImageHandle, SystemTable, &kernelFileBuf, &kernelFileSize);
    if (EFI_ERROR(status)) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut, L"ERROR: Failed to read boot configuration or kernel\r\n");
        while (1) __asm__ __volatile__("hlt");
    }

    // 2. Map PE32+ sections & apply .reloc
    UINT64 kernelBase = 0;
    UINT64 kernelSize = 0;
    KernelEntryFn KernelEntry = NULL;
    status = LoadPeKernel(BS, kernelFileBuf, kernelFileSize, &kernelBase, &kernelSize, &KernelEntry);
    BS->FreePool(kernelFileBuf);
    if (EFI_ERROR(status)) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut, L"ERROR: Invalid PE32+ kernel\r\n");
        while (1) __asm__ __volatile__("hlt");
    }

    // 3. Populate BootInfo (GOP Framebuffer + ACPI RSDP)

    bootInfo.Magic                 = BOOTINFO_MAGIC;
    bootInfo.KernelBase            = kernelBase;
    bootInfo.KernelSize            = kernelSize;
    bootInfo.RuntimeServices       = SystemTable->RuntimeServices;
    bootInfo.AcpiRsdp              = FindAcpiRsdp(SystemTable);


    EFI_GUID gopGuid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    status = BS->LocateProtocol(&gopGuid, NULL, (VOID **)&gop);
    if (!EFI_ERROR(status) && gop && gop->Mode) {
        SetPreferredGopResolution(SystemTable->BootServices, gop, 1280, 800);

        if (gop->Mode->Info) {
            bootInfo.Framebuffer.BaseAddress       = (UINT64)gop->Mode->FrameBufferBase;
            bootInfo.Framebuffer.BufferSize        = (UINT64)gop->Mode->FrameBufferSize;
            bootInfo.Framebuffer.Width             = gop->Mode->Info->HorizontalResolution;
            bootInfo.Framebuffer.Height            = gop->Mode->Info->VerticalResolution;
            bootInfo.Framebuffer.PixelsPerScanLine = gop->Mode->Info->PixelsPerScanLine;
            bootInfo.Framebuffer.PixelFormat       = (UINT32)gop->Mode->Info->PixelFormat;
        }
    }

    // 4. ExitBootServices() retry loop
    UINTN mapSize = 0;
    UINTN mapKey = 0;
    UINTN descSize = 0;
    UINT32 descVersion = 0;
    EFI_MEMORY_DESCRIPTOR *memMap = NULL;

    // Initial query to get required buffer size (+ extra headroom for subsequent allocations)
    status = BS->GetMemoryMap(&mapSize, NULL, &mapKey, &descSize, &descVersion);
    mapSize += 4 * descSize;
    status = BS->AllocatePool(EfiLoaderData, mapSize, (VOID **)&memMap);
    if (EFI_ERROR(status)) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut, L"ERROR: AllocatePool for MemoryMap failed\r\n");
        while (1) __asm__ __volatile__("hlt");
    }

    // The frame allocator shares this pool with the kernel. Negotiate
    // a contiguous extent with firmware and fall back on smaller machines.
    UINTN heapPages = 524288;
    EFI_PHYSICAL_ADDRESS heapBase = 0;
    while (heapPages >= 4096) {
        status = BS->AllocatePages(AllocateAnyPages, EfiLoaderData, heapPages, &heapBase);
        if (!EFI_ERROR(status)) break;
        heapPages /= 2;
    }
    if (EFI_ERROR(status)) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut, L"ERROR: Failed to allocate kernel heap\r\n");
        while (1) __asm__ __volatile__("hlt");
    }

    bootInfo.HeapBase = heapBase;
    bootInfo.HeapSize = heapPages * 0x1000;

    while (1) {
        UINTN currentMapSize = mapSize;
        status = BS->GetMemoryMap(&currentMapSize, memMap, &mapKey, &descSize, &descVersion);
        if (status == EFI_BUFFER_TOO_SMALL) {
            BS->FreePool(memMap);
            mapSize = currentMapSize + 4 * descSize;
            status = BS->AllocatePool(EfiLoaderData, mapSize, (VOID **)&memMap);
            if (EFI_ERROR(status)) {
                while (1) __asm__ __volatile__("hlt");
            }
            continue;
        }
        if (EFI_ERROR(status)) {
            while (1) __asm__ __volatile__("hlt");
        }

        bootInfo.MemoryMap.Map               = memMap;
        bootInfo.MemoryMap.MapSize           = currentMapSize;
        bootInfo.MemoryMap.DescriptorSize    = descSize;
        bootInfo.MemoryMap.DescriptorVersion = descVersion;

        // No prints or allocations allowed between GetMemoryMap() and ExitBootServices()!
        status = BS->ExitBootServices(ImageHandle, mapKey);
        if (!EFI_ERROR(status)) {
            break; // Boot Services are now terminated!
        }
    }

    // 5. Disable interrupts until kernel sets up its own IDT, then jump to KernelMain(&bootInfo)
    __asm__ __volatile__("cli");
    KernelEntry(&bootInfo);

    while (1) {
        __asm__ __volatile__("hlt");
    }
    return EFI_SUCCESS;
}
