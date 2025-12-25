/*
 * QEMU Virtual BME280 I2C Device
 *
 * Simulates a Bosch BME280 temperature/humidity/pressure sensor
 * on an I2C bus inside QEMU. This is a QEMU device model written
 * in C that gets compiled into QEMU itself (or loaded as a plugin).
 *
 * Register the device in QEMU:
 *   1. Copy this file to hw/i2c/bme280_sim.c in QEMU source tree
 *   2. Add to hw/i2c/meson.build:
 *        softmmu_ss.add(files('bme280_sim.c'))
 *   3. Rebuild QEMU
 *
 * Device appears as an I2C device at address 0x76 (or 0x77).
 * The Linux driver reads Temperature, Pressure, Humidity.
 *
 * QEMU instance creation (in machine init code):
 *   i2c_slave_create_simple(i2c_bus, "bme280-sim", 0x76);
 *
 * This file: QEMU simulation of the PHYSICAL device.
 * The file drivers/i2c/bme280_driver.c: Linux DRIVER for this device.
 */

#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "qapi/error.h"

#define TYPE_BME280_SIM "bme280-sim"
OBJECT_DECLARE_SIMPLE_TYPE(BME280SimState, BME280_SIM)

/* BME280 Registers */
#define BME280_REG_HUM_LSB      0xFE
#define BME280_REG_HUM_MSB      0xFD
#define BME280_REG_TEMP_XLSB    0xFC
#define BME280_REG_TEMP_LSB     0xFB
#define BME280_REG_TEMP_MSB     0xFA
#define BME280_REG_PRESS_XLSB   0xF9
#define BME280_REG_PRESS_LSB    0xF8
#define BME280_REG_PRESS_MSB    0xF7
#define BME280_REG_CONFIG       0xF5
#define BME280_REG_CTRL_MEAS    0xF4
#define BME280_REG_STATUS       0xF3
#define BME280_REG_CTRL_HUM     0xF2
#define BME280_REG_RESET        0xE0
#define BME280_REG_ID           0xD0

/* Calibration registers (trimming parameters from NVM) */
#define BME280_REG_CAL_T1_LSB   0x88
#define BME280_REG_CAL_T1_MSB   0x89
#define BME280_REG_CAL_T2_LSB   0x8A
#define BME280_REG_CAL_T2_MSB   0x8B
#define BME280_REG_CAL_T3_LSB   0x8C
#define BME280_REG_CAL_T3_MSB   0x8D

#define BME280_CHIP_ID          0x60
#define BME280_RESET_WORD       0xB6

/* Simulated sensor values (fixed for QEMU) */
#define SIM_TEMPERATURE_RAW     519888  /* ~25°C in ADC units */
#define SIM_PRESSURE_RAW        103765  /* ~101325 Pa */
#define SIM_HUMIDITY_RAW        25600   /* ~50% RH (Q22.10 format) */

/* Calibration constants (from datasheet example) */
#define CAL_DIG_T1  27504
#define CAL_DIG_T2  26435
#define CAL_DIG_T3  -1000
#define CAL_DIG_P1  36477
#define CAL_DIG_P2  -10685

struct BME280SimState {
    I2CSlave    parent_obj;

    /* Simulated ADC output registers (raw) */
    uint32_t    raw_temp;
    uint32_t    raw_press;
    uint32_t    raw_hum;

    /* Control registers */
    uint8_t     ctrl_hum;
    uint8_t     ctrl_meas;
    uint8_t     config;
    uint8_t     status;

    /* I2C state machine */
    uint8_t     reg_addr;       /* last written register address */
    bool        first_byte;     /* true = next byte is register address */
};

/* ---------------------------------------------------------------
 * Register read (QEMU emulates what the Linux driver reads)
 * --------------------------------------------------------------- */
static uint8_t bme280_sim_read_reg(BME280SimState *s, uint8_t reg)
{
    uint32_t raw;

    switch (reg) {
    case BME280_REG_ID:
        return BME280_CHIP_ID;

    case BME280_REG_STATUS:
        return 0x00; /* measurement complete, no image update */

    case BME280_REG_CTRL_HUM:
        return s->ctrl_hum;

    case BME280_REG_CTRL_MEAS:
        return s->ctrl_meas;

    case BME280_REG_CONFIG:
        return s->config;

    /* Temperature MSB/LSB/XLSB (20-bit packed) */
    case BME280_REG_TEMP_MSB:
        return (s->raw_temp >> 12) & 0xFF;
    case BME280_REG_TEMP_LSB:
        return (s->raw_temp >> 4) & 0xFF;
    case BME280_REG_TEMP_XLSB:
        return (s->raw_temp & 0xF) << 4;

    /* Pressure MSB/LSB/XLSB (20-bit packed) */
    case BME280_REG_PRESS_MSB:
        return (s->raw_press >> 12) & 0xFF;
    case BME280_REG_PRESS_LSB:
        return (s->raw_press >> 4) & 0xFF;
    case BME280_REG_PRESS_XLSB:
        return (s->raw_press & 0xF) << 4;

    /* Humidity MSB/LSB (16-bit) */
    case BME280_REG_HUM_MSB:
        return (s->raw_hum >> 8) & 0xFF;
    case BME280_REG_HUM_LSB:
        return s->raw_hum & 0xFF;

    /* Calibration data (T1) */
    case BME280_REG_CAL_T1_LSB:
        return CAL_DIG_T1 & 0xFF;
    case BME280_REG_CAL_T1_MSB:
        return (CAL_DIG_T1 >> 8) & 0xFF;
    case BME280_REG_CAL_T2_LSB:
        return CAL_DIG_T2 & 0xFF;
    case BME280_REG_CAL_T2_MSB:
        return (CAL_DIG_T2 >> 8) & 0xFF;
    case BME280_REG_CAL_T3_LSB:
        return CAL_DIG_T3 & 0xFF;
    case BME280_REG_CAL_T3_MSB:
        return (CAL_DIG_T3 >> 8) & 0xFF;

    default:
        return 0x00;
    }
}

