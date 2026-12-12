/*
 * Raspberry Pi RP1 south bridge (PCIe endpoint).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_RP1_H
#define HW_MISC_RP1_H

#include "hw/pci/pci_device.h"
#include "hw/net/cadence_gem.h"
#include "hw/misc/unimp.h"

#define TYPE_RP1 "rp1"
OBJECT_DECLARE_SIMPLE_TYPE(RP1State, RP1)

#define RP1_NUM_IRQS 61
#define RP1_CLK_SIZE 0x10040

struct RP1State {
    PCIDevice parent_obj;
    MemoryRegion bar0;      /* MSI-X table and PBA */
    MemoryRegion bar1;      /* peripherals */
    MemoryRegion sram;      /* BAR2 */
    MemoryRegion apbs;
    MemoryRegion clocks;
    MemoryRegion sysinfo;
    uint32_t clk[RP1_CLK_SIZE / 4];
    UnimplementedDeviceState unimp;
    CadenceGEMState gem;
    uint32_t cfg[RP1_NUM_IRQS];
    bool level[RP1_NUM_IRQS];
    bool held[RP1_NUM_IRQS];
};

#endif
