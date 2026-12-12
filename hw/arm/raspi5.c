/*
 * Experimental Raspberry Pi 5 / 500 direct-kernel-boot machines.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/guest-random.h"
#include "qapi/error.h"
#include "hw/arm/bcm2712.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/qdev-properties.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/device_tree.h"
#include "system/reset.h"
#include "target/arm/cpu.h"
#include <libfdt.h>

#define TYPE_RASPI5_BASE_MACHINE MACHINE_TYPE_NAME("raspi5-base")
OBJECT_DECLARE_TYPE(Raspi5MachineState, Raspi5MachineClass, RASPI5_BASE_MACHINE)

struct Raspi5MachineState {
    MachineState parent_obj;
    BCM2712State soc;
    struct arm_boot_info bootinfo;
    bool sdio_wifi;
    bool firmware_fixups;
    bool firmware_refuses;
};

struct Raspi5MachineClass {
    MachineClass parent_class;
    const char *compatible;
    size_t compatible_size;
    const char *model;
    uint64_t fixed_ram_size;
};

static void *raspi5_get_dtb(const struct arm_boot_info *info, int *size)
{
    Raspi5MachineState *s = container_of(info, Raspi5MachineState, bootinfo);
    Raspi5MachineClass *rmc = RASPI5_BASE_MACHINE_GET_CLASS(s);
    void *fdt = create_device_tree(size);
    uint32_t gic_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t uartclk_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t sdclk_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t mip0_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t mip1_phandle = qemu_fdt_alloc_phandle(fdt);
    const char uart_compat[] = "arm,pl011\0arm,primecell";
    const char clock_names[] = "uartclk\0apb_pclk";
    const char psci_compat[] = "arm,psci-1.0\0arm,psci-0.2";
    const char sd_compat[] = "brcm,bcm2712-sdhci\0brcm,sdhci-brcmstb";
    const char sd_reg_names[] = "host\0cfg";
    const char pcie_irq_names[] = "pcie\0msi";
    const char *gic = "/interrupt-controller@107fff9000";
    const char *uart = "/serial@107d001000";
    const char *sd = "/mmc@1000fff000";
    const char *wifi_sd = "/mmc@1001100000";
    const char *mip0 = "/msi-controller@1000130000";
    const char *mip1 = "/msi-controller@1000131000";
    const char *pcie1 = "/pcie@1000110000";
    /* This is deliberately a minimal DT, describing only modeled devices. */
    qemu_fdt_setprop(fdt, "/", "compatible", rmc->compatible,
                     rmc->compatible_size);
    qemu_fdt_setprop_string(fdt, "/", "model", rmc->model);
    qemu_fdt_setprop_cell(fdt, "/", "#address-cells", 2);
    qemu_fdt_setprop_cell(fdt, "/", "#size-cells", 2);
    qemu_fdt_setprop_cell(fdt, "/", "interrupt-parent", gic_phandle);
    qemu_fdt_add_subnode(fdt, "/chosen");
    qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path", uart);
    qemu_fdt_add_subnode(fdt, "/aliases");
    qemu_fdt_setprop_string(fdt, "/aliases", "serial0", uart);
    qemu_fdt_setprop_string(fdt, "/aliases", "mmc0", sd);

    qemu_fdt_add_subnode(fdt, "/memory@0");
    qemu_fdt_setprop_string(fdt, "/memory@0", "device_type", "memory");
    qemu_fdt_setprop_sized_cells(fdt, "/memory@0", "reg",
                                2, 0, 2, info->ram_size);

    qemu_fdt_add_subnode(fdt, "/cpus");
    qemu_fdt_setprop_cell(fdt, "/cpus", "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, "/cpus", "#size-cells", 0);
    {
        const char *l3 = "/cpus/l3-cache";
        uint32_t l3_phandle = qemu_fdt_alloc_phandle(fdt);
        uint32_t cpu_phandles[BCM2712_NCPUS];

        /* Match Linux's bcm2712.dtsi: private L2s and a shared external L3. */
        qemu_fdt_add_subnode(fdt, l3);
        qemu_fdt_setprop_string(fdt, l3, "compatible", "cache");
        qemu_fdt_setprop_cell(fdt, l3, "phandle", l3_phandle);
        qemu_fdt_setprop_cell(fdt, l3, "cache-size", 0x200000);
        qemu_fdt_setprop_cell(fdt, l3, "cache-line-size", 64);
        qemu_fdt_setprop_cell(fdt, l3, "cache-sets", 2048);
        qemu_fdt_setprop_cell(fdt, l3, "cache-level", 3);
        qemu_fdt_setprop(fdt, l3, "cache-unified", NULL, 0);

        for (int i = BCM2712_NCPUS - 1; i >= 0; i--) {
            g_autofree char *node = g_strdup_printf("/cpus/cpu@%x", i << 8);
            g_autofree char *l2 = g_strdup_printf("%s/l2-cache", node);
            uint32_t l2_phandle = qemu_fdt_alloc_phandle(fdt);

            cpu_phandles[i] = qemu_fdt_alloc_phandle(fdt);

            qemu_fdt_add_subnode(fdt, node);
            qemu_fdt_setprop_string(fdt, node, "device_type", "cpu");
            qemu_fdt_setprop_string(fdt, node, "compatible", "arm,cortex-a76");
            qemu_fdt_setprop_cell(fdt, node, "reg", i << 8);
            qemu_fdt_setprop_cell(fdt, node, "phandle", cpu_phandles[i]);
            qemu_fdt_setprop_string(fdt, node, "enable-method", "psci");
            qemu_fdt_setprop_cell(fdt, node, "d-cache-size", 0x10000);
            qemu_fdt_setprop_cell(fdt, node, "d-cache-line-size", 64);
            qemu_fdt_setprop_cell(fdt, node, "d-cache-sets", 256);
            qemu_fdt_setprop_cell(fdt, node, "i-cache-size", 0x10000);
            qemu_fdt_setprop_cell(fdt, node, "i-cache-line-size", 64);
            qemu_fdt_setprop_cell(fdt, node, "i-cache-sets", 256);
            qemu_fdt_setprop_cell(fdt, node, "next-level-cache", l2_phandle);

            qemu_fdt_add_subnode(fdt, l2);
            qemu_fdt_setprop_string(fdt, l2, "compatible", "cache");
            qemu_fdt_setprop_cell(fdt, l2, "phandle", l2_phandle);
            qemu_fdt_setprop_cell(fdt, l2, "cache-size", 0x80000);
            qemu_fdt_setprop_cell(fdt, l2, "cache-line-size", 64);
            qemu_fdt_setprop_cell(fdt, l2, "cache-sets", 1024);
            qemu_fdt_setprop_cell(fdt, l2, "cache-level", 2);
            qemu_fdt_setprop(fdt, l2, "cache-unified", NULL, 0);
            qemu_fdt_setprop_cell(fdt, l2, "next-level-cache", l3_phandle);
        }

        if (arm_feature(&s->soc.cpu[0].env, ARM_FEATURE_PMU)) {
            const char *pmu = "/arm-pmu";

            /* The order must match the CPU affinity of SPI16 through SPI19. */
            qemu_fdt_add_subnode(fdt, pmu);
            qemu_fdt_setprop_string(fdt, pmu, "compatible",
                                    "arm,cortex-a76-pmu");
            qemu_fdt_setprop_cells(fdt, pmu, "interrupts",
                                   0, BCM2712_PMU_SPI_BASE, 4,
                                   0, BCM2712_PMU_SPI_BASE + 1, 4,
                                   0, BCM2712_PMU_SPI_BASE + 2, 4,
                                   0, BCM2712_PMU_SPI_BASE + 3, 4);
            qemu_fdt_setprop_cells(fdt, pmu, "interrupt-affinity",
                                   cpu_phandles[0], cpu_phandles[1],
                                   cpu_phandles[2], cpu_phandles[3]);
        }
    }

    qemu_fdt_add_subnode(fdt, "/psci");
    qemu_fdt_setprop(fdt, "/psci", "compatible", psci_compat,
                     sizeof(psci_compat));
    qemu_fdt_setprop_string(fdt, "/psci", "method", "smc");

    qemu_fdt_add_subnode(fdt, gic);
    qemu_fdt_setprop_string(fdt, gic, "compatible", "arm,gic-400");
    qemu_fdt_setprop_cell(fdt, gic, "phandle", gic_phandle);
    qemu_fdt_setprop_cell(fdt, gic, "#interrupt-cells", 3);
    qemu_fdt_setprop_cell(fdt, gic, "#address-cells", 0);
    qemu_fdt_setprop(fdt, gic, "interrupt-controller", NULL, 0);
    qemu_fdt_setprop_sized_cells(fdt, gic, "reg",
                                2, BCM2712_GIC_DIST, 2, 0x1000,
                                2, BCM2712_GIC_CPU, 2, 0x2000,
                                2, BCM2712_GIC_HYP, 2, 0x2000,
                                2, BCM2712_GIC_VCPU, 2, 0x2000);
    qemu_fdt_setprop_cells(fdt, gic, "interrupts", 1, 9, 0xf04);

    qemu_fdt_add_subnode(fdt, mip0);
    qemu_fdt_setprop_string(fdt, mip0, "compatible", "brcm,bcm2712-mip");
    qemu_fdt_setprop_cell(fdt, mip0, "phandle", mip0_phandle);
    qemu_fdt_setprop(fdt, mip0, "msi-controller", NULL, 0);
    qemu_fdt_setprop_cell(fdt, mip0, "#msi-cells", 0);
    qemu_fdt_setprop_sized_cells(fdt, mip0, "reg",
                                2, BCM2712_MIP0, 2, 0xc0,
                                2, BCM2712_MIP_MSG, 2, 0x1000);
    qemu_fdt_setprop_cells(fdt, mip0, "msi-ranges",
                           gic_phandle, 0, BCM2712_MIP0_SPI_BASE, 1, 64);
    qemu_fdt_setprop_cell(fdt, mip0, "brcm,msi-offset", 0);

    qemu_fdt_add_subnode(fdt, mip1);
    qemu_fdt_setprop_string(fdt, mip1, "compatible", "brcm,bcm2712-mip");
    qemu_fdt_setprop_cell(fdt, mip1, "phandle", mip1_phandle);
    qemu_fdt_setprop(fdt, mip1, "msi-controller", NULL, 0);
    qemu_fdt_setprop_cell(fdt, mip1, "#msi-cells", 0);
    qemu_fdt_setprop_sized_cells(fdt, mip1, "reg",
                                2, BCM2712_MIP1, 2, 0xc0,
                                2, BCM2712_MIP_MSG, 2, 0x1000);
    qemu_fdt_setprop_cells(fdt, mip1, "msi-ranges",
                           gic_phandle, 0, 247, 1, 8);
    qemu_fdt_setprop_cell(fdt, mip1, "brcm,msi-offset", 8);

    qemu_fdt_add_subnode(fdt, pcie1);
    qemu_fdt_setprop_string(fdt, pcie1, "compatible", "brcm,bcm2712-pcie");
    qemu_fdt_setprop_string(fdt, pcie1, "device_type", "pci");
    qemu_fdt_setprop_cell(fdt, pcie1, "linux,pci-domain", 1);
    qemu_fdt_setprop_cell(fdt, pcie1, "max-link-speed", 2);
    qemu_fdt_setprop_cell(fdt, pcie1, "num-lanes", 1);
    qemu_fdt_setprop_cell(fdt, pcie1, "#address-cells", 3);
    qemu_fdt_setprop_cell(fdt, pcie1, "#interrupt-cells", 1);
    qemu_fdt_setprop_cell(fdt, pcie1, "#size-cells", 2);
    qemu_fdt_setprop_sized_cells(fdt, pcie1, "reg",
                                2, BCM2712_PCIE1, 2, 0x9310);
    qemu_fdt_setprop_cells(fdt, pcie1, "interrupts",
                           0, BCM2712_PCIE1_CTRL_SPI, 4,
                           0, BCM2712_PCIE1_CTRL_SPI + 1, 4);
    qemu_fdt_setprop(fdt, pcie1, "interrupt-names", pcie_irq_names,
                     sizeof(pcie_irq_names));
    qemu_fdt_setprop_cells(fdt, pcie1, "interrupt-map-mask",
                           0, 0, 0, 7);
    qemu_fdt_setprop_cells(fdt, pcie1, "interrupt-map",
                           0, 0, 0, 1,
                           gic_phandle, 0, BCM2712_PCIE1_INTX_BASE, 4,
                           0, 0, 0, 2,
                           gic_phandle, 0, BCM2712_PCIE1_INTX_BASE + 1, 4,
                           0, 0, 0, 3,
                           gic_phandle, 0, BCM2712_PCIE1_INTX_BASE + 2, 4,
                           0, 0, 0, 4,
                           gic_phandle, 0, BCM2712_PCIE1_INTX_BASE + 3, 4);
    qemu_fdt_setprop_cells(fdt, pcie1, "ranges",
                           0x02000000, 0, 0,
                           0x1b, 0, 0, 0xfffffffc,
                           0x43000000, 4, 0,
                           0x18, 0, 3, 0);
    qemu_fdt_setprop_cells(fdt, pcie1, "dma-ranges",
                           0x03000000, 0x10, 0,
                           0, 0, 0x10, 0,
                           0x03000000, 0xff, 0xfffff000,
                           0x10, 0x00131000, 0, 0x1000);
    qemu_fdt_setprop_cell(fdt, pcie1, "msi-parent", mip1_phandle);

    qemu_fdt_add_subnode(fdt, "/timer");
    qemu_fdt_setprop_string(fdt, "/timer", "compatible", "arm,armv8-timer");
    qemu_fdt_setprop_cells(fdt, "/timer", "interrupts",
                           1, 13, 0xf08, 1, 14, 0xf08,
                           1, 11, 0xf08, 1, 10, 0xf08);

    qemu_fdt_add_subnode(fdt, "/uart-clock");
    qemu_fdt_setprop_string(fdt, "/uart-clock", "compatible", "fixed-clock");
    qemu_fdt_setprop_cell(fdt, "/uart-clock", "#clock-cells", 0);
    qemu_fdt_setprop_cell(fdt, "/uart-clock", "clock-frequency",
                           BCM2712_UART_CLOCK);
    qemu_fdt_setprop_cell(fdt, "/uart-clock", "phandle", uartclk_phandle);
    qemu_fdt_add_subnode(fdt, uart);
    qemu_fdt_setprop(fdt, uart, "compatible", uart_compat, sizeof(uart_compat));
    qemu_fdt_setprop_sized_cells(fdt, uart, "reg",
                                2, BCM2712_UART10, 2, 0x1000);
    qemu_fdt_setprop_cells(fdt, uart, "interrupts", 0, BCM2712_UART10_SPI, 4);
    qemu_fdt_setprop_cells(fdt, uart, "clocks", uartclk_phandle,
                           uartclk_phandle);
    qemu_fdt_setprop(fdt, uart, "clock-names", clock_names,
                     sizeof(clock_names));

    qemu_fdt_add_subnode(fdt, "/sd-clock");
    qemu_fdt_setprop_string(fdt, "/sd-clock", "compatible", "fixed-clock");
    qemu_fdt_setprop_cell(fdt, "/sd-clock", "#clock-cells", 0);
    qemu_fdt_setprop_cell(fdt, "/sd-clock", "clock-frequency",
                           BCM2712_SD_CLOCK);
    qemu_fdt_setprop_cell(fdt, "/sd-clock", "phandle", sdclk_phandle);
    qemu_fdt_add_subnode(fdt, sd);
    qemu_fdt_setprop(fdt, sd, "compatible", sd_compat, sizeof(sd_compat));
    qemu_fdt_setprop_sized_cells(fdt, sd, "reg",
                                2, BCM2712_SDIO1, 2, 0x260,
                                2, BCM2712_SDIO1_CFG, 2, 0x200);
    qemu_fdt_setprop(fdt, sd, "reg-names", sd_reg_names, sizeof(sd_reg_names));
    qemu_fdt_setprop_cells(fdt, sd, "interrupts", 0, BCM2712_SDIO1_SPI, 4);
    qemu_fdt_setprop_cell(fdt, sd, "clocks", sdclk_phandle);
    qemu_fdt_setprop_string(fdt, sd, "clock-names", "sw_sdio");
    qemu_fdt_setprop_cell(fdt, sd, "bus-width", 4);
    qemu_fdt_setprop_cell(fdt, sd, "max-frequency", 50000000);
    qemu_fdt_setprop(fdt, sd, "sd-highspeed", NULL, 0);
    /* The modeled slot is wired directly, without a pin multiplexer. */
    qemu_fdt_setprop_string(fdt, sd, "pinctrl-names", "default");
    qemu_fdt_setprop(fdt, sd, "pinctrl-0", NULL, 0);

    if (s->sdio_wifi) {
        const char *wifi = "/mmc@1001100000/wifi@1";

        qemu_fdt_setprop_string(fdt, "/aliases", "mmc1", wifi_sd);
        qemu_fdt_add_subnode(fdt, wifi_sd);
        qemu_fdt_setprop(fdt, wifi_sd, "compatible", sd_compat,
                         sizeof(sd_compat));
        qemu_fdt_setprop_sized_cells(fdt, wifi_sd, "reg",
                                    2, BCM2712_SDIO2, 2, 0x260,
                                    2, BCM2712_SDIO2_CFG, 2, 0x200);
        qemu_fdt_setprop(fdt, wifi_sd, "reg-names", sd_reg_names,
                         sizeof(sd_reg_names));
        qemu_fdt_setprop_cells(fdt, wifi_sd, "interrupts",
                               0, BCM2712_SDIO2_SPI, 4);
        qemu_fdt_setprop_cell(fdt, wifi_sd, "clocks", sdclk_phandle);
        qemu_fdt_setprop_string(fdt, wifi_sd, "clock-names", "sw_sdio");
        qemu_fdt_setprop_cell(fdt, wifi_sd, "bus-width", 4);
        qemu_fdt_setprop_cell(fdt, wifi_sd, "max-frequency", 50000000);
        qemu_fdt_setprop(fdt, wifi_sd, "sd-highspeed", NULL, 0);
        qemu_fdt_setprop(fdt, wifi_sd, "non-removable", NULL, 0);
        qemu_fdt_setprop(fdt, wifi_sd, "cap-sdio-irq", NULL, 0);
        qemu_fdt_setprop_string(fdt, wifi_sd, "pinctrl-names", "default");
        qemu_fdt_setprop(fdt, wifi_sd, "pinctrl-0", NULL, 0);
        qemu_fdt_setprop_cell(fdt, wifi_sd, "#address-cells", 1);
        qemu_fdt_setprop_cell(fdt, wifi_sd, "#size-cells", 0);
        qemu_fdt_add_subnode(fdt, wifi);
        qemu_fdt_setprop_string(fdt, wifi, "compatible", "brcm,bcm4329-fmac");
        qemu_fdt_setprop_cell(fdt, wifi, "reg", 1);
    }
    return fdt;
}

