/**
  HakiOS: starts loader.efi (arch/arm64/boot) from the "XNUP" payload the boot shim put at PAYLOAD_BASE.

  The payload is u32 magic, u32 size, then entries of char name[16], u32 size, u32 reserved and the data padded to 16
  bytes, the last with an empty name (arch/arm64/boot/mkpayload.py). Comes back when there is no loader in it.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include "StartLoader.h"

#define PAYLOAD_MAGIC SIGNATURE_32 ('X', 'N', 'U', 'P')

typedef struct {
  CHAR8  Name[16];
  UINT32 Size;
  UINT32 Reserved;
} PAYLOAD_ENTRY;

VOID
StartLoader (VOID)
{
  UINT32     *Header = (UINT32 *)(UINTN)PAYLOAD_BASE;
  UINT8      *At     = (UINT8 *)(Header + 2);
  UINT8      *End;
  EFI_HANDLE  Image  = NULL;
  EFI_STATUS  Status;

  if (Header[0] != PAYLOAD_MAGIC || Header[1] > PAYLOAD_MAX_SIZE - 8) {
    Print (L"HakiOS: no payload at %lx\n", (UINT64)PAYLOAD_BASE);
    return;
  }

  End = At + Header[1];
  while (At + sizeof (PAYLOAD_ENTRY) <= End) {
    PAYLOAD_ENTRY *Entry = (PAYLOAD_ENTRY *)At;

    At += sizeof (PAYLOAD_ENTRY);
    if (Entry->Name[0] == 0 || Entry->Size > (UINTN)(End - At)) {
      break;
    }

    if (AsciiStrnCmp (Entry->Name, "loader.efi", sizeof (Entry->Name)) == 0) {
      // The storage's partitions have to be there: the loader looks for its log's and Darwin's by name
      EfiBootManagerConnectAll ();

      Status = gBS->LoadImage (FALSE, gImageHandle, NULL, At, Entry->Size, &Image);
      if (!EFI_ERROR (Status)) {
        Status = gBS->StartImage (Image, NULL, NULL);
      }

      Print (L"HakiOS: the loader ended: %r\n", Status);
      return;
    }

    At += ALIGN_VALUE ((UINTN)Entry->Size, 16);
  }

  Print (L"HakiOS: no loader.efi in the payload\n");
}
