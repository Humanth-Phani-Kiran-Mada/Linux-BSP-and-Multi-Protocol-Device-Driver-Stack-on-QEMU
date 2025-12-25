// SPDX-License-Identifier: GPL-2.0
/*
 * BME280 I2C Sensor Driver
 * Simulates Bosch BME280 temperature/humidity/pressure sensor
 * Registers with Linux IIO subsystem + character device interface
 *
 * Target: ARM64 QEMU virt board
 * Cross-compiled with: aarch64-linux-gnu-gcc
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/delay.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>

#define DRIVER_NAME         "bme280_sim"
#define BME280_CHIP_ID      0x60
#define BME280_REG_ID       0xD0
#define BME280_REG_RESET    0xE0
#define BME280_REG_CTRL_HUM 0xF2
#define BME280_REG_STATUS   0xF3
#define BME280_REG_CTRL_MEAS 0xF4
#define BME280_REG_CONFIG   0xF5
#define BME280_REG_TEMP_MSB 0xFA
#define BME280_REG_PRESS_MSB 0xF7
#define BME280_REG_HUM_MSB  0xFD

#define BME280_IOCTL_MAGIC      'B'
#define BME280_IOCTL_GET_TEMP   _IOR(BME280_IOCTL_MAGIC, 0, int)
#define BME280_IOCTL_GET_PRESS  _IOR(BME280_IOCTL_MAGIC, 1, int)
#define BME280_IOCTL_GET_HUM    _IOR(BME280_IOCTL_MAGIC, 2, int)

/* Simulated calibration constants (real device has these in NVM) */
#define BME280_CAL_DIG_T1   27504
#define BME280_CAL_DIG_T2   26435
#define BME280_CAL_DIG_T3   -1000

static int bme280_major;
static struct class *bme280_class;

struct bme280_data {
    struct i2c_client   *client;
    struct mutex         lock;
    struct cdev          cdev;
    struct device       *char_dev;

    /* Simulated raw sensor values */
    s32 raw_temp;       /* fixed: 25.00 degC */
    u32 raw_press;      /* fixed: 101325 Pa  */
    u32 raw_hum;        /* fixed: 50 %RH     */

    /* IIO channels */
    struct iio_dev      *indio_dev;

    /* PM state */
    bool suspended;
};

/* ---------------------------------------------------------------
 * Simulated register read — returns canned sensor data
 * In a real driver this issues I2C transactions to the HW
 * --------------------------------------------------------------- */
static int bme280_read_reg(struct bme280_data *data, u8 reg)
{
    return i2c_smbus_read_byte_data(data->client, reg);
}

static int bme280_write_reg(struct bme280_data *data, u8 reg, u8 val)
{
    return i2c_smbus_write_byte_data(data->client, reg, val);
}

/* Compensated temperature in 0.01 degC */
static s32 bme280_compensate_temp(struct bme280_data *data)
{
    s32 var1, var2, T;
    s32 adc_T = data->raw_temp;

    var1 = ((((adc_T >> 3) - ((s32)BME280_CAL_DIG_T1 << 1))) *
            ((s32)BME280_CAL_DIG_T2)) >> 11;
    var2 = (((((adc_T >> 4) - ((s32)BME280_CAL_DIG_T1)) *
              ((adc_T >> 4) - ((s32)BME280_CAL_DIG_T1))) >> 12) *
            ((s32)BME280_CAL_DIG_T3)) >> 14;
    T = ((var1 + var2) * 5 + 128) >> 8;
    return T; /* units: 0.01 degC */
}

/* ---------------------------------------------------------------
 * IIO subsystem interface
 * --------------------------------------------------------------- */
static const struct iio_chan_spec bme280_channels[] = {
    {
        .type = IIO_TEMP,
        .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
                              BIT(IIO_CHAN_INFO_SCALE),
        .scan_index = 0,
    },
    {
        .type = IIO_PRESSURE,
        .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
                              BIT(IIO_CHAN_INFO_SCALE),
        .scan_index = 1,
    },
    {
        .type = IIO_HUMIDITYRELATIVE,
        .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
                              BIT(IIO_CHAN_INFO_SCALE),
        .scan_index = 2,
    },
};