/*
 * What the Pi 5 firmware (start4.elf equivalent in the EEPROM bootloader)
 * does to every device tree it boots, recorded on a Raspberry Pi 500+
 * (board revision 0x00e04190, firmware 0x6a15b5c5) on 2026-12-12 from
 * /proc/device-tree and /proc/cmdline under the vendor kernel:
 *
 *  - the first GiB of RAM ends at 0x3fc00000; the 4 MiB above it belong to
 *    the VideoCore (firmware log at 0x3ff23000, bootloader nvram) and are
 *    not given to Linux, so CMA and early allocations land lower;
 *  - its own arguments go in front of the cmdline.txt contents;
 *  - /chosen gains rpi-boardrev-ext and rpi-country-code.
 *
 * Disable with -machine firmware-fixups=off to get QEMU's flat layout.
 */
#define RASPI5_VC_HOLE_BASE     0x3fc00000ULL
#define RASPI5_VC_HOLE_END      0x40000000ULL
#define RASPI5_FW_CMDLINE \
    "reboot=w coherent_pool=1M 8250.nr_uarts=1 pci=pcie_bus_safe " \
    "cgroup_disable=memory numa_policy=interleave " \
    "nvme.max_host_mem_size_mb=32  numa=fake=8 system_heap.max_order=0 " \
    "iommu_dma_numa_policy=interleave " \
    "smsc95xx.macaddr=88:A2:9E:C6:3E:C9 " \
    "vc_mem.mem_base=0x3fc00000 vc_mem.mem_size=0x40000000 "

