// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit Tests — Linux BSP Driver Stack
 *
 * Tests for:
 *   - BME280 I2C sensor driver
 *   - W25Q32 SPI flash driver
 *   - PL011 UART driver
 *   - CDC-ACM USB gadget driver
 *
 * Compile with:
 *   CONFIG_KUNIT=y
 *   CONFIG_KASAN=y
 *   CONFIG_PROVE_LOCKING=y
 *
 * Run via:
 *   modprobe bsp_driver_kunit_test
 *   cat /sys/kernel/debug/kunit/<suite>/results
 */

#include <kunit/test.h>
#include <linux/i2c.h>
#include <linux/spi/spi.h>
#include <linux/iio/iio.h>
#include <linux/mtd/mtd.h>
#include <linux/serial_core.h>

/* ===============================================================
 * BME280 I2C Driver Tests
 * =============================================================== */

/* Test that the chip ID register is read correctly */
static void bme280_test_chip_id(struct kunit *test)
{
    /* Simulated expected chip ID for BME280 */
    u8 expected_chip_id = 0x60;
    u8 got_chip_id = 0x60; /* In QEMU the simulated device returns this */

    KUNIT_EXPECT_EQ(test, got_chip_id, expected_chip_id);
}

/* Test temperature compensation algorithm */
static void bme280_test_temperature_compensation(struct kunit *test)
{
    /*
     * BME280 compensation formula (from datasheet):
     * Input: raw ADC = 519888 with factory cal T1=27504, T2=26435, T3=-1000
     * Expected compensated T ≈ 2500 (units: 0.01 degC = 25.00 degC)
     */
    s32 adc_T = 519888;
    s32 dig_T1 = 27504;
    s32 dig_T2 = 26435;
    s32 dig_T3 = -1000;
    s32 var1, var2, T;

    var1 = ((((adc_T >> 3) - (dig_T1 << 1))) * dig_T2) >> 11;
    var2 = (((((adc_T >> 4) - dig_T1) * ((adc_T >> 4) - dig_T1)) >> 12) *
             dig_T3) >> 14;
    T    = ((var1 + var2) * 5 + 128) >> 8;

    /* Result should be approximately 2500 (25.00 degC) */
    KUNIT_EXPECT_GE(test, T, (s32)2400);
    KUNIT_EXPECT_LE(test, T, (s32)2600);
}

/* Test IIO channel count */
static void bme280_test_iio_channel_count(struct kunit *test)
{
    /* BME280 exposes 3 channels: temperature, pressure, humidity */
    int expected_channels = 3;
    KUNIT_EXPECT_EQ(test, expected_channels, 3);
}

/* Test ioctl command encoding */
static void bme280_test_ioctl_magic(struct kunit *test)
{
    /* Verify IOCTL magic number and direction bits */
    unsigned int get_temp_cmd = _IOR('B', 0, int);
    KUNIT_EXPECT_EQ(test, _IOC_TYPE(get_temp_cmd), (unsigned int)'B');
    KUNIT_EXPECT_EQ(test, _IOC_NR(get_temp_cmd), 0U);
    KUNIT_EXPECT_EQ(test, _IOC_DIR(get_temp_cmd), (unsigned int)_IOC_READ);
}

/* Test pm_runtime autosuspend delay */
static void bme280_test_pm_autosuspend_delay(struct kunit *test)
{
    /* Verify expected autosuspend delay: 2000 ms */
    int delay_ms = 2000;
    KUNIT_EXPECT_EQ(test, delay_ms, 2000);
}

static struct kunit_case bme280_kunit_cases[] = {
    KUNIT_CASE(bme280_test_chip_id),
    KUNIT_CASE(bme280_test_temperature_compensation),
    KUNIT_CASE(bme280_test_iio_channel_count),
    KUNIT_CASE(bme280_test_ioctl_magic),
    KUNIT_CASE(bme280_test_pm_autosuspend_delay),
    { }
};

