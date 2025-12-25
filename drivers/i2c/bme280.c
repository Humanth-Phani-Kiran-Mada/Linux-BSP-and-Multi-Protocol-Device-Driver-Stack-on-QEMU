// SPDX-License-Identifier: GPL-2.0
/*
 * BME280 I2C Sensor Driver (Simulated)
 * Supports temperature, pressure, humidity via IIO subsystem.
 *
 * Compatible with QEMU virtual I2C device.
 * Target: ARM64 Linux 6.6 LTS
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/regmap.h>
#include <linux/pm_runtime.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>

/* BME280 Register Map */
#define BME280_REG_CHIP_ID          0xD0
#define BME280_REG_RESET            0xE0
#define BME280_REG_STATUS           0xF3
#define BME280_REG_CTRL_MEAS        0xF4
#define BME280_REG_CTRL_HUM         0xF2
#define BME280_REG_CONFIG           0xF5
#define BME280_REG_PRESS_MSB        0xF7
#define BME280_REG_TEMP_MSB         0xFA
#define BME280_REG_HUM_MSB          0xFD

/* Calibration registers */
#define BME280_REG_CALIB_T1         0x88
#define BME280_REG_CALIB_H1         0xA1
#define BME280_REG_CALIB_H2         0xE1

/* Chip ID */
#define BME280_CHIP_ID              0x60
#define BMP280_CHIP_ID              0x58

/* Operating modes */
#define BME280_MODE_SLEEP           0x00
#define BME280_MODE_FORCED          0x01
#define BME280_MODE_NORMAL          0x03

/* Oversampling settings */
#define BME280_OSRS_SKIP            0x00
#define BME280_OSRS_1X              0x01
#define BME280_OSRS_2X              0x02
#define BME280_OSRS_4X              0x03
#define BME280_OSRS_8X              0x04
#define BME280_OSRS_16X             0x05

/* Autosuspend delay ms */
#define BME280_AUTOSUSPEND_DELAY_MS 2000

/* ioctl commands */
#define BME280_IOC_MAGIC            'b'
#define BME280_IOC_READ_TEMP        _IOR(BME280_IOC_MAGIC, 0, int32_t)
#define BME280_IOC_READ_PRESS       _IOR(BME280_IOC_MAGIC, 1, uint32_t)
#define BME280_IOC_READ_HUM         _IOR(BME280_IOC_MAGIC, 2, uint32_t)
#define BME280_IOC_SET_MODE         _IOW(BME280_IOC_MAGIC, 3, uint8_t)

/* Calibration data */
struct bme280_calib {
    u16 T1;
    s16 T2, T3;
    u16 P1;
    s16 P2, P3, P4, P5, P6, P7, P8, P9;
    u8  H1;
    s16 H2;
    u8  H3;
    s16 H4, H5;
    s8  H6;
    s32 t_fine; /* shared fine temp used for compensation */
};

/* Driver private data */
struct bme280_data {
    struct i2c_client       *client;
    struct iio_dev          *indio_dev;
    struct mutex            lock;
    struct bme280_calib     calib;

    /* Cached compensated readings */
    s32                     temp_comp;    /* 0.01 °C units */
    u32                     press_comp;   /* Pa */
    u32                     hum_comp;     /* 1/1024 %RH */

    /* char device */
    struct cdev             cdev;
    dev_t                   devt;
    struct class            *cls;

    u8                      chip_id;
    u8                      mode;
};

/* ------------------------------------------------------------------ */
/* Regmap configuration                                                 */
/* ------------------------------------------------------------------ */
static const struct regmap_range bme280_readable_ranges[] = {
    regmap_reg_range(0x88, 0xA1),
    regmap_reg_range(0xD0, 0xD0),
    regmap_reg_range(0xE1, 0xF0),
    regmap_reg_range(0xF2, 0xFF),
};

static const struct regmap_access_table bme280_readable_table = {
    .yes_ranges  = bme280_readable_ranges,
    .n_yes_ranges = ARRAY_SIZE(bme280_readable_ranges),
};

