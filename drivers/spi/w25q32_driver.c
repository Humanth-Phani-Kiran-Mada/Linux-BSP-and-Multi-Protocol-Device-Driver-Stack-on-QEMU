// SPDX-License-Identifier: GPL-2.0
/*
 * W25Q32 SPI NOR Flash Driver (QEMU Simulation)
 *
 * Simulates Winbond W25Q32 32Mbit SPI NOR flash.
 * Registers with Linux MTD subsystem.
 * Exposes /dev/mtd0 and /dev/mtdblock0.
 *
 * Supported commands:
 *   0x9F - JEDEC ID
 *   0x03 - READ DATA
 *   0x02 - PAGE PROGRAM
 *   0x06 - WRITE ENABLE
 *   0x20 - SECTOR ERASE (4KB)
 *   0x05 - READ STATUS REGISTER
 *
 * Target: ARM64 QEMU virt board
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/spi/spi.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/pm_runtime.h>
#include <linux/mutex.h>
#include <linux/vmalloc.h>
#include <linux/delay.h>

#define DRIVER_NAME         "w25q32_sim"

/* Flash geometry */
#define W25Q32_SIZE         (4 * 1024 * 1024)   /* 4 MB */
#define W25Q32_SECTOR_SIZE  (4 * 1024)           /* 4 KB sectors */
#define W25Q32_PAGE_SIZE    256
#define W25Q32_SECTORS      (W25Q32_SIZE / W25Q32_SECTOR_SIZE)

/* JEDEC ID: Winbond W25Q32JV = EF 40 16 */
#define W25Q32_MFR          0xEF
#define W25Q32_MEM_TYPE     0x40
#define W25Q32_CAPACITY     0x16

/* SPI command opcodes */
#define CMD_JEDEC_ID        0x9F
#define CMD_READ_DATA       0x03
#define CMD_PAGE_PROGRAM    0x02
#define CMD_WRITE_ENABLE    0x06
#define CMD_WRITE_DISABLE   0x04
#define CMD_SECTOR_ERASE    0x20
#define CMD_CHIP_ERASE      0xC7
#define CMD_READ_STATUS     0x05
#define CMD_WRITE_STATUS    0x01
#define CMD_POWER_DOWN      0xB9
#define CMD_RELEASE_PD      0xAB

/* Status register bits */
#define SR_WIP              BIT(0)  /* Write in progress */
#define SR_WEL              BIT(1)  /* Write enable latch */

struct w25q32_data {
    struct spi_device   *spi;
    struct mtd_info      mtd;
    struct mutex         lock;

    u8                  *flash_mem;   /* Simulated flash storage */
    u8                   status_reg;
    bool                 write_enabled;
    bool                 powered_down;
};

/* ---------------------------------------------------------------
 * Low-level SPI transfer helper
 * --------------------------------------------------------------- */
static int w25q32_spi_transfer(struct w25q32_data *flash,
                                const u8 *tx, u8 *rx, size_t len)
{
    struct spi_transfer xfer = {
        .tx_buf = tx,
        .rx_buf = rx,
        .len    = len,
    };
    struct spi_message msg;

    spi_message_init(&msg);
    spi_message_add_tail(&xfer, &msg);
    return spi_sync(flash->spi, &msg);
}

/* ---------------------------------------------------------------
 * JEDEC ID read
 * --------------------------------------------------------------- */
static int w25q32_read_jedec_id(struct w25q32_data *flash,
                                 u8 *id_buf)
{
    u8 tx[4] = { CMD_JEDEC_ID };
    u8 rx[4] = { 0 };
    int ret;

    ret = w25q32_spi_transfer(flash, tx, rx, 4);
    if (ret)
        return ret;

    id_buf[0] = rx[1];  /* Manufacturer */
    id_buf[1] = rx[2];  /* Memory type  */
    id_buf[2] = rx[3];  /* Capacity     */
    return 0;
}

/* ---------------------------------------------------------------
 * MTD erase operation
 * --------------------------------------------------------------- */
