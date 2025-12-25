/*
 * QEMU Virtual W25Q32 SPI NOR Flash Device
 *
 * Emulates Winbond W25Q32 SPI NOR flash inside QEMU.
 * This is a QEMU device model (goes into QEMU source tree).
 *
 * Place in: hw/block/ssi_w25q32_sim.c
 * Add to hw/block/meson.build:
 *   softmmu_ss.add(files('ssi_w25q32_sim.c'))
 *
 * Wire into virt machine (hw/arm/virt.c):
 *   DeviceState *flash;
 *   flash = qdev_new("w25q32-sim");
 *   qdev_realize_and_unref(flash, BUS(ssi_bus), &error_fatal);
 *
 * The Linux driver (drivers/spi/w25q32_driver.c) sends SPI
 * transactions to this virtual device.
 *
 * Key behaviors simulated:
 *   - JEDEC ID response (EF 40 16)
 *   - Flash erased state = 0xFF
 *   - NOR write semantics (can only clear bits, not set)
 *   - Sector erase (4 KB)
 *   - Page program (256 bytes)
 *   - Write Enable/Disable latch
 *   - Status register (WIP, WEL bits)
 */

#include "qemu/osdep.h"
#include "hw/ssi/ssi.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qom/object.h"

#define TYPE_W25Q32_SIM "w25q32-sim"
OBJECT_DECLARE_SIMPLE_TYPE(W25Q32SimState, W25Q32_SIM)

/* Flash geometry */
#define W25Q32_SIZE         (4 * 1024 * 1024)
#define W25Q32_SECTOR_SIZE  (4 * 1024)
#define W25Q32_PAGE_SIZE    256

/* JEDEC ID */
#define JEDEC_MFR           0xEF
#define JEDEC_MEM_TYPE      0x40
#define JEDEC_CAPACITY      0x16

/* SPI Commands */
#define CMD_JEDEC_ID        0x9F
#define CMD_READ_DATA       0x03
#define CMD_FAST_READ       0x0B
#define CMD_PAGE_PROGRAM    0x02
#define CMD_WRITE_ENABLE    0x06
#define CMD_WRITE_DISABLE   0x04
#define CMD_SECTOR_ERASE    0x20
#define CMD_BLOCK_ERASE_32K 0x52
#define CMD_BLOCK_ERASE_64K 0xD8
#define CMD_CHIP_ERASE      0xC7
#define CMD_READ_STATUS1    0x05
#define CMD_READ_STATUS2    0x35
#define CMD_WRITE_STATUS    0x01
#define CMD_POWER_DOWN      0xB9
#define CMD_RELEASE_PD      0xAB
#define CMD_READ_UID        0x4B
#define CMD_NOP             0x00

/* Status register bits */
#define SR1_BUSY            (1 << 0)  /* Write in progress */
#define SR1_WEL             (1 << 1)  /* Write enable latch */

/* Internal state machine */
typedef enum {
    STATE_IDLE,
    STATE_JEDEC_ID,
    STATE_READ_DATA,
    STATE_PAGE_PROGRAM,
    STATE_SECTOR_ERASE,
    STATE_READ_STATUS,
    STATE_WRITE_STATUS,
    STATE_POWER_DOWN,
    STATE_GET_ADDR,
} W25Q32State;

struct W25Q32SimState {
    SSIPeripheral   parent_obj;

    uint8_t        *data;           /* Flash storage (heap allocated) */
    uint8_t         status1;        /* Status register 1 */
    uint8_t         status2;        /* Status register 2 */

    W25Q32State     state;
    uint8_t         cmd;            /* Current command being processed */
    uint32_t        addr;           /* Current 24-bit address */
    uint8_t         addr_bytes;     /* Address bytes received so far */
    uint32_t        page_buf_idx;   /* Index into page program buffer */
    uint8_t         page_buf[W25Q32_PAGE_SIZE];
    bool            powered_down;
};

/* ---------------------------------------------------------------
 * SPI transfer handler (called once per byte exchanged)
 * --------------------------------------------------------------- */
