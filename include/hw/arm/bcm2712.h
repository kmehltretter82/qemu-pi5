/*
 * Experimental BCM2712 core platform.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_BCM2712_H
#define HW_ARM_BCM2712_H

#include "hw/core/sysbus.h"
#include "hw/intc/arm_gic.h"
#include "hw/intc/bcm2712_mip.h"
#include "hw/misc/bcm2712_firmware.h"
#include "hw/misc/rp1.h"
#include "hw/pci-host/bcm2712_pcie.h"
#include "hw/char/pl011.h"
#include "hw/sd/bcm2712_sdhci.h"
#include "target/arm/cpu.h"

#define TYPE_BCM2712 "bcm2712"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712State, BCM2712)

#define BCM2712_NCPUS           4
#define BCM2712_GIC_IRQS        320
#define BCM2712_GIC_SPIS        (BCM2712_GIC_IRQS - GIC_INTERNAL)
#define BCM2712_PMU_SPI_BASE    16
#define BCM2712_GIC_DIST        UINT64_C(0x107fff9000)
#define BCM2712_GIC_CPU         UINT64_C(0x107fffa000)
#define BCM2712_GIC_HYP         UINT64_C(0x107fffc000)
#define BCM2712_GIC_VCPU        UINT64_C(0x107fffe000)
#define BCM2712_UART10          UINT64_C(0x107d001000)
#define BCM2712_UART10_SPI      121
#define BCM2712_UART_CLOCK      9216000
#define BCM2712_COUNTER_HZ      54000000
#define BCM2712_SDIO1           UINT64_C(0x1000fff000)
#define BCM2712_SDIO1_CFG       UINT64_C(0x1000fff400)
#define BCM2712_SDIO1_SPI       273
#define BCM2712_SDIO2           UINT64_C(0x1001100000)
#define BCM2712_SDIO2_CFG       UINT64_C(0x1001100400)
#define BCM2712_SDIO2_SPI       274
#define BCM2712_MBOX            UINT64_C(0x107c013880)
#define BCM2712_MBOX_SPI        33
#define BCM2712_RESCAL          UINT64_C(0x1000119500)
#define BCM2712_PERIPH_BASE     UINT64_C(0x1000000000)
#define BCM2712_PERIPH_SIZE     UINT64_C(0x100000000)
#define BCM2712_MIP0            UINT64_C(0x1000130000)
#define BCM2712_MIP1            UINT64_C(0x1000131000)
#define BCM2712_MIP_MSG         UINT64_C(0xfffffff000)
#define BCM2712_MIP0_SPI_BASE   128
#define BCM2712_MIP1_SPI_BASE   255
#define BCM2712_PCIE1           UINT64_C(0x1000110000)
#define BCM2712_PCIE1_INTX_BASE 219
#define BCM2712_PCIE1_CTRL_SPI  223
#define BCM2712_PCIE2           UINT64_C(0x1000120000)
#define BCM2712_PCIE2_INTX_BASE 229
#define BCM2712_PCIE2_CTRL_SPI  233

struct BCM2712State {
    SysBusDevice parent_obj;
    ARMCPU cpu[BCM2712_NCPUS];
    GICState gic;
    PL011State uart10;
    BCM2712SDHCIState sdio1;
    BCM2712SDHCIState sdio2;
    bool sdio_wifi;
    BCM2712MIPState mip0;
    BCM2712FirmwareState firmware;
    MemoryRegion rescal;
    uint32_t rescal_start;
    BCM2712MIPState mip1;
    BCM2712PCIeHost pcie1;
    BCM2712PCIeHost pcie2;     /* RP1 */

    /* Bus stalls: see bcm2712_bus_stall() */
    char *gated_access;         /* "hang", "serror" or "log" */
    char *stall_ranges;         /* "base+size[:name],..." */
    GPtrArray *stalls;
    MemoryRegion usb_gate;
    MemoryRegion avs;
    uint32_t avs_temp_mc;  /* SoC temperature, milli-degC */      /* DWC2 while the USB domain is off */
};

#define BCM2712_DWC2            UINT64_C(0x1000480000)
#define BCM2712_DWC2_SIZE       0x10000

#endif
