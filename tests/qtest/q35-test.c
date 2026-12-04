/*
 * QTest testcase for Q35 northbridge
 *
 * Copyright (c) 2015 Red Hat, Inc.
 *
 * Author: Gerd Hoffmann <kraxel@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "hw/pci-host/q35.h"
#include "qobject/qdict.h"

#define TSEG_SIZE_TEST_GUEST_RAM_MBYTES 128
#define Q35_MMIO_UART_BASE 0xfe02e000
#define UART_LSR_OFFSET 5
#define UART_LSR_THRE 0x20

/* Intel LPSS / Synopsys DW_apb_uart flavour of the same UART */
#define Q35_LPSS_UART_CFG 0xfe02f000
#define PCI_CFG_BAR0 0x10
#define DW_UART_CTR_ID 0x44570110
#define DW_UART_USR_TFNF 0x02
#define DW_UART_MCR_AFCE 0x20
/* Vendor register indices, scaled by the configured stride */
#define DW_UART_MCR_REG 4
#define DW_UART_USR_REG 0x1f

/* @esmramc_tseg_sz: ESMRAMC.TSEG_SZ bitmask for selecting the requested TSEG
 *                   size. Must be a subset of
 *                   MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_MASK.
 *
 * @extended_tseg_mbytes: Size of the extended TSEG. Only consulted if
 *                        @esmramc_tseg_sz equals
 *                        MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_MASK precisely.
 *
 * @expected_tseg_mbytes: Expected guest-visible TSEG size in megabytes,
 *                        matching @esmramc_tseg_sz and @extended_tseg_mbytes
 *                        above.
 */
struct TsegSizeArgs {
    uint8_t esmramc_tseg_sz;
    uint16_t extended_tseg_mbytes;
    uint16_t expected_tseg_mbytes;
};
typedef struct TsegSizeArgs TsegSizeArgs;

static const TsegSizeArgs tseg_1mb = {
    .esmramc_tseg_sz      = MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_1MB,
    .extended_tseg_mbytes = 0,
    .expected_tseg_mbytes = 1,
};
static const TsegSizeArgs tseg_2mb = {
    .esmramc_tseg_sz      = MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_2MB,
    .extended_tseg_mbytes = 0,
    .expected_tseg_mbytes = 2,
};
static const TsegSizeArgs tseg_8mb = {
    .esmramc_tseg_sz      = MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_8MB,
    .extended_tseg_mbytes = 0,
    .expected_tseg_mbytes = 8,
};
static const TsegSizeArgs tseg_ext_16mb = {
    .esmramc_tseg_sz      = MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_MASK,
    .extended_tseg_mbytes = 16,
    .expected_tseg_mbytes = 16,
};

static void smram_set_bit(QPCIDevice *pcidev, uint8_t mask, bool enabled)
{
    uint8_t smram;

    smram = qpci_config_readb(pcidev, MCH_HOST_BRIDGE_SMRAM);
    if (enabled) {
        smram |= mask;
    } else {
        smram &= ~mask;
    }
    qpci_config_writeb(pcidev, MCH_HOST_BRIDGE_SMRAM, smram);
}

static bool smram_test_bit(QPCIDevice *pcidev, uint8_t mask)
{
    uint8_t smram;

    smram = qpci_config_readb(pcidev, MCH_HOST_BRIDGE_SMRAM);
    return smram & mask;
}

static void test_smram_lock(void)
{
    QPCIBus *pcibus;
    QPCIDevice *pcidev;
    QTestState *qts;

    qts = qtest_init("-M q35");

    pcibus = qpci_new_pc(qts, NULL);
    g_assert(pcibus != NULL);

    pcidev = qpci_device_find(pcibus, 0);
    g_assert(pcidev != NULL);

    /* check open is settable */
    smram_set_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN, false);
    g_assert(smram_test_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN) == false);
    smram_set_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN, true);
    g_assert(smram_test_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN) == true);

    /* lock, check open is cleared & not settable */
    smram_set_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_LCK, true);
    g_assert(smram_test_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN) == false);
    smram_set_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN, true);
    g_assert(smram_test_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN) == false);

    /* reset */
    qtest_system_reset(qts);

    /* check open is settable again */
    smram_set_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN, false);
    g_assert(smram_test_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN) == false);
    smram_set_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN, true);
    g_assert(smram_test_bit(pcidev, MCH_HOST_BRIDGE_SMRAM_D_OPEN) == true);

    g_free(pcidev);
    qpci_free_pc(pcibus);

    qtest_quit(qts);
}

