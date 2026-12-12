/*
 * BCM2712 VideoCore mailbox and firmware property channel.
 *
 * The ARM side is the BCM2835 mailbox register block Linux drives with
 * drivers/mailbox/bcm2835-mailbox.c.  Only channel 8 (property tags) is
 * served.  Tag answers were recorded with vcmailbox on a Raspberry Pi 500+
 * (board revision 0x00e04190, firmware 6a15b5c5) on 2026-12-12; they are
 * the values the vendor firmware hands to Linux, not guesses.
 *
 * Power domains, clock states and clock rates are kept as state so that a
 * set followed by a get reads back what Linux wrote, as on hardware.  No
 * hardware is actually gated: a device behind a domain Linux leaves off
 * still answers.  Every request is traced (bcm2712_fw_tag) so a boot log
 * shows which domains and clocks the kernel asked for, in order.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/bcm2712_firmware.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "exec/cpu-common.h"
#include "qemu/timer.h"
#include "trace.h"

/* Register offsets, drivers/mailbox/bcm2835-mailbox.c */
#define MAIL0_RD        0x00
#define MAIL0_POL       0x10
#define MAIL0_STA       0x18
#define MAIL0_CNF       0x1c
#define MAIL1_WRT       0x20
#define MAIL1_STA       0x38
#define ARM_MS_FULL     (1u << 31)
#define ARM_MS_EMPTY    (1u << 30)
#define ARM_MC_IHAVEDATAIRQEN 1u

#define CHAN_PROPERTY   8
#define STATUS_REQUEST  0x00000000
#define STATUS_SUCCESS  0x80000000
#define STATUS_ERROR    0x80000001
#define TAG_RESPONSE    0x80000000

/* Tags, include/soc/bcm2835/raspberrypi-firmware.h */
#define T_GET_FIRMWARE_REVISION 0x00000001
#define T_GET_FIRMWARE_VARIANT  0x00000002
#define T_GET_FIRMWARE_HASH     0x00000003
#define T_GET_BOARD_MODEL       0x00010001
#define T_GET_BOARD_REVISION    0x00010002
#define T_GET_BOARD_MAC_ADDRESS 0x00010003
#define T_GET_BOARD_SERIAL      0x00010004
#define T_GET_ARM_MEMORY        0x00010005
#define T_GET_VC_MEMORY         0x00010006
#define T_GET_CLOCKS            0x00010007
#define T_GET_POWER_STATE       0x00020001
#define T_GET_TIMING            0x00020002
#define T_SET_POWER_STATE       0x00028001
#define T_GET_CLOCK_STATE       0x00030001
#define T_GET_CLOCK_RATE        0x00030002
#define T_GET_VOLTAGE           0x00030003
#define T_GET_MAX_CLOCK_RATE    0x00030004
#define T_GET_MAX_VOLTAGE       0x00030005
#define T_GET_TEMPERATURE       0x00030006
#define T_GET_MIN_CLOCK_RATE    0x00030007
#define T_GET_MIN_VOLTAGE       0x00030008
#define T_GET_MAX_TEMPERATURE   0x0003000a
#define T_GET_STC               0x0003000b
#define T_GET_DOMAIN_STATE      0x00030030
#define T_GET_THROTTLED         0x00030046
#define T_GET_CLOCK_MEASURED    0x00030047
#define T_NOTIFY_REBOOT         0x00030048
#define T_NOTIFY_XHCI_RESET     0x00030058
#define T_SET_CLOCK_STATE       0x00038001
#define T_SET_CLOCK_RATE        0x00038002
#define T_SET_DOMAIN_STATE      0x00038030
#define T_GET_RTC_REG           0x00030087
#define T_SET_RTC_REG           0x00038087

/* rpi-rtc registers (RTC_TIME .. RTC_BBAT_VOLTS) */
#define RTC_TIME                0
#define RTC_NREGS               8

