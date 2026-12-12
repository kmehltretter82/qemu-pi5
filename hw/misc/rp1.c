/*
 * Raspberry Pi RP1 south bridge, as a PCIe endpoint behind BCM2712 PCIe2.
 *
 * The PCI face follows a capture from a Raspberry Pi 500+
 * (docs/system/arm/evidence/pi500p-rp1-lspci-20261212.txt):
 * 1de4:0001 revision 0, class 0x020000, PM at 0x40, PCIe endpoint at
 * 0x70, MSI-X at 0xb0 with 61 vectors, table at BAR0+0 and PBA at
 * BAR0+0x2000.  BAR0 is 16 KiB, BAR1 4 MiB of peripherals, BAR2 64 KiB of
 * shared SRAM.
 *
 * Inside BAR1:
 *   0x100000  GEM Ethernet (QEMU cadence_gem), RP1 interrupt source 6,
 *             DMA through the endpoint's bus-master address space
 *   0x108000  PCIE_APBS: per-source MSI-X configuration, as driven by
 *             drivers/misc/rp1/rp1_pci.c (enable bit 0, ack bit 2,
 *             ack-enable bit 3; +0x800 set and +0xc00 clear aliases)
 *   rest      reads as zero, logged with -d unimp
 *
 * Interrupt delivery: a source that is enabled sends its MSI-X vector on
 * a rising level.  With ack-enable set, the source is then held off until
 * Linux writes ack; if it is still asserted then, it is sent again.  This
 * is the behaviour the RP1 datasheet describes for level sources.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/rp1.h"
#include "hw/misc/unimp.h"
#include "hw/pci/msix.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pci_ids.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "trace.h"
#include "rp1_clocks_reset.h"

#define RP1_BAR0_SIZE       0x4000
#define RP1_BAR1_SIZE       0x400000
#define RP1_BAR2_SIZE       0x10000
#define RP1_ETH_BASE        0x100000
#define RP1_ETH_SIZE        0x4000
#define RP1_ETH_SOURCE      6
#define RP1_APBS_BASE       0x108000
#define RP1_CLK_BASE        0x18000
#define PLL_CS_LOCK         (1u << 31)
#define PLL_PWR_PD          (1u << 0)
#define RP1_APBS_SIZE       0x1000
#define MSIX_CFG_BASE       0x8
#define MSIX_CFG_ENABLE     (1u << 0)
#define MSIX_CFG_IACK       (1u << 2)
#define MSIX_CFG_IACK_EN    (1u << 3)
#define MSIX_CFG_MASK       (MSIX_CFG_ENABLE | MSIX_CFG_IACK_EN)

static void rp1_send(RP1State *s, unsigned src)
{
    PCIDevice *pdev = PCI_DEVICE(s);

    trace_rp1_msix(src, s->level[src], s->cfg[src]);
    if (msix_enabled(pdev)) {
        msix_notify(pdev, src);
    }
    if (s->cfg[src] & MSIX_CFG_IACK_EN) {
        s->held[src] = true;
    }
}

static void rp1_irq(void *opaque, int src, int level)
{
    RP1State *s = opaque;
    bool rising = level && !s->level[src];

    s->level[src] = level;
    if (rising && (s->cfg[src] & MSIX_CFG_ENABLE) && !s->held[src]) {
        rp1_send(s, src);
    }
}

static void rp1_cfg_write(RP1State *s, unsigned src, uint32_t value, int op)
{
    uint32_t old = s->cfg[src];

    switch (op) {
    case 0:
        s->cfg[src] = value & MSIX_CFG_MASK;
        break;
    case 1:
        s->cfg[src] |= value & MSIX_CFG_MASK;
        break;
    default:
        s->cfg[src] &= ~(value & MSIX_CFG_MASK);
        break;
    }
    if (op != 2 && (value & MSIX_CFG_IACK)) {
        s->held[src] = false;
        if (s->level[src] && (s->cfg[src] & MSIX_CFG_ENABLE)) {
            rp1_send(s, src);
        }
    } else if (!(old & MSIX_CFG_ENABLE) && (s->cfg[src] & MSIX_CFG_ENABLE) &&
               s->level[src] && !s->held[src]) {
        rp1_send(s, src);
    }
}

static uint64_t rp1_apbs_read(void *opaque, hwaddr addr, unsigned size)
{
    RP1State *s = opaque;
    hwaddr reg = addr & 0x7ff;

    if (reg >= MSIX_CFG_BASE && reg < MSIX_CFG_BASE + 4 * RP1_NUM_IRQS) {
        return s->cfg[(reg - MSIX_CFG_BASE) / 4];
    }
    qemu_log_mask(LOG_UNIMP, "rp1-pcie-apbs: read 0x%" HWADDR_PRIx "\n",
                  addr);
    return 0;
}

static void rp1_apbs_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    RP1State *s = opaque;
    hwaddr reg = addr & 0x7ff;
    int op = addr < 0x800 ? 0 : addr < 0xc00 ? 1 : 2;

    if (addr >= 0x400 && addr < 0x800) {
        op = -1;    /* reserved quarter */
    }
    if (op >= 0 && reg >= MSIX_CFG_BASE &&
        reg < MSIX_CFG_BASE + 4 * RP1_NUM_IRQS) {
        rp1_cfg_write(s, (reg - MSIX_CFG_BASE) / 4, value, op);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "rp1-pcie-apbs: write 0x%" HWADDR_PRIx
                  " = 0x%" PRIx64 "\n", addr, value);
}

