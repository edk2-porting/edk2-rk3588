/** @file
 *
 *  Power up the RK3588 NPU (RKNN, three cores) for an OS driver that has no
 *  clock, regulator or power-domain framework of its own, such as a Windows
 *  driver binding the ACPI device in AcpiTables/Npu.asl.
 *
 *  Runs once, at the first ReadyToBoot, only when the board sets
 *  PcdAcpiNpuSupported, "NPU (experimental)" is enabled in setup
 *  (PcdAcpiNpu) and the firmware hands the OS ACPI tables. With any of
 *  those missing nothing in here touches the hardware, and AcpiPlatformDxe
 *  does not install the NPU SSDT either.
 *
 *  The order is the one Linux uses: the rail, then the domains parent first,
 *  then the block. Every step checks the previous one and stops on a
 *  failure, before any register of the NPU itself is read.
 *
 *  1. The rail, vdd_npu_s0, driven through Rk860xRegulatorDxe. The board
 *     lists it in PcdRk860xRegulator* with the tag SCMI_CLK_NPU. In the
 *     mainline device trees it is a regulator at 0x42 on most boards (I2C1
 *     on many RK3588 boards, I2C2 on most RK3588S boards) with
 *     regulator-min/max-microvolt 550000/950000; a few boards, such as the
 *     Rockchip EVBs, use a PMIC DCDC, which is not supported here. It is set to
 *     800 mV and switched on if it is off. A rail that is already on at a
 *     voltage outside 550-950 mV is left alone and the NPU stays off; every
 *     write is read back. Rockchip's RK3588 NPU OPP table (vendor
 *     rk3588s.dtsi npu_opp_table) asks at most 750 mV at 800 MHz for the
 *     slowest bin, so 800 mV at the clock below leaves 50 mV or more.
 *
 *  2. The clock, clk_npu_dsu0 (clk-rk3588.c "npu"): CLKSEL_CON(73) [9:7] mux
 *     (gpll cpll aupll npll spll), [6:2] div. The fastest of GPLL / n and
 *     CPLL / n that does not exceed NPU_MAX_HZ, from the PLL rates read
 *     back: 750 MHz from a 1500 MHz CPLL. The CRU is programmed directly,
 *     not through the SCMI NPU clock, whose TF-A implementation is not
 *     public. hclk_npu_root and pclk_npu_root keep their muxes (mainline
 *     does not assign them). Gates (set-to-disable, hiword mask), opened:
 *       CLKGATE_CON(27) bit 0 aclk_npu1, 2 hclk_npu1
 *       CLKGATE_CON(28) bit 0 aclk_npu2, 2 hclk_npu2
 *       CLKGATE_CON(29) bit 0 hclk_npu_root, 1 clk_npu_dsu0, 4 pclk_npu_root
 *       CLKGATE_CON(30) bit 1 hclk_npu_cm0_root, 6 aclk_npu0, 8 hclk_npu0
 *     hclk_npu_cm0_root is in PD_NPUTOP's clock list; the rest are the
 *     clocks of the rknn_core nodes and their domains.
 *
 *  3. The resets (rst-rk3588.c), released: SOFTRST_CON(27) and (28) bits
 *     0-3 (A/H_RKNN1/2 and their BIUs), SOFTRST_CON(29) bits 3, 5
 *     (A_RKNN_DSU0, P_NPUTOP_BIU), SOFTRST_CON(30) bits 6-9 (A/H_RKNN0 and
 *     their BIUs). Released is their reset state; the write is for
 *     certainty.
 *
 *  4. The domains (pm-domains.c rk3588_pm_domains[] and rk3588_pmu):
 *       PD_NPU    PWR_CON (0x14C) bit 1, on when PWR_STATUS (0x180) bit 1
 *                 is 0; no bus idle, need_regulator
 *       PD_NPUTOP pwr bit 3, mem status bit 11, repair (0x290) bit 2,
 *                 idle req/ack/idle bit 1
 *       PD_NPU1   pwr bit 4, mem status bit 12, repair bit 3, idle bit 2
 *       PD_NPU2   pwr bit 5, mem status bit 13, repair bit 4, idle bit 3
 *     Each in rockchip_pd_power()'s order: power on (with the memory chain
 *     reset of rockchip_pmu_domain_mem_reset() when the domain's memory was
 *     already on), wait for the repair status, release the bus idle
 *     request, wait for ack and idle to clear. The RK3588 domains have no
 *     PMU clock ungate. Linux restores the domain's QoS registers next;
 *     nothing here touches a QoS register. A domain already on is left as
 *     it is, apart from releasing a bus idle request that is still set.
 *
 *  Afterwards, reads only, for the debug log: each core's PC version
 *  registers and the status word of its IOMMU instances (bit 0 = paging
 *  enabled; it should be 0, the reset state).
 *
 *  Copyright (c) 2026, Ga Hing Woo <gahing@gahingwoo.com>
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/CruLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/I2c.h>
#include <Protocol/Rk860xRegulator.h>
#include <Soc.h>
#include <VarStoreData.h>

#include "RK3588DxeFormSetGuid.h"
#include "Npu.h"

#define SCMI_CLK_NPU  6

/* rk3588_pmu in pm-domains.c, PMU at 0xfd8d8000. */
#define PMU_PWR             (SYS_PMU_BASE + 0x14C)
#define PMU_PWR_STATUS      (SYS_PMU_BASE + 0x180)
#define PMU_REQ             (SYS_PMU_BASE + 0x10C)
#define PMU_ACK             (SYS_PMU_BASE + 0x118)
#define PMU_IDLE            (SYS_PMU_BASE + 0x120)
#define PMU_MEM_PWR         (SYS_PMU_BASE + 0x1A0)
#define PMU_CHAIN_STATUS    (SYS_PMU_BASE + 0x1F0)
#define PMU_MEM_STATUS      (SYS_PMU_BASE + 0x1F8)
#define PMU_REPAIR_STATUS   (SYS_PMU_BASE + 0x290)

