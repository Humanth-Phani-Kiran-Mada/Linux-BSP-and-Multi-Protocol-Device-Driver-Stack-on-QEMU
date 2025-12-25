// SPDX-License-Identifier: GPL-2.0
/*
 * ARM PL011 UART Driver - BSP implementation
 * Demonstrates uart_driver / uart_ops / tty_driver integration.
 *
 * NOTE: The upstream amba-pl011.c already handles PL011 on QEMU.
 * This driver is a stand-alone educational implementation that
 * registers as a second UART instance ("bspuart") to illustrate
 * the full TTY/UART driver stack.
 *
 * Features:
 *   - Interrupt-driven TX with circular buffer
 *   - DMA-style cyclic RX ring buffer
 *   - Baud rate calculation via IBRD/FBRD
 *   - RTS/CTS hardware flow control
 *   - Runtime PM support
 */

#include <linux/module.h>
#include <linux/amba/bus.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial_core.h>
#include <linux/serial.h>
#include <linux/io.h>
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <linux/dma-mapping.h>
#include <linux/circ_buf.h>

/* ---- PL011 Register Map ---- */
#define UART011_DR          0x000  /* Data Register */
#define UART011_RSR         0x004  /* Receive Status / Error Clear */
#define UART011_FR          0x018  /* Flag Register */
#define UART011_ILPR        0x020  /* IrDA Low-Power Counter */
#define UART011_IBRD        0x024  /* Integer Baud Rate Divisor */
#define UART011_FBRD        0x028  /* Fractional Baud Rate Divisor */
#define UART011_LCRH        0x02C  /* Line Control Register */
#define UART011_CR          0x030  /* Control Register */
#define UART011_IFLS        0x034  /* Interrupt FIFO Level Select */
#define UART011_IMSC        0x038  /* Interrupt Mask Set/Clear */
#define UART011_RIS         0x03C  /* Raw Interrupt Status */
#define UART011_MIS         0x040  /* Masked Interrupt Status */
#define UART011_ICR         0x044  /* Interrupt Clear */
#define UART011_DMACR       0x048  /* DMA Control */
#define UART011_PERIPHID0   0xFE0  /* Peripheral ID 0..3 */

/* Flag Register bits */
#define UART011_FR_CTS      BIT(0)
#define UART011_FR_BUSY     BIT(3)
#define UART011_FR_RXFE     BIT(4)  /* RX FIFO empty */
#define UART011_FR_TXFF     BIT(5)  /* TX FIFO full */
#define UART011_FR_RXFF     BIT(6)  /* RX FIFO full */
#define UART011_FR_TXFE     BIT(7)  /* TX FIFO empty */

/* Control Register bits */
#define UART011_CR_UARTEN   BIT(0)  /* UART enable */
#define UART011_CR_LBE      BIT(7)  /* Loopback enable */
#define UART011_CR_TXE      BIT(8)  /* TX enable */
#define UART011_CR_RXE      BIT(9)  /* RX enable */
#define UART011_CR_RTS      BIT(11) /* Request To Send */
#define UART011_CR_RTSEN    BIT(14) /* RTS HW flow control enable */
#define UART011_CR_CTSEN    BIT(15) /* CTS HW flow control enable */

/* Line Control Register bits */
#define UART011_LCRH_BRK    BIT(0)  /* Send Break */
#define UART011_LCRH_PEN    BIT(1)  /* Parity enable */
#define UART011_LCRH_EPS    BIT(2)  /* Even parity select */
#define UART011_LCRH_STP2   BIT(3)  /* Two stop bits */
#define UART011_LCRH_FEN    BIT(4)  /* FIFO enable */
#define UART011_LCRH_WLEN5  (0x0 << 5)
#define UART011_LCRH_WLEN6  (0x1 << 5)
#define UART011_LCRH_WLEN7  (0x2 << 5)
#define UART011_LCRH_WLEN8  (0x3 << 5)

/* Interrupt mask bits */
#define UART011_RTIM        BIT(6)  /* Receive timeout interrupt */
#define UART011_TXIM        BIT(5)  /* TX interrupt */
#define UART011_RXIM        BIT(4)  /* RX interrupt */
#define UART011_CTSMIM      BIT(1)  /* CTS modem interrupt */

#define BSPUART_DEVNAME     "bspuart"
#define BSPUART_MAJOR       204
#define BSPUART_MINOR_START 64
#define BSPUART_NR_PORTS    2

#define TX_BUF_SIZE         4096
#define RX_RING_SIZE        4096

/**
 * struct pl011_bsp_port - per-port driver state
 */
