// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <efi/efi.h>

BOOLEAN OhciKeyboardOpen(EFI_BOOT_SERVICES *bs, EFI_HANDLE image);
BOOLEAN OhciKeyboardRead(EFI_INPUT_KEY *key);
void OhciKeyboardClose(void);
