/** @file
 *
 *  Leave the Mali-G610 powered and clocked for the OS.
 *
 *  An OS that boots with ACPI has no driver for the RK3588 power domains,
 *  so the GPU must already be on when it takes over. Runs at ReadyToBoot
 *  on boards that set PcdGpuPowerOnAtBoot, which is what a board that
 *  describes the GPU to the OS (AcpiTables/Gpu.asl) must do. The sequence
 *  follows mainline Linux:
 *
 *  - drivers/pmdomain/rockchip/pm-domains.c: rk3588_pm_domains[RK3588_PD_GPU]
 *    and rk3588_pmu; rockchip_pd_power_on() (supply first, then
 *    rockchip_pd_power()).
 *  - drivers/clk/rockchip/clk-rk3588.c: the "gpu" gates in CLKGATE_CON(66).
 *  - arch/arm64/boot/dts/rockchip/rk3588-base.dtsi: the pd_gpu clocks
 *    (CLK_GPU, CLK_GPU_COREGROUP, CLK_GPU_STACKS) and the gpu node's
 *    SCMI_CLK_GPU assigned rate.
 *
 *  Copyright (c) 2026, Ga Hing Woo <gahing@gahingwoo.com>
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/ArmScmi.h>
#include <Protocol/ArmScmiClockProtocol.h>
#include <Soc.h>

#include "Gpu.h"

//
// rk3588_pmu in pm-domains.c. The regmap is the PMU at 0xfd8d8000
// (pmu: power-management@fd8d8000 in rk3588-base.dtsi).
//
#define PMU_PWR_OFFSET            0x14C
#define PMU_REQ_OFFSET            0x10C
#define PMU_IDLE_OFFSET           0x120
#define PMU_ACK_OFFSET            0x118
#define PMU_REPAIR_STATUS_OFFSET  0x290

//
// rk3588_pm_domains[RK3588_PD_GPU] =
//   DOMAIN_RK3588("gpu", 0x0, BIT(0), 0, 0x0, 0, BIT(1), 0x0, BIT(0), BIT(0), false, true)
// pwr_offset 0, pwr BIT(0), no status mask, no mem status mask,
// repair status BIT(1), req_offset 0, req BIT(0), idle (and ack) BIT(0),
// need_regulator true.
//
#define PD_GPU_PWR_MASK     BIT0
#define PD_GPU_REPAIR_MASK  BIT1
#define PD_GPU_REQ_MASK     BIT0
#define PD_GPU_IDLE_MASK    BIT0
#define PD_GPU_ACK_MASK     BIT0

//
// clk-rk3588.c: RK3588_CLKGATE_CON(x) = x * 4 + 0x800, gates are
// set-to-disable with a hiword write mask.
//   CLK_GPU_SRC        CLKGATE_CON(66) bit 1
//   CLK_GPU            CLKGATE_CON(66) bit 4
//   CLK_GPU_COREGROUP  CLKGATE_CON(66) bit 6
//   CLK_GPU_STACKS     CLKGATE_CON(66) bit 7
//
#define CRU_CLKGATE_CON(x)  ((x) * 4 + 0x800)
#define GPU_CLK_GATE_MASK   (BIT1 | BIT4 | BIT6 | BIT7)

//
// SCMI_CLK_GPU in include/dt-bindings/clock/rockchip,rk3588-cru.h.
// 300 MHz is the lowest entry of gpu_opp_table in rk3588-opp.dtsi
// (675 mV minimum); the board libraries set vdd_gpu_s0 to 750 mV or more
// in Rk806Configure().
//
#define SCMI_CLK_GPU      5
#define GPU_CLK_RATE_HZ   300000000ULL

#define POLL_TIMEOUT_US   10000

STATIC
BOOLEAN
PollPmu (
  IN UINT32  Offset,
  IN UINT32  Mask,
  IN UINT32  Expected
  )
{
  UINT32  Elapsed;

  for (Elapsed = 0; Elapsed < POLL_TIMEOUT_US; Elapsed++) {
    if ((MmioRead32 (SYS_PMU_BASE + Offset) & Mask) == Expected) {
      return TRUE;
    }

    gBS->Stall (1);
  }

  return FALSE;
}

STATIC
VOID
GpuSetClockRate (
  VOID
  )
{
  EFI_STATUS           Status;
  SCMI_CLOCK_PROTOCOL  *ClockProtocol;
  EFI_GUID             ClockProtocolGuid = ARM_SCMI_CLOCK_PROTOCOL_GUID;
  UINT64               Rate;

  Status = gBS->LocateProtocol (&ClockProtocolGuid, NULL, (VOID **)&ClockProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "GPU: SCMI clock protocol not found. Status=%r\n", Status));
    return;
  }

  Status = ClockProtocol->RateSet (ClockProtocol, SCMI_CLK_GPU, GPU_CLK_RATE_HZ);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "GPU: SCMI rate set failed. Status=%r\n", Status));
    return;
  }

  Status = ClockProtocol->RateGet (ClockProtocol, SCMI_CLK_GPU, &Rate);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "GPU: SCMI rate get failed. Status=%r\n", Status));
    return;
  }

  DEBUG ((DEBUG_INFO, "GPU: SCMI clock rate %lu Hz\n", Rate));
}

VOID
EFIAPI
GpuPowerOn (
  VOID
  )
{
  //
  // Supply first (need_regulator): vdd_gpu_s0 (RK806 BUCK1 on the
  // reference design) is set and enabled by the board's Rk806Configure()
  // from RK3588InitPeripherals() in this driver's entry point, well before
  // this runs.
  //

  //
  // rockchip_pd_power() enables the domain clocks before touching the PMU.
  // Leave them ungated afterwards so the OS driver finds a running GPU.
  //
  MmioWrite32 (CRU_BASE + CRU_CLKGATE_CON (66), GPU_CLK_GATE_MASK << 16);

  //
  // rockchip_pmu_domain_is_on(): with a repair status mask, 1 = on.
  //
  if ((MmioRead32 (SYS_PMU_BASE + PMU_REPAIR_STATUS_OFFSET) & PD_GPU_REPAIR_MASK) == 0) {
    //
    // rockchip_do_pmu_set_power_domain(on): write the mask with the bit
    // clear. No mem_status_mask, so no memory reset step.
    //
    MmioWrite32 (SYS_PMU_BASE + PMU_PWR_OFFSET, PD_GPU_PWR_MASK << 16);

    if (!PollPmu (PMU_REPAIR_STATUS_OFFSET, PD_GPU_REPAIR_MASK, PD_GPU_REPAIR_MASK)) {
      DEBUG ((
        DEBUG_ERROR,
        "GPU: PD_GPU did not power on, repair status 0x%x\n",
        MmioRead32 (SYS_PMU_BASE + PMU_REPAIR_STATUS_OFFSET)
        ));
      return;
    }
  }

  //
  // rockchip_pmu_set_idle_request(false): release the NIU idle request,
  // wait for ack and idle to clear.
  //
  MmioWrite32 (SYS_PMU_BASE + PMU_REQ_OFFSET, PD_GPU_REQ_MASK << 16);

  if (!PollPmu (PMU_ACK_OFFSET, PD_GPU_ACK_MASK, 0)) {
    DEBUG ((
      DEBUG_ERROR,
      "GPU: PD_GPU idle ack did not clear, ack 0x%x\n",
      MmioRead32 (SYS_PMU_BASE + PMU_ACK_OFFSET)
      ));
    return;
  }

  if (!PollPmu (PMU_IDLE_OFFSET, PD_GPU_IDLE_MASK, 0)) {
    DEBUG ((
      DEBUG_ERROR,
      "GPU: PD_GPU still idle, idle 0x%x\n",
      MmioRead32 (SYS_PMU_BASE + PMU_IDLE_OFFSET)
      ));
    return;
  }

  DEBUG ((
    DEBUG_INFO,
    "GPU: PD_GPU on, repair 0x%x idle 0x%x gate66 0x%x\n",
    MmioRead32 (SYS_PMU_BASE + PMU_REPAIR_STATUS_OFFSET),
    MmioRead32 (SYS_PMU_BASE + PMU_IDLE_OFFSET),
    MmioRead32 (CRU_BASE + CRU_CLKGATE_CON (66))
    ));

  //
  // The TF-A SCMI GPU clock may program the PVTPLL in the GPU GRF, so set
  // the rate only once the domain is up.
  //
  GpuSetClockRate ();
}
