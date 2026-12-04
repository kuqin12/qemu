/*
 * QEMU 16550A UART emulation
 *
 * Copyright (c) 2003-2004 Fabrice Bellard
 * Copyright (c) 2008 Citrix Systems, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "hw/char/serial-mm.h"
#include "exec/cpu-common.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"

static uint64_t serial_mm_read(void *opaque, hwaddr addr, unsigned size)
{
    SerialMM *s = SERIAL_MM(opaque);
    return serial_io_ops.read(&s->serial, addr >> s->regshift, 1);
}

static void serial_mm_write(void *opaque, hwaddr addr,
                            uint64_t value, unsigned size)
{
    SerialMM *s = SERIAL_MM(opaque);
    value &= 255;
    serial_io_ops.write(&s->serial, addr >> s->regshift, value, 1);
}

static const MemoryRegionOps serial_mm_ops[] = {
    [DEVICE_NATIVE_ENDIAN] = {
        .read = serial_mm_read,
        .write = serial_mm_write,
        .endianness = DEVICE_NATIVE_ENDIAN,
        .valid.max_access_size = 8,
        .impl.max_access_size = 8,
    },
    [DEVICE_LITTLE_ENDIAN] = {
        .read = serial_mm_read,
        .write = serial_mm_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.max_access_size = 8,
        .impl.max_access_size = 8,
    },
    [DEVICE_BIG_ENDIAN] = {
        .read = serial_mm_read,
        .write = serial_mm_write,
        .endianness = DEVICE_BIG_ENDIAN,
        .valid.max_access_size = 8,
        .impl.max_access_size = 8,
    },
};

/*
 * Synopsys DW_apb_uart, as integrated by Intel's LPSS ("Serial IO")
 * controllers. The block is 16550 compatible for the first eight registers and
 * adds a few vendor registers higher up in a 4KB window. Firmware identifies
 * the UART by reading the component type register and locates it through a
 * memory mapped shadow of the PCI configuration header, which the LPSS exposes
 * as a second 4KB window.
 *
 * The vendor registers follow 'regshift' like the 16550 ones do. Real Intel
 * silicon uses a four byte stride, which puts the component type register at
 * 0xfc and lets firmware select 32 bit accesses, but firmware that expects a
 * byte stride works equally well with regshift left at 0.
 *
 * Public references for the vendor registers modelled here:
 *   - Linux drivers/tty/serial/8250/8250_dwlib.h: USR as register index 0x1f,
 *     UCV at 0xf8, USR bit 0 BUSY.
 *   - FreeBSD sys/dev/ic/ns16550.h: DW_REG_USR 31, USR_BUSY,
 *     USR_TXFIFO_NOTFULL.
 *   - Sophgo SG2042 TRM, UART chapter: USR at 0x7c with BUSY/TFNF/TFE/RFNE/RFF,
 *     UCV at 0xf8 and its ASCII version encoding, CTR at 0xfc reading
 *     0x44570110.
 *   - Linux include/uapi/linux/serial_reg.h: UART_MCR_AFE 0x20.
 *
 * The config shadow follows edk2-platforms
 * Silicon/Intel/AlderlakeSiliconPkg/Include/SerialIoDevices.h, which documents
 * that for a hidden or COM mode Serial IO UART "Both BARs are enabled, BAR1
 * becomes devices Pci Config Space", combined with the standard PCI type 0
 * header layout that puts BAR0 at offset 0x10.
 */
#define LPSS_WINDOW_SIZE    0x1000  /* register and config window size */
#define LPSS_CFG_OFFSET     0x1000  /* config shadow sits above the registers */

/* DW_apb_uart vendor registers, as register indices rather than offsets */
#define DW_UART_USR_REG     0x1f    /* UART status register */
#define DW_UART_UCV_REG     0x3e    /* component version */
#define DW_UART_CTR_REG     0x3f    /* component type */