#define PD_NPU_PWR          BIT1             /* PWR and PWR_STATUS (1 = off) */

#define CRU_CLKSEL(n)       (CRU_BASE + 0x300 + (n) * 4)
#define CRU_GATE(n)         (CRU_BASE + 0x800 + (n) * 4)
#define CRU_SOFTRST(n)      (CRU_BASE + 0xA00 + (n) * 4)

#define DSU0_SEL_MASK       0x3FCU           /* CLKSEL_CON(73) [9:2] */
#define DSU0_DIV_SHIFT      2
#define DSU0_MUX_SHIFT      7
#define DSU0_MUX_GPLL       0
#define DSU0_MUX_CPLL       1
#define NPU_MAX_HZ          800000000U

/* The three cores (rk3588-base.dtsi rknn_core_0..2, rknn_mmu_0..2). */
#define NPU_BASE            0xFDAB0000UL
#define NPU_CORE_STRIDE     0x10000UL
#define NPU_PC_VERSION      0x0000
#define NPU_PC_VERSION_NUM  0x0004
#define RK_MMU_STATUS       0x04

/* vdd_npu_s0: 800 mV, inside the device tree's 550-950 mV. */
#define NPU_RAIL_UV         800000U
#define NPU_RAIL_MIN_UV     550000U
#define NPU_RAIL_MAX_UV     950000U

#define POLL_TIMEOUT_US     10000

typedef struct {
  CONST CHAR8    *Name;
  UINT32         PwrBit;      /* PWR and MEM_PWR */
  UINT32         MemBit;      /* MEM_STATUS (1 = off), CHAIN_STATUS (1 = on) */
  UINT32         RepairBit;   /* REPAIR_STATUS: 1 = on */
  UINT32         IdleBit;     /* REQ / ACK / IDLE */
} NPU_DOMAIN;

STATIC CONST NPU_DOMAIN  mNpuDomains[] = {
  { "nputop", BIT3, BIT11, BIT2, BIT1 },
  { "npu1",   BIT4, BIT12, BIT3, BIT2 },
  { "npu2",   BIT5, BIT13, BIT4, BIT3 },
};

STATIC
BOOLEAN
PollBits (
  IN UINTN   Address,
  IN UINT32  Mask,
  IN UINT32  Want
  )
{
  UINTN  Elapsed;

  for (Elapsed = 0; Elapsed < POLL_TIMEOUT_US; Elapsed++) {
    if ((MmioRead32 (Address) & Mask) == Want) {
      return TRUE;
    }

    MicroSecondDelay (1);
  }

  return FALSE;
}

VOID
EFIAPI
SetupNpuVariables (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Size;
  UINT8       Var8;

  if (!FixedPcdGetBool (PcdAcpiNpuSupported)) {
    return;
  }

  Size   = sizeof (Var8);
  Status = gRT->GetVariable (
                  L"AcpiNpu",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var8
                  );
  if (EFI_ERROR (Status) || (Var8 > 1)) {
    Status = PcdSet8S (PcdAcpiNpu, FixedPcdGet8 (PcdAcpiNpuDefault));
    ASSERT_EFI_ERROR (Status);
  }
}