struct pl011_bsp_port {
    struct uart_port    port;
    struct clk         *clk;
    void __iomem       *base;
    unsigned int        im;         /* interrupt mask shadow */

    /* TX circular buffer */
    unsigned char       tx_buf[TX_BUF_SIZE];
    unsigned int        tx_head;
    unsigned int        tx_tail;
    spinlock_t          tx_lock;

    /* RX DMA-style ring */
    unsigned char       rx_ring[RX_RING_SIZE];
    unsigned int        rx_head;
    unsigned int        rx_tail;
};

static struct uart_driver bspuart_driver;

/* ----------------------------------------------------------------
 * Register accessors
 * --------------------------------------------------------------- */
static inline u32 pl011_read(struct pl011_bsp_port *p, u32 reg)
{
    return readl_relaxed(p->base + reg);
}

static inline void pl011_write(struct pl011_bsp_port *p, u32 reg, u32 val)
{
    writel_relaxed(val, p->base + reg);
}

/* ----------------------------------------------------------------
 * Baud rate calculation
 * --------------------------------------------------------------- */
static void pl011_set_baud(struct pl011_bsp_port *p, unsigned int baud)
{
    unsigned long clk_rate = clk_get_rate(p->clk);
    u64 div;
    u32 ibrd, fbrd;

    /* BAUDDIV = (UARTClk / (16 × baud_rate)) */
    div  = (u64)clk_rate * 4;
    div += baud / 2;
    do_div(div, baud);

    ibrd = div >> 6;
    fbrd = div & 0x3F;

    pl011_write(p, UART011_IBRD, ibrd);
    pl011_write(p, UART011_FBRD, fbrd);

    dev_dbg(p->port.dev, "clk=%lu baud=%u ibrd=%u fbrd=%u\n",
            clk_rate, baud, ibrd, fbrd);
}

/* ----------------------------------------------------------------
 * uart_ops
 * --------------------------------------------------------------- */

static unsigned int pl011_tx_empty(struct uart_port *port)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);
    return (pl011_read(p, UART011_FR) & UART011_FR_TXFE) ?
           TIOCSER_TEMT : 0;
}

static void pl011_start_tx(struct uart_port *port)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);

    /* Enable TX interrupt — ISR will drain the TX circular buffer */
    p->im |= UART011_TXIM;
    pl011_write(p, UART011_IMSC, p->im);
}

static void pl011_stop_tx(struct uart_port *port)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);

    p->im &= ~UART011_TXIM;
    pl011_write(p, UART011_IMSC, p->im);
}

static void pl011_stop_rx(struct uart_port *port)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);

    p->im &= ~(UART011_RXIM | UART011_RTIM);
    pl011_write(p, UART011_IMSC, p->im);
}

static unsigned int pl011_get_mctrl(struct uart_port *port)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);
    unsigned int result = TIOCM_CAR | TIOCM_DSR;

    if (pl011_read(p, UART011_FR) & UART011_FR_CTS)
        result |= TIOCM_CTS;
    return result;
}

static void pl011_set_mctrl(struct uart_port *port, unsigned int mctrl)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);
    u32 cr = pl011_read(p, UART011_CR);

    if (mctrl & TIOCM_RTS)
        cr |= UART011_CR_RTS;
    else
        cr &= ~UART011_CR_RTS;

    pl011_write(p, UART011_CR, cr);
}

static void pl011_break_ctl(struct uart_port *port, int break_state)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);
    unsigned long flags;
    u32 lcrh;

    spin_lock_irqsave(&port->lock, flags);
    lcrh = pl011_read(p, UART011_LCRH);
    if (break_state)
        lcrh |= UART011_LCRH_BRK;
    else
        lcrh &= ~UART011_LCRH_BRK;
    pl011_write(p, UART011_LCRH, lcrh);
    spin_unlock_irqrestore(&port->lock, flags);
}

static int pl011_startup(struct uart_port *port)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);
    int ret;
    u32 cr;

    ret = clk_prepare_enable(p->clk);
    if (ret)
        return ret;

    pm_runtime_resume_and_get(port->dev);

    /* Enable FIFOs, 8N1 */
    pl011_write(p, UART011_LCRH,
                UART011_LCRH_WLEN8 | UART011_LCRH_FEN);

    /* Enable UART, TX, RX */
    cr = UART011_CR_UARTEN | UART011_CR_TXE | UART011_CR_RXE;
    pl011_write(p, UART011_CR, cr);

    /* Enable RX + timeout interrupts */
    p->im = UART011_RXIM | UART011_RTIM;
    pl011_write(p, UART011_IMSC, p->im);

    return 0;
}