static int bme280_read_raw(struct iio_dev *indio_dev,
                           struct iio_chan_spec const *chan,
                           int *val, int *val2, long mask)
{
    struct bme280_data *data = iio_priv(indio_dev);
    int ret = 0;

    mutex_lock(&data->lock);

    if (data->suspended) {
        mutex_unlock(&data->lock);
        return -EBUSY;
    }

    switch (mask) {
    case IIO_CHAN_INFO_RAW:
        switch (chan->type) {
        case IIO_TEMP:
            *val = bme280_compensate_temp(data);
            ret = IIO_VAL_INT;
            break;
        case IIO_PRESSURE:
            *val = data->raw_press;
            ret = IIO_VAL_INT;
            break;
        case IIO_HUMIDITYRELATIVE:
            *val = data->raw_hum;
            ret = IIO_VAL_INT;
            break;
        default:
            ret = -EINVAL;
        }
        break;
    case IIO_CHAN_INFO_SCALE:
        switch (chan->type) {
        case IIO_TEMP:
            /* 0.01 degC per LSB */
            *val = 0;
            *val2 = 10000;
            ret = IIO_VAL_INT_PLUS_MICRO;
            break;
        case IIO_PRESSURE:
            *val = 0;
            *val2 = 1000; /* Pa */
            ret = IIO_VAL_INT_PLUS_MICRO;
            break;
        case IIO_HUMIDITYRELATIVE:
            *val = 1;
            *val2 = 0;
            ret = IIO_VAL_INT;
            break;
        default:
            ret = -EINVAL;
        }
        break;
    default:
        ret = -EINVAL;
    }

    mutex_unlock(&data->lock);
    return ret;
}

static const struct iio_info bme280_iio_info = {
    .read_raw = bme280_read_raw,
};

/* ---------------------------------------------------------------
 * Character device interface (ioctl)
 * --------------------------------------------------------------- */
static int bme280_cdev_open(struct inode *inode, struct file *file)
{
    struct bme280_data *data =
        container_of(inode->i_cdev, struct bme280_data, cdev);
    file->private_data = data;
    pm_runtime_get_sync(&data->client->dev);
    return 0;
}

static int bme280_cdev_release(struct inode *inode, struct file *file)
{
    struct bme280_data *data = file->private_data;
    pm_runtime_mark_last_busy(&data->client->dev);
    pm_runtime_put_autosuspend(&data->client->dev);
    return 0;
}

static long bme280_cdev_ioctl(struct file *file, unsigned int cmd,
                               unsigned long arg)
{
    struct bme280_data *data = file->private_data;
    int val;

    switch (cmd) {
    case BME280_IOCTL_GET_TEMP:
        val = bme280_compensate_temp(data);
        if (copy_to_user((int __user *)arg, &val, sizeof(val)))
            return -EFAULT;
        break;
    case BME280_IOCTL_GET_PRESS:
        val = (int)data->raw_press;
        if (copy_to_user((int __user *)arg, &val, sizeof(val)))
            return -EFAULT;
        break;
    case BME280_IOCTL_GET_HUM:
        val = (int)data->raw_hum;
        if (copy_to_user((int __user *)arg, &val, sizeof(val)))
            return -EFAULT;
        break;
    default:
        return -ENOTTY;
    }
    return 0;
}

static const struct file_operations bme280_fops = {
    .owner          = THIS_MODULE,
    .open           = bme280_cdev_open,
    .release        = bme280_cdev_release,
    .unlocked_ioctl = bme280_cdev_ioctl,
};

/* ---------------------------------------------------------------
 * Power management
 * --------------------------------------------------------------- */
static int bme280_runtime_suspend(struct device *dev)
{
    struct i2c_client *client = to_i2c_client(dev);
    struct iio_dev *indio_dev = i2c_get_clientdata(client);
    struct bme280_data *data = iio_priv(indio_dev);

    mutex_lock(&data->lock);
    /* Put sensor in sleep mode: ctrl_meas[1:0] = 00 */
    bme280_write_reg(data, BME280_REG_CTRL_MEAS, 0x00);
    data->suspended = true;
    mutex_unlock(&data->lock);

    dev_dbg(dev, "runtime suspend\n");
    return 0;
}

static int bme280_runtime_resume(struct device *dev)
{
    struct i2c_client *client = to_i2c_client(dev);
    struct iio_dev *indio_dev = i2c_get_clientdata(client);
    struct bme280_data *data = iio_priv(indio_dev);

    mutex_lock(&data->lock);
    /* Normal mode: ctrl_meas[1:0] = 11, osrs_t = 001, osrs_p = 001 */
    bme280_write_reg(data, BME280_REG_CTRL_MEAS, 0x27);
    data->suspended = false;
    mutex_unlock(&data->lock);

    dev_dbg(dev, "runtime resume\n");
    return 0;
}

static const struct dev_pm_ops bme280_pm_ops = {
    SET_RUNTIME_PM_OPS(bme280_runtime_suspend,
                       bme280_runtime_resume, NULL)
};

/* ---------------------------------------------------------------
 * I2C probe / remove
 * --------------------------------------------------------------- */
