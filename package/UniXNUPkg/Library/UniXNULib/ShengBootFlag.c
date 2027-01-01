/** @file
  Sheng (Xiaomi Pad 6S Pro) pre-UEFI selector requests from the UniXNU menu:
  the one-shot HyperOS flag in SPMI SDAM 0x7149 and the ABL fastboot reboot
  reason in SDAM 0x7148.  Register facts match firmware/selector/selector.c
  (SPMI arbiter v7, EE 0, SDAM SID 0 PPID 0x071).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"
#include "ShengBootFlag.h"

#include <Library/BaseLib.h>

#define SHENG_SPMI_CORE  0x0C400000UL
#define SHENG_SPMI_CNFG  0x0C42D000UL
#define SHENG_SPMI_OBSV  0x0C440000UL
#define SHENG_SPMI_CHNL  0x0C500000UL

#define SHENG_CH_CMD     0x00
#define SHENG_CH_STATUS  0x08
#define SHENG_CH_WDATA0  0x10
#define SHENG_CH_RDATA0  0x18
#define SHENG_ST_DONE    0x00000001U
#define SHENG_ST_ERRORS  0x0000000EU
#define SHENG_OP_WRITE   0U
#define SHENG_OP_READ    1U

#define SHENG_REBOOT_CELL 0x48U
#define SHENG_REBOOT_MASK 0xFEU
#define SHENG_REBOOT_BOOTLOADER 2U

STATIC
volatile UINT32 *
SpmiReg (
  IN UINTN  Address
  )
{
  return (volatile UINT32 *)(UINTN)Address;
}

STATIC
INTN
SpmiFindApid (
  IN  UINT16  Ppid,
  OUT UINT32  *Owner
  )
{
  UINT32        Version;
  UINT32        Count;
  UINT32        Index;
  UINT32        Map;
  UINT32        Ap;
  INTN          Found;
  UINT32        FoundOwner;

  Version = *SpmiReg (SHENG_SPMI_CORE);
  Count   = *SpmiReg (SHENG_SPMI_CORE + 4) & 0x7FFU;
  if (((Version >> 28) != 7U) || (Count == 0U) || (Count > 1024U)) {
    return -1;
  }

  Found      = -1;
  FoundOwner = 0;
  for (Index = 0; Index < Count; Index++) {
    Map = *SpmiReg (SHENG_SPMI_CORE + 0x2000U + 4U * Index);
    if ((Map == 0U) || (((Map >> 8) & 0xFFFU) != Ppid)) {
      continue;
    }

    Ap = *SpmiReg (SHENG_SPMI_CNFG + 4U * Index) & 7U;
    if ((Found < 0) || ((Ap == 0U) && (FoundOwner != 0U))) {
      Found      = (INTN)Index;
      FoundOwner = Ap;
    }
  }

  if (Found >= 0) {
    *Owner = FoundOwner;
  }

  return Found;
}

STATIC
INTN
SpmiPoll (
  IN volatile UINT32  *Channel
  )
{
  UINT32  Status;
  UINTN   Poll;

  for (Poll = 0; Poll < 100000U; Poll++) {
    Status = Channel[SHENG_CH_STATUS / 4];
    if ((Status & SHENG_ST_DONE) != 0U) {
      return ((Status & SHENG_ST_ERRORS) != 0U) ? -2 : 0;
    }

    MemoryFence ();
  }

  return -1;
}

STATIC
INTN
SpmiRead8 (
  IN  UINT32  Apid,
  IN  UINT8   Offset,
  OUT UINT8   *Value
  )
{
  volatile UINT32  *Channel;
  UINTN            Try;
  UINT32           Status;

  if ((Apid == (UINT32)-1) || (Value == NULL)) {
    return -1;
  }

  Channel = SpmiReg (SHENG_SPMI_OBSV + 0x20U * (UINTN)Apid);
  for (Try = 0; Try < 5U; Try++) {
    UINTN  Poll;

    Channel[SHENG_CH_CMD / 4] = ((UINT32)SHENG_OP_READ << 27) | ((UINT32)Offset << 4);
    MemoryFence ();
    for (Poll = 0; Poll < 100000U; Poll++) {
      Status = Channel[SHENG_CH_STATUS / 4];
      if ((Status & SHENG_ST_DONE) != 0U) {
        break;
      }

      MemoryFence ();
    }

    if ((Status & SHENG_ST_DONE) == 0U) {
      continue;
    }

    if ((Status & SHENG_ST_ERRORS) != 0U) {
      return -2;
    }

    *Value = (UINT8)(Channel[SHENG_CH_RDATA0 / 4] & 0xFFU);
    return 0;
  }

  return -1;
}

STATIC
INTN
SpmiWrite8 (
  IN UINT32  Apid,
  IN UINT32  Owner,
  IN UINT8   Offset,
  IN UINT8   Value
  )
{
  volatile UINT32  *Channel;

  if ((Apid == (UINT32)-1) || (Owner != 0U)) {
    return -1;
  }

  Channel = SpmiReg (SHENG_SPMI_CHNL + 0x1000U * (UINTN)Apid);
  Channel[SHENG_CH_WDATA0 / 4] = (UINT32)Value;
  Channel[SHENG_CH_CMD / 4]    = ((UINT32)SHENG_OP_WRITE << 27) | ((UINT32)Offset << 4);
  MemoryFence ();
  return SpmiPoll (Channel);
}

STATIC
EFI_STATUS
ShengSpmiWriteCell (
  IN UINT8  Offset,
  IN UINT8  Value
  )
{
  UINT32  Owner;
  INTN    Apid;

  Apid  = SpmiFindApid (PIANO_BOOTFLAG_PPID, &Owner);
  if (Apid < 0) {
    return EFI_DEVICE_ERROR;
  }

  if (SpmiWrite8 ((UINT32)Apid, Owner, Offset, Value) != 0) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ShengSpmiReadCell (
  IN  UINT8  Offset,
  OUT UINT8  *Value
  )
{
  UINT32  Owner;
  INTN    Apid;

  Apid = SpmiFindApid (PIANO_BOOTFLAG_PPID, &Owner);
  if (Apid < 0) {
    return EFI_DEVICE_ERROR;
  }

  if (SpmiRead8 ((UINT32)Apid, Offset, Value) != 0) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Arm a one-shot HyperOS (stock kernel) boot for the next reset.  The
  pre-UEFI selector consumes the one-shot bit and jumps to the stock kernel
  wrapped into the same boot image.
**/
EFI_STATUS
ShengBootFlagRequestAndroid (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Old;
  UINT8       New;
  UINT8       Back;
  unsigned    Out;
  INTN        Rc;

  Status = ShengSpmiReadCell (PIANO_BOOTFLAG_OFFSET, &Old);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Rc = piano_bootflag_apply (Old, PIANO_REQ_ONCE_ANDROID, &Out);
  if (Rc != 0) {
    //
    // The byte holds something this design does not own.  The selector only
    // trusts 0x00 or our encoded values, so fall back to a plain one-shot.
    //
    Out = piano_bootflag_encode (PIANO_BOOTFLAG_ONCE_ANDROID);
  }

  New    = (UINT8)Out;
  Status = ShengSpmiWriteCell (PIANO_BOOTFLAG_OFFSET, New);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ShengSpmiReadCell (PIANO_BOOTFLAG_OFFSET, &Back);
  if (EFI_ERROR (Status) || (Back != New)) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Ask ABL to enter fastboot on the next reset by writing the reboot-reason
  cell (the same value the stock bootloader reads).
**/
EFI_STATUS
ShengFastbootRequest (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Old;
  UINT8       New;
  UINT8       Back;

  Status = ShengSpmiReadCell (SHENG_REBOOT_CELL, &Old);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  New    = (UINT8)((Old & (UINT8)~SHENG_REBOOT_MASK) | (SHENG_REBOOT_BOOTLOADER << 1));
  Status = ShengSpmiWriteCell (SHENG_REBOOT_CELL, New);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ShengSpmiReadCell (SHENG_REBOOT_CELL, &Back);
  if (EFI_ERROR (Status) || (Back != New)) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}