#define DW_UART_UCV_4_01A   0x3430312a  /* ASCII "4.01a" */
#define DW_UART_CTR_ID      0x44570110  /* "DW" followed by the revision */

/* UART status register bits */
#define DW_UART_USR_BUSY    0x01    /* UART is busy transmitting */
#define DW_UART_USR_TFNF    0x02    /* transmit FIFO not full */
#define DW_UART_USR_TFE     0x04    /* transmit FIFO empty */
#define DW_UART_USR_RFNE    0x08    /* receive FIFO not empty */
#define DW_UART_USR_RFF     0x10    /* receive FIFO full */

/* Auto flow control enable, which the 16550 core masks out of the MCR */
#define DW_UART_MCR_AFCE    0x20

/* 16550 core state needed to synthesise the status register */
#define UART_REG_MCR        4
#define UART_LSR_DR         0x01    /* receiver data ready */
#define UART_LSR_THRE       0x20    /* transmit hold register empty */
#define UART_LSR_TEMT       0x40    /* transmitter empty */
#define UART_FCR_FE         0x01    /* FIFO enable */

/* Layout of the LPSS config shadow, matching a type 0 PCI header */
#define LPSS_CFG_VENDOR_DEVICE  0x00
#define LPSS_CFG_COMMAND        0x04
#define LPSS_CFG_CLASS_REV      0x08
#define LPSS_CFG_BAR0_LO        0x10
#define LPSS_CFG_BAR0_HI        0x14
#define LPSS_CFG_BAR1_LO        0x18
#define LPSS_CFG_BAR1_HI        0x1c

#define LPSS_VENDOR_ID          0x8086
#define LPSS_DEVICE_ID          0xa826      /* Lunar Lake Serial IO UART1 */
#define LPSS_CLASS_REV          0x07000201  /* simple comms, 16550, rev 1 */
#define LPSS_CMD_MEM_BME        0x0006      /* memory space + bus master */
#define LPSS_BAR_MEM_TYPE_64    0x4

static uint8_t serial_lpss_usr(SerialMM *smm)
{
    SerialState *s = &smm->serial;
    bool fifo_enabled = s->fcr & UART_FCR_FE;
    uint8_t usr = 0;

    if (fifo_enabled ? !fifo8_is_full(&s->xmit_fifo)
                     : !!(s->lsr & UART_LSR_THRE)) {
        usr |= DW_UART_USR_TFNF;
    }
    if (s->lsr & UART_LSR_TEMT) {
        usr |= DW_UART_USR_TFE;
    } else {
        usr |= DW_UART_USR_BUSY;
    }
    if (s->lsr & UART_LSR_DR) {
        usr |= DW_UART_USR_RFNE;
    }
    if (fifo_enabled && fifo8_is_full(&s->recv_fifo)) {
        usr |= DW_UART_USR_RFF;
    }

    return usr;
}

static uint64_t serial_lpss_read(void *opaque, hwaddr addr, unsigned size)
{
    SerialMM *smm = SERIAL_MM(opaque);
    unsigned reg = addr >> smm->regshift;

    /* The registers are 8 bits wide, the upper byte lanes read as zero */
    if (addr & ((1u << smm->regshift) - 1)) {
        return 0;
    }

    switch (reg) {
    case DW_UART_USR_REG:
        return serial_lpss_usr(smm);
    case DW_UART_UCV_REG:
        return DW_UART_UCV_4_01A;
    case DW_UART_CTR_REG:
        return DW_UART_CTR_ID;
    case UART_REG_MCR:
        return serial_io_ops.read(&smm->serial, UART_REG_MCR, 1) | smm->mcr_ext;
    default:
        break;
    }

    /* Everything outside the 16550 block reads as zero */
    if (reg >= 8) {
        return 0;
    }

    return serial_io_ops.read(&smm->serial, reg, 1);
}