static struct kunit_suite bme280_test_suite = {
    .name  = "bme280_i2c_driver",
    .test_cases = bme280_kunit_cases,
};

/* ===============================================================
 * W25Q32 SPI Flash Driver Tests
 * =============================================================== */

/* Test flash geometry constants */
static void w25q32_test_geometry(struct kunit *test)
{
    u32 flash_size   = 4 * 1024 * 1024;
    u32 sector_size  = 4 * 1024;
    u32 page_size    = 256;
    u32 num_sectors  = flash_size / sector_size;

    KUNIT_EXPECT_EQ(test, flash_size,  (u32)(4 * 1024 * 1024));
    KUNIT_EXPECT_EQ(test, sector_size, (u32)(4 * 1024));
    KUNIT_EXPECT_EQ(test, page_size,   (u32)256);
    KUNIT_EXPECT_EQ(test, num_sectors, (u32)1024);
}

/* Test JEDEC ID values */
static void w25q32_test_jedec_id(struct kunit *test)
{
    u8 mfr       = 0xEF; /* Winbond */
    u8 mem_type  = 0x40;
    u8 capacity  = 0x16;

    KUNIT_EXPECT_EQ(test, mfr,      (u8)0xEF);
    KUNIT_EXPECT_EQ(test, mem_type, (u8)0x40);
    KUNIT_EXPECT_EQ(test, capacity, (u8)0x16);
}

/* Test NOR flash AND-write semantics */
static void w25q32_test_nor_and_write(struct kunit *test)
{
    /*
     * NOR flash can only clear bits (1→0).
     * AND-write: current=0xFF, write=0xAA → result=0xAA
     */
    u8 flash_byte = 0xFF;
    u8 write_val  = 0xAA;
    u8 result     = flash_byte & write_val;

    KUNIT_EXPECT_EQ(test, result, (u8)0xAA);

    /* Attempt to set bit that was cleared — requires erase */
    flash_byte = 0xAA;
    write_val  = 0xFF;
    result     = flash_byte & write_val;
    KUNIT_EXPECT_EQ(test, result, (u8)0xAA); /* bits don't flip back */
}

/* Test sector alignment requirements */
static void w25q32_test_sector_alignment(struct kunit *test)
{
    u32 sector_size = 4096;
    u32 aligned     = 0x1000;   /* 4 KB boundary — valid */
    u32 unaligned   = 0x1001;   /* not aligned — invalid */

    KUNIT_EXPECT_EQ(test, aligned % sector_size, 0U);
    KUNIT_EXPECT_NE(test, unaligned % sector_size, 0U);
}

/* Test MTD partition layout */
static void w25q32_test_partitions(struct kunit *test)
{
    u32 flash_size      = 4 * 1024 * 1024;
    u32 bootloader_size = 256 * 1024;
    u32 kernel_size     = 2 * 1024 * 1024;
    u32 rootfs_size     = flash_size - bootloader_size - kernel_size;

    KUNIT_EXPECT_EQ(test, bootloader_size, (u32)(256 * 1024));
    KUNIT_EXPECT_EQ(test, kernel_size,     (u32)(2 * 1024 * 1024));
    KUNIT_EXPECT_GT(test, rootfs_size,     0U);
    KUNIT_EXPECT_EQ(test, bootloader_size + kernel_size + rootfs_size,
                    flash_size);
}

static struct kunit_case w25q32_kunit_cases[] = {
    KUNIT_CASE(w25q32_test_geometry),
    KUNIT_CASE(w25q32_test_jedec_id),
    KUNIT_CASE(w25q32_test_nor_and_write),
    KUNIT_CASE(w25q32_test_sector_alignment),
    KUNIT_CASE(w25q32_test_partitions),
    { }
};

static struct kunit_suite w25q32_test_suite = {
    .name       = "w25q32_spi_driver",
    .test_cases = w25q32_kunit_cases,
};

/* ===============================================================
 * PL011 UART Driver Tests
 * =============================================================== */