/*
 * SYSINFO at BAR1 + 0: CHIP_ID.  The vendor rp1 driver refuses other
 * values ("wrong chip id"); the board prints "rp1 0002:01:00.0: chip_id
 * 0x20001927" (C0 silicon).
 */
#define RP1_SYSINFO_SIZE    0x10
#define RP1_C0_CHIP_ID      0x20001927

static uint64_t rp1_sysinfo_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr == 0 ? RP1_C0_CHIP_ID : 0;
}

static void rp1_sysinfo_write(void *opaque, hwaddr addr, uint64_t v,
                              unsigned size)
{
}

static const MemoryRegionOps rp1_sysinfo_ops = {
    .read = rp1_sysinfo_read,
    .write = rp1_sysinfo_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps rp1_apbs_ops = {
    .read = rp1_apbs_read,
    .write = rp1_apbs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * Clock manager (drivers/clk/clk-rp1.c): a register file that starts with
 * the values the firmware leaves on hardware.  The three PLLs at 0x8000,
 * 0xc000 and 0x10000 report lock in CS bit 31 while their PWR register has
 * the power-down bit clear; they lock at once.
 */
static bool rp1_clk_is_pll_cs(hwaddr addr)
{
    return addr == 0x8000 || addr == 0xc000 || addr == 0x10000;
}

static uint64_t rp1_clk_read(void *opaque, hwaddr addr, unsigned size)
{
    RP1State *s = opaque;
    uint32_t v = s->clk[addr / 4];

    if (rp1_clk_is_pll_cs(addr)) {
        v &= ~PLL_CS_LOCK;
        if (!(s->clk[(addr + 4) / 4] & PLL_PWR_PD)) {
            v |= PLL_CS_LOCK;
        }
    }
    return v;
}

static void rp1_clk_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned size)
{
    RP1State *s = opaque;

    trace_rp1_clk_write(addr, value);
    s->clk[addr / 4] = value;
}

static const MemoryRegionOps rp1_clk_ops = {
    .read = rp1_clk_read,
    .write = rp1_clk_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp1_realize(PCIDevice *pdev, Error **errp)
{
    RP1State *s = RP1(pdev);
    DeviceState *gem = DEVICE(&s->gem);

    pci_config_set_interrupt_pin(pdev->config, 1);
    pdev->config[PCI_INTERRUPT_LINE] = 0;

    memory_region_init(&s->bar0, OBJECT(s), "rp1-bar0", RP1_BAR0_SIZE);
    memory_region_init(&s->bar1, OBJECT(s), "rp1-bar1", RP1_BAR1_SIZE);
    if (!memory_region_init_ram(&s->sram, OBJECT(s), "rp1-sram",
                                RP1_BAR2_SIZE, errp)) {
        return;
    }

    if (pci_pm_init(pdev, 0x40, errp) < 0) {
        return;
    }
    if (pcie_endpoint_cap_init(pdev, 0x70) < 0) {
        error_setg(errp, "rp1: PCIe capability");
        return;
    }
    if (msix_init(pdev, RP1_NUM_IRQS, &s->bar0, 0, 0, &s->bar0, 0, 0x2000,
                  0xb0, errp) < 0) {
        return;
    }
    for (unsigned i = 0; i < RP1_NUM_IRQS; i++) {
        msix_vector_use(pdev, i);
    }

    /* Peripherals without a model. */
    qdev_prop_set_string(DEVICE(&s->unimp), "name", "rp1-periph");
    qdev_prop_set_uint64(DEVICE(&s->unimp), "size", RP1_BAR1_SIZE);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->unimp), errp)) {
        return;
    }
    memory_region_add_subregion_overlap(&s->bar1, 0,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->unimp), 0), -1000);

    memory_region_init_io(&s->apbs, OBJECT(s), &rp1_apbs_ops, s,
                          "rp1-pcie-apbs", RP1_APBS_SIZE);
    memory_region_add_subregion(&s->bar1, RP1_APBS_BASE, &s->apbs);
    memory_region_init_io(&s->clocks, OBJECT(s), &rp1_clk_ops, s,
                          "rp1-clocks", RP1_CLK_SIZE);
    memory_region_add_subregion(&s->bar1, RP1_CLK_BASE, &s->clocks);
    memory_region_init_io(&s->sysinfo, OBJECT(s), &rp1_sysinfo_ops, s,
                          "rp1-sysinfo", RP1_SYSINFO_SIZE);
    memory_region_add_subregion(&s->bar1, 0, &s->sysinfo);

    qdev_init_gpio_in(DEVICE(s), rp1_irq, RP1_NUM_IRQS);

    /* GEM: RP1 wires a BCM54213PE at MDIO address 1. */
    qemu_configure_nic_device(gem, true, NULL);
    qdev_prop_set_uint8(gem, "phy-addr", 1);
    object_property_set_link(OBJECT(gem), "dma",
                             OBJECT(&pdev->bus_master_container_region),
                             &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(gem), errp)) {
        return;
    }
    memory_region_add_subregion(&s->bar1, RP1_ETH_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(gem), 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(gem), 0,
                       qdev_get_gpio_in(DEVICE(s), RP1_ETH_SOURCE));

    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar1);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->sram);
}