/* Recorded on the Pi 500+, clock ids 1..16: state, rate, max, min. */
static const uint32_t pi500p_clocks[BCM2712_FW_NCLOCKS][4] = {
    [1]  = { 1, 0x0bebc200, 0x0bebc200, 0x0bebc200 }, /* EMMC 200 MHz */
    [2]  = { 0, 0x00000000, 0x3b9aca00, 0x00000000 }, /* UART */
    [3]  = { 0, 0x8f0d1800, 0x8f0d1800, 0x59682f00 }, /* ARM 2.4 GHz */
    [4]  = { 0, 0x1dcd6500, 0x363d7f80, 0x1dcd6500 }, /* CORE */
    [5]  = { 0, 0x1dcd6500, 0x448b9b80, 0x1dcd6500 }, /* V3D */
    [6]  = { 0, 0x00000000, 0x1dcd6500, 0x1dcd6500 }, /* H264 */
    [7]  = { 0, 0x1dcd6500, 0x363d7f80, 0x1dcd6500 }, /* ISP */
    [8]  = { 0, 0x00000000, 0x17d78400, 0x17d78400 }, /* SDRAM */
    [9]  = { 1, 0x00000000, 0x8f0d1800, 0x00000000 }, /* PIXEL */
    [10] = { 0, 0x00000000, 0x1dcd6500, 0x00000000 }, /* PWM */
    [11] = { 0, 0x1dcd6500, 0x363d7f80, 0x1dcd6500 }, /* HEVC */
    [12] = { 0, 0x00000000, 0x1dcd6500, 0x00000000 }, /* EMMC2 */
    [13] = { 1, 0x07270e00, 0x269fb200, 0x269fb200 }, /* M2MC */
    [14] = { 1, 0x134fd900, 0x134fd900, 0x134fd900 }, /* PIXEL_BVB */
    [15] = { 1, 0x00000000, 0x066ff300, 0x00000000 }, /* VEC */
    [16] = { 1, 0x269fb200, 0x269fb200, 0x269fb200 }, /* DISP */
};

#define CLOCK_MISSING   2   /* state bit 1: no such clock */

static void bcm2712_fw_update_irq(BCM2712FirmwareState *s)
{
    qemu_set_irq(s->irq, (s->config & ARM_MC_IHAVEDATAIRQEN) && s->count);
}

static void bcm2712_fw_push(BCM2712FirmwareState *s, uint32_t msg)
{
    if (s->count == BCM2712_FW_FIFO) {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm2712-fw: reply FIFO overflow\n");
        return;
    }
    s->fifo[(s->head + s->count) % BCM2712_FW_FIFO] = msg;
    s->count++;
    bcm2712_fw_update_irq(s);
}

static uint32_t rd(hwaddr a)
{
    return ldl_le_phys(&address_space_memory, a);
}

static void wr(hwaddr a, uint32_t v)
{
    stl_le_phys(&address_space_memory, a, v);
}

/*
 * Handle one tag.  @v points at the value buffer; returns the response
 * length, or -1 for a tag this model does not know.
 */
