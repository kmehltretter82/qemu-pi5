/*
 * Experimental BCM2712 platform: CPU cluster, GIC, debug UART and SDIO hosts.
 * Register addresses and interrupts follow Linux's bcm2712.dtsi.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/arm/bcm2712.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/unimp.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/cutils.h"
#include "system/system.h"
#include "target/arm/gtimer.h"

static qemu_irq bcm2712_ppi(BCM2712State *s, unsigned cpu, unsigned intid)
{
    return qdev_get_gpio_in(DEVICE(&s->gic),
                           BCM2712_GIC_SPIS + cpu * GIC_INTERNAL + intid);
}

/*
 * SATA/PCIe resistor calibration (drivers/reset/reset-brcmstb-rescal.c):
 * START bit 0 begins a calibration, STATUS bit 0 reports it finished.
 * Calibration completes at once.
 */
static uint64_t bcm2712_rescal_read(void *opaque, hwaddr addr, unsigned size)
{
    BCM2712State *s = opaque;

    switch (addr) {
    case 0x0:
        return s->rescal_start;
    case 0x8:
        return s->rescal_start & 1;
    default:
        return 0;
    }
}

static void bcm2712_rescal_write(void *opaque, hwaddr addr, uint64_t value,
                                 unsigned size)
{
    BCM2712State *s = opaque;

    if (addr == 0x0) {
        s->rescal_start = value;
    }
}

static const MemoryRegionOps bcm2712_rescal_ops = {
    .read = bcm2712_rescal_read,
    .write = bcm2712_rescal_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * Bus stalls.  On a Raspberry Pi 500+ a CPU read of some register ranges
 * never completes: the core stalls and the board stays dead until its
 * watchdog resets it (seen 2026-12-12 with a /dev/mem dump under the
 * vendor kernel).  Accesses to a "stall" region take the action chosen
 * with gated-access:
 *   hang    report and pause the VM, as the stalled core would stop;
 *   serror  complete with a bus error, so Linux prints its own
 *           "synchronous external abort" with pc and call trace;
 *   log     log and read as zero.
 * Stall regions are the stall-ranges property and DWC2 while the firmware
 * reports its USB power domain off.
 */
typedef struct BCM2712Stall {
    BCM2712State *soc;
    MemoryRegion mr;
    hwaddr base;
    char *name;
} BCM2712Stall;

static MemTxResult bcm2712_bus_stall(BCM2712Stall *st, hwaddr off,
                                     bool write, uint64_t value)
{
    BCM2712State *s = st->soc;
    const char *action = s->gated_access ? s->gated_access : "log";
    int cpu = current_cpu ? current_cpu->cpu_index : -1;
    hwaddr addr = st->base + off;

    if (!strcmp(action, "serror")) {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm2712: bus error on %s of 0x%"
                      HWADDR_PRIx " (%s), CPU%d\n", write ? "write" : "read",
                      addr, st->name, cpu);
        return MEMTX_ERROR;
    }
    if (!strcmp(action, "hang")) {
        error_report("bcm2712: CPU%d stalled on %s of 0x%" HWADDR_PRIx
                     " (%s); pausing the VM", cpu, write ? "write" : "read",
                     addr, st->name);
        qemu_system_vmstop_request_prepare();
        qemu_system_vmstop_request(RUN_STATE_PAUSED);
        if (current_cpu) {
            cpu_exit(current_cpu);
        }
        return MEMTX_OK;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "bcm2712: stall region %s of 0x%"
                  HWADDR_PRIx " (%s), CPU%d, value 0x%" PRIx64 "\n",
                  write ? "write" : "read", addr, st->name, cpu, value);
    return MEMTX_OK;
}

static MemTxResult bcm2712_stall_read(void *opaque, hwaddr off,
                                      uint64_t *data, unsigned size,
                                      MemTxAttrs attrs)
{
    *data = 0;
    return bcm2712_bus_stall(opaque, off, false, 0);
}

static MemTxResult bcm2712_stall_write(void *opaque, hwaddr off,
                                       uint64_t value, unsigned size,
                                       MemTxAttrs attrs)
{
    return bcm2712_bus_stall(opaque, off, true, value);
}