static const struct regmap_config bme280_regmap_config = {
    .reg_bits    = 8,
    .val_bits    = 8,
    .max_register = 0xFF,
    .rd_table    = &bme280_readable_table,
};

/* ------------------------------------------------------------------ */
/* Compensation formulas (from BME280 datasheet)                        */
/* ------------------------------------------------------------------ */
static s32 bme280_compensate_temp(struct bme280_calib *c, s32 adc_T)
{
    s32 var1, var2, T;

    var1 = (((adc_T >> 3) - ((s32)c->T1 << 1)) * (s32)c->T2) >> 11;
    var2 = (((((adc_T >> 4) - (s32)c->T1) *
              ((adc_T >> 4) - (s32)c->T1)) >> 12) * (s32)c->T3) >> 14;
    c->t_fine = var1 + var2;
    T = (c->t_fine * 5 + 128) >> 8;
    return T;
}

static u32 bme280_compensate_press(struct bme280_calib *c, s32 adc_P)
{
    s64 var1, var2, p;

    var1 = (s64)c->t_fine - 128000;
    var2 = var1 * var1 * (s64)c->P6;
    var2 = var2 + ((var1 * (s64)c->P5) << 17);
    var2 = var2 + ((s64)c->P4 << 35);
    var1 = ((var1 * var1 * (s64)c->P3) >> 8) +
           ((var1 * (s64)c->P2) << 12);
    var1 = (((s64)1 << 47) + var1) * (s64)c->P1 >> 33;
    if (var1 == 0)
        return 0;
    p = 1048576 - adc_P;
    p = (((p << 31) - var2) * 3125) / var1;
    var1 = ((s64)c->P9 * (p >> 13) * (p >> 13)) >> 25;
    var2 = ((s64)c->P8 * p) >> 19;
    p = ((p + var1 + var2) >> 8) + ((s64)c->P7 << 4);
    return (u32)p;
}

static u32 bme280_compensate_hum(struct bme280_calib *c, s32 adc_H)
{
    s32 x;

    x = c->t_fine - 76800;
    x = ((((adc_H << 14) - ((s32)c->H4 << 20) - ((s32)c->H5 * x)) +
          16384) >> 15) *
        (((((((x * (s32)c->H6) >> 10) *
             (((x * (s32)c->H3) >> 11) + 32768)) >> 10) + 2097152) *
          (s32)c->H2 + 8192) >> 14);
    x = x - (((((x >> 15) * (x >> 15)) >> 7) * (s32)c->H1) >> 4);
    x = clamp(x, 0, 419430400);
    return (u32)(x >> 12);
}

/* ------------------------------------------------------------------ */
/* Calibration read                                                     */
/* ------------------------------------------------------------------ */
static int bme280_read_calibration(struct bme280_data *data)
{
    struct i2c_client *client = data->client;
    u8 buf[26];
    int ret;

    /* T and P calibration: regs 0x88..0xA1 */
    ret = i2c_smbus_read_i2c_block_data(client, BME280_REG_CALIB_T1,
                                         26, buf);
    if (ret < 0)
        return ret;

    data->calib.T1 = le16_to_cpup((__le16 *)&buf[0]);
    data->calib.T2 = le16_to_cpup((__le16 *)&buf[2]);
    data->calib.T3 = le16_to_cpup((__le16 *)&buf[4]);
    data->calib.P1 = le16_to_cpup((__le16 *)&buf[6]);
    data->calib.P2 = le16_to_cpup((__le16 *)&buf[8]);
    data->calib.P3 = le16_to_cpup((__le16 *)&buf[10]);
    data->calib.P4 = le16_to_cpup((__le16 *)&buf[12]);
    data->calib.P5 = le16_to_cpup((__le16 *)&buf[14]);
    data->calib.P6 = le16_to_cpup((__le16 *)&buf[16]);
    data->calib.P7 = le16_to_cpup((__le16 *)&buf[18]);
    data->calib.P8 = le16_to_cpup((__le16 *)&buf[20]);
    data->calib.P9 = le16_to_cpup((__le16 *)&buf[22]);

    data->calib.H1 = i2c_smbus_read_byte_data(client, BME280_REG_CALIB_H1);

    /* H calibration: regs 0xE1..0xE7 */
    ret = i2c_smbus_read_i2c_block_data(client, BME280_REG_CALIB_H2,
                                         7, buf);
    if (ret < 0)
        return ret;

    data->calib.H2 = le16_to_cpup((__le16 *)&buf[0]);
    data->calib.H3 = buf[2];
    data->calib.H4 = (s16)((buf[3] << 4) | (buf[4] & 0x0F));
    data->calib.H5 = (s16)((buf[5] << 4) | (buf[4] >> 4));
    data->calib.H6 = (s8)buf[6];

    return 0;
}