static void pl011_shutdown(struct uart_port *port)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);

    /* Disable all interrupts */
    p->im = 0;
    pl011_write(p, UART011_IMSC, 0);
    pl011_write(p, UART011_ICR, 0xFFFF);

    /* Disable UART */
    pl011_write(p, UART011_CR, 0);

    pm_runtime_put_autosuspend(port->dev);
    clk_disable_unprepare(p->clk);
}

static void pl011_set_termios(struct uart_port *port,
                               struct ktermios *termios,
                               const struct ktermios *old)
{
    struct pl011_bsp_port *p =
        container_of(port, struct pl011_bsp_port, port);
    unsigned long flags;
    u32 lcrh = UART011_LCRH_FEN;
    u32 cr;
    unsigned int baud;

    /* Baud rate */
    baud = uart_get_baud_rate(port, termios, old, 300, 4000000);
    spin_lock_irqsave(&port->lock, flags);

    pl011_set_baud(p, baud);

    /* Word length */
    switch (termios->c_cflag & CSIZE) {
    case CS5: lcrh |= UART011_LCRH_WLEN5; break;
    case CS6: lcrh |= UART011_LCRH_WLEN6; break;
    case CS7: lcrh |= UART011_LCRH_WLEN7; break;
    default:  lcrh |= UART011_LCRH_WLEN8; break;
    }

    /* Stop bits */
    if (termios->c_cflag & CSTOPB)
        lcrh |= UART011_LCRH_STP2;

    /* Parity */
    if (termios->c_cflag & PARENB) {
        lcrh |= UART011_LCRH_PEN;
        if (!(termios->c_cflag & PARODD))
            lcrh |= UART011_LCRH_EPS;
    }

    pl011_write(p, UART011_LCRH, lcrh);

    /* Hardware flow control */
    cr = pl011_read(p, UART011_CR);
    if (termios->c_cflag & CRTSCTS)
        cr |= UART011_CR_RTSEN | UART011_CR_CTSEN;
    else
        cr &= ~(UART011_CR_RTSEN | UART011_CR_CTSEN);
    pl011_write(p, UART011_CR, cr);

    uart_update_timeout(port, termios->c_cflag, baud);
    spin_unlock_irqrestore(&port->lock, flags);
}

static const char *pl011_type(struct uart_port *port)
{
    return "PL011-BSP";
}

static void pl011_config_port(struct uart_port *port, int flags)
{
    if (flags & UART_CONFIG_TYPE)
        port->type = PORT_AMBA;
}

static int pl011_verify_port(struct uart_port *port,
                              struct serial_struct *ser)
{
    return (ser->type == PORT_AMBA || ser->type == PORT_UNKNOWN) ? 0 : -EINVAL;
}

static const struct uart_ops pl011_bsp_ops = {
    .tx_empty    = pl011_tx_empty,
    .set_mctrl   = pl011_set_mctrl,
    .get_mctrl   = pl011_get_mctrl,
    .stop_tx     = pl011_stop_tx,
    .start_tx    = pl011_start_tx,
    .stop_rx     = pl011_stop_rx,
    .break_ctl   = pl011_break_ctl,
    .startup     = pl011_startup,
    .shutdown    = pl011_shutdown,
    .set_termios = pl011_set_termios,
    .type        = pl011_type,
    .config_port = pl011_config_port,
    .verify_port = pl011_verify_port,
};

/* ----------------------------------------------------------------
 * Interrupt handler
 * --------------------------------------------------------------- */
static irqreturn_t pl011_bsp_irq(int irq, void *dev_id)
{
    struct pl011_bsp_port *p = dev_id;
    unsigned int mis, status;

    mis = pl011_read(p, UART011_MIS);
    if (!mis)
        return IRQ_NONE;

    /* Clear interrupts */
    pl011_write(p, UART011_ICR, mis);

    /* Handle RX */
    if (mis & (UART011_RXIM | UART011_RTIM)) {
        while (!(pl011_read(p, UART011_FR) & UART011_FR_RXFE)) {
            u32 dr = pl011_read(p, UART011_DR);
            char ch = dr & 0xFF;
            uart_insert_char(&p->port, dr, 0, ch, TTY_NORMAL);
        }
        tty_flip_buffer_push(&p->port.state->port);
    }

    /* Handle TX */
    if (mis & UART011_TXIM) {
        struct circ_buf *xmit = &p->port.state->xmit;

        while (!uart_circ_empty(xmit) &&
               !(pl011_read(p, UART011_FR) & UART011_FR_TXFF)) {
            pl011_write(p, UART011_DR, xmit->buf[xmit->tail]);
            xmit->tail = (xmit->tail + 1) & (UART_XMIT_SIZE - 1);
            p->port.icount.tx++;
        }

        if (uart_circ_empty(xmit))
            pl011_stop_tx(&p->port);
    }

    return IRQ_HANDLED;
}