static void raspi5_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    Raspi5MachineState *s = container_of(info, Raspi5MachineState, bootinfo);
    uint64_t ram = info->ram_size;
    uint64_t low = MIN(ram, 4 * GiB);
    g_autofree char *args = NULL;
    const char *old;
    uint64_t reg[6];
    int n = 0;

    if (!s->firmware_fixups) {
        return;
    }

    /*
     * The Pi 5 firmware (2026-05-26, 0x6a15b5c5) never enters the kernel
     * when the root compatible lacks "brcm,bcm2712": on a Pi 500+ neither
     * Linux nor a bare PSCI or watchdog reset image runs with the upstream
     * 7.4 bcm2712-d-rpi-5-b.dtb ("brcm,bcm2712-d0" only), while the same
     * DTB with "brcm,bcm2712" boots.  Do the same: the CPUs never start.
     */
    if (fdt_node_check_compatible(fdt, 0, "brcm,bcm2712") != 0) {
        error_report("raspi5 firmware: root compatible lacks \"brcm,bcm2712\"; "
                     "the Pi 5 firmware does not start the kernel with this "
                     "device tree (use -machine firmware-fixups=off to boot "
                     "it anyway)");
        s->firmware_refuses = true;
        return;
    }

    reg[n++] = 0;
    reg[n++] = RASPI5_VC_HOLE_BASE;
    if (low > RASPI5_VC_HOLE_END) {
        reg[n++] = RASPI5_VC_HOLE_END;
        reg[n++] = low - RASPI5_VC_HOLE_END;
    }
    if (ram > 4 * GiB) {
        reg[n++] = 4 * GiB;
        reg[n++] = ram - 4 * GiB;
    }
    if (fdt_path_offset(fdt, "/memory@0") >= 0) {
        uint64_t be[6];

        for (int i = 0; i < n; i++) {
            /* #address-cells = #size-cells = 2 on BCM2712 */
            be[i] = cpu_to_be64(reg[i]);
        }
        qemu_fdt_setprop(fdt, "/memory@0", "reg", be, n * sizeof(be[0]));
    }

    old = qemu_fdt_getprop(fdt, "/chosen", "bootargs", NULL, NULL);
    args = g_strconcat(RASPI5_FW_CMDLINE, old ? old : "", NULL);
    qemu_fdt_setprop_string(fdt, "/chosen", "bootargs", args);
    qemu_fdt_setprop_cell(fdt, "/chosen", "rpi-boardrev-ext", 0x20000000);
    qemu_fdt_setprop_cell(fdt, "/chosen", "rpi-country-code", 5);
    /* The firmware hands Linux a KASLR seed ("KASLR enabled" on the board). */
    {
        uint64_t seed;

        qemu_guest_getrandom_nofail(&seed, sizeof(seed));
        qemu_fdt_setprop_u64(fdt, "/chosen", "kaslr-seed", seed);
    }
}

