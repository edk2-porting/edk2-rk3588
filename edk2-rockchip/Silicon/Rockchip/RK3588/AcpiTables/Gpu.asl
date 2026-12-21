/** @file
 *
 *  Mali-G610 (Valhall CSF) GPU for an ACPI OS.
 *
 *  This device defines the interface between the firmware and an OS GPU
 *  driver. A driver may rely on everything listed under "Interface" below;
 *  changing any of it breaks existing drivers.
 *
 *  A board opts in by including this file from its DSDT and setting
 *  PcdGpuPowerOnAtBoot: the device has no power methods, so RK3588Dxe
 *  (Gpu.c) must power PD_GPU, ungate the GPU clocks and set the GPU clock
 *  at ReadyToBoot. The OS driver gets a powered, clocked GPU and does no
 *  power or clock management of its own. The board must have set and
 *  enabled vdd_gpu_s0 (RK806 BUCK1 on the reference design) before that,
 *  which every board library's Rk806Configure() does.
 *
 *  Consumer: the Windows maliwddm display driver
 *  (https://github.com/gahingwoo/wddm-mali) binds _HID RKCP7410.
 *
 *  Interface
 *  ---------
 *
 *  Device \_SB.GPU0, _HID "RKCP7410", _UID 0, _STA 0xF.
 *
 *  _CCA 0: the GPU is not cache coherent (no dma-coherent in the device
 *  tree).
 *
 *  _CRS, in this order:
 *    memory 0     0xFB000000, 0x200000: the GPU registers
 *    interrupt 0  GSIV 124, "job", level high
 *    interrupt 1  GSIV 125, "mmu", level high
 *    interrupt 2  GSIV 126, "gpu", level high
 *
 *  _DSD (device properties UUID daffd814-6eba-4d8c-8a91-bc9bbf4aa301):
 *    "interrupt-names"  Package { "job", "mmu", "gpu" }, the names of the
 *                       three interrupts in _CRS order
 *
 *  The GPU core clock is SCMI clock 5 (SCMI_CLK_GPU, see Scmi.asl).
 *
 *  Source
 *  ------
 *
 *  From the gpu@fb000000 node of mainline rk3588-base.dtsi:
 *    compatible = "rockchip,rk3588-mali", "arm,mali-valhall-csf"
 *    reg = <0x0 0xfb000000 0x0 0x200000>
 *    interrupts = GIC_SPI 92, 93, 94 (IRQ_TYPE_LEVEL_HIGH), GSIV = SPI + 32
 *    interrupt-names = "job", "mmu", "gpu"
 *
 *  Copyright (c) 2026, Ga Hing Woo <gahing@gahingwoo.com>
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include "AcpiTables.h"

Device (GPU0) {
  Name (_HID, "RKCP7410")
  Name (_UID, 0)
  Name (_CCA, 0)
  Name (_STA, 0xF)

  Method (_CRS, 0x0, Serialized) {
    Name (RBUF, ResourceTemplate () {
      Memory32Fixed (ReadWrite, 0xfb000000, 0x200000)
      Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 124 }  // job
      Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 125 }  // mmu
      Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 126 }  // gpu
    })
    Return (RBUF)
  }

  Name (_DSD, Package () {
    ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
    Package () {
      Package () { "interrupt-names", Package () { "job", "mmu", "gpu" } },
    }
  })
}