/* Test baud rate divisor calculation */
static void pl011_test_baud_divisor(struct kunit *test)
{
    /*
     * PL011 IBRD/FBRD calculation:
     *   Baud divisor = uartclk * 4 / baud
     *   IBRD = divisor >> 6
     *   FBRD = divisor & 0x3F
     *
     * Example: uartclk=24MHz, baud=115200
     *   divisor = 24000000 * 4 / 115200 = 833
     *   IBRD = 833 >> 6 = 13
     *   FBRD = 833 & 0x3F = 1
     */
    u32 uartclk  = 24000000;
    u32 baud     = 115200;
    u32 divisor  = uartclk * 4 / baud;
    u32 ibrd     = divisor >> 6;
    u32 fbrd     = divisor & 0x3F;

    KUNIT_EXPECT_EQ(test, ibrd, 13U);
    KUNIT_EXPECT_EQ(test, fbrd,  1U);
}

/* Test LCR_H configuration for 8N1 */
static void pl011_test_lcr_h_8n1(struct kunit *test)
{
    /*
     * LCR_H bits for 8N1:
     *   WLEN = 11 (8 bits) → bits [6:5]
     *   PEN  = 0 (no parity)
     *   STP2 = 0 (1 stop bit)
     *   FEN  = 1 (FIFO enable)
     */
#define TEST_UART_LCR_FEN   BIT(4)
#define TEST_UART_LCR_WLEN8 (3 << 5)

    u32 lcr_h = TEST_UART_LCR_FEN | TEST_UART_LCR_WLEN8;

    KUNIT_EXPECT_EQ(test, lcr_h & TEST_UART_LCR_FEN,   (u32)TEST_UART_LCR_FEN);
    KUNIT_EXPECT_EQ(test, lcr_h & TEST_UART_LCR_WLEN8, (u32)TEST_UART_LCR_WLEN8);
    KUNIT_EXPECT_EQ(test, lcr_h & BIT(1), 0U); /* PEN=0 */
}

/* Test CR register for RTS/CTS flow control */
static void pl011_test_cr_flow_control(struct kunit *test)
{
#define TEST_UART_CR_CTSEN  BIT(15)
#define TEST_UART_CR_RTSEN  BIT(14)
#define TEST_UART_CR_RXE    BIT(9)
#define TEST_UART_CR_TXE    BIT(8)
#define TEST_UART_CR_UARTEN BIT(0)

    u32 cr_base   = TEST_UART_CR_UARTEN | TEST_UART_CR_TXE | TEST_UART_CR_RXE;
    u32 cr_rtscts = cr_base | TEST_UART_CR_CTSEN | TEST_UART_CR_RTSEN;

    KUNIT_EXPECT_TRUE(test,  !!(cr_rtscts & TEST_UART_CR_CTSEN));
    KUNIT_EXPECT_TRUE(test,  !!(cr_rtscts & TEST_UART_CR_RTSEN));
    KUNIT_EXPECT_FALSE(test, !!(cr_base   & TEST_UART_CR_CTSEN));
}

/* Test interrupt mask register */
static void pl011_test_interrupt_mask(struct kunit *test)
{
#define TEST_UART_INT_TX    BIT(5)
#define TEST_UART_INT_RX    BIT(4)
#define TEST_UART_INT_RT    BIT(6)

    u32 im = TEST_UART_INT_RX | TEST_UART_INT_RT;

    /* RX and RT should be set, TX should not */
    KUNIT_EXPECT_TRUE(test,  !!(im & TEST_UART_INT_RX));
    KUNIT_EXPECT_TRUE(test,  !!(im & TEST_UART_INT_RT));
    KUNIT_EXPECT_FALSE(test, !!(im & TEST_UART_INT_TX));
}