static int bme280_probe(struct i2c_client *client)
{
    struct bme280_data *data;
    struct iio_dev *indio_dev;
    dev_t devno;
    int ret;
    int chip_id;

    /* Verify chip identity */
    chip_id = i2c_smbus_read_byte_data(client, BME280_REG_ID);
    if (chip_id < 0) {
        dev_err(&client->dev, "Failed to read chip ID: %d\n", chip_id);
        return chip_id;
    }
    if (chip_id != BME280_CHIP_ID) {
        dev_err(&client->dev, "Unexpected chip ID 0x%02x (expected 0x%02x)\n",
                chip_id, BME280_CHIP_ID);
        return -ENODEV;
    }
    dev_info(&client->dev, "BME280 detected, chip ID=0x%02x\n", chip_id);

    /* Allocate IIO device + private data */
    indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
    if (!indio_dev)
        return -ENOMEM;

    data = iio_priv(indio_dev);
    data->client = client;
    mutex_init(&data->lock);
    data->suspended = false;

    /* Simulated raw sensor values */
    data->raw_temp  = 519888; /* ~25 degC in BME280 ADC units */
    data->raw_press = 101325;
    data->raw_hum   = 50;

    i2c_set_clientdata(client, indio_dev);

    /* Configure IIO device */
    indio_dev->name = DRIVER_NAME;
    indio_dev->info = &bme280_iio_info;
    indio_dev->modes = INDIO_DIRECT_MODE;
    indio_dev->channels = bme280_channels;
    indio_dev->num_channels = ARRAY_SIZE(bme280_channels);

    /* Character device setup */
    ret = alloc_chrdev_region(&devno, 0, 1, DRIVER_NAME);
    if (ret < 0) {
        dev_err(&client->dev, "alloc_chrdev_region failed\n");
        return ret;
    }
    bme280_major = MAJOR(devno);

    cdev_init(&data->cdev, &bme280_fops);
    data->cdev.owner = THIS_MODULE;
    ret = cdev_add(&data->cdev, devno, 1);
    if (ret) {
        unregister_chrdev_region(devno, 1);
        return ret;
    }

    bme280_class = class_create(DRIVER_NAME);
    if (IS_ERR(bme280_class)) {
        cdev_del(&data->cdev);
        unregister_chrdev_region(devno, 1);
        return PTR_ERR(bme280_class);
    }

    data->char_dev = device_create(bme280_class, &client->dev,
                                   devno, NULL, DRIVER_NAME);
    if (IS_ERR(data->char_dev)) {
        class_destroy(bme280_class);
        cdev_del(&data->cdev);
        unregister_chrdev_region(devno, 1);
        return PTR_ERR(data->char_dev);
    }

    /* Runtime PM */
    pm_runtime_set_autosuspend_delay(&client->dev, 2000); /* 2 s */
    pm_runtime_use_autosuspend(&client->dev);
    pm_runtime_set_active(&client->dev);
    pm_runtime_enable(&client->dev);

    /* Put sensor in normal measurement mode */
    bme280_write_reg(data, BME280_REG_CTRL_HUM,  0x01); /* osrs_h = 1x */
    bme280_write_reg(data, BME280_REG_CTRL_MEAS, 0x27); /* normal mode */
    bme280_write_reg(data, BME280_REG_CONFIG,    0xA0); /* t_sb=1000ms */

    /* Register IIO device */
    ret = devm_iio_device_register(&client->dev, indio_dev);
    if (ret) {
        pm_runtime_disable(&client->dev);
        device_destroy(bme280_class, MKDEV(bme280_major, 0));
        class_destroy(bme280_class);
        cdev_del(&data->cdev);
        unregister_chrdev_region(MKDEV(bme280_major, 0), 1);
        return ret;
    }

    dev_info(&client->dev, "BME280 probe complete — /dev/%s\n", DRIVER_NAME);
    return 0;
}

static void bme280_remove(struct i2c_client *client)
{
    struct iio_dev *indio_dev = i2c_get_clientdata(client);
    struct bme280_data *data = iio_priv(indio_dev);
    dev_t devno = MKDEV(bme280_major, 0);

    pm_runtime_disable(&client->dev);
    pm_runtime_set_suspended(&client->dev);

    device_destroy(bme280_class, devno);
    class_destroy(bme280_class);
    cdev_del(&data->cdev);
    unregister_chrdev_region(devno, 1);

    dev_info(&client->dev, "BME280 removed\n");
}

/* ---------------------------------------------------------------
 * OF / ACPI match table
 * --------------------------------------------------------------- */
static const struct of_device_id bme280_of_match[] = {
    { .compatible = "bosch,bme280-sim" },
    { /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, bme280_of_match);

static const struct i2c_device_id bme280_id[] = {
    { "bme280_sim", 0 },
    { /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, bme280_id);

static struct i2c_driver bme280_driver = {
    .driver = {
        .name           = DRIVER_NAME,
        .of_match_table = bme280_of_match,
        .pm             = &bme280_pm_ops,
    },
    .probe    = bme280_probe,
    .remove   = bme280_remove,
    .id_table = bme280_id,
};

module_i2c_driver(bme280_driver);

MODULE_AUTHOR("BSP Engineer");
MODULE_DESCRIPTION("BME280 I2C Sensor Driver (QEMU Simulation)");
MODULE_LICENSE("GPL v2");