static void rp1_exit(PCIDevice *pdev)
{
    msix_uninit(pdev, &RP1(pdev)->bar0, &RP1(pdev)->bar0);
}

static void rp1_reset(DeviceState *dev)
{
    RP1State *s = RP1(dev);

    memset(s->clk, 0, sizeof(s->clk));
    for (unsigned i = 0; i < ARRAY_SIZE(rp1_clocks_reset); i++) {
        s->clk[rp1_clocks_reset[i].offset / 4] = rp1_clocks_reset[i].value;
    }
    memset(s->cfg, 0, sizeof(s->cfg));
    memset(s->held, 0, sizeof(s->held));
    msix_reset(PCI_DEVICE(dev));
}

static void rp1_init(Object *obj)
{
    RP1State *s = RP1(obj);

    object_initialize_child(obj, "gem", &s->gem, TYPE_CADENCE_GEM);
    object_initialize_child(obj, "periph", &s->unimp,
                            TYPE_UNIMPLEMENTED_DEVICE);
}

static const VMStateDescription vmstate_rp1 = {
    .name = TYPE_RP1,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, RP1State),
        VMSTATE_MSIX(parent_obj, RP1State),
        VMSTATE_UINT32_ARRAY(cfg, RP1State, RP1_NUM_IRQS),
        VMSTATE_UINT32_ARRAY(clk, RP1State, RP1_CLK_SIZE / 4),
        VMSTATE_BOOL_ARRAY(level, RP1State, RP1_NUM_IRQS),
        VMSTATE_BOOL_ARRAY(held, RP1State, RP1_NUM_IRQS),
        VMSTATE_END_OF_LIST()
    },
};

static void rp1_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = rp1_realize;
    k->exit = rp1_exit;
    k->vendor_id = 0x1de4;
    k->device_id = 0x0001;
    k->revision = 0;
    k->class_id = PCI_CLASS_NETWORK_ETHERNET;
    dc->desc = "Raspberry Pi RP1 south bridge";
    dc->vmsd = &vmstate_rp1;
    device_class_set_legacy_reset(dc, rp1_reset);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo rp1_type = {
    .name = TYPE_RP1,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(RP1State),
    .instance_init = rp1_init,
    .class_init = rp1_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void rp1_register_types(void)
{
    type_register_static(&rp1_type);
}

type_init(rp1_register_types)