static int w25q32_erase(struct mtd_info *mtd, struct erase_info *instr)
{
    struct w25q32_data *flash = mtd->priv;
    u32 addr = instr->addr;
    u32 len  = instr->len;
    u8 tx[4];

    if (addr + len > W25Q32_SIZE)
        return -EINVAL;
    if (addr % W25Q32_SECTOR_SIZE || len % W25Q32_SECTOR_SIZE)
        return -EINVAL;

    mutex_lock(&flash->lock);

    while (len > 0) {
        /* WRITE ENABLE must be set before each erase */
        tx[0] = CMD_WRITE_ENABLE;
        w25q32_spi_transfer(flash, tx, NULL, 1);
        flash->write_enabled = true;

        /* Simulate SECTOR ERASE: fill with 0xFF */
        memset(flash->flash_mem + addr, 0xFF, W25Q32_SECTOR_SIZE);

        dev_dbg(&flash->spi->dev, "erased sector @ 0x%08x\n", addr);

        addr += W25Q32_SECTOR_SIZE;
        len  -= W25Q32_SECTOR_SIZE;
    }

    flash->status_reg &= ~SR_WEL;
    flash->write_enabled = false;
    mutex_unlock(&flash->lock);

    return 0;
}

/* ---------------------------------------------------------------
 * MTD read operation
 * --------------------------------------------------------------- */
static int w25q32_read(struct mtd_info *mtd, loff_t from, size_t len,
                        size_t *retlen, u_char *buf)
{
    struct w25q32_data *flash = mtd->priv;

    if (from + len > W25Q32_SIZE)
        return -EINVAL;

    mutex_lock(&flash->lock);

    /* Simulate READ DATA command (0x03 + 3-byte addr + data) */
    memcpy(buf, flash->flash_mem + from, len);
    *retlen = len;

    mutex_unlock(&flash->lock);
    return 0;
}

/* ---------------------------------------------------------------
 * MTD write (page program) operation
 * --------------------------------------------------------------- */
static int w25q32_write(struct mtd_info *mtd, loff_t to, size_t len,
                         size_t *retlen, const u_char *buf)
{
    struct w25q32_data *flash = mtd->priv;
    size_t bytes_written = 0;
    u32 page_offset, page_remain;
    const u8 *src = buf;

    if (to + len > W25Q32_SIZE)
        return -EINVAL;

    mutex_lock(&flash->lock);

    /* Page-by-page write (SPI NOR can only program within a page) */
    while (bytes_written < len) {
        page_offset = (to + bytes_written) % W25Q32_PAGE_SIZE;
        page_remain = min_t(size_t,
                            W25Q32_PAGE_SIZE - page_offset,
                            len - bytes_written);

        /*
         * Simulate PAGE PROGRAM:
         * NOR flash can only clear bits (1→0), never set (0→1).
         * To set bits back to 1 an erase is required.
         * We AND the incoming data with current content.
         */
        u32 dest_off = to + bytes_written;
        size_t i;
        for (i = 0; i < page_remain; i++)
            flash->flash_mem[dest_off + i] &= src[bytes_written + i];

        bytes_written += page_remain;
    }

    *retlen = bytes_written;
    mutex_unlock(&flash->lock);
    return 0;
}

/* ---------------------------------------------------------------
 * MTD partitions
 * --------------------------------------------------------------- */
static const struct mtd_partition w25q32_partitions[] = {
    {
        .name   = "bootloader",
        .offset = 0,
        .size   = 256 * 1024,   /* 256 KB */
    },
    {
        .name   = "kernel",
        .offset = 256 * 1024,
        .size   = 2 * 1024 * 1024, /* 2 MB */
    },
    {
        .name   = "rootfs",
        .offset = (256 + 2048) * 1024,
        .size   = MTDPART_SIZ_FULL,
    },
};

/* ---------------------------------------------------------------
 * Power management
 * --------------------------------------------------------------- */
static int w25q32_runtime_suspend(struct device *dev)
{
    struct spi_device *spi = to_spi_device(dev);
    struct w25q32_data *flash = spi_get_drvdata(spi);
    u8 tx = CMD_POWER_DOWN;

    mutex_lock(&flash->lock);
    w25q32_spi_transfer(flash, &tx, NULL, 1);
    flash->powered_down = true;
    mutex_unlock(&flash->lock);

    dev_dbg(dev, "W25Q32 powered down\n");
    return 0;
}

static int w25q32_runtime_resume(struct device *dev)
{
    struct spi_device *spi = to_spi_device(dev);
    struct w25q32_data *flash = spi_get_drvdata(spi);
    u8 tx = CMD_RELEASE_PD;

    mutex_lock(&flash->lock);
    w25q32_spi_transfer(flash, &tx, NULL, 1);
    udelay(3); /* tRES1: 3 µs max */
    flash->powered_down = false;
    mutex_unlock(&flash->lock);

    dev_dbg(dev, "W25Q32 resumed\n");
    return 0;
}

static const struct dev_pm_ops w25q32_pm_ops = {
    SET_RUNTIME_PM_OPS(w25q32_runtime_suspend,
                       w25q32_runtime_resume, NULL)
};