static void test_tseg_size(const void *data)
{
    const TsegSizeArgs *args = data;
    QPCIBus *pcibus;
    QPCIDevice *pcidev;
    uint8_t smram_val;
    uint8_t esmramc_val;
    uint32_t ram_offs;
    QTestState *qts;

    if (args->esmramc_tseg_sz == MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_MASK) {
        qts = qtest_initf("-M q35 -m %uM -global mch.extended-tseg-mbytes=%u",
                          TSEG_SIZE_TEST_GUEST_RAM_MBYTES,
                          args->extended_tseg_mbytes);
    } else {
        qts = qtest_initf("-M q35 -m %uM", TSEG_SIZE_TEST_GUEST_RAM_MBYTES);
    }

    /* locate the DRAM controller */
    pcibus = qpci_new_pc(qts, NULL);
    g_assert(pcibus != NULL);
    pcidev = qpci_device_find(pcibus, 0);
    g_assert(pcidev != NULL);

    /* Set TSEG size. Restrict TSEG visibility to SMM by setting T_EN. */
    esmramc_val = qpci_config_readb(pcidev, MCH_HOST_BRIDGE_ESMRAMC);
    esmramc_val &= ~MCH_HOST_BRIDGE_ESMRAMC_TSEG_SZ_MASK;
    esmramc_val |= args->esmramc_tseg_sz;
    esmramc_val |= MCH_HOST_BRIDGE_ESMRAMC_T_EN;
    qpci_config_writeb(pcidev, MCH_HOST_BRIDGE_ESMRAMC, esmramc_val);

    /* Enable TSEG by setting G_SMRAME. Close TSEG by setting D_CLS. */
    smram_val = qpci_config_readb(pcidev, MCH_HOST_BRIDGE_SMRAM);
    smram_val &= ~(MCH_HOST_BRIDGE_SMRAM_D_OPEN |
                   MCH_HOST_BRIDGE_SMRAM_D_LCK);
    smram_val |= (MCH_HOST_BRIDGE_SMRAM_D_CLS |
                  MCH_HOST_BRIDGE_SMRAM_G_SMRAME);
    qpci_config_writeb(pcidev, MCH_HOST_BRIDGE_SMRAM, smram_val);

    /* lock TSEG */
    smram_val |= MCH_HOST_BRIDGE_SMRAM_D_LCK;
    qpci_config_writeb(pcidev, MCH_HOST_BRIDGE_SMRAM, smram_val);

    /* Now check that the byte right before the TSEG is r/w, and that the first
     * byte in the TSEG always reads as 0xff.
     */
    ram_offs = (TSEG_SIZE_TEST_GUEST_RAM_MBYTES - args->expected_tseg_mbytes) *
               1024 * 1024 - 1;
    g_assert_cmpint(qtest_readb(qts, ram_offs), ==, 0);
    qtest_writeb(qts, ram_offs, 1);
    g_assert_cmpint(qtest_readb(qts, ram_offs), ==, 1);

    ram_offs++;
    g_assert_cmpint(qtest_readb(qts, ram_offs), ==, 0xff);
    qtest_writeb(qts, ram_offs, 1);
    g_assert_cmpint(qtest_readb(qts, ram_offs), ==, 0xff);

    g_free(pcidev);
    qpci_free_pc(pcibus);
    qtest_quit(qts);
}

#define SMBASE 0x30000
#define SMRAM_TEST_PATTERN 0x32
#define SMRAM_TEST_RESET_PATTERN 0x23