/*
 * vdd_npu_s0 to 800 mV and on. Refuses, and the caller then powers
 * nothing, if no regulator is tagged SCMI_CLK_NPU, if it cannot be read,
 * if it is already on outside the device tree's range or if a write does
 * not read back.
 */
STATIC
BOOLEAN
NpuRailOn (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      Count;
  UINTN                      Index;
  RK860X_REGULATOR_PROTOCOL  *Reg;
  RK860X_REGULATOR_PROTOCOL  *Found;
  UINT32                     Uv;
  BOOLEAN                    Enabled;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gRk860xRegulatorProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: no RK860x regulator at all (%r)\n", Status));
    return FALSE;
  }

  Found = NULL;
  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gRk860xRegulatorProtocolGuid, (VOID **)&Reg);
    if (!EFI_ERROR (Status) && (Reg->Tag == SCMI_CLK_NPU)) {
      Found = Reg;
      break;
    }
  }

  gBS->FreePool (Handles);

  if (Found == NULL) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: no RK860x regulator tagged for the NPU\n"));
    return FALSE;
  }

  Reg = Found;
  if (EFI_ERROR (Reg->GetVoltage (Reg, &Uv, FALSE)) ||
      EFI_ERROR (Reg->GetEnable (Reg, &Enabled, FALSE)))
  {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: vdd_npu_s0 could not be read\n"));
    return FALSE;
  }

  DEBUG ((
    DEBUG_INFO,
    "RK3588Dxe: NPU: vdd_npu_s0 (I2C%u 0x%02x) found at %u uV, %a\n",
    (UINT32)I2C_DEVICE_BUS (Reg->Identifier),
    (UINT32)I2C_DEVICE_ADDRESS (Reg->Identifier),
    Uv,
    Enabled ? "on" : "off"
    ));

  /*
   * A rail that is on at a voltage outside the device tree's range is not
   * ours to change. A rail that is off can be at anything; nothing sees
   * that voltage until it is switched on, and the 800 mV written below
   * must read back before it is.
   *
   * "On" is BUCK_EN (bit 7) of VSEL0_A, the enable register Linux's
   * fan53555 driver uses for an RK8602 with fcs,suspend-voltage-selector
   * = <1>; with the EN pin high, that bit switches the buck. Linux leaves
   * it clear (VSEL0_A = 0x17) once it has turned the unused rail off, and
   * the chip keeps that across a reboot, so "off" here after Linux is
   * expected and SetEnable below is what Linux's regulator_enable() does.
   */
  if (Enabled && ((Uv < NPU_RAIL_MIN_UV) || (Uv > NPU_RAIL_MAX_UV))) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: vdd_npu_s0 on and outside 550-950 mV, not touching it\n"));
    return FALSE;
  }

  if (Uv != NPU_RAIL_UV) {
    if (EFI_ERROR (Reg->SetVoltage (Reg, NPU_RAIL_UV, FALSE)) ||
        EFI_ERROR (Reg->GetVoltage (Reg, &Uv, FALSE)) ||
        (Uv != NPU_RAIL_UV))
    {
      DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: vdd_npu_s0 did not take 800 mV (reads %u uV)\n", Uv));
      return FALSE;
    }
  }

  if (!Enabled) {
    if (EFI_ERROR (Reg->SetEnable (Reg, TRUE, FALSE)) ||
        EFI_ERROR (Reg->GetEnable (Reg, &Enabled, FALSE)) ||
        !Enabled)
    {
      DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: vdd_npu_s0 did not switch on\n"));
      return FALSE;
    }
  }

  /*
   * regulator-enable-ramp-delay = <500> (us) and regulator-ramp-delay =
   * <2300> (uV/us): 500 us + 174 us at most for 550 -> 950 mV.
   */
  MicroSecondDelay (1000);

  DEBUG ((DEBUG_INFO, "RK3588Dxe: NPU: vdd_npu_s0 %u uV, on\n", Uv));
  return TRUE;
}

/* The smallest divider (1..32) that brings Parent to Max or below. */
STATIC
UINT32
NpuDiv (
  IN UINT32  Parent,
  IN UINT32  Max
  )
{
  UINT32  Div;

  Div = (Parent + Max - 1) / Max;
  if (Div == 0) {
    Div = 1;
  }

  if (Div > 32) {
    Div = 32;
  }

  return Div;
}