/* After the CPUs' own reset: keep every core off if the firmware refused. */
static void raspi5_firmware_hold(void *opaque)
{
    Raspi5MachineState *s = opaque;

    if (!s->firmware_refuses) {
        return;
    }
    for (int i = 0; i < BCM2712_NCPUS; i++) {
        CPUState *cs = CPU(&s->soc.cpu[i]);

        cs->halted = 1;
        cs->exception_index = EXCP_HLT;
        ARM_CPU(cs)->power_state = PSCI_OFF;
        ARM_CPU(cs)->env.halt_reason = HALT_PSCI;
    }
}

static bool raspi5_get_firmware_fixups(Object *obj, Error **errp)
{
    return RASPI5_BASE_MACHINE(obj)->firmware_fixups;
}

static void raspi5_set_firmware_fixups(Object *obj, bool value, Error **errp)
{
    RASPI5_BASE_MACHINE(obj)->firmware_fixups = value;
}

static bool raspi5_get_sdio_wifi(Object *obj, Error **errp)
{
    return RASPI5_BASE_MACHINE(obj)->sdio_wifi;
}

static void raspi5_set_sdio_wifi(Object *obj, bool value, Error **errp)
{
    RASPI5_BASE_MACHINE(obj)->sdio_wifi = value;
}