static int bcm2712_fw_tag(BCM2712FirmwareState *s, uint32_t tag, hwaddr v,
                          uint32_t bufsize)
{
    uint32_t id, val;

    switch (tag) {
    case T_GET_FIRMWARE_REVISION:
        wr(v, s->fw_revision);
        return 4;
    case T_GET_FIRMWARE_VARIANT:
        wr(v, 4);           /* start_cd, as on the recorded board */
        return 4;
    case T_GET_FIRMWARE_HASH:
        /* "Firmware hash is 086b83e3000...", recorded */
        wr(v, 0x086b83e3);
        for (int i = 4; i < 20; i += 4) {
            wr(v + i, 0);
        }
        return 20;
    case T_GET_RTC_REG:
    case T_SET_RTC_REG:
        /*
         * The Pi 500+ RTC has no battery fitted: it counts from 1970 at
         * power-on ("setting system clock to 1970-01-01T00:00:40" on the
         * board).  Model RTC_TIME as seconds of guest time; keep the
         * other registers (alarm, charger) as written.
         */
        id = rd(v);
        if (id >= RTC_NREGS) {
            return -1;
        }
        if (tag == T_SET_RTC_REG) {
            val = rd(v + 4);
            if (id == RTC_TIME) {
                s->rtc_offset = (int64_t)val -
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND;
            } else {
                s->rtc[id] = val;
            }
        }
        if (id == RTC_TIME) {
            val = s->rtc_offset +
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND;
        } else {
            val = s->rtc[id];
        }
        wr(v + 4, val);
        return 8;
    case T_GET_BOARD_MODEL:
        wr(v, 0);
        return 4;
    case T_GET_BOARD_REVISION:
        wr(v, s->board_rev);
        return 4;
    case T_GET_BOARD_MAC_ADDRESS:
        wr(v, 0xc69ea288);  /* 88:a2:9e:c6:3e:c9, as recorded */
        wr(v + 4, (rd(v + 4) & 0xffff0000) | 0xc93e);
        return 6;
    case T_GET_BOARD_SERIAL:
        wr(v, 0x4f817ab4);
        wr(v + 4, 0x93cafefb);
        return 8;
    case T_GET_ARM_MEMORY:
        wr(v, 0);
        wr(v + 4, 0x3fc00000);
        return 8;
    case T_GET_VC_MEMORY:
        wr(v, 0xfdb00000);
        wr(v + 4, 0x02100000);
        return 8;
    case T_GET_CLOCKS: {
        unsigned n = 0;

        for (id = 1; id < BCM2712_FW_NCLOCKS && (n + 1) * 8 <= bufsize; id++) {
            wr(v + n * 8, 0);       /* parent */
            wr(v + n * 8 + 4, id);
            n++;
        }
        return n * 8;
    }
    case T_GET_CLOCK_STATE:
    case T_SET_CLOCK_STATE:
    case T_GET_CLOCK_RATE:
    case T_SET_CLOCK_RATE:
    case T_GET_MAX_CLOCK_RATE:
    case T_GET_MIN_CLOCK_RATE:
    case T_GET_CLOCK_MEASURED:
        id = rd(v);
        val = rd(v + 4);
        trace_bcm2712_fw_clock(tag, id, val);
        if (id == 0 || id >= BCM2712_FW_NCLOCKS) {
            wr(v + 4, tag == T_GET_CLOCK_STATE || tag == T_SET_CLOCK_STATE ?
                      CLOCK_MISSING : 0);
            return 8;
        }
        switch (tag) {
        case T_SET_CLOCK_STATE:
            s->clk_state[id] = val & 1;
            /* fall through */
        case T_GET_CLOCK_STATE:
            wr(v + 4, s->clk_state[id]);
            break;
        case T_SET_CLOCK_RATE:
            val = MIN(MAX(val, pi500p_clocks[id][3]), pi500p_clocks[id][2]);
            s->clk_rate[id] = val;
            /* fall through */
        case T_GET_CLOCK_RATE:
        case T_GET_CLOCK_MEASURED:
            wr(v + 4, s->clk_rate[id]);
            break;
        case T_GET_MAX_CLOCK_RATE:
            wr(v + 4, pi500p_clocks[id][2]);
            break;
        case T_GET_MIN_CLOCK_RATE:
            wr(v + 4, pi500p_clocks[id][3]);
            break;
        }
        return 8;
    case T_GET_VOLTAGE:
    case T_GET_MAX_VOLTAGE:
    case T_GET_MIN_VOLTAGE:
        wr(v + 4, 0x000d52f0);  /* 0.873 V core, as recorded */
        return 8;
    case T_GET_TEMPERATURE:
        wr(v + 4, 0x0000dee8);  /* 57 C */
        return 8;
    case T_GET_MAX_TEMPERATURE:
        wr(v + 4, 0x00014c08);  /* 85 C */
        return 8;
    case T_GET_THROTTLED:
        wr(v, 0);
        return 4;
    case T_GET_STC:
        wr(v, 0);
        wr(v + 4, 0);
        return 8;
    case T_GET_DOMAIN_STATE:
    case T_SET_DOMAIN_STATE:
        id = rd(v);
        val = rd(v + 4);
        trace_bcm2712_fw_domain(tag == T_SET_DOMAIN_STATE, id, val);
        if (id < BCM2712_FW_NDOMAINS) {
            if (tag == T_SET_DOMAIN_STATE) {
                s->domain[id] = val & 1;
                if (id == 6) {      /* RPI_POWER_DOMAIN_USB */
                    qemu_set_irq(s->usb_power, s->domain[id]);
                }
            }
            wr(v + 4, s->domain[id]);
        }
        return 8;
    case T_GET_POWER_STATE:
    case T_SET_POWER_STATE:
        /* Legacy interface: bit 0 on, bit 1 no such device. */
        id = rd(v);
        val = rd(v + 4);
        trace_bcm2712_fw_power(tag == T_SET_POWER_STATE, id, val);
        if (id < BCM2712_FW_NPOWER) {
            if (tag == T_SET_POWER_STATE) {
                s->power[id] = val & 1;
                if (id == 3) {      /* RPI_OLD_POWER_DOMAIN_USB */
                    qemu_set_irq(s->usb_power, s->power[id]);
                }
            }
            wr(v + 4, s->power[id]);
        } else {
            wr(v + 4, 2);
        }
        return 8;
    case T_NOTIFY_REBOOT:
    case T_NOTIFY_XHCI_RESET:
        return 0;
    default:
        return -1;
    }
}

