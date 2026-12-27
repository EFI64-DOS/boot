#ifndef PE_LOADER_H
#define PE_LOADER_H

#include <efi/efi.h>

typedef void (*KernelEntryFn)(const void *BootInfo);

EFI_STATUS LoadPeKernel(
    EFI_BOOT_SERVICES *BS,
    const VOID *FileBuffer,
    UINTN FileSize,
    UINT64 *OutKernelBase,
    UINT64 *OutKernelSize,
    KernelEntryFn *OutEntryPoint
);

#endif