/* ------------------------------------------------------------------ */
/* Trigger measurement and read raw ADC values                          */
/* ------------------------------------------------------------------ */
static int bme280_read_raw_adc(struct bme280_data *data,
                                s32 *adc_T, s32 *adc_P, s32 *adc_H)
{
    struct i2c_client *client = data->client;
    u8 buf[8];
    int ret;

    /* Set forced mode: osrs_t=1x, osrs_p=1x */
    ret = i2c_smbus_write_byte_data(client, BME280_REG_CTRL_MEAS,
                                     (BME280_OSRS_1X << 5) |
                                     (BME280_OSRS_1X << 2) |
                                     BME280_MODE_FORCED);
    if (ret)
        return ret;

    /* Wait for measurement (max 10ms for 1x oversampling) */
    usleep_range(5000, 10000);

    /* Read burst: 0xF7 to 0xFE (8 bytes) */
    ret = i2c_smbus_read_i2c_block_data(client, BME280_REG_PRESS_MSB,
                                         8, buf);
    if (ret < 0)
        return ret;

    *adc_P = (s32)((buf[0] << 12) | (buf[1] << 4) | (buf[2] >> 4));
    *adc_T = (s32)((buf[3] << 12) | (buf[4] << 4) | (buf[5] >> 4));
    *adc_H = (s32)((buf[6] << 8)  |  buf[7]);

    return 0;
}

/* ------------------------------------------------------------------ */
/* IIO channel definitions                                              */
/* ------------------------------------------------------------------ */
static const struct iio_chan_spec bme280_channels[] = {
    {
        .type        = IIO_TEMP,
        .info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
        .info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
    },
    {
        .type        = IIO_PRESSURE,
        .info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
        .info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
    },
    {
        .type        = IIO_HUMIDITYRELATIVE,
        .info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
        .info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
    },
};

static int bme280_read_raw(struct iio_dev *indio_dev,
                            struct iio_chan_spec const *chan,
                            int *val, int *val2, long mask)
{
    struct bme280_data *data = iio_priv(indio_dev);
    s32 adc_T, adc_P, adc_H;
    int ret;

    if (mask != IIO_CHAN_INFO_PROCESSED)
        return -EINVAL;

    ret = pm_runtime_resume_and_get(&data->client->dev);
    if (ret < 0)
        return ret;

    mutex_lock(&data->lock);
    ret = bme280_read_raw_adc(data, &adc_T, &adc_P, &adc_H);
    if (ret) {
        mutex_unlock(&data->lock);
        pm_runtime_mark_last_busy(&data->client->dev);
        pm_runtime_put_autosuspend(&data->client->dev);
        return ret;
    }

    data->temp_comp  = bme280_compensate_temp(&data->calib, adc_T);
    data->press_comp = bme280_compensate_press(&data->calib, adc_P);
    data->hum_comp   = bme280_compensate_hum(&data->calib, adc_H);

    switch (chan->type) {
    case IIO_TEMP:
        *val  = data->temp_comp;
        *val2 = 0;
        ret   = IIO_VAL_INT;
        break;
    case IIO_PRESSURE:
        *val  = data->press_comp >> 8; /* convert Q24.8 to Pa */
        *val2 = 0;
        ret   = IIO_VAL_INT;
        break;
    case IIO_HUMIDITYRELATIVE:
        *val  = data->hum_comp >> 10; /* Q22.10 → integer %RH */
        *val2 = 0;
        ret   = IIO_VAL_INT;
        break;
    default:
        ret = -EINVAL;
        break;
    }

    mutex_unlock(&data->lock);
    pm_runtime_mark_last_busy(&data->client->dev);
    pm_runtime_put_autosuspend(&data->client->dev);
    return ret;
}