static void serial_lpss_write(void *opaque, hwaddr addr,
                              uint64_t value, unsigned size)
{
    SerialMM *smm = SERIAL_MM(opaque);
    unsigned reg = addr >> smm->regshift;

    /* The registers are 8 bits wide, the upper byte lanes are ignored */
    if (addr & ((1u << smm->regshift) - 1)) {
        return;
    }
    /* The vendor registers outside the 16550 block are read only */
    if (reg >= 8) {
        return;
    }
    if (reg == UART_REG_MCR) {
        smm->mcr_ext = value & DW_UART_MCR_AFCE;
    }

    serial_io_ops.write(&smm->serial, reg, value & 255, 1);
}

static uint64_t serial_lpss_cfg_read(void *opaque, hwaddr addr, unsigned size)
{
    SerialMM *smm = SERIAL_MM(opaque);

    switch (addr) {
    case LPSS_CFG_VENDOR_DEVICE:
        return LPSS_VENDOR_ID | ((uint32_t)LPSS_DEVICE_ID << 16);
    case LPSS_CFG_COMMAND:
        return LPSS_CMD_MEM_BME;
    case LPSS_CFG_CLASS_REV:
        return LPSS_CLASS_REV;
    case LPSS_CFG_BAR0_LO:
        return (smm->addr & 0xfffff000) | LPSS_BAR_MEM_TYPE_64;
    case LPSS_CFG_BAR0_HI:
        return smm->addr >> 32;
    case LPSS_CFG_BAR1_LO:
        return ((smm->addr + LPSS_CFG_OFFSET) & 0xfffff000) |
               LPSS_BAR_MEM_TYPE_64;
    case LPSS_CFG_BAR1_HI:
        return (smm->addr + LPSS_CFG_OFFSET) >> 32;
    default:
        return 0;
    }
}

static void serial_lpss_cfg_write(void *opaque, hwaddr addr,
                                  uint64_t value, unsigned size)
{
    /* The BARs are fixed by the LPSS integration, so the shadow is read only */
}

#define SERIAL_LPSS_OPS(endian) {                                       \
        .read = serial_lpss_read,                                       \
        .write = serial_lpss_write,                                     \
        .endianness = endian,                                           \
        .valid.min_access_size = 1,                                     \
        .valid.max_access_size = 4,                                     \
        .impl.min_access_size = 1,                                      \
        .impl.max_access_size = 4,                                      \
    }

/* The LPSS wrapper only ever appears on little endian Intel SoCs */
static const MemoryRegionOps serial_lpss_ops =
    SERIAL_LPSS_OPS(DEVICE_LITTLE_ENDIAN);

#define SERIAL_LPSS_CFG_OPS(endian) {                                   \
        .read = serial_lpss_cfg_read,                                   \
        .write = serial_lpss_cfg_write,                                 \
        .endianness = endian,                                           \
        .valid.min_access_size = 1,                                     \
        .valid.max_access_size = 4,                                     \
        .impl.min_access_size = 4,                                      \
        .impl.max_access_size = 4,                                      \
    }

static const MemoryRegionOps serial_lpss_cfg_ops =
    SERIAL_LPSS_CFG_OPS(DEVICE_LITTLE_ENDIAN);

