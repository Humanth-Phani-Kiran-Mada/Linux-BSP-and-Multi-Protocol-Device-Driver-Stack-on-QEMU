// SPDX-License-Identifier: GPL-2.0
/*
 * W25Q32 SPI NOR Flash Driver
 * Simulated for QEMU ARM64 virt board
 *
 * Registers with Linux MTD subsystem. Exposes:
 *   /dev/mtd0      - raw MTD device
 *   /dev/mtdblock0 - block device for filesystem use
 *
 * Implements SPI commands: JEDEC_ID, READ, PAGE_PROGRAM,
 *                          WRITE_ENABLE, SECTOR_ERASE
 */

#include <linux/module.h>
#include <linux/spi/spi.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/pm_runtime.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/mutex.h>

/* ---- W25Q32 SPI command opcodes ---- */
#define W25Q32_CMD_WRSR         0x01  /* Write Status Register */
#define W25Q32_CMD_PP           0x02  /* Page Program */
#define W25Q32_CMD_READ         0x03  /* Read Data */
#define W25Q32_CMD_WRDI         0x04  /* Write Disable */
#define W25Q32_CMD_RDSR1        0x05  /* Read Status Register 1 */
#define W25Q32_CMD_WREN         0x06  /* Write Enable */
#define W25Q32_CMD_FAST_READ    0x0B  /* Fast Read */
#define W25Q32_CMD_SE           0x20  /* Sector Erase (4KB) */
#define W25Q32_CMD_BE32         0x52  /* Block Erase (32KB) */
#define W25Q32_CMD_BE64         0xD8  /* Block Erase (64KB) */
#define W25Q32_CMD_CE           0xC7  /* Chip Erase */
#define W25Q32_CMD_RDID         0x9F  /* Read JEDEC ID */
#define W25Q32_CMD_RES          0xAB  /* Release Power-Down/Get Device ID */
#define W25Q32_CMD_DP           0xB9  /* Deep Power-Down */

/* ---- W25Q32 device parameters ---- */
#define W25Q32_JEDEC_ID         0xEF4016  /* Winbond W25Q32 */
#define W25Q32_PAGE_SIZE        256
#define W25Q32_SECTOR_SIZE      (4 * 1024)
#define W25Q32_BLOCK32_SIZE     (32 * 1024)
#define W25Q32_BLOCK64_SIZE     (64 * 1024)
#define W25Q32_TOTAL_SIZE       (4 * 1024 * 1024)  /* 4MB = 32Mbit */
#define W25Q32_SECTOR_COUNT     (W25Q32_TOTAL_SIZE / W25Q32_SECTOR_SIZE)

/* Status register bits */
#define W25Q32_SR_WIP           BIT(0)  /* Write in Progress */
#define W25Q32_SR_WEL           BIT(1)  /* Write Enable Latch */

#define W25Q32_AUTOSUSPEND_DELAY_MS  1000

/**
 * struct w25q32_flash - Per-device driver state
 */
struct w25q32_flash {
    struct spi_device *spi;
    struct mtd_info    mtd;
    struct mutex       lock;
    u8                 status_reg;
    u8                *buf;        /* scratch buffer for SPI transfers */
};

/* ----------------------------------------------------------------
 * Low-level SPI helpers
 * --------------------------------------------------------------- */

/**
 * w25q32_spi_write() - Write bytes to SPI bus (full duplex ignored)
 */
static int w25q32_spi_write(struct w25q32_flash *flash,
                             const u8 *buf, size_t len)
{
    struct spi_transfer t = {
        .tx_buf = buf,
        .len    = len,
    };
    struct spi_message m;

    spi_message_init(&m);
    spi_message_add_tail(&t, &m);
    return spi_sync(flash->spi, &m);
}

/**
 * w25q32_spi_read() - Write command then read response bytes
 */
static int w25q32_spi_read(struct w25q32_flash *flash,
                            u8 *cmd_buf, size_t cmd_len,
                            u8 *rx_buf, size_t rx_len)
{
    struct spi_transfer t[2] = {
        { .tx_buf = cmd_buf, .len = cmd_len },
        { .rx_buf = rx_buf,  .len = rx_len  },
    };
    struct spi_message m;

    spi_message_init(&m);
    spi_message_add_tail(&t[0], &m);
    spi_message_add_tail(&t[1], &m);
    return spi_sync(flash->spi, &m);
}

