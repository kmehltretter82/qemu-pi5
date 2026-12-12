/*
 * BCM2712 VideoCore mailbox and firmware property channel.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_BCM2712_FIRMWARE_H
#define HW_MISC_BCM2712_FIRMWARE_H

#include "hw/core/sysbus.h"

#define TYPE_BCM2712_FIRMWARE "bcm2712-firmware"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712FirmwareState, BCM2712_FIRMWARE)

#define BCM2712_FW_FIFO      8
#define BCM2712_FW_NCLOCKS   17   /* ids 1..16 exist */
#define BCM2712_FW_NDOMAINS  24
#define BCM2712_FW_NPOWER    9

struct BCM2712FirmwareState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    qemu_irq usb_power;
    uint32_t rtc[8];
    int64_t rtc_offset;     /* level: firmware USB power domain on */
    uint32_t fifo[BCM2712_FW_FIFO];
    uint32_t head, count, config;
    uint32_t clk_state[BCM2712_FW_NCLOCKS];
    uint32_t clk_rate[BCM2712_FW_NCLOCKS];
    uint32_t domain[BCM2712_FW_NDOMAINS];
    uint32_t power[BCM2712_FW_NPOWER];
    uint32_t board_rev, fw_revision;
};

#endif