static void test_smram_smbase_lock(void)
{
    QPCIBus *pcibus;
    QPCIDevice *pcidev;
    QTestState *qts;
    int i;

    qts = qtest_init("-M q35");

    pcibus = qpci_new_pc(qts, NULL);
    g_assert(pcibus != NULL);

    pcidev = qpci_device_find(pcibus, 0);
    g_assert(pcidev != NULL);

    /* check that SMRAM is not enabled by default */
    g_assert(qpci_config_readb(pcidev, MCH_HOST_BRIDGE_F_SMBASE) == 0);
    qtest_writeb(qts, SMBASE, SMRAM_TEST_PATTERN);
    g_assert_cmpint(qtest_readb(qts, SMBASE), ==, SMRAM_TEST_PATTERN);

    /* enable SMRAM at SMBASE */
    qpci_config_writeb(pcidev, MCH_HOST_BRIDGE_F_SMBASE, 0xff);
    g_assert(qpci_config_readb(pcidev, MCH_HOST_BRIDGE_F_SMBASE) == 0x01);
    /* lock SMRAM at SMBASE */
    qpci_config_writeb(pcidev, MCH_HOST_BRIDGE_F_SMBASE, 0x02);
    g_assert(qpci_config_readb(pcidev, MCH_HOST_BRIDGE_F_SMBASE) == 0x02);

    /* check that SMRAM at SMBASE is locked and can't be unlocked */
    g_assert_cmpint(qtest_readb(qts, SMBASE), ==, 0xff);
    for (i = 0; i <= 0xff; i++) {
        /* make sure register is immutable */
        qpci_config_writeb(pcidev, MCH_HOST_BRIDGE_F_SMBASE, i);
        g_assert(qpci_config_readb(pcidev, MCH_HOST_BRIDGE_F_SMBASE) == 0x02);

        /* RAM access should go into black hole */
        qtest_writeb(qts, SMBASE, SMRAM_TEST_PATTERN);
        g_assert_cmpint(qtest_readb(qts, SMBASE), ==, 0xff);
    }

    /* reset */
    qtest_system_reset(qts);

    /* check RAM at SMBASE is available after reset */
    g_assert_cmpint(qtest_readb(qts, SMBASE), ==, SMRAM_TEST_PATTERN);
    g_assert(qpci_config_readb(pcidev, MCH_HOST_BRIDGE_F_SMBASE) == 0);
    qtest_writeb(qts, SMBASE, SMRAM_TEST_RESET_PATTERN);
    g_assert_cmpint(qtest_readb(qts, SMBASE), ==, SMRAM_TEST_RESET_PATTERN);

    g_free(pcidev);
    qpci_free_pc(pcibus);

    qtest_quit(qts);
}

static void test_mmio_uart(void)
{
    QTestState *qts;

    qts = qtest_init("-M q35 -chardev null,id=uart0 "
                     "-device serial-mm,addr=0xfe02e000,regshift=0,"
                     "chardev=uart0");

    g_assert_cmphex(qtest_readb(qts, Q35_MMIO_UART_BASE + UART_LSR_OFFSET) &
                    UART_LSR_THRE, ==, UART_LSR_THRE);
    qtest_writeb(qts, Q35_MMIO_UART_BASE, 'A');

    qtest_quit(qts);
}

static void test_lpss_uart(gconstpointer data)
{
    unsigned regshift = GPOINTER_TO_UINT(data);
    g_autofree char *args = NULL;
    QTestState *qts;
    uint64_t base;

    args = g_strdup_printf("-M q35 -chardev null,id=uart0 "
                           "-device serial-mm,addr=0xfe02e000,lpss=on,"
                           "regshift=%u,chardev=uart0", regshift);
    qts = qtest_init(args);

    /* Firmware locates the register block through the config shadow */
    base = qtest_readl(qts, Q35_LPSS_UART_CFG + PCI_CFG_BAR0) & 0xfffff000;
    base |= (uint64_t)qtest_readl(qts,
                                  Q35_LPSS_UART_CFG + PCI_CFG_BAR0 + 4) << 32;
    g_assert_cmphex(base, ==, Q35_MMIO_UART_BASE);

    /*
     * The component type register tells firmware whether it can use 32 bit
     * accesses. It only lands at the offset the SEA driver probes, 0xfc, when
     * the registers are four bytes apart; with a byte stride the probe has to
     * come back as something else so that firmware falls back to 8 bit access.
     */
    if (regshift == 2) {
        g_assert_cmphex(qtest_readl(qts, base + 0xfc), ==, DW_UART_CTR_ID);
    } else {
        g_assert_cmphex(qtest_readl(qts, base + 0xfc), !=, DW_UART_CTR_ID);
    }

    /* The transmit FIFO starts out empty, so it has to report room */
    g_assert_cmphex(qtest_readb(qts, base + (DW_UART_USR_REG << regshift)) &
                    DW_UART_USR_TFNF, ==, DW_UART_USR_TFNF);
    qtest_writeb(qts, base, 'A');

    /* Auto flow control is a DesignWare MCR bit the 16550 core discards */
    qtest_writeb(qts, base + (DW_UART_MCR_REG << regshift), DW_UART_MCR_AFCE);
    g_assert_cmphex(qtest_readb(qts, base + (DW_UART_MCR_REG << regshift)) &
                    DW_UART_MCR_AFCE, ==, DW_UART_MCR_AFCE);

    /* The plain 16550 registers stay reachable at the configured stride */
    g_assert_cmphex(qtest_readb(qts, base + (UART_LSR_OFFSET << regshift)) &
                    UART_LSR_THRE, ==, UART_LSR_THRE);

    qtest_quit(qts);
}