STATIC
VOID
NpuSetClock (
  VOID
  )
{
  UINT32  Gpll;
  UINT32  Cpll;
  UINT32  GDiv;
  UINT32  CDiv;
  UINT32  Mux;
  UINT32  Div;
  UINT32  Hz;

  Gpll = HAL_CRU_ClkGetFreq (PLL_GPLL);
  Cpll = HAL_CRU_ClkGetFreq (PLL_CPLL);
  GDiv = NpuDiv (Gpll, NPU_MAX_HZ);
  CDiv = NpuDiv (Cpll, NPU_MAX_HZ);

  if ((Cpll / CDiv) > (Gpll / GDiv)) {
    Mux = DSU0_MUX_CPLL;
    Div = CDiv;
    Hz  = Cpll / CDiv;
  } else {
    Mux = DSU0_MUX_GPLL;
    Div = GDiv;
    Hz  = Gpll / GDiv;
  }

  MmioWrite32 (
    CRU_CLKSEL (73),
    (DSU0_SEL_MASK << 16) | (Mux << DSU0_MUX_SHIFT) | ((Div - 1) << DSU0_DIV_SHIFT)
    );

  DEBUG ((
    DEBUG_INFO,
    "RK3588Dxe: NPU: gpll %u Hz, cpll %u Hz -> clk_npu_dsu0 %a / %u = %u Hz (CLKSEL_CON73=0x%08x CON74=0x%08x)\n",
    Gpll,
    Cpll,
    (Mux == DSU0_MUX_CPLL) ? "cpll" : "gpll",
    Div,
    Hz,
    MmioRead32 (CRU_CLKSEL (73)),
    MmioRead32 (CRU_CLKSEL (74))
    ));
}

/* rockchip_pmu_set_idle_request(false). */
STATIC
BOOLEAN
NpuIdleRelease (
  IN CONST NPU_DOMAIN  *Pd
  )
{
  MmioWrite32 (PMU_REQ, Pd->IdleBit << 16);
  if (!PollBits (PMU_ACK, Pd->IdleBit, 0) || !PollBits (PMU_IDLE, Pd->IdleBit, 0)) {
    DEBUG ((
      DEBUG_ERROR,
      "RK3588Dxe: NPU: %a bus did not leave idle (ACK=0x%08x IDLE=0x%08x)\n",
      Pd->Name,
      MmioRead32 (PMU_ACK),
      MmioRead32 (PMU_IDLE)
      ));
    return FALSE;
  }

  return TRUE;
}

/* rockchip_pmu_domain_mem_reset(). */
STATIC
BOOLEAN
NpuMemReset (
  IN CONST NPU_DOMAIN  *Pd
  )
{
  if (!PollBits (PMU_CHAIN_STATUS, Pd->MemBit, Pd->MemBit)) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: %a chain status not on (0x%08x)\n", Pd->Name, MmioRead32 (PMU_CHAIN_STATUS)));
    return FALSE;
  }

  MicroSecondDelay (20);

  MmioWrite32 (PMU_MEM_PWR, (Pd->PwrBit << 16) | Pd->PwrBit);
  if (!PollBits (PMU_MEM_STATUS, Pd->MemBit, Pd->MemBit)) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: %a memory did not go off (0x%08x)\n", Pd->Name, MmioRead32 (PMU_MEM_STATUS)));
    return FALSE;
  }

  MmioWrite32 (PMU_MEM_PWR, Pd->PwrBit << 16);
  if (!PollBits (PMU_MEM_STATUS, Pd->MemBit, 0)) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: %a memory did not come on (0x%08x)\n", Pd->Name, MmioRead32 (PMU_MEM_STATUS)));
    return FALSE;
  }

  return TRUE;
}

STATIC
BOOLEAN
NpuDomainOn (
  IN CONST NPU_DOMAIN  *Pd
  )
{
  BOOLEAN  MemWasOn;

  if ((MmioRead32 (PMU_REPAIR_STATUS) & Pd->RepairBit) != 0) {
    if ((MmioRead32 (PMU_IDLE) & Pd->IdleBit) == 0) {
      DEBUG ((DEBUG_INFO, "RK3588Dxe: NPU: %a was already on\n", Pd->Name));
      return TRUE;
    }

    DEBUG ((DEBUG_WARN, "RK3588Dxe: NPU: %a was already on with its bus idle, releasing it\n", Pd->Name));
    return NpuIdleRelease (Pd);
  }

  MemWasOn = (MmioRead32 (PMU_MEM_STATUS) & Pd->MemBit) == 0;

  MmioWrite32 (PMU_PWR, Pd->PwrBit << 16);

  if (MemWasOn && !NpuMemReset (Pd)) {
    return FALSE;
  }

  if (!PollBits (PMU_REPAIR_STATUS, Pd->RepairBit, Pd->RepairBit)) {
    DEBUG ((
      DEBUG_ERROR,
      "RK3588Dxe: NPU: %a did not come up (REPAIR=0x%08x MEM=0x%08x)\n",
      Pd->Name,
      MmioRead32 (PMU_REPAIR_STATUS),
      MmioRead32 (PMU_MEM_STATUS)
      ));
    return FALSE;
  }

  return NpuIdleRelease (Pd);
}