static const struct iio_info bme280_iio_info = {
    .read_raw = bme280_read_raw,
};

/* ------------------------------------------------------------------ */
/* Character device (ioctl interface)                                   */
/* ------------------------------------------------------------------ */
static int bme280_cdev_open(struct inode *inode, struct file *filp)
{
    struct bme280_data *data =
        container_of(inode->i_cdev, struct bme280_data, cdev);
    filp->private_data = data;
    return 0;
}

static long bme280_cdev_ioctl(struct file *filp, unsigned int cmd,
                               unsigned long arg)
{
    struct bme280_data *data = filp->private_data;
    s32 adc_T, adc_P, adc_H;
    int ret;

    ret = bme280_read_raw_adc(data, &adc_T, &adc_P, &adc_H);
    if (ret)
        return ret;

    data->temp_comp  = bme280_compensate_temp(&data->calib, adc_T);
    data->press_comp = bme280_compensate_press(&data->calib, adc_P);
    data->hum_comp   = bme280_compensate_hum(&data->calib, adc_H);

    switch (cmd) {
    case BME280_IOC_READ_TEMP:
        return copy_to_user((void __user *)arg, &data->temp_comp,
                             sizeof(s32)) ? -EFAULT : 0;
    case BME280_IOC_READ_PRESS:
        return copy_to_user((void __user *)arg, &data->press_comp,
                             sizeof(u32)) ? -EFAULT : 0;
    case BME280_IOC_READ_HUM:
        return copy_to_user((void __user *)arg, &data->hum_comp,
                             sizeof(u32)) ? -EFAULT : 0;
    default:
        return -ENOTTY;
    }
}

static const struct file_operations bme280_fops = {
    .owner          = THIS_MODULE,
    .open           = bme280_cdev_open,
    .unlocked_ioctl = bme280_cdev_ioctl,
};

/* ------------------------------------------------------------------ */
/* Runtime PM callbacks                                                 */
/* ------------------------------------------------------------------ */
static int bme280_runtime_suspend(struct device *dev)
{
    struct i2c_client *client = to_i2c_client(dev);
    /* Put sensor into sleep mode */
    return i2c_smbus_write_byte_data(client, BME280_REG_CTRL_MEAS,
                                      BME280_MODE_SLEEP);
}

static int bme280_runtime_resume(struct device *dev)
{
    /* Nothing to do; measurement triggered on-demand */
    return 0;
}

static const struct dev_pm_ops bme280_pm_ops = {
    SET_RUNTIME_PM_OPS(bme280_runtime_suspend,
                       bme280_runtime_resume, NULL)
};