static void test_stm_test_txt(gconstpointer data)
{
    unsigned cpus = GPOINTER_TO_UINT(data);
    QTestState *qts;
    uint64_t heap;

    qts = qtest_initf("-M q35 -smp %u -global mch.x-stm-test-txt=on", cpus);
    g_assert_cmphex(qtest_readq(qts, 0xfed30000), ==, 1);
    g_assert_cmphex(qtest_readb(qts, 0xfed30000), ==, 1);
    g_assert_cmphex(qtest_readl(qts, 0xfed30004), ==, 0);
    heap = qtest_readq(qts, 0xfed30300);
    g_assert_cmphex(heap, ==, 0xfed31000);
    g_assert_cmphex(qtest_readq(qts, 0xfed30308), ==, 0x28);
    g_assert_cmphex(qtest_readq(qts, heap), ==, 0x28);
    g_assert_cmpuint(qtest_readl(qts, heap + 8), ==, 3);
    g_assert_cmpuint(qtest_readl(qts, heap + 0x20), ==, cpus);
    g_assert_cmphex(qtest_readq(qts, heap + 0x10), ==, 0);
    g_assert_cmphex(qtest_readq(qts, heap + 0x18), ==, 0);

    qtest_writeq(qts, 0xfed30000, 0);
    qtest_writel(qts, heap + 0x20, 99);
    g_assert_cmphex(qtest_readq(qts, 0xfed30000), ==, 1);
    g_assert_cmpuint(qtest_readl(qts, heap + 0x20), ==, cpus);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readq(qts, 0xfed30000), ==, 1);
    g_assert_cmpuint(qtest_readl(qts, heap + 0x20), ==, cpus);
    qtest_quit(qts);
}

static void test_stm_test_txt_disabled(void)
{
    QTestState *qts = qtest_init("-M q35");

    g_assert_cmphex(qtest_readl(qts, 0xfed30000), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0xfed30300), ==, 0);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/q35/smram/lock", test_smram_lock);

    qtest_add_data_func("/q35/tseg-size/1mb", &tseg_1mb, test_tseg_size);
    qtest_add_data_func("/q35/tseg-size/2mb", &tseg_2mb, test_tseg_size);
    qtest_add_data_func("/q35/tseg-size/8mb", &tseg_8mb, test_tseg_size);
    qtest_add_data_func("/q35/tseg-size/ext/16mb", &tseg_ext_16mb,
                        test_tseg_size);
    qtest_add_func("/q35/smram/smbase_lock", test_smram_smbase_lock);
    qtest_add_func("/q35/mmio-uart", test_mmio_uart);
    qtest_add_data_func("/q35/lpss-uart/stride1", GUINT_TO_POINTER(0),
                        test_lpss_uart);
    qtest_add_data_func("/q35/lpss-uart/stride4", GUINT_TO_POINTER(2),
                        test_lpss_uart);
    qtest_add_data_func("/q35/stm-test-txt/1cpu", GUINT_TO_POINTER(1),
                       test_stm_test_txt);
    qtest_add_data_func("/q35/stm-test-txt/8cpus", GUINT_TO_POINTER(8),
                       test_stm_test_txt);
    qtest_add_func("/q35/stm-test-txt/disabled", test_stm_test_txt_disabled);

    return g_test_run();
}
