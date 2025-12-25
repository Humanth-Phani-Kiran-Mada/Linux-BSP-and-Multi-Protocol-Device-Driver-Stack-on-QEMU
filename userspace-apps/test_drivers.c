/*
 * BSP Driver Stack — Userspace Test Applications
 * =================================================
 *
 * Compile (on ARM64 target or cross-compiled):
 *
 *   aarch64-linux-gnu-gcc -o test_bme280 test_bme280.c
 *   aarch64-linux-gnu-gcc -o test_w25q32 test_w25q32.c
 *   aarch64-linux-gnu-gcc -o test_uart   test_uart.c
 *   aarch64-linux-gnu-gcc -o test_usb    test_usb.c
 *
 * Or build all:
 *   make -C userspace-apps CROSS_COMPILE=aarch64-linux-gnu-
 */

/* ============================================================
 * test_bme280.c — BME280 I2C Sensor
 * ============================================================ */
#ifdef TEST_BME280

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <errno.h>
#include <string.h>

#define BME280_I2C_ADDR     0x76
#define I2C_DEV             "/dev/i2c-0"
#define BME280_CDEV         "/dev/bme280_sim"

/* ioctl commands matching the kernel driver */
#define BME280_IOCTL_MAGIC      'B'
#define BME280_IOCTL_GET_TEMP   _IOR(BME280_IOCTL_MAGIC, 0, int)
#define BME280_IOCTL_GET_PRESS  _IOR(BME280_IOCTL_MAGIC, 1, int)
#define BME280_IOCTL_GET_HUM    _IOR(BME280_IOCTL_MAGIC, 2, int)

/* Read sensor via ioctl on character device */
static int test_bme280_cdev(void)
{
    int fd, ret;
    int temp, press, hum;

    fd = open(BME280_CDEV, O_RDONLY);
    if (fd < 0) {
        perror("open /dev/bme280_sim");
        return -1;
    }

    ret = ioctl(fd, BME280_IOCTL_GET_TEMP, &temp);
    if (ret < 0) { perror("ioctl TEMP"); close(fd); return -1; }

    ret = ioctl(fd, BME280_IOCTL_GET_PRESS, &press);
    if (ret < 0) { perror("ioctl PRESS"); close(fd); return -1; }

    ret = ioctl(fd, BME280_IOCTL_GET_HUM, &hum);
    if (ret < 0) { perror("ioctl HUM"); close(fd); return -1; }

    printf("=== BME280 Sensor Readings (via ioctl) ===\n");
    printf("  Temperature : %d.%02d °C\n", temp / 100, temp % 100);
    printf("  Pressure    : %d Pa\n", press);
    printf("  Humidity    : %d %%RH\n", hum);

    close(fd);
    return 0;
}

/* Read sensor via IIO sysfs interface */
static void test_bme280_iio(void)
{
    const char *iio_base = "/sys/bus/iio/devices/iio:device0";
    char path[256], buf[64];
    FILE *f;

    printf("\n=== BME280 IIO sysfs interface ===\n");

    /* Temperature */
    snprintf(path, sizeof(path), "%s/in_temp_raw", iio_base);
    f = fopen(path, "r");
    if (f) {
        fgets(buf, sizeof(buf), f);
        fclose(f);
        printf("  in_temp_raw    : %s", buf);
    }

    snprintf(path, sizeof(path), "%s/in_temp_scale", iio_base);
    f = fopen(path, "r");
    if (f) {
        fgets(buf, sizeof(buf), f);
        fclose(f);
        printf("  in_temp_scale  : %s", buf);
    }

    /* Pressure */
    snprintf(path, sizeof(path), "%s/in_pressure_raw", iio_base);
    f = fopen(path, "r");
    if (f) {
        fgets(buf, sizeof(buf), f);
        fclose(f);
        printf("  in_pressure_raw: %s", buf);
    }

    /* Humidity */
    snprintf(path, sizeof(path), "%s/in_humidityrelative_raw", iio_base);
    f = fopen(path, "r");
    if (f) {
        fgets(buf, sizeof(buf), f);
        fclose(f);
        printf("  in_humidity_raw: %s", buf);
    }
}

/* Check runtime PM state */
static void test_bme280_pm(void)
{
    const char *pm_path =
        "/sys/bus/i2c/devices/0-0076/power/runtime_status";
    FILE *f;
    char buf[64];

    printf("\n=== BME280 Runtime PM ===\n");
    f = fopen(pm_path, "r");
    if (f) {
        fgets(buf, sizeof(buf), f);
        fclose(f);
        printf("  runtime_status: %s", buf);
    } else {
        printf("  (path not found: %s)\n", pm_path);
    }
}

int main(void)
{
    printf("BME280 I2C Sensor Test\n");
    printf("======================\n\n");

    test_bme280_cdev();
    test_bme280_iio();
    test_bme280_pm();

    return 0;
}
#endif /* TEST_BME280 */