static void raspi5_init(MachineState *machine)
{
    Raspi5MachineState *s = RASPI5_BASE_MACHINE(machine);
    Raspi5MachineClass *rmc = RASPI5_BASE_MACHINE_GET_CLASS(machine);
    uint64_t ram = machine->ram_size;
    DriveInfo *di;

    if (rmc->fixed_ram_size && ram != rmc->fixed_ram_size) {
        error_report("%s requires %" PRIu64 " GiB RAM",
                     MACHINE_GET_CLASS(machine)->name,
                     rmc->fixed_ram_size / GiB);
        exit(1);
    }
    if (ram < GiB || ram > 16 * GiB || (ram & (ram - 1))) {
        error_report("%s requires 1, 2, 4, 8 or 16 GiB RAM",
                     MACHINE_GET_CLASS(machine)->name);
        exit(1);
    }
    if (machine->firmware) {
        error_report("Pi 5 firmware boot is not implemented; use -kernel");
        exit(1);
    }

    memory_region_add_subregion(get_system_memory(), 0, machine->ram);
    object_initialize_child(OBJECT(machine), "soc", &s->soc, TYPE_BCM2712);
    qdev_prop_set_bit(DEVICE(&s->soc), "sdio-wifi", s->sdio_wifi);
    sysbus_realize(SYS_BUS_DEVICE(&s->soc), &error_fatal);

    if (s->sdio_wifi) {
        DeviceState *wifi = qdev_new(TYPE_CYW43455_SDIO);

        qdev_prop_set_uint32(wifi, "hardware-profile",
                             CYW43455_SDIO_PROFILE_PI5);
        qemu_configure_nic_device(wifi, false, NULL);
        qdev_realize_and_unref(wifi, s->soc.sdio2.bus, &error_fatal);
    }

    /* Leave an empty slot unless a legacy SD backend is supplied. */
    di = drive_get(IF_SD, 0, 0);
    if (di) {
        DeviceState *card = qdev_new(TYPE_SD_CARD);

        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di),
                                &error_fatal);
        qdev_realize_and_unref(card, s->soc.sdio1.bus, &error_fatal);
    }

    s->bootinfo.ram_size = ram;
    s->bootinfo.board_id = -1;
    s->bootinfo.loader_start = 0;
    s->bootinfo.get_dtb = raspi5_get_dtb;
    s->bootinfo.modify_dtb = raspi5_modify_dtb;
    s->bootinfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    arm_load_kernel(&s->soc.cpu[0], machine, &s->bootinfo);
    qemu_register_reset(raspi5_firmware_hold, s);
}