/* ----------------------------------------------------------------
 * Flash commands
 * --------------------------------------------------------------- */

static int w25q32_write_enable(struct w25q32_flash *flash)
{
    u8 cmd = W25Q32_CMD_WREN;
    return w25q32_spi_write(flash, &cmd, 1);
}

static int w25q32_write_disable(struct w25q32_flash *flash)
{
    u8 cmd = W25Q32_CMD_WRDI;
    return w25q32_spi_write(flash, &cmd, 1);
}

static int w25q32_read_sr(struct w25q32_flash *flash, u8 *sr)
{
    u8 cmd = W25Q32_CMD_RDSR1;
    return w25q32_spi_read(flash, &cmd, 1, sr, 1);
}

static int w25q32_wait_till_ready(struct w25q32_flash *flash)
{
    u8 sr;
    int ret;
    unsigned long deadline = jiffies + msecs_to_jiffies(3000);

    do {
        ret = w25q32_read_sr(flash, &sr);
        if (ret)
            return ret;
        if (!(sr & W25Q32_SR_WIP))
            return 0;
        cond_resched();
    } while (time_before(jiffies, deadline));

    dev_err(&flash->spi->dev, "timeout waiting for WIP clear\n");
    return -ETIMEDOUT;
}

static int w25q32_read_jedec_id(struct w25q32_flash *flash, u32 *id)
{
    u8 cmd = W25Q32_CMD_RDID;
    u8 rx[3];
    int ret;

    ret = w25q32_spi_read(flash, &cmd, 1, rx, 3);
    if (ret)
        return ret;

    *id = (rx[0] << 16) | (rx[1] << 8) | rx[2];
    return 0;
}

/* ----------------------------------------------------------------
 * MTD operations
 * --------------------------------------------------------------- */

/**
 * w25q32_mtd_read() - MTD read callback
 */
static int w25q32_mtd_read(struct mtd_info *mtd, loff_t from, size_t len,
                            size_t *retlen, u_char *buf)
{
    struct w25q32_flash *flash = mtd->priv;
    u8 cmd[4];
    int ret;

    if (from + len > mtd->size)
        return -EINVAL;

    mutex_lock(&flash->lock);

    ret = pm_runtime_resume_and_get(&flash->spi->dev);
    if (ret < 0)
        goto out;

    ret = w25q32_wait_till_ready(flash);
    if (ret)
        goto put_pm;

    cmd[0] = W25Q32_CMD_READ;
    cmd[1] = (from >> 16) & 0xFF;
    cmd[2] = (from >> 8)  & 0xFF;
    cmd[3] = (from)       & 0xFF;

    ret = w25q32_spi_read(flash, cmd, 4, buf, len);
    if (!ret)
        *retlen = len;

put_pm:
    pm_runtime_mark_last_busy(&flash->spi->dev);
    pm_runtime_put_autosuspend(&flash->spi->dev);
out:
    mutex_unlock(&flash->lock);
    return ret;
}

/**
 * w25q32_mtd_write() - MTD write callback (page-aligned)
 */
static int w25q32_mtd_write(struct mtd_info *mtd, loff_t to, size_t len,
                             size_t *retlen, const u_char *buf)
{
    struct w25q32_flash *flash = mtd->priv;
    size_t written = 0;
    int ret;

    if (to + len > mtd->size)
        return -EINVAL;

    mutex_lock(&flash->lock);

    ret = pm_runtime_resume_and_get(&flash->spi->dev);
    if (ret < 0)
        goto out;

    while (written < len) {
        size_t page_off  = (to + written) % W25Q32_PAGE_SIZE;
        size_t page_left = W25Q32_PAGE_SIZE - page_off;
        size_t chunk     = min(page_left, len - written);
        u8 *tx;

        ret = w25q32_wait_till_ready(flash);
        if (ret)
            break;

        ret = w25q32_write_enable(flash);
        if (ret)
            break;

        /* Build cmd + data in scratch buffer */
        tx    = flash->buf;
        tx[0] = W25Q32_CMD_PP;
        tx[1] = ((to + written) >> 16) & 0xFF;
        tx[2] = ((to + written) >> 8)  & 0xFF;
        tx[3] = ((to + written))       & 0xFF;
        memcpy(&tx[4], buf + written, chunk);

        ret = w25q32_spi_write(flash, tx, 4 + chunk);
        if (ret)
            break;

        written += chunk;
    }

    *retlen = written;

    pm_runtime_mark_last_busy(&flash->spi->dev);
    pm_runtime_put_autosuspend(&flash->spi->dev);
out:
    mutex_unlock(&flash->lock);
    return ret;
}