/* ============================================================
 * test_w25q32.c — W25Q32 SPI Flash via MTD
 * ============================================================ */
#ifdef TEST_W25Q32

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <sys/ioctl.h>
#include <mtd/mtd-user.h>

#define MTD_DEV "/dev/mtd0"

static int test_mtd_info(void)
{
    int fd;
    struct mtd_info_user info;

    fd = open(MTD_DEV, O_RDONLY);
    if (fd < 0) { perror("open " MTD_DEV); return -1; }

    if (ioctl(fd, MEMGETINFO, &info) < 0) {
        perror("MEMGETINFO");
        close(fd);
        return -1;
    }

    printf("=== MTD Device Info (/dev/mtd0) ===\n");
    printf("  Type       : %u\n", info.type);
    printf("  Size       : %u bytes (%u KB)\n",
           info.size, info.size / 1024);
    printf("  Erase size : %u bytes (%u KB)\n",
           info.erasesize, info.erasesize / 1024);
    printf("  Write size : %u\n", info.writesize);

    close(fd);
    return 0;
}

static int test_mtd_erase_write_read(void)
{
    int fd;
    struct erase_info_user erase;
    char write_buf[512];
    char read_buf[512];

    printf("\n=== MTD Erase / Write / Read Test ===\n");

    fd = open(MTD_DEV, O_RDWR);
    if (fd < 0) { perror("open " MTD_DEV); return -1; }

    /* Erase first sector */
    erase.start  = 0;
    erase.length = 4096;
    printf("  Erasing sector 0 (offset 0x%x, len %u)...\n",
           erase.start, erase.length);
    if (ioctl(fd, MEMERASE, &erase) < 0) {
        perror("MEMERASE");
        close(fd);
        return -1;
    }
    printf("  Erase OK\n");

    /* Write test pattern */
    memset(write_buf, 0xA5, sizeof(write_buf));
    snprintf(write_buf, sizeof(write_buf),
             "W25Q32 SPI Flash Test — BSP Driver Stack\n");

    lseek(fd, 0, SEEK_SET);
    if (write(fd, write_buf, sizeof(write_buf)) != sizeof(write_buf)) {
        perror("write");
        close(fd);
        return -1;
    }
    printf("  Write OK (%zu bytes)\n", sizeof(write_buf));

    /* Read back and verify */
    lseek(fd, 0, SEEK_SET);
    if (read(fd, read_buf, sizeof(read_buf)) != sizeof(read_buf)) {
        perror("read");
        close(fd);
        return -1;
    }

    if (memcmp(write_buf, read_buf, sizeof(read_buf)) == 0) {
        printf("  Read-back PASS ✓\n");
        printf("  Data: %.40s...\n", read_buf);
    } else {
        printf("  Read-back FAIL ✗\n");
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

int main(void)
{
    printf("W25Q32 SPI Flash MTD Test\n");
    printf("=========================\n\n");

    test_mtd_info();
    test_mtd_erase_write_read();

    printf("\nMount FAT filesystem on mtdblock0:\n");
    printf("  mkdosfs /dev/mtdblock0\n");
    printf("  mount /dev/mtdblock0 /mnt/flash\n");

    return 0;
}
#endif /* TEST_W25Q32 */


/* ============================================================
 * test_uart.c — PL011 UART
 * ============================================================ */
#ifdef TEST_UART

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <string.h>
#include <errno.h>

#define UART_DEV "/dev/ttyPL0"

static int uart_configure(int fd, speed_t baud)
{
    struct termios tty;

    if (tcgetattr(fd, &tty) < 0) {
        perror("tcgetattr");
        return -1;
    }

    cfsetospeed(&tty, baud);
    cfsetispeed(&tty, baud);

    /* 8N1 */
    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |=  CS8;

    /* Hardware flow control */
    tty.c_cflag |= CRTSCTS;

    /* Raw mode */
    tty.c_lflag &= ~(ICANON | ECHO | ECHOE | ISIG);
    tty.c_iflag &= ~(IXON | IXOFF | IXANY);
    tty.c_oflag &= ~OPOST;

    tty.c_cc[VTIME] = 10; /* 1 second timeout */
    tty.c_cc[VMIN]  = 0;

    if (tcsetattr(fd, TCSANOW, &tty) < 0) {
        perror("tcsetattr");
        return -1;
    }
    return 0;
}

int main(void)
{
    int fd, ret;
    const char *msg = "Hello from BSP UART driver test!\n";
    char buf[256];

    printf("PL011 UART Test\n");
    printf("===============\n\n");

    fd = open(UART_DEV, O_RDWR | O_NOCTTY | O_SYNC);
    if (fd < 0) {
        perror("open " UART_DEV);
        return 1;
    }
    printf("  Opened %s\n", UART_DEV);

    if (uart_configure(fd, B115200) < 0) {
        close(fd);
        return 1;
    }
    printf("  Configured 115200 8N1 with RTS/CTS\n");

    ret = write(fd, msg, strlen(msg));
    printf("  TX: wrote %d bytes: '%s'\n", ret, msg);

    ret = read(fd, buf, sizeof(buf) - 1);
    if (ret > 0) {
        buf[ret] = '\0';
        printf("  RX: received %d bytes: '%s'\n", ret, buf);
    } else {
        printf("  RX: no echo (normal for loopback-less QEMU)\n");
    }

    close(fd);
    return 0;
}
#endif /* TEST_UART */


/* ============================================================
 * test_usb.c — CDC-ACM USB Gadget
 * ============================================================ */
#ifdef TEST_USB

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <termios.h>

#define ACM_DEV "/dev/ttyACM0"

/* Configure USB ACM gadget via configfs */
static void print_configfs_setup(void)
{
    printf("=== USB Gadget configfs Setup ===\n\n");
    printf("# Run these commands as root inside QEMU:\n\n");
    printf("modprobe usb_f_acm\n");
    printf("modprobe libcomposite\n");
    printf("modprobe dwc2\n\n");

    printf("GADGET=/sys/kernel/config/usb_gadget/acm_gadget\n");
    printf("mkdir -p $GADGET\n");
    printf("cd $GADGET\n\n");

    printf("# Device descriptors\n");
    printf("echo 0x1D6B > idVendor\n");
    printf("echo 0x0104 > idProduct\n");
    printf("echo 0x0100 > bcdDevice\n");
    printf("echo 0x0200 > bcdUSB\n\n");

    printf("# Strings\n");
    printf("mkdir -p strings/0x409\n");
    printf("echo 'QEMU BSP Project' > strings/0x409/manufacturer\n");
    printf("echo 'CDC ACM Gadget'   > strings/0x409/product\n");
    printf("echo 'QEMU0001'         > strings/0x409/serialnumber\n\n");

    printf("# Configuration\n");
    printf("mkdir -p configs/c.1\n");
    printf("echo 250 > configs/c.1/MaxPower\n\n");

    printf("# ACM function\n");
    printf("mkdir -p functions/acm.GS0\n");
    printf("ln -s functions/acm.GS0 configs/c.1/\n\n");

    printf("# Bind to UDC (Device Controller)\n");
    printf("ls /sys/class/udc/\n");
    printf("echo <udc_name> > UDC\n\n");

    printf("# ACM device now appears as /dev/ttyACM0\n");
}

int main(void)
{
    int fd, ret;
    const char *msg = "USB CDC-ACM test from BSP gadget driver\n";
    char buf[256];

    print_configfs_setup();

    printf("=== Testing /dev/ttyACM0 ===\n\n");

    fd = open(ACM_DEV, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        perror("open " ACM_DEV);
        printf("  (Is the USB gadget configured? Run configfs setup first)\n");
        return 1;
    }
    printf("  Opened %s\n", ACM_DEV);

    ret = write(fd, msg, strlen(msg));
    printf("  TX: wrote %d bytes\n", ret);

    ret = read(fd, buf, sizeof(buf) - 1);
    if (ret > 0) {
        buf[ret] = '\0';
        printf("  RX: received %d bytes: '%s'\n", ret, buf);
    } else {
        printf("  RX: nothing received\n");
    }

    close(fd);
    return 0;
}
#endif /* TEST_USB */


/* ============================================================
 * test_ftrace.sh — ftrace tracing helper
 *
 * Source this script or run it as root inside QEMU.
 * ============================================================ */
#ifdef FTRACE_SCRIPT
/*
#!/bin/bash
# ftrace function tracing for BSP drivers

TRACEFS=/sys/kernel/debug/tracing

echo "=== Enabling ftrace function tracing ==="

# Clear previous trace
echo 0 > $TRACEFS/tracing_on
echo > $TRACEFS/trace

# Set tracer
echo function > $TRACEFS/current_tracer

# Filter to BSP driver functions only
echo bme280* > $TRACEFS/set_ftrace_filter
echo w25q32* >> $TRACEFS/set_ftrace_filter
echo pl011* >> $TRACEFS/set_ftrace_filter
echo cdc_acm* >> $TRACEFS/set_ftrace_filter

# Enable tracing
echo 1 > $TRACEFS/tracing_on

# Run some driver I/O (cat IIO sysfs, read MTD, etc.)
cat /sys/bus/iio/devices/iio:device0/in_temp_raw 2>/dev/null

sleep 2

# Disable and read trace
echo 0 > $TRACEFS/tracing_on
cat $TRACEFS/trace | head -50

echo "=== kprobes on probe/remove ==="
echo "p:bme280_probe bme280_probe" > $TRACEFS/kprobe_events
echo 1 > $TRACEFS/events/kprobes/enable
echo 1 > $TRACEFS/tracing_on

# Reload driver to trigger probe
modprobe -r bme280_sim
modprobe bme280_sim

echo 0 > $TRACEFS/tracing_on
cat $TRACEFS/trace | grep bme280_probe
*/
#endif /* FTRACE_SCRIPT */