STATIC
VOID
NpuLogCores (
  VOID
  )
{
  UINTN  Core;
  UINTN  Base;

  for (Core = 0; Core < 3; Core++) {
    Base = NPU_BASE + Core * NPU_CORE_STRIDE;
    DEBUG ((
      DEBUG_INFO,
      "RK3588Dxe: NPU: core %u version=0x%08x version_num=0x%08x mmu status=0x%08x",
      (UINT32)Core,
      MmioRead32 (Base + NPU_PC_VERSION),
      MmioRead32 (Base + NPU_PC_VERSION_NUM),
      MmioRead32 (Base + 0xA000 + RK_MMU_STATUS)
      ));
    if (Core == 0) {
      DEBUG ((DEBUG_INFO, "/0x%08x", MmioRead32 (Base + 0x9000 + RK_MMU_STATUS)));
    }

    DEBUG ((DEBUG_INFO, "\n"));
  }
}

VOID
EFIAPI
NpuPowerOn (
  VOID
  )
{
  UINTN  Index;

  if (!FixedPcdGetBool (PcdAcpiNpuSupported) || (PcdGet8 (PcdAcpiNpu) == 0) ||
      ((PcdGet32 (PcdConfigTableMode) & CONFIG_TABLE_MODE_ACPI) == 0))
  {
    return;
  }

  /* 1. The rail.  Nothing else is touched unless it is confirmed. */
  if (!NpuRailOn ()) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: rail not confirmed, NPU left off\n"));
    return;
  }

  /* 2. Clock: the rate first, then the gates. */
  NpuSetClock ();
  MmioWrite32 (CRU_GATE (27), (BIT0 | BIT2) << 16);
  MmioWrite32 (CRU_GATE (28), (BIT0 | BIT2) << 16);
  MmioWrite32 (CRU_GATE (29), (BIT0 | BIT1 | BIT4) << 16);
  MmioWrite32 (CRU_GATE (30), (BIT1 | BIT6 | BIT8) << 16);

  /* 3. Resets released. */
  MmioWrite32 (CRU_SOFTRST (27), (BIT0 | BIT1 | BIT2 | BIT3) << 16);
  MmioWrite32 (CRU_SOFTRST (28), (BIT0 | BIT1 | BIT2 | BIT3) << 16);
  MmioWrite32 (CRU_SOFTRST (29), (BIT3 | BIT5) << 16);
  MmioWrite32 (CRU_SOFTRST (30), (BIT6 | BIT7 | BIT8 | BIT9) << 16);

  /* 4. Domains, parent first. */
  if ((MmioRead32 (PMU_PWR_STATUS) & PD_NPU_PWR) != 0) {
    MmioWrite32 (PMU_PWR, PD_NPU_PWR << 16);
    if (!PollBits (PMU_PWR_STATUS, PD_NPU_PWR, 0)) {
      DEBUG ((DEBUG_ERROR, "RK3588Dxe: NPU: npu did not come up (PWR_STATUS=0x%08x)\n", MmioRead32 (PMU_PWR_STATUS)));
      return;
    }
  } else {
    DEBUG ((DEBUG_INFO, "RK3588Dxe: NPU: npu was already on\n"));
  }

  for (Index = 0; Index < ARRAY_SIZE (mNpuDomains); Index++) {
    if (!NpuDomainOn (&mNpuDomains[Index])) {
      return;
    }
  }

  DEBUG ((
    DEBUG_INFO,
    "RK3588Dxe: NPU: powered, PWR_STATUS=0x%08x REPAIR=0x%08x IDLE=0x%08x MEM=0x%08x\n",
    MmioRead32 (PMU_PWR_STATUS),
    MmioRead32 (PMU_REPAIR_STATUS),
    MmioRead32 (PMU_IDLE),
    MmioRead32 (PMU_MEM_STATUS)
    ));

  /* Safe to touch the block only now.  Reads only. */
  NpuLogCores ();
}