/**
 * w25q32_mtd_erase() - MTD erase callback (sector erase, 4KB granularity)
 */
static int w25q32_mtd_erase(struct mtd_info *mtd, struct erase_info *instr)
{
    struct w25q32_flash *flash = mtd->priv;
    loff_t addr  = instr->addr;
    size_t len   = instr->len;
    int ret;

    if (addr + len > mtd->size)
        return -EINVAL;
    if (addr & (W25Q32_SECTOR_SIZE - 1))
        return -EINVAL;

    mutex_lock(&flash->lock);

    ret = pm_runtime_resume_and_get(&flash->spi->dev);
    if (ret < 0)
        goto out;

    while (len > 0) {
        u8 cmd[4];

        ret = w25q32_wait_till_ready(flash);
        if (ret)
            break;

        ret = w25q32_write_enable(flash);
        if (ret)
            break;

        cmd[0] = W25Q32_CMD_SE;
        cmd[1] = (addr >> 16) & 0xFF;
        cmd[2] = (addr >> 8)  & 0xFF;
        cmd[3] =  addr        & 0xFF;

        ret = w25q32_spi_write(flash, cmd, 4);
        if (ret)
            break;

        addr += W25Q32_SECTOR_SIZE;
        len  -= W25Q32_SECTOR_SIZE;
    }

    pm_runtime_mark_last_busy(&flash->spi->dev);
    pm_runtime_put_autosuspend(&flash->spi->dev);
out:
    mutex_unlock(&flash->lock);
    return ret;
}

/* ----------------------------------------------------------------
 * MTD partition layout
 * --------------------------------------------------------------- */
static const struct mtd_partition w25q32_partitions[] = {
    {
        .name   = "bootloader",
        .offset = 0,
        .size   = 256 * 1024,   /* 256KB */
    },
    {
        .name   = "env",
        .offset = 256 * 1024,
        .size   = 64 * 1024,    /* 64KB */
    },
    {
        .name   = "filesystem",
        .offset = 320 * 1024,
        .size   = MTDPART_SIZ_FULL,
    },
};

/* ----------------------------------------------------------------
 * Power management
 * --------------------------------------------------------------- */
static int w25q32_runtime_suspend(struct device *dev)
{
    struct spi_device *spi = to_spi_device(dev);
    struct w25q32_flash *flash = spi_get_drvdata(spi);
    u8 cmd = W25Q32_CMD_DP;

    dev_dbg(dev, "runtime suspend: entering deep power down\n");
    return w25q32_spi_write(flash, &cmd, 1);
}

static int w25q32_runtime_resume(struct device *dev)
{
    struct spi_device *spi = to_spi_device(dev);
    struct w25q32_flash *flash = spi_get_drvdata(spi);
    u8 cmd = W25Q32_CMD_RES;

    dev_dbg(dev, "runtime resume: releasing from deep power down\n");
    w25q32_spi_write(flash, &cmd, 1);
    udelay(30); /* tRES1 = 3us max, use 30us for safety */
    return 0;
}

static const struct dev_pm_ops w25q32_pm_ops = {
    SET_RUNTIME_PM_OPS(w25q32_runtime_suspend, w25q32_runtime_resume, NULL)
};

/* ----------------------------------------------------------------
 * Probe / Remove
 * --------------------------------------------------------------- */