/* ------------------------------------------------------------------ */
/* probe / remove                                                        */
/* ------------------------------------------------------------------ */
static int bme280_probe(struct i2c_client *client)
{
    struct bme280_data *data;
    struct iio_dev *indio_dev;
    int ret;

    if (!i2c_check_functionality(client->adapter,
                                  I2C_FUNC_SMBUS_BYTE_DATA |
                                  I2C_FUNC_SMBUS_READ_I2C_BLOCK))
        return -EOPNOTSUPP;

    indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
    if (!indio_dev)
        return -ENOMEM;

    data = iio_priv(indio_dev);
    data->client    = client;
    data->indio_dev = indio_dev;
    mutex_init(&data->lock);
    i2c_set_clientdata(client, data);

    /* Verify chip ID */
    ret = i2c_smbus_read_byte_data(client, BME280_REG_CHIP_ID);
    if (ret < 0) {
        dev_err(&client->dev, "Failed to read chip ID: %d\n", ret);
        return ret;
    }
    data->chip_id = ret;
    if (data->chip_id != BME280_CHIP_ID && data->chip_id != BMP280_CHIP_ID) {
        dev_err(&client->dev, "Unexpected chip ID: 0x%02x\n", data->chip_id);
        return -ENODEV;
    }
    dev_info(&client->dev, "BME280 chip ID: 0x%02x\n", data->chip_id);

    /* Soft reset */
    i2c_smbus_write_byte_data(client, BME280_REG_RESET, 0xB6);
    msleep(5);

    /* Read humidity oversampling (write before CTRL_MEAS) */
    i2c_smbus_write_byte_data(client, BME280_REG_CTRL_HUM, BME280_OSRS_1X);

    ret = bme280_read_calibration(data);
    if (ret) {
        dev_err(&client->dev, "Failed to read calibration: %d\n", ret);
        return ret;
    }

    /* Register IIO device */
    indio_dev->name        = "bme280";
    indio_dev->info        = &bme280_iio_info;
    indio_dev->modes       = INDIO_DIRECT_MODE;
    indio_dev->channels    = bme280_channels;
    indio_dev->num_channels = ARRAY_SIZE(bme280_channels);

    ret = devm_iio_device_register(&client->dev, indio_dev);
    if (ret) {
        dev_err(&client->dev, "IIO device register failed: %d\n", ret);
        return ret;
    }

    /* Register character device */
    ret = alloc_chrdev_region(&data->devt, 0, 1, "bme280");
    if (ret)
        return ret;

    cdev_init(&data->cdev, &bme280_fops);
    data->cdev.owner = THIS_MODULE;
    ret = cdev_add(&data->cdev, data->devt, 1);
    if (ret)
        goto err_unregister_chrdev;

    data->cls = class_create("bme280");
    if (IS_ERR(data->cls)) {
        ret = PTR_ERR(data->cls);
        goto err_cdev_del;
    }
    device_create(data->cls, &client->dev, data->devt, data, "bme280");

    /* Runtime PM */
    pm_runtime_set_autosuspend_delay(&client->dev, BME280_AUTOSUSPEND_DELAY_MS);
    pm_runtime_use_autosuspend(&client->dev);
    pm_runtime_enable(&client->dev);

    dev_info(&client->dev, "BME280 driver probed successfully\n");
    return 0;

err_cdev_del:
    cdev_del(&data->cdev);
err_unregister_chrdev:
    unregister_chrdev_region(data->devt, 1);
    return ret;
}

static void bme280_remove(struct i2c_client *client)
{
    struct bme280_data *data = i2c_get_clientdata(client);

    pm_runtime_disable(&client->dev);
    pm_runtime_set_suspended(&client->dev);

    device_destroy(data->cls, data->devt);
    class_destroy(data->cls);
    cdev_del(&data->cdev);
    unregister_chrdev_region(data->devt, 1);

    dev_info(&client->dev, "BME280 driver removed\n");
}

/* ------------------------------------------------------------------ */
/* OF / ACPI match tables                                               */
/* ------------------------------------------------------------------ */
static const struct of_device_id bme280_of_match[] = {
    { .compatible = "bosch,bme280" },
    { .compatible = "bosch,bmp280" },
    { }
};
MODULE_DEVICE_TABLE(of, bme280_of_match);

static const struct i2c_device_id bme280_id[] = {
    { "bme280", 0 },
    { "bmp280", 0 },
    { }
};
MODULE_DEVICE_TABLE(i2c, bme280_id);

static struct i2c_driver bme280_driver = {
    .driver = {
        .name           = "bme280",
        .of_match_table = bme280_of_match,
        .pm             = &bme280_pm_ops,
    },
    .probe    = bme280_probe,
    .remove   = bme280_remove,
    .id_table = bme280_id,
};

module_i2c_driver(bme280_driver);

MODULE_AUTHOR("BSP Team");
MODULE_DESCRIPTION("BME280 I2C sensor driver with IIO and char device");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0");