static void serial_mm_realize(DeviceState *dev, Error **errp)
{
    SerialMM *smm = SERIAL_MM(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    SerialState *s = &smm->serial;

    if (smm->lpss && smm->addr == (hwaddr)-1) {
        error_setg(errp,
                   "'lpss' mode requires the 'addr' property to be set, "
                   "as the config shadow has to report a fixed BAR0");
        return;
    }

    if (!qdev_realize(DEVICE(s), NULL, errp)) {
        return;
    }

    if (smm->lpss) {
        memory_region_init_io(&s->io, OBJECT(dev),
                              &serial_lpss_ops, smm,
                              "serial", LPSS_WINDOW_SIZE);
        memory_region_init_io(&smm->cfg, OBJECT(dev),
                              &serial_lpss_cfg_ops, smm,
                              "serial-lpss-cfg", LPSS_WINDOW_SIZE);
    } else {
        memory_region_init_io(&s->io, OBJECT(dev),
                              &serial_mm_ops[smm->endianness], smm, "serial",
                              8 << smm->regshift);
    }

    sysbus_init_mmio(sbd, &s->io);
    if (smm->lpss) {
        sysbus_init_mmio(sbd, &smm->cfg);
    }
    sysbus_init_irq(sbd, &smm->serial.irq);
    if (smm->addr != (hwaddr)-1) {
        sysbus_mmio_map(sbd, 0, smm->addr);
        if (smm->lpss) {
            sysbus_mmio_map(sbd, 1, smm->addr + LPSS_CFG_OFFSET);
        }
    }
}

static bool serial_mm_lpss_needed(void *opaque)
{
    return SERIAL_MM(opaque)->lpss;
}

static const VMStateDescription vmstate_serial_mm_lpss = {
    .name = "serial-mm/lpss",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = serial_mm_lpss_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(mcr_ext, SerialMM),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_serial_mm = {
    .name = "serial",
    .version_id = 3,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(serial, SerialMM, 0, vmstate_serial, SerialState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_serial_mm_lpss,
        NULL
    }
};

SerialMM *serial_mm_init(MemoryRegion *address_space,
                         hwaddr base, int regshift,
                         qemu_irq irq, int baudbase,
                         Chardev *chr, enum device_endian end)
{
    SerialMM *smm = SERIAL_MM(qdev_new(TYPE_SERIAL_MM));
    MemoryRegion *mr;

    qdev_prop_set_uint8(DEVICE(smm), "regshift", regshift);
    qdev_prop_set_uint32(DEVICE(smm), "baudbase", baudbase);
    qdev_prop_set_chr(DEVICE(smm), "chardev", chr);
    qdev_set_legacy_instance_id(DEVICE(smm), base, 2);
    qdev_prop_set_uint8(DEVICE(smm), "endianness", end);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(smm), &error_fatal);

    sysbus_connect_irq(SYS_BUS_DEVICE(smm), 0, irq);
    mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(smm), 0);
    memory_region_add_subregion(address_space, base, mr);

    return smm;
}

static void serial_mm_instance_init(Object *o)
{
    SerialMM *smm = SERIAL_MM(o);

    object_initialize_child(o, "serial", &smm->serial, TYPE_SERIAL);

    qdev_alias_all_properties(DEVICE(&smm->serial), o);
}

static const Property serial_mm_properties[] = {
    DEFINE_PROP_UINT64("addr", SerialMM, addr, -1),
    /*
     * Set the spacing between adjacent memory-mapped UART registers.
     * Each register will be at (1 << regshift) bytes after the previous one.
     */
    DEFINE_PROP_UINT8("regshift", SerialMM, regshift, 0),
    DEFINE_PROP_UINT8("endianness", SerialMM, endianness, DEVICE_NATIVE_ENDIAN),
    /*
     * Expose the UART as a Synopsys DW_apb_uart behind an Intel LPSS
     * ("Serial IO") wrapper: DesignWare vendor registers in a 4KB window at
     * 'addr', plus a shadow of the PCI config header at 'addr' + 0x1000.
     */
    DEFINE_PROP_BOOL("lpss", SerialMM, lpss, false),
};

static void serial_mm_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, serial_mm_properties);
    dc->realize = serial_mm_realize;
    dc->vmsd = &vmstate_serial_mm;
}

static const TypeInfo types[] = {
    {
        .name = TYPE_SERIAL_MM,
        .parent = TYPE_DYNAMIC_SYS_BUS_DEVICE,
        .class_init = serial_mm_class_init,
        .instance_init = serial_mm_instance_init,
        .instance_size = sizeof(SerialMM),
    },
};

DEFINE_TYPES(types)