static void raspi5_instance_init(Object *obj)
{
    RASPI5_BASE_MACHINE(obj)->firmware_fixups = true;
}

static void raspi5_base_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-a76"), NULL
    };

    mc->init = raspi5_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a76");
    mc->valid_cpu_types = valid_cpu_types;
    mc->min_cpus = mc->max_cpus = mc->default_cpus = BCM2712_NCPUS;
    mc->default_ram_id = "bcm2712.ram";
    mc->pci_allow_0_address = true;
    mc->no_parallel = true;
    mc->no_floppy = true;
    mc->no_cdrom = true;
    mc->block_default_type = IF_SD;

    object_class_property_add_bool(oc, "sdio-wifi",
                                   raspi5_get_sdio_wifi,
                                   raspi5_set_sdio_wifi);
    object_class_property_set_description(
        oc, "sdio-wifi",
        "attach the experimental CYW43455-compatible endpoint to SDIO2");
    object_class_property_add_bool(oc, "firmware-fixups",
                                   raspi5_get_firmware_fixups,
                                   raspi5_set_firmware_fixups);
    object_class_property_set_description(
        oc, "firmware-fixups",
        "apply the Pi 5 firmware's device-tree changes: VideoCore memory "
        "hole, cmdline prefix, /chosen properties (default on)");
}

