/** @file
 *
 *  Secondary System Description Table (SSDT): the RK3588 NPU (RKNN, three
 *  cores) for an ACPI OS.
 *
 *  This table defines the interface between the firmware and an OS NPU
 *  driver. A driver may rely on everything listed under "Interface" below;
 *  changing any of it breaks existing drivers.
 *
 *  Installed only when "NPU (experimental)" is enabled in setup (PcdAcpiNpu)
 *  on a board that sets PcdAcpiNpuSupported: AcpiPlatformDxe skips the SSDT
 *  with OEM table ID "RKNPU" otherwise. Under the same condition RK3588Dxe
 *  (Npu.c) sets vdd_npu_s0, the NPU clock and resets, and powers the NPU
 *  domains before the OS starts. The OS driver gets a powered, clocked NPU
 *  with every core out of reset and its IOMMUs untouched (paging off, their
 *  reset state), and does no power or clock management of its own. Nothing
 *  in this table changes the clock or the rail.
 *
 *  Consumer: the Windows rknpu and rknpumcdm drivers
 *  (https://github.com/gahingwoo/woa-rockchip-npu) bind _HID RKCP3588.
 *
 *  Interface
 *  ---------
 *
 *  Device \_SB.NPU0, _HID "RKCP3588", _UID 0. One device for all three
 *  cores.
 *
 *  _CCA 0: the NPU is not cache coherent.
 *
 *  _CRS, in this order:
 *    memory 0     0xFDAB0000, 0x30000 (192 KiB): the three cores, core n at
 *                 +n * 0x10000, each with pc (+0x0), cna (+0x1000) and core
 *                 (+0x3000) register blocks; IOMMU instances at +0x9000 and
 *                 +0xA000 for core 0, +0x1A000 for core 1, +0x2A000 for
 *                 core 2
 *    interrupt 0  GSIV 142, core 0 and its IOMMUs, level high
 *    interrupt 1  GSIV 143, core 1 and its IOMMU, level high
 *    interrupt 2  GSIV 144, core 2 and its IOMMU, level high
 *
 *  _STA returns 0xF only while PD_NPU is on (PMU_PWR_STATUS bit 1 clear),
 *  NPUTOP, NPU1 and NPU2 are on (PMU_REPAIR_STATUS bits 2, 3 and 4, the
 *  bits mainline's rockchip_pmu_domain_is_on() reads) and the NPU clocks
 *  are ungated (CLKGATE_CON27 bits 0, 2; CON28 bits 0, 2; CON29 bits 0, 1,
 *  4; CON30 bits 1, 6, 8), and 0 otherwise. A register access to a
 *  powered-down domain is an SError, so a driver is never started against
 *  one.
 *
 *  _DSM, UUID 8599ea0d-52b6-41f1-993a-ce314872566c, revision 0 (the same
 *  UUID and functions as the RK3576 NPU device, _HID RKCP3576):
 *    function 0  supported functions: Buffer { 0x03 }
 *    function 1  soft-reset one core. Arg3 = Package () { core }, core 0,
 *                1 or 2. Asserts the core's srst_a and srst_h for 10 us,
 *                then releases them (the sequence of mainline Linux's
 *                rocket_core_reset()):
 *                  core 0  SRST_A_RKNN0, SRST_H_RKNN0  SOFTRST_CON30 bits 6, 8
 *                  core 1  SRST_A_RKNN1, SRST_H_RKNN1  SOFTRST_CON27 bits 0, 2
 *                  core 2  SRST_A_RKNN2, SRST_H_RKNN2  SOFTRST_CON28 bits 0, 2
 *                (rst-rk3588.c). Returns Integer 0, or 1 for a bad core
 *                number. The writes are masked (the upper half of each
 *                register is a write enable), so no other reset moves. The
 *                CRU is shared by every block on the SoC, so it is not in
 *                _CRS.
 *
 *  Source
 *  ------
 *
 *  From mainline rk3588-base.dtsi:
 *
 *    rknn_core_0: npu@fdab0000 {
 *      reg = <0x0 0xfdab0000 0x0 0x1000>,     "pc"
 *            <0x0 0xfdab1000 0x0 0x1000>,     "cna"
 *            <0x0 0xfdab3000 0x0 0x1000>;     "core"
 *      interrupts = <GIC_SPI 110 IRQ_TYPE_LEVEL_HIGH 0>;     GSIV 142
 *      resets = <&cru SRST_A_RKNN0>, <&cru SRST_H_RKNN0>;
 *      power-domains = <&power RK3588_PD_NPUTOP>;
 *    };
 *    rknn_mmu_0: iommu@fdab9000 { 0xfdab9000, 0xfdaba000; GIC_SPI 110 };
 *    rknn_core_1: npu@fdac0000 { ... GIC_SPI 111 (GSIV 143),
 *      SRST_A_RKNN1, SRST_H_RKNN1, RK3588_PD_NPU1 };
 *    rknn_mmu_1: iommu@fdaca000 { 0xfdaca000; GIC_SPI 111 };
 *    rknn_core_2: npu@fdad0000 { ... GIC_SPI 112 (GSIV 144),
 *      SRST_A_RKNN2, SRST_H_RKNN2, RK3588_PD_NPU2 };
 *    rknn_mmu_2: iommu@fdada000 { 0xfdada000; GIC_SPI 112 };
 *
 *  Copyright (c) 2026, Ga Hing Woo <gahing@gahingwoo.com>
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

DefinitionBlock ("Npu.aml", "SSDT", 2, "RKCP  ", "RKNPU   ", 1)
{
  Scope (\_SB) {
    Device (NPU0) {
      Name (_HID, "RKCP3588")
      Name (_UID, 0)
      Name (_CCA, 0)

      // PMU_PWR_STATUS, 0xFD8D8000 + 0x180.  Read only.
      OperationRegion (PMUS, SystemMemory, 0xFD8D8180, 0x4)
      Field (PMUS, DWordAcc, NoLock, Preserve) {
        PSTA, 32
      }
      // PMU_REPAIR_STATUS, 0xFD8D8000 + 0x290.  Read only.
      OperationRegion (PMUR, SystemMemory, 0xFD8D8290, 0x4)
      Field (PMUR, DWordAcc, NoLock, Preserve) {
        PREP, 32
      }
      // CRU_CLKGATE_CON27..30, 0xFD7C0000 + 0x800 + 27 * 4.  Read only.
      OperationRegion (CRUG, SystemMemory, 0xFD7C086C, 0x10)
      Field (CRUG, DWordAcc, NoLock, Preserve) {
        GT27, 32,
        GT28, 32,
        GT29, 32,
        GT30, 32
      }
      // CRU_SOFTRST_CON27..30, 0xFD7C0000 + 0xA00 + 27 * 4.  Masked writes.
      OperationRegion (CRUR, SystemMemory, 0xFD7C0A6C, 0x10)
      Field (CRUR, DWordAcc, NoLock, WriteAsZeros) {
        SR27, 32,
        SR28, 32,
        SR29, 32,
        SR30, 32
      }

      Method (_STA, 0, Serialized) {
        If (((PSTA & 0x2) == 0) &&
            ((PREP & 0x1C) == 0x1C) &&
            ((GT27 & 0x5) == 0) && ((GT28 & 0x5) == 0) &&
            ((GT29 & 0x13) == 0) && ((GT30 & 0x142) == 0)) {
          Return (0xF)
        }
        Return (0x0)
      }

      Name (_CRS, ResourceTemplate () {
        Memory32Fixed (ReadWrite, 0xFDAB0000, 0x30000)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 142 }
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 143 }
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 144 }
      })

      Method (_DSM, 4, Serialized) {
        If (Arg0 == ToUUID ("8599ea0d-52b6-41f1-993a-ce314872566c")) {
          If (Arg2 == 0) {
            Return (Buffer () { 0x03 })
          }
          If (Arg2 == 1) {
            Local0 = DerefOf (Arg3[0])
            If (Local0 == 0) {
              SR30 = 0x01400140
              Stall (10)
              SR30 = 0x01400000
              Return (0)
            }
            If (Local0 == 1) {
              SR27 = 0x00050005
              Stall (10)
              SR27 = 0x00050000
              Return (0)
            }
            If (Local0 == 2) {
              SR28 = 0x00050005
              Stall (10)
              SR28 = 0x00050000
              Return (0)
            }
            Return (1)
          }
        }
        Return (Buffer () { 0x00 })
      }
    }
  }
}