static void bme280_sim_write_reg(BME280SimState *s, uint8_t reg, uint8_t val)
{
    switch (reg) {
    case BME280_REG_RESET:
        if (val == BME280_RESET_WORD) {
            /* Perform soft reset */
            s->ctrl_hum  = 0x00;
            s->ctrl_meas = 0x00;
            s->config    = 0x00;
        }
        break;
    case BME280_REG_CTRL_HUM:
        s->ctrl_hum = val & 0x07;
        break;
    case BME280_REG_CTRL_MEAS:
        s->ctrl_meas = val;
        /* Trigger measurement if forced mode */
        if ((val & 0x03) == 0x01 || (val & 0x03) == 0x02) {
            /* In QEMU, measurements are always ready instantly */
            s->status = 0x00; /* no measurement in progress */
        }
        break;
    case BME280_REG_CONFIG:
        s->config = val;
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------
 * I2C callbacks (called by QEMU I2C bus)
 * --------------------------------------------------------------- */
static int bme280_sim_i2c_event(I2CSlave *i2c, enum i2c_event event)
{
    BME280SimState *s = BME280_SIM(i2c);

    switch (event) {
    case I2C_START_SEND:
        s->first_byte = true;
        break;
    case I2C_START_RECV:
        /* reg_addr already set by previous SEND phase */
        break;
    case I2C_FINISH:
        s->first_byte = true;
        break;
    default:
        break;
    }
    return 0;
}

static uint8_t bme280_sim_recv(I2CSlave *i2c)
{
    BME280SimState *s = BME280_SIM(i2c);
    uint8_t val = bme280_sim_read_reg(s, s->reg_addr);

    /* Auto-increment register address for burst reads */
    s->reg_addr++;
    return val;
}

static int bme280_sim_send(I2CSlave *i2c, uint8_t data)
{
    BME280SimState *s = BME280_SIM(i2c);

    if (s->first_byte) {
        /* First byte after START+ADDR is always the register address */
        s->reg_addr  = data;
        s->first_byte = false;
    } else {
        /* Subsequent bytes are data written to the register */
        bme280_sim_write_reg(s, s->reg_addr, data);
        s->reg_addr++;
    }
    return 0;
}

/* ---------------------------------------------------------------
 * Device initialization
 * --------------------------------------------------------------- */
static void bme280_sim_reset(DeviceState *dev)
{
    BME280SimState *s = BME280_SIM(dev);

    s->raw_temp   = SIM_TEMPERATURE_RAW;
    s->raw_press  = SIM_PRESSURE_RAW;
    s->raw_hum    = SIM_HUMIDITY_RAW;
    s->ctrl_hum   = 0x00;
    s->ctrl_meas  = 0x00;
    s->config     = 0x00;
    s->status     = 0x00;
    s->reg_addr   = 0x00;
    s->first_byte = true;
}

static void bme280_sim_class_init(ObjectClass *klass, void *data)
{
    DeviceClass  *dc  = DEVICE_CLASS(klass);
    I2CSlaveClass *k  = I2C_SLAVE_CLASS(klass);

    dc->reset    = bme280_sim_reset;
    k->event     = bme280_sim_i2c_event;
    k->recv      = bme280_sim_recv;
    k->send      = bme280_sim_send;
}

static const TypeInfo bme280_sim_info = {
    .name          = TYPE_BME280_SIM,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(BME280SimState),
    .class_init    = bme280_sim_class_init,
};

static void bme280_sim_register_types(void)
{
    type_register_static(&bme280_sim_info);
}

type_init(bme280_sim_register_types)

/*
 * =============================================================
 * How to wire this into the QEMU virt machine:
 *
 * In hw/arm/virt.c, inside virt_machine_init():
 *
 *   #include "hw/i2c/i2c.h"
 *
 *   // After creating the I2C bus (vms->i2c_bus):
 *   i2c_slave_create_simple(vms->i2c_bus, "bme280-sim", 0x76);
 *
 * For the test environment (without modifying QEMU source),
 * you can use the Linux kernel's I2C stub driver instead:
 *
 *   echo bme280 0x76 > /sys/bus/i2c/devices/i2c-0/new_device
 *
 * Or via device tree (preferred — already in virt-bsp.dts):
 *
 *   &i2c0 {
 *       bme280@76 {
 *           compatible = "bosch,bme280-sim";
 *           reg = <0x76>;
 *       };
 *   };
 * =============================================================
 */