static void bcm2712_fw_property(BCM2712FirmwareState *s, hwaddr buf)
{
    uint32_t size = rd(buf);
    hwaddr p = buf + 8, end = buf + size;
    uint32_t status = STATUS_SUCCESS;

    if (size < 12 || size >= 1024 * 1024) {
        wr(buf + 4, STATUS_ERROR);
        return;
    }
    while (p + 4 <= end) {
        uint32_t tag = rd(p), bufsize, len;
        int resp;

        if (tag == 0) {
            break;
        }
        bufsize = rd(p + 4);
        if (p + 12 + bufsize > end) {
            status = STATUS_ERROR;
            break;
        }
        /*
         * The firmware never writes past a tag's value buffer; it reports
         * the full length and the caller sees it is truncated.  Handlers
         * here write their whole answer, so restore what lies beyond.
         */
        {
            uint8_t after[256];
            hwaddr tail = p + 12 + bufsize;
            hwaddr n = MIN(sizeof(after), end - tail);

            address_space_read(&address_space_memory, tail, MEMTXATTRS_UNSPECIFIED, after, n);
            resp = bcm2712_fw_tag(s, tag, p + 12, bufsize);
            if (resp > (int)bufsize) {
                address_space_write(&address_space_memory, tail, MEMTXATTRS_UNSPECIFIED, after, n);
            }
        }
        trace_bcm2712_fw_tag(tag, bufsize, resp);
        if (resp < 0) {
            qemu_log_mask(LOG_UNIMP, "bcm2712-fw: unknown tag 0x%08x\n", tag);
            status = STATUS_ERROR;
        } else {
            len = resp;
            wr(p + 8, TAG_RESPONSE | len);
        }
        p += 12 + ROUND_UP(bufsize, 4);
    }
    wr(buf + 4, status);
}

static uint64_t bcm2712_fw_read(void *opaque, hwaddr addr, unsigned size)
{
    BCM2712FirmwareState *s = opaque;
    uint32_t v;

    switch (addr) {
    case MAIL0_RD:
        if (!s->count) {
            return 0;
        }
        v = s->fifo[s->head];
        s->head = (s->head + 1) % BCM2712_FW_FIFO;
        s->count--;
        bcm2712_fw_update_irq(s);
        return v;
    case MAIL0_POL:
        return s->count ? s->fifo[s->head] : 0;
    case MAIL0_STA:
        return (s->count ? 0 : ARM_MS_EMPTY) |
               (s->count == BCM2712_FW_FIFO ? ARM_MS_FULL : 0) | s->count;
    case MAIL0_CNF:
        return s->config;
    case MAIL1_STA:
        return ARM_MS_EMPTY;    /* the VideoCore drains requests at once */
    default:
        qemu_log_mask(LOG_UNIMP, "bcm2712-fw: read 0x%" HWADDR_PRIx "\n",
                      addr);
        return 0;
    }
}