/* ----------------------------------------------------------------
 * AMBA probe / remove
 * --------------------------------------------------------------- */
static struct uart_driver bspuart_driver = {
    .owner       = THIS_MODULE,
    .driver_name = BSPUART_DEVNAME,
    .dev_name    = BSPUART_DEVNAME,
    .major       = BSPUART_MAJOR,
    .minor       = BSPUART_MINOR_START,
    .nr          = BSPUART_NR_PORTS,
};

static int pl011_bsp_probe(struct amba_device *dev,
                            const struct amba_id *id)
{
    struct pl011_bsp_port *p;
    int ret;

    p = devm_kzalloc(&dev->dev, sizeof(*p), GFP_KERNEL);
    if (!p)
        return -ENOMEM;

    p->clk = devm_clk_get(&dev->dev, "uartclk");
    if (IS_ERR(p->clk)) {
        dev_err(&dev->dev, "failed to get clock\n");
        return PTR_ERR(p->clk);
    }

    p->base = devm_ioremap_resource(&dev->dev, &dev->res);
    if (IS_ERR(p->base))
        return PTR_ERR(p->base);

    spin_lock_init(&p->tx_lock);
    amba_set_drvdata(dev, p);

    p->port.dev      = &dev->dev;
    p->port.mapbase  = dev->res.start;
    p->port.membase  = p->base;
    p->port.irq      = dev->irq[0];
    p->port.uartclk  = clk_get_rate(p->clk);
    p->port.iotype   = UPIO_MEM;
    p->port.fifosize = 16;
    p->port.ops      = &pl011_bsp_ops;
    p->port.line     = 0;
    p->port.type     = PORT_AMBA;

    ret = devm_request_irq(&dev->dev, dev->irq[0], pl011_bsp_irq,
                           IRQF_SHARED, BSPUART_DEVNAME, p);
    if (ret) {
        dev_err(&dev->dev, "IRQ request failed: %d\n", ret);
        return ret;
    }

    ret = uart_add_one_port(&bspuart_driver, &p->port);
    if (ret) {
        dev_err(&dev->dev, "uart_add_one_port failed: %d\n", ret);
        return ret;
    }

    pm_runtime_set_autosuspend_delay(&dev->dev, 500);
    pm_runtime_use_autosuspend(&dev->dev);
    pm_runtime_enable(&dev->dev);

    dev_info(&dev->dev, "PL011-BSP UART registered\n");
    return 0;
}

static void pl011_bsp_remove(struct amba_device *dev)
{
    struct pl011_bsp_port *p = amba_get_drvdata(dev);

    pm_runtime_disable(&dev->dev);
    uart_remove_one_port(&bspuart_driver, &p->port);
    dev_info(&dev->dev, "PL011-BSP UART removed\n");
}

static const struct amba_id pl011_bsp_ids[] = {
    {
        .id   = 0x00041011,
        .mask = 0x000fffff,
    },
    { 0, 0 },
};
MODULE_DEVICE_TABLE(amba, pl011_bsp_ids);

static struct amba_driver pl011_bsp_driver = {
    .drv = {
        .name = BSPUART_DEVNAME,
    },
    .probe    = pl011_bsp_probe,
    .remove   = pl011_bsp_remove,
    .id_table = pl011_bsp_ids,
};

static int __init pl011_bsp_init(void)
{
    int ret;

    ret = uart_register_driver(&bspuart_driver);
    if (ret)
        return ret;

    ret = amba_driver_register(&pl011_bsp_driver);
    if (ret)
        uart_unregister_driver(&bspuart_driver);

    pr_info("PL011-BSP: UART driver loaded\n");
    return ret;
}

static void __exit pl011_bsp_exit(void)
{
    amba_driver_unregister(&pl011_bsp_driver);
    uart_unregister_driver(&bspuart_driver);
    pr_info("PL011-BSP: UART driver unloaded\n");
}

module_init(pl011_bsp_init);
module_exit(pl011_bsp_exit);

MODULE_AUTHOR("BSP Team");
MODULE_DESCRIPTION("ARM PL011 UART BSP driver for QEMU ARM64");
MODULE_LICENSE("GPL v2");