static const MemoryRegionOps bcm2712_stall_ops = {
    .read_with_attrs = bcm2712_stall_read,
    .write_with_attrs = bcm2712_stall_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static BCM2712Stall *bcm2712_add_stall(BCM2712State *s, hwaddr base,
                                       uint64_t size, const char *name)
{
    BCM2712Stall *st = g_new0(BCM2712Stall, 1);

    st->soc = s;
    st->base = base;
    st->name = g_strdup(name);
    memory_region_init_io(&st->mr, OBJECT(s), &bcm2712_stall_ops, st,
                          st->name, size);
    /* Above every model and above the read-as-zero fallback. */
    memory_region_add_subregion_overlap(get_system_memory(), base, &st->mr,
                                        100);
    g_ptr_array_add(s->stalls, st);
    return st;
}

static bool bcm2712_parse_stalls(BCM2712State *s, Error **errp)
{
    g_auto(GStrv) items = NULL;

    if (!s->stall_ranges || !*s->stall_ranges) {
        return true;
    }
    items = g_strsplit(s->stall_ranges, ",", -1);
    for (char **it = items; *it; it++) {
        g_auto(GStrv) parts = g_strsplit(*it, ":", 2);
        g_auto(GStrv) bs = g_strsplit(parts[0], "+", 2);
        uint64_t base, size;

        if (!bs[0] || !bs[1] || qemu_strtou64(bs[0], NULL, 0, &base) ||
            qemu_strtou64(bs[1], NULL, 0, &size) || !size) {
            error_setg(errp, "bcm2712: bad stall range '%s' "
                       "(want base+size[:name])", *it);
            return false;
        }
        bcm2712_add_stall(s, base, size, parts[1] ? parts[1] : *it);
    }
    return true;
}

static void bcm2712_usb_power(void *opaque, int n, int level)
{
    BCM2712State *s = opaque;

    /* DWC2 answers only while the firmware has its domain powered. */
    memory_region_set_enabled(&((BCM2712Stall *)
                                g_ptr_array_index(s->stalls, 0))->mr, !level);
}

/*
 * AVS monitor: only RO_TEMP_STATUS (0x200) is modelled.  bcm2711_thermal
 * needs a valid bit (16 or 10) and a 10-bit code; the DT coefficients
 * are slope -550, offset 450000 (milli-degC), so code =
 * (450000 - temp) / 550.  Temperature from the avs-temp-mc property.
 */
#define BCM2712_AVS             UINT64_C(0x107d542000)
#define BCM2712_AVS_SIZE        0xf00
#define AVS_RO_TEMP_STATUS      0x200

static uint64_t bcm2712_avs_read(void *opaque, hwaddr addr, unsigned size)
{
    BCM2712State *s = opaque;
    int32_t code;

    if (addr != AVS_RO_TEMP_STATUS) {
        return 0;
    }
    code = (450000 - (int32_t)s->avs_temp_mc) / 550;
    code = MAX(0, MIN(code, 0x3ff));
    return (1u << 16) | (1u << 10) | code;
}

static void bcm2712_avs_write(void *opaque, hwaddr addr, uint64_t v,
                              unsigned size)
{
}

static const MemoryRegionOps bcm2712_avs_ops = {
    .read = bcm2712_avs_read,
    .write = bcm2712_avs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_init(Object *obj)
{
    BCM2712State *s = BCM2712(obj);

    for (unsigned i = 0; i < BCM2712_NCPUS; i++) {
        g_autofree char *name = g_strdup_printf("cpu%u", i);

        object_initialize_child(obj, name, &s->cpu[i],
                                ARM_CPU_TYPE_NAME("cortex-a76"));
    }
    object_initialize_child(obj, "gic", &s->gic, TYPE_ARM_GIC);
    object_initialize_child(obj, "uart10", &s->uart10, TYPE_PL011);
    object_initialize_child(obj, "sdio1", &s->sdio1, TYPE_BCM2712_SDHCI);
    object_initialize_child(obj, "mip0", &s->mip0, TYPE_BCM2712_MIP);
    object_initialize_child(obj, "firmware", &s->firmware,
                            TYPE_BCM2712_FIRMWARE);
    object_initialize_child(obj, "mip1", &s->mip1, TYPE_BCM2712_MIP);
    object_initialize_child(obj, "pcie1", &s->pcie1,
                            TYPE_BCM2712_PCIE_HOST);
    object_initialize_child(obj, "pcie2", &s->pcie2,
                            TYPE_BCM2712_PCIE_HOST);
}

static void bcm2712_realize(DeviceState *dev, Error **errp)
{
    BCM2712State *s = BCM2712(dev);
    DeviceState *gic = DEVICE(&s->gic);
    SysBusDevice *gicbus = SYS_BUS_DEVICE(gic);
    DeviceState *uart = DEVICE(&s->uart10);

    for (unsigned i = 0; i < BCM2712_NCPUS; i++) {
        Object *cpu = OBJECT(&s->cpu[i]);

        /* Each core occupies a different Aff1, as on the physical BCM2712. */
        object_property_set_int(cpu, "mp-affinity", i << 8, &error_abort);
        object_property_set_int(cpu, "cntfrq", BCM2712_COUNTER_HZ,
                                &error_abort);
        object_property_set_bool(cpu, "has_el3", false, &error_abort);
        object_property_set_bool(cpu, "start-powered-off", i != 0,
                                 &error_abort);
        if (!qdev_realize(DEVICE(cpu), NULL, errp)) {
            return;
        }
    }

    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", BCM2712_NCPUS);
    qdev_prop_set_uint32(gic, "num-irq", BCM2712_GIC_IRQS);
    qdev_prop_set_uint32(gic, "num-priority-bits", 5);
    qdev_prop_set_bit(gic, "has-virtualization-extensions", true);
    if (!sysbus_realize(gicbus, errp)) {
        return;
    }
    sysbus_mmio_map(gicbus, 0, BCM2712_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, BCM2712_GIC_CPU);
    sysbus_mmio_map(gicbus, 2, BCM2712_GIC_HYP);
    sysbus_mmio_map(gicbus, 3, BCM2712_GIC_VCPU);
    for (unsigned i = 0; i < BCM2712_NCPUS; i++) {
        DeviceState *cpu = DEVICE(&s->cpu[i]);

        sysbus_mmio_map(gicbus, 4 + BCM2712_NCPUS + i,
                        BCM2712_GIC_HYP + 0x1000 + i * 0x200);
        sysbus_connect_irq(gicbus, i, qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, i + BCM2712_NCPUS,
                           qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
        sysbus_connect_irq(gicbus, i + 2 * BCM2712_NCPUS,
                           qdev_get_gpio_in(cpu, ARM_CPU_VIRQ));
        sysbus_connect_irq(gicbus, i + 3 * BCM2712_NCPUS,
                           qdev_get_gpio_in(cpu, ARM_CPU_VFIQ));
        sysbus_connect_irq(gicbus, i + 4 * BCM2712_NCPUS,
                           bcm2712_ppi(s, i, 25));
        qdev_connect_gpio_out(cpu, GTIMER_PHYS, bcm2712_ppi(s, i, 30));
        qdev_connect_gpio_out(cpu, GTIMER_VIRT, bcm2712_ppi(s, i, 27));
        qdev_connect_gpio_out(cpu, GTIMER_HYP, bcm2712_ppi(s, i, 26));
        qdev_connect_gpio_out(cpu, GTIMER_SEC, bcm2712_ppi(s, i, 29));
        /* BCM2712 has a separate PMU SPI for each core, not a shared PPI. */
        qdev_connect_gpio_out_named(cpu, "pmu-interrupt", 0,
                                    qdev_get_gpio_in(gic,
                                        BCM2712_PMU_SPI_BASE + i));
    }

    qdev_prop_set_chr(uart, "chardev", serial_hd(0));
    clock_set_hz(qdev_get_clock_in(uart, "clk"), BCM2712_UART_CLOCK);
    if (!sysbus_realize(SYS_BUS_DEVICE(uart), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, BCM2712_UART10);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(gic, BCM2712_UART10_SPI));

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->sdio1), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->sdio1), 0, BCM2712_SDIO1);
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->sdio1), 1, BCM2712_SDIO1_CFG);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->sdio1), 0,
                       qdev_get_gpio_in(gic, BCM2712_SDIO1_SPI));

    /* The optional soldered Wi-Fi endpoint has its own host and interrupt. */
    if (s->sdio_wifi) {
        object_initialize_child(OBJECT(s), "sdio2", &s->sdio2,
                                TYPE_BCM2712_SDHCI);
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->sdio2), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->sdio2), 0, BCM2712_SDIO2);
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->sdio2), 1, BCM2712_SDIO2_CFG);
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->sdio2), 0,
                           qdev_get_gpio_in(gic, BCM2712_SDIO2_SPI));
    }

    qdev_prop_set_uint32(DEVICE(&s->mip0), "num-irqs", 64);
    qdev_prop_set_uint32(DEVICE(&s->mip0), "offset", 0);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->mip0), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->mip0), 0, BCM2712_MIP0);
    for (unsigned i = 0; i < 64; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->mip0), i,
                           qdev_get_gpio_in(gic, BCM2712_MIP0_SPI_BASE + i));
    }

    qdev_prop_set_uint32(DEVICE(&s->mip1), "num-irqs", 8);
    qdev_prop_set_uint32(DEVICE(&s->mip1), "offset", 8);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->mip1), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->mip1), 0, BCM2712_MIP1);
    for (unsigned i = 0; i < 8; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->mip1), i,
                           qdev_get_gpio_in(gic, BCM2712_MIP1_SPI_BASE + i));
    }

    bcm2712_pcie_set_msi_region(&s->pcie1, &s->mip1.message,
                                BCM2712_MIP1);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->pcie1), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->pcie1), 0, BCM2712_PCIE1);
    for (unsigned i = 0; i < 4; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->pcie1), i,
                           qdev_get_gpio_in(gic,
                               BCM2712_PCIE1_INTX_BASE + i));
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->pcie1), 4,
                       qdev_get_gpio_in(gic, BCM2712_PCIE1_CTRL_SPI));

    /* PCIe2 is the x4 port to RP1; its MSI-X land in MIP0. */
    qdev_prop_set_string(DEVICE(&s->pcie2), "bus-name", "pcie2");
    qdev_prop_set_uint32(DEVICE(&s->pcie2), "domain", 2);
    bcm2712_pcie_set_msi_region(&s->pcie2, &s->mip0.message, BCM2712_MIP0);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->pcie2), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->pcie2), 0, BCM2712_PCIE2);
    for (unsigned i = 0; i < 4; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->pcie2), i,
                           qdev_get_gpio_in(gic,
                               BCM2712_PCIE2_INTX_BASE + i));
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->pcie2), 4,
                       qdev_get_gpio_in(gic, BCM2712_PCIE2_CTRL_SPI));
    if (!pci_realize_and_unref(pci_new(PCI_DEVFN(0, 0), TYPE_RP1),
                               pci_bridge_get_sec_bus(PCI_BRIDGE(&s->pcie2.root)),
                               errp)) {
        return;
    }

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->firmware), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->firmware), 0, BCM2712_MBOX);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->firmware), 0,
                       qdev_get_gpio_in(gic, BCM2712_MBOX_SPI));

    s->stalls = g_ptr_array_new();
    /* Index 0: DWC2, gated by the firmware USB domain, which starts off. */
    bcm2712_add_stall(s, BCM2712_DWC2, BCM2712_DWC2_SIZE,
                      "dwc2 (USB power domain off)");
    qdev_connect_gpio_out_named(DEVICE(&s->firmware), "usb-power", 0,
        qemu_allocate_irq(bcm2712_usb_power, s, 0));
    if (!bcm2712_parse_stalls(s, errp)) {
        return;
    }

    memory_region_init_io(&s->avs, OBJECT(s), &bcm2712_avs_ops, s,
                          "bcm2712-avs", BCM2712_AVS_SIZE);
    memory_region_add_subregion(get_system_memory(), BCM2712_AVS, &s->avs);

    memory_region_init_io(&s->rescal, OBJECT(s), &bcm2712_rescal_ops, s,
                          "bcm2712-rescal", 0x10);
    memory_region_add_subregion(get_system_memory(), BCM2712_RESCAL,
                                &s->rescal);

    /*
     * Every BCM2712 peripheral without a model reads as zero and ignores
     * writes, logged with -d unimp.  Without this, Linux takes a
     * synchronous external abort on the first unmodeled register that a
     * hardware device tree makes it touch.  Modeled devices sit above
     * this at priority 0.
     */
    create_unimplemented_device("bcm2712-periph", BCM2712_PERIPH_BASE,
                                BCM2712_PERIPH_SIZE);
}

static const Property bcm2712_properties[] = {
    DEFINE_PROP_BOOL("sdio-wifi", BCM2712State, sdio_wifi, false),
    DEFINE_PROP_STRING("gated-access", BCM2712State, gated_access),
    DEFINE_PROP_UINT32("avs-temp-mc", BCM2712State, avs_temp_mc, 50000),
    DEFINE_PROP_STRING("stall-ranges", BCM2712State, stall_ranges),
};

static void bcm2712_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_realize;
    dc->user_creatable = false;
    device_class_set_props(dc, bcm2712_properties);
}

static const TypeInfo bcm2712_type = {
    .name = TYPE_BCM2712,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712State),
    .instance_init = bcm2712_init,
    .class_init = bcm2712_class_init,
};

static void bcm2712_register_types(void)
{
    type_register_static(&bcm2712_type);
}

type_init(bcm2712_register_types)