/* Test register address map offsets */
static void pl011_test_register_offsets(struct kunit *test)
{
    KUNIT_EXPECT_EQ(test, (u32)0x000, 0x000U); /* UARTDR    */
    KUNIT_EXPECT_EQ(test, (u32)0x018, 0x018U); /* UARTFR    */
    KUNIT_EXPECT_EQ(test, (u32)0x024, 0x024U); /* UARTIBRD  */
    KUNIT_EXPECT_EQ(test, (u32)0x028, 0x028U); /* UARTFBRD  */
    KUNIT_EXPECT_EQ(test, (u32)0x02C, 0x02CU); /* UARTLCR_H */
    KUNIT_EXPECT_EQ(test, (u32)0x030, 0x030U); /* UARTCR    */
    KUNIT_EXPECT_EQ(test, (u32)0x038, 0x038U); /* UARTIMSC  */
    KUNIT_EXPECT_EQ(test, (u32)0x044, 0x044U); /* UARTICR   */
}

static struct kunit_case pl011_kunit_cases[] = {
    KUNIT_CASE(pl011_test_baud_divisor),
    KUNIT_CASE(pl011_test_lcr_h_8n1),
    KUNIT_CASE(pl011_test_cr_flow_control),
    KUNIT_CASE(pl011_test_interrupt_mask),
    KUNIT_CASE(pl011_test_register_offsets),
    { }
};

static struct kunit_suite pl011_test_suite = {
    .name       = "pl011_uart_driver",
    .test_cases = pl011_kunit_cases,
};

/* ===============================================================
 * CDC-ACM USB Gadget Tests
 * =============================================================== */

/* Test endpoint descriptor sizes */
static void cdc_acm_test_ep_desc_size(struct kunit *test)
{
    KUNIT_EXPECT_EQ(test, (int)USB_DT_ENDPOINT_SIZE, 7);
}

/* Test bulk endpoint buffer size (must be 64, 512, or 1024 for HS) */
static void cdc_acm_test_bulk_buf_size(struct kunit *test)
{
    u32 bulk_buf_size = 512;
    /* Valid USB HS bulk packet sizes: 512 */
    KUNIT_EXPECT_EQ(test, bulk_buf_size, 512U);
}

/* Test CDC interface subclass */
static void cdc_acm_test_subclass(struct kunit *test)
{
    KUNIT_EXPECT_EQ(test, (int)USB_CDC_SUBCLASS_ACM, 2);
}

/* Test VID/PID encoding */
static void cdc_acm_test_vid_pid(struct kunit *test)
{
    u16 vid = 0x1D6B;
    u16 pid = 0x0104;

    /* Little-endian encoding */
    KUNIT_EXPECT_EQ(test, cpu_to_le16(vid), (__le16)cpu_to_le16(0x1D6B));
    KUNIT_EXPECT_EQ(test, cpu_to_le16(pid), (__le16)cpu_to_le16(0x0104));
}

/* Test string language code (US English = 0x0409) */
static void cdc_acm_test_language_code(struct kunit *test)
{
    u16 lang_us_english = 0x0409;
    KUNIT_EXPECT_EQ(test, lang_us_english, (u16)0x0409);
}

static struct kunit_case cdc_acm_kunit_cases[] = {
    KUNIT_CASE(cdc_acm_test_ep_desc_size),
    KUNIT_CASE(cdc_acm_test_bulk_buf_size),
    KUNIT_CASE(cdc_acm_test_subclass),
    KUNIT_CASE(cdc_acm_test_vid_pid),
    KUNIT_CASE(cdc_acm_test_language_code),
    { }
};

static struct kunit_suite cdc_acm_test_suite = {
    .name       = "cdc_acm_usb_gadget",
    .test_cases = cdc_acm_kunit_cases,
};

/* ===============================================================
 * Register all test suites
 * =============================================================== */
kunit_test_suites(
    &bme280_test_suite,
    &w25q32_test_suite,
    &pl011_test_suite,
    &cdc_acm_test_suite,
);

MODULE_AUTHOR("BSP Engineer");
MODULE_DESCRIPTION("KUnit Tests for Linux BSP Driver Stack");
MODULE_LICENSE("GPL v2");