/* ---------------------------------------------------------------
 * SPI probe / remove
 * --------------------------------------------------------------- */
static int w25q32_probe(struct spi_device *spi)
{
    struct w25q32_data *flash;
    u8 jedec_id[3];
    int ret;

    flash = devm_kzalloc(&spi->dev, sizeof(*flash), GFP_KERNEL);
    if (!flash)
        return -ENOMEM;

    flash->spi = spi;
    mutex_init(&flash->lock);
    spi_set_drvdata(spi, flash);

    /* Allocate simulated flash memory (initialized to 0xFF = erased) */
    flash->flash_mem = vmalloc(W25Q32_SIZE);
    if (!flash->flash_mem)
        return -ENOMEM;
    memset(flash->flash_mem, 0xFF, W25Q32_SIZE);

    /* Read JEDEC ID to verify presence */
    ret = w25q32_read_jedec_id(flash, jedec_id);
    if (ret) {
        dev_err(&spi->dev, "JEDEC ID read failed: %d\n", ret);
        vfree(flash->flash_mem);
        return ret;
    }

    /*
     * In simulation the QEMU SPI device echoes our canned response.
     * On real hardware these would match W25Q32_MFR / MEM_TYPE / CAPACITY.
     */
    dev_info(&spi->dev, "SPI flash JEDEC ID: %02x %02x %02x\n",
             jedec_id[0], jedec_id[1], jedec_id[2]);

    /* Set up MTD device */
    flash->mtd.dev.parent   = &spi->dev;
    flash->mtd.name         = DRIVER_NAME;
    flash->mtd.type         = MTD_NORFLASH;
    flash->mtd.flags        = MTD_CAP_NORFLASH;
    flash->mtd.size         = W25Q32_SIZE;
    flash->mtd.erasesize    = W25Q32_SECTOR_SIZE;
    flash->mtd.writesize    = 1;
    flash->mtd.writebufsize = W25Q32_PAGE_SIZE;
    flash->mtd._erase       = w25q32_erase;
    flash->mtd._read        = w25q32_read;
    flash->mtd._write       = w25q32_write;
    flash->mtd.priv         = flash;
    flash->mtd.owner        = THIS_MODULE;

    /* Runtime PM */
    pm_runtime_set_autosuspend_delay(&spi->dev, 5000); /* 5 s */
    pm_runtime_use_autosuspend(&spi->dev);
    pm_runtime_set_active(&spi->dev);
    pm_runtime_enable(&spi->dev);

    /* Register MTD with partitions */
    ret = mtd_device_register(&flash->mtd,
                               w25q32_partitions,
                               ARRAY_SIZE(w25q32_partitions));
    if (ret) {
        dev_err(&spi->dev, "mtd_device_register failed: %d\n", ret);
        pm_runtime_disable(&spi->dev);
        vfree(flash->flash_mem);
        return ret;
    }

    dev_info(&spi->dev,
             "W25Q32 registered: %llu KB, %u sectors of %u KB\n",
             (unsigned long long)W25Q32_SIZE / 1024,
             W25Q32_SECTORS,
             W25Q32_SECTOR_SIZE / 1024);
    return 0;
}

static void w25q32_remove(struct spi_device *spi)
{
    struct w25q32_data *flash = spi_get_drvdata(spi);

    pm_runtime_disable(&spi->dev);
    mtd_device_unregister(&flash->mtd);
    vfree(flash->flash_mem);
    dev_info(&spi->dev, "W25Q32 removed\n");
}

/* ---------------------------------------------------------------
 * OF match table
 * --------------------------------------------------------------- */
static const struct of_device_id w25q32_of_match[] = {
    { .compatible = "winbond,w25q32-sim" },
    { /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, w25q32_of_match);

static const struct spi_device_id w25q32_spi_id[] = {
    { "w25q32_sim", 0 },
    { /* sentinel */ }
};
MODULE_DEVICE_TABLE(spi, w25q32_spi_id);

static struct spi_driver w25q32_driver = {
    .driver = {
        .name           = DRIVER_NAME,
        .of_match_table = w25q32_of_match,
        .pm             = &w25q32_pm_ops,
    },
    .probe    = w25q32_probe,
    .remove   = w25q32_remove,
    .id_table = w25q32_spi_id,
};

module_spi_driver(w25q32_driver);

MODULE_AUTHOR("BSP Engineer");
MODULE_DESCRIPTION("W25Q32 SPI NOR Flash Driver (QEMU Simulation)");
MODULE_LICENSE("GPL v2");