static int w25q32_probe(struct spi_device *spi)
{
    struct w25q32_flash *flash;
    u32 jedec_id;
    int ret;

    flash = devm_kzalloc(&spi->dev, sizeof(*flash), GFP_KERNEL);
    if (!flash)
        return -ENOMEM;

    flash->buf = devm_kmalloc(&spi->dev, W25Q32_PAGE_SIZE + 4, GFP_KERNEL);
    if (!flash->buf)
        return -ENOMEM;

    flash->spi = spi;
    mutex_init(&flash->lock);
    spi_set_drvdata(spi, flash);

    spi->mode = SPI_MODE_0;
    spi->max_speed_hz = 80000000;  /* 80 MHz max read speed */
    ret = spi_setup(spi);
    if (ret) {
        dev_err(&spi->dev, "SPI setup failed: %d\n", ret);
        return ret;
    }

    /* Verify JEDEC ID */
    ret = w25q32_read_jedec_id(flash, &jedec_id);
    if (ret) {
        dev_err(&spi->dev, "JEDEC ID read failed: %d\n", ret);
        return ret;
    }
    if (jedec_id != W25Q32_JEDEC_ID) {
        dev_warn(&spi->dev, "unexpected JEDEC ID 0x%06x (expected 0x%06x)\n",
                 jedec_id, W25Q32_JEDEC_ID);
    }
    dev_info(&spi->dev, "W25Q32 found, JEDEC ID=0x%06x\n", jedec_id);

    /* Setup MTD */
    flash->mtd.dev.parent  = &spi->dev;
    flash->mtd.priv        = flash;
    flash->mtd.name        = "w25q32";
    flash->mtd.type        = MTD_NORFLASH;
    flash->mtd.flags       = MTD_CAP_NORFLASH;
    flash->mtd.size        = W25Q32_TOTAL_SIZE;
    flash->mtd.erasesize   = W25Q32_SECTOR_SIZE;
    flash->mtd.writesize   = 1;
    flash->mtd.writebufsize = W25Q32_PAGE_SIZE;
    flash->mtd._read       = w25q32_mtd_read;
    flash->mtd._write      = w25q32_mtd_write;
    flash->mtd._erase      = w25q32_mtd_erase;

    ret = mtd_device_register(&flash->mtd, w25q32_partitions,
                               ARRAY_SIZE(w25q32_partitions));
    if (ret) {
        dev_err(&spi->dev, "MTD register failed: %d\n", ret);
        return ret;
    }

    /* Runtime PM */
    pm_runtime_set_autosuspend_delay(&spi->dev, W25Q32_AUTOSUSPEND_DELAY_MS);
    pm_runtime_use_autosuspend(&spi->dev);
    pm_runtime_enable(&spi->dev);

    dev_info(&spi->dev, "W25Q32 %dMB NOR flash registered\n",
             W25Q32_TOTAL_SIZE >> 20);
    return 0;
}

static void w25q32_remove(struct spi_device *spi)
{
    struct w25q32_flash *flash = spi_get_drvdata(spi);

    pm_runtime_disable(&spi->dev);
    mtd_device_unregister(&flash->mtd);
    dev_info(&spi->dev, "W25Q32 driver removed\n");
}

/* ----------------------------------------------------------------
 * Device Tree matching
 * --------------------------------------------------------------- */
static const struct of_device_id w25q32_of_match[] = {
    { .compatible = "winbond,w25q32" },
    { .compatible = "jedec,spi-nor"  },
    { }
};
MODULE_DEVICE_TABLE(of, w25q32_of_match);

static const struct spi_device_id w25q32_id[] = {
    { "w25q32", 0 },
    { }
};
MODULE_DEVICE_TABLE(spi, w25q32_id);

static struct spi_driver w25q32_driver = {
    .driver = {
        .name           = "w25q32",
        .of_match_table = w25q32_of_match,
        .pm             = &w25q32_pm_ops,
    },
    .probe    = w25q32_probe,
    .remove   = w25q32_remove,
    .id_table = w25q32_id,
};

module_spi_driver(w25q32_driver);

MODULE_AUTHOR("BSP Team");
MODULE_DESCRIPTION("W25Q32 SPI NOR Flash driver for QEMU ARM64");
MODULE_LICENSE("GPL v2");