static uint32_t w25q32_sim_transfer(SSIPeripheral *dev, uint32_t tx)
{
    W25Q32SimState *s = W25Q32_SIM(dev);
    uint8_t  byte_in = (uint8_t)(tx & 0xFF);
    uint8_t  byte_out = 0xFF;  /* default: flash idle output */
    uint32_t page_base;
    uint32_t sector_base;
    uint32_t i;

    /* Ignore all commands when powered down except RELEASE_PD */
    if (s->powered_down && byte_in != CMD_RELEASE_PD)
        return 0xFF;

    switch (s->state) {

    /* -------------------------------------------------------
     * IDLE — receive and decode command byte
     * ------------------------------------------------------- */
    case STATE_IDLE:
        s->cmd        = byte_in;
        s->addr       = 0;
        s->addr_bytes = 0;

        switch (byte_in) {
        case CMD_JEDEC_ID:
            s->state = STATE_JEDEC_ID;
            break;
        case CMD_READ_DATA:
        case CMD_FAST_READ:
            s->state = STATE_GET_ADDR;
            break;
        case CMD_PAGE_PROGRAM:
            if (s->status1 & SR1_WEL) {
                s->state        = STATE_GET_ADDR;
                s->page_buf_idx = 0;
                memset(s->page_buf, 0xFF, W25Q32_PAGE_SIZE);
            } else {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "W25Q32: PAGE_PROGRAM without WEL\n");
            }
            break;
        case CMD_SECTOR_ERASE:
        case CMD_BLOCK_ERASE_32K:
        case CMD_BLOCK_ERASE_64K:
            if (s->status1 & SR1_WEL)
                s->state = STATE_GET_ADDR;
            break;
        case CMD_CHIP_ERASE:
            if (s->status1 & SR1_WEL) {
                memset(s->data, 0xFF, W25Q32_SIZE);
                s->status1 &= ~SR1_WEL;
            }
            break;
        case CMD_WRITE_ENABLE:
            s->status1 |= SR1_WEL;
            break;
        case CMD_WRITE_DISABLE:
            s->status1 &= ~SR1_WEL;
            break;
        case CMD_READ_STATUS1:
            s->state = STATE_READ_STATUS;
            break;
        case CMD_POWER_DOWN:
            s->powered_down = true;
            break;
        case CMD_RELEASE_PD:
            s->powered_down = false;
            break;
        default:
            break;
        }
        break;

    /* -------------------------------------------------------
     * Receive 3-byte address
     * ------------------------------------------------------- */
    case STATE_GET_ADDR:
        s->addr = (s->addr << 8) | byte_in;
        s->addr_bytes++;

        if (s->addr_bytes < 3)
            break;

        /* Have full address — proceed based on command */
        switch (s->cmd) {
        case CMD_READ_DATA:
        case CMD_FAST_READ:
            s->state = STATE_READ_DATA;
            /* For FAST_READ skip one dummy byte */
            if (s->cmd == CMD_FAST_READ)
                s->addr_bytes = 99; /* hack: absorb dummy byte */
            break;
        case CMD_PAGE_PROGRAM:
            s->state = STATE_PAGE_PROGRAM;
            break;
        case CMD_SECTOR_ERASE:
            sector_base = s->addr & ~(W25Q32_SECTOR_SIZE - 1);
            if (sector_base + W25Q32_SECTOR_SIZE <= W25Q32_SIZE)
                memset(s->data + sector_base, 0xFF, W25Q32_SECTOR_SIZE);
            s->status1 &= ~SR1_WEL;
            s->state = STATE_IDLE;
            break;
        case CMD_BLOCK_ERASE_32K:
            sector_base = s->addr & ~(32 * 1024 - 1);
            if (sector_base + 32 * 1024 <= W25Q32_SIZE)
                memset(s->data + sector_base, 0xFF, 32 * 1024);
            s->status1 &= ~SR1_WEL;
            s->state = STATE_IDLE;
            break;
        case CMD_BLOCK_ERASE_64K:
            sector_base = s->addr & ~(64 * 1024 - 1);
            if (sector_base + 64 * 1024 <= W25Q32_SIZE)
                memset(s->data + sector_base, 0xFF, 64 * 1024);
            s->status1 &= ~SR1_WEL;
            s->state = STATE_IDLE;
            break;
        }
        break;

    /* -------------------------------------------------------
     * Sequential read
     * ------------------------------------------------------- */
    case STATE_READ_DATA:
        if (s->addr < W25Q32_SIZE) {
            byte_out = s->data[s->addr];
            s->addr++;
        } else {
            byte_out = 0xFF;
        }
        break;

    /* -------------------------------------------------------
     * Page program (NOR: AND write)
     * ------------------------------------------------------- */
    case STATE_PAGE_PROGRAM:
        if (s->page_buf_idx < W25Q32_PAGE_SIZE) {
            s->page_buf[s->page_buf_idx++] = byte_in;
        }
        /* Data is committed on CS deassert (handled in cs_change) */
        break;

    /* -------------------------------------------------------
     * Status register read
     * ------------------------------------------------------- */
    case STATE_READ_STATUS:
        byte_out = s->status1;
        break;

    /* -------------------------------------------------------
     * JEDEC ID response: MFR, MemType, Capacity
     * ------------------------------------------------------- */
    case STATE_JEDEC_ID:
        switch (s->addr_bytes) {
        case 0: byte_out = JEDEC_MFR;       break;
        case 1: byte_out = JEDEC_MEM_TYPE;  break;
        case 2: byte_out = JEDEC_CAPACITY;  break;
        default: byte_out = 0xFF;           break;
        }
        s->addr_bytes++;
        break;

    default:
        break;
    }

    return byte_out;
}