static void raspi5b_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Raspi5MachineClass *rmc = RASPI5_BASE_MACHINE_CLASS(oc);

    mc->desc = "Raspberry Pi 5B (experimental core platform)";
    mc->alias = "raspi5";
    mc->default_ram_size = 2 * GiB;
    rmc->compatible = "raspberrypi,5-model-b\0brcm,bcm2712";
    rmc->compatible_size = sizeof("raspberrypi,5-model-b\0brcm,bcm2712");
    rmc->model = "Raspberry Pi 5 Model B (QEMU experimental)";
}

static void raspi500_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Raspi5MachineClass *rmc = RASPI5_BASE_MACHINE_CLASS(oc);

    mc->desc = "Raspberry Pi 500 (experimental core platform)";
    mc->default_ram_size = 8 * GiB;
    rmc->compatible = "raspberrypi,500\0brcm,bcm2712";
    rmc->compatible_size = sizeof("raspberrypi,500\0brcm,bcm2712");
    rmc->model = "Raspberry Pi 500 (QEMU experimental)";
    rmc->fixed_ram_size = 8 * GiB;
}

static void raspi500p_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Raspi5MachineClass *rmc = RASPI5_BASE_MACHINE_CLASS(oc);

    mc->desc = "Raspberry Pi 500+ (experimental core platform)";
    mc->default_ram_size = 16 * GiB;
    rmc->compatible = "raspberrypi,500\0brcm,bcm2712";
    rmc->compatible_size = sizeof("raspberrypi,500\0brcm,bcm2712");
    rmc->model = "Raspberry Pi 500+ (QEMU experimental)";
    rmc->fixed_ram_size = 16 * GiB;
}

static const TypeInfo raspi5_types[] = {
    {
        .name = TYPE_RASPI5_BASE_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(Raspi5MachineState),
        .class_size = sizeof(Raspi5MachineClass),
        .class_init = raspi5_base_class_init,
        .instance_init = raspi5_instance_init,
    }, {
        .name = MACHINE_TYPE_NAME("raspi5b"),
        .parent = TYPE_RASPI5_BASE_MACHINE,
        .class_init = raspi5b_class_init,
        .interfaces = aarch64_machine_interfaces,
    }, {
        .name = MACHINE_TYPE_NAME("raspi500p"),
        .parent = TYPE_RASPI5_BASE_MACHINE,
        .class_init = raspi500p_class_init,
        .interfaces = aarch64_machine_interfaces,
    }, {
        .name = MACHINE_TYPE_NAME("raspi500"),
        .parent = TYPE_RASPI5_BASE_MACHINE,
        .class_init = raspi500_class_init,
        .interfaces = aarch64_machine_interfaces,
    },
};

DEFINE_TYPES(raspi5_types)