static void bcm2712_fw_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size)
{
    BCM2712FirmwareState *s = opaque;

    switch (addr) {
    case MAIL0_CNF:
        s->config = value;
        bcm2712_fw_update_irq(s);
        return;
    case MAIL1_WRT:
        if ((value & 0xf) == CHAN_PROPERTY) {
            bcm2712_fw_property(s, value & ~0xfULL);
        } else {
            qemu_log_mask(LOG_UNIMP, "bcm2712-fw: channel %u\n",
                          (unsigned)(value & 0xf));
        }
        bcm2712_fw_push(s, value);
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "bcm2712-fw: write 0x%" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", addr, value);
    }
}

static const MemoryRegionOps bcm2712_fw_ops = {
    .read = bcm2712_fw_read,
    .write = bcm2712_fw_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_fw_reset(DeviceState *dev)
{
    BCM2712FirmwareState *s = BCM2712_FIRMWARE(dev);

    s->head = s->count = s->config = 0;
    memset(s->rtc, 0, sizeof(s->rtc));
    s->rtc_offset = 0;
    for (unsigned i = 0; i < BCM2712_FW_NCLOCKS; i++) {
        s->clk_state[i] = pi500p_clocks[i][0] & 1;
        s->clk_rate[i] = pi500p_clocks[i][1];
    }
    /* As recorded under the vendor kernel: only domain 23 is on. */
    memset(s->domain, 0, sizeof(s->domain));
    s->domain[23] = 1;
    memset(s->power, 0, sizeof(s->power));
}

static void bcm2712_fw_realize(DeviceState *dev, Error **errp)
{
    BCM2712FirmwareState *s = BCM2712_FIRMWARE(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &bcm2712_fw_ops, s,
                          TYPE_BCM2712_FIRMWARE, 0x40);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
    qdev_init_gpio_out_named(dev, &s->usb_power, "usb-power", 1);
}

static const VMStateDescription vmstate_bcm2712_fw = {
    .name = TYPE_BCM2712_FIRMWARE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(fifo, BCM2712FirmwareState, BCM2712_FW_FIFO),
        VMSTATE_UINT32(head, BCM2712FirmwareState),
        VMSTATE_UINT32(count, BCM2712FirmwareState),
        VMSTATE_UINT32(config, BCM2712FirmwareState),
        VMSTATE_UINT32_ARRAY(clk_state, BCM2712FirmwareState,
                             BCM2712_FW_NCLOCKS),
        VMSTATE_UINT32_ARRAY(clk_rate, BCM2712FirmwareState,
                             BCM2712_FW_NCLOCKS),
        VMSTATE_UINT32_ARRAY(domain, BCM2712FirmwareState,
                             BCM2712_FW_NDOMAINS),
        VMSTATE_UINT32_ARRAY(power, BCM2712FirmwareState, BCM2712_FW_NPOWER),
        VMSTATE_END_OF_LIST()
    },
};

static const Property bcm2712_fw_properties[] = {
    DEFINE_PROP_UINT32("board-rev", BCM2712FirmwareState, board_rev,
                       0x00e04190),
    DEFINE_PROP_UINT32("fw-revision", BCM2712FirmwareState, fw_revision,
                       0x6a15b5c5),
};

static void bcm2712_fw_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_fw_realize;
    dc->vmsd = &vmstate_bcm2712_fw;
    device_class_set_legacy_reset(dc, bcm2712_fw_reset);
    device_class_set_props(dc, bcm2712_fw_properties);
}

static const TypeInfo bcm2712_fw_type = {
    .name = TYPE_BCM2712_FIRMWARE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712FirmwareState),
    .class_init = bcm2712_fw_class_init,
};

static void bcm2712_fw_register_types(void)
{
    type_register_static(&bcm2712_fw_type);
}

type_init(bcm2712_fw_register_types)