/* Called when chip select changes (CS deassert = end of transaction) */
static int w25q32_sim_cs_change(SSIPeripheral *dev, bool select)
{
    W25Q32SimState *s = W25Q32_SIM(dev);

    if (!select) {
        /* CS deasserted — commit page program */
        if (s->state == STATE_PAGE_PROGRAM && s->page_buf_idx > 0) {
            uint32_t base = s->addr & ~(W25Q32_PAGE_SIZE - 1);
            uint32_t i;
            for (i = 0; i < s->page_buf_idx && (base + i) < W25Q32_SIZE; i++)
                s->data[base + i] &= s->page_buf[i]; /* NOR AND-write */
            s->status1 &= ~SR1_WEL;
        }
        /* Reset state machine */
        s->state = STATE_IDLE;
    }
    return 0;
}

/* ---------------------------------------------------------------
 * Device lifecycle
 * --------------------------------------------------------------- */
static void w25q32_sim_reset(DeviceState *dev)
{
    W25Q32SimState *s = W25Q32_SIM(dev);

    memset(s->data, 0xFF, W25Q32_SIZE); /* erased state */
    s->status1      = 0x00;
    s->status2      = 0x02; /* Quad enable bit set */
    s->state        = STATE_IDLE;
    s->powered_down = false;
    s->addr         = 0;
    s->addr_bytes   = 0;
}

static void w25q32_sim_realize(SSIPeripheral *dev, Error **errp)
{
    W25Q32SimState *s = W25Q32_SIM(dev);

    s->data = g_malloc(W25Q32_SIZE);
    if (!s->data) {
        error_setg(errp, "W25Q32: failed to allocate flash storage");
        return;
    }
    memset(s->data, 0xFF, W25Q32_SIZE);
}

static void w25q32_sim_unrealize(SSIPeripheral *dev)
{
    W25Q32SimState *s = W25Q32_SIM(dev);
    g_free(s->data);
    s->data = NULL;
}

static void w25q32_sim_class_init(ObjectClass *klass, void *data)
{
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);
    DeviceClass *dc       = DEVICE_CLASS(klass);

    k->realize    = w25q32_sim_realize;
    k->unrealize  = w25q32_sim_unrealize;
    k->transfer   = w25q32_sim_transfer;
    k->cs_polarity = SSI_CS_LOW;
    dc->reset      = w25q32_sim_reset;
}

static const TypeInfo w25q32_sim_info = {
    .name          = TYPE_W25Q32_SIM,
    .parent        = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(W25Q32SimState),
    .class_init    = w25q32_sim_class_init,
};

static void w25q32_sim_register_types(void)
{
    type_register_static(&w25q32_sim_info);
}

type_init(w25q32_sim_register_types)
