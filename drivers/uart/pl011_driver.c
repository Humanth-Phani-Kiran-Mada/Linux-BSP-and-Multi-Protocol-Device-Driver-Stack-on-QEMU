// SPDX-License-Identifier: GPL-2.0
/*
 * ARM PL011 UART Driver (QEMU Simulation)
 *
 * Implements uart_driver + uart_ops + tty_driver.
 * Features:
 *   - Interrupt-driven TX
 *   - DMA cyclic RX ring buffer (simulated)
 *   - Baud rate configuration
 *   - RTS/CTS hardware flow control
 *   - Runtime PM
 *
 * PL011 Register Map (ARM DDI0183):
 *   0x000 UARTDR    Data register
 *   0x018 UARTFR    Flag register
 *   0x024 UARTIBRD  Integer baud rate divisor
 *   0x028 UARTFBRD  Fractional baud rate divisor
 *   0x02C UARTLCR_H Line control register
 *   0x030 UARTCR    Control register
 *   0x038 UARTIMSC  Interrupt mask set/clear
 *   0x040 UARTMIS   Masked interrupt status
 *   0x044 UARTICR   Interrupt clear register
 *
 * Target: ARM64 QEMU virt board
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/console.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial.h>
#include <linux/serial_core.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/circ_buf.h>
#include <linux/delay.h>

#define DRIVER_NAME     "pl011_sim"
#define PL011_NR_UARTS  4

/* PL011 Registers */
#define UARTDR          0x000
#define UARTRSR         0x004
#define UARTFR          0x018
#define UARTILPR        0x020
#define UARTIBRD        0x024
#define UARTFBRD        0x028
#define UARTLCR_H       0x02C
#define UARTCR          0x030
#define UARTIFLS        0x034
#define UARTIMSC        0x038
#define UARTRIS         0x03C
#define UARTMIS         0x040
#define UARTICR         0x044
#define UARTDMACR       0x048

/* Flag register bits */
#define UART_FR_TXFF    BIT(5)  /* TX FIFO full  */
#define UART_FR_RXFE    BIT(4)  /* RX FIFO empty */
#define UART_FR_BUSY    BIT(3)  /* UART busy     */
#define UART_FR_CTS     BIT(0)  /* Clear to send */

/* Control register bits */
#define UART_CR_CTSEN   BIT(15)
#define UART_CR_RTSEN   BIT(14)
#define UART_CR_RXE     BIT(9)
#define UART_CR_TXE     BIT(8)
#define UART_CR_UARTEN  BIT(0)

/* Interrupt mask bits */
#define UART_INT_TX     BIT(5)
#define UART_INT_RX     BIT(4)
#define UART_INT_RT     BIT(6)  /* Receive timeout */
#define UART_INT_CTS    BIT(1)

/* LCR_H bits */
#define UART_LCR_FEN    BIT(4)  /* FIFO enable */
#define UART_LCR_SPS    BIT(7)
#define UART_LCR_WLEN8  (3 << 5)
#define UART_LCR_WLEN7  (2 << 5)

/* DMA RX ring buffer size */
#define PL011_DMA_BUFFER_SIZE   4096

struct pl011_dma_rx {
    void            *buf;
    dma_addr_t       dma_addr;
    struct dma_chan  *chan;
    unsigned int     head;  /* DMA write position */
    unsigned int     tail;  /* driver read position */
};

struct pl011_port {
    struct uart_port        port;
    struct clk             *clk;
    struct pl011_dma_rx     dma_rx;
    bool                    dma_rx_running;

    /* Cached register state */
    u32                     im;     /* interrupt mask */
    u32                     lcr_h;
    u32                     cr;

    bool                    autorts;
    bool                    ms_enabled;
};

#define to_pl011_port(p) container_of((p), struct pl011_port, port)

/* ---------------------------------------------------------------
 * Register I/O helpers
 * --------------------------------------------------------------- */
static inline u32 pl011_read(struct pl011_port *uap, unsigned int reg)
{
    return readl(uap->port.membase + reg);
}

static inline void pl011_write(struct pl011_port *uap, u32 val,
                                unsigned int reg)
{
    writel(val, uap->port.membase + reg);
}

/* ---------------------------------------------------------------
 * Interrupt handler
 * --------------------------------------------------------------- */
static void pl011_rx_chars(struct pl011_port *uap)
{
    struct tty_port *port = &uap->port.state->port;
    u32 status, ch, flag;

    while (!(pl011_read(uap, UARTFR) & UART_FR_RXFE)) {
        ch     = pl011_read(uap, UARTDR);
        flag   = TTY_NORMAL;
        status = ch & 0xF00;  /* top nibble = error bits */
        ch    &= 0xFF;

        uap->port.icount.rx++;

        if (unlikely(status)) {
            if (status & BIT(11)) { /* Break */
                uap->port.icount.brk++;
                if (uart_handle_break(&uap->port))
                    continue;
                flag = TTY_BREAK;
            } else if (status & BIT(10)) { /* Parity */
                uap->port.icount.parity++;
                flag = TTY_PARITY;
            } else if (status & BIT(9)) { /* Frame */
                uap->port.icount.frame++;
                flag = TTY_FRAME;
            } else if (status & BIT(8)) { /* Overrun */
                uap->port.icount.overrun++;
                tty_insert_flip_char(port, 0, TTY_OVERRUN);
            }
        }

        if (uart_handle_sysrq_char(&uap->port, ch))
            continue;
        uart_insert_char(&uap->port, status, BIT(8), ch, flag);
    }

    tty_flip_buffer_push(port);
}

static void pl011_tx_chars(struct pl011_port *uap)
{
    struct circ_buf *xmit = &uap->port.state->xmit;
    int count = uap->port.fifosize >> 1;

    if (uap->port.x_char) {
        pl011_write(uap, uap->port.x_char, UARTDR);
        uap->port.icount.tx++;
        uap->port.x_char = 0;
        return;
    }

    if (uart_circ_empty(xmit) || uart_tx_stopped(&uap->port)) {
        /* Disable TX interrupt when buffer empty */
        uap->im &= ~UART_INT_TX;
        pl011_write(uap, uap->im, UARTIMSC);
        return;
    }

    while (count-- > 0) {
        if (pl011_read(uap, UARTFR) & UART_FR_TXFF)
            break;
        pl011_write(uap, xmit->buf[xmit->tail], UARTDR);
        xmit->tail = (xmit->tail + 1) & (UART_XMIT_SIZE - 1);
        uap->port.icount.tx++;
        if (uart_circ_empty(xmit))
            break;
    }

    if (uart_circ_chars_pending(xmit) < WAKEUP_CHARS)
        uart_write_wakeup(&uap->port);

    if (uart_circ_empty(xmit)) {
        uap->im &= ~UART_INT_TX;
        pl011_write(uap, uap->im, UARTIMSC);
    }
}

static irqreturn_t pl011_int(int irq, void *dev_id)
{
    struct pl011_port *uap = dev_id;
    u32 status;
    unsigned long flags;
    unsigned int pass_counter = 256;
    irqreturn_t handled = IRQ_NONE;

    spin_lock_irqsave(&uap->port.lock, flags);

    status = pl011_read(uap, UARTMIS);
    if (!status)
        goto done;

    do {
        /* Clear active interrupts */
        pl011_write(uap, status & ~(UART_INT_TX | UART_INT_CTS), UARTICR);

        if (status & (UART_INT_RX | UART_INT_RT))
            pl011_rx_chars(uap);

        if (status & UART_INT_TX)
            pl011_tx_chars(uap);

        if (pass_counter-- == 0)
            break;

        status = pl011_read(uap, UARTMIS);
    } while (status);

    handled = IRQ_HANDLED;
done:
    spin_unlock_irqrestore(&uap->port.lock, flags);
    return handled;
}

/* ---------------------------------------------------------------
 * uart_ops implementation
 * --------------------------------------------------------------- */
static unsigned int pl011_tx_empty(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);
    u32 status = pl011_read(uap, UARTFR);
    return (status & (UART_FR_TXFF | UART_FR_BUSY)) ? 0 : TIOCSER_TEMT;
}

static unsigned int pl011_get_mctrl(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);
    u32 fr = pl011_read(uap, UARTFR);
    unsigned int result = 0;

    if (fr & UART_FR_CTS)
        result |= TIOCM_CTS;
    return result | TIOCM_CAR | TIOCM_DSR;
}

static void pl011_set_mctrl(struct uart_port *port, unsigned int mctrl)
{
    struct pl011_port *uap = to_pl011_port(port);
    u32 cr = pl011_read(uap, UARTCR);

    if (mctrl & TIOCM_RTS)
        cr |= UART_CR_RTSEN;
    else
        cr &= ~UART_CR_RTSEN;

    pl011_write(uap, cr, UARTCR);
}

static void pl011_start_tx(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);

    uap->im |= UART_INT_TX;
    pl011_write(uap, uap->im, UARTIMSC);
}

static void pl011_stop_tx(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);

    uap->im &= ~UART_INT_TX;
    pl011_write(uap, uap->im, UARTIMSC);
}

static void pl011_stop_rx(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);

    uap->im &= ~(UART_INT_RX | UART_INT_RT);
    pl011_write(uap, uap->im, UARTIMSC);
}

static void pl011_enable_ms(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);

    uap->im |= UART_INT_CTS;
    pl011_write(uap, uap->im, UARTIMSC);
    uap->ms_enabled = true;
}

static int pl011_startup(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);
    int ret;

    ret = clk_prepare_enable(uap->clk);
    if (ret)
        return ret;

    uap->port.uartclk = clk_get_rate(uap->clk);

    ret = request_irq(uap->port.irq, pl011_int, 0,
                      DRIVER_NAME, uap);
    if (ret) {
        clk_disable_unprepare(uap->clk);
        return ret;
    }

    /* Enable FIFO, 8N1 */
    uap->lcr_h = UART_LCR_FEN | UART_LCR_WLEN8;
    pl011_write(uap, uap->lcr_h, UARTLCR_H);

    /* Enable UART, TX, RX */
    uap->cr = UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE;
    pl011_write(uap, uap->cr, UARTCR);

    /* Enable RX and receive timeout interrupts */
    uap->im = UART_INT_RX | UART_INT_RT;
    pl011_write(uap, uap->im, UARTIMSC);

    pm_runtime_get_sync(port->dev);
    return 0;
}

static void pl011_shutdown(struct uart_port *port)
{
    struct pl011_port *uap = to_pl011_port(port);

    /* Disable all interrupts */
    uap->im = 0;
    pl011_write(uap, 0, UARTIMSC);
    pl011_write(uap, 0xFFFF, UARTICR);

    /* Disable UART */
    pl011_write(uap, 0, UARTCR);
    pl011_write(uap, 0, UARTLCR_H);

    free_irq(uap->port.irq, uap);
    clk_disable_unprepare(uap->clk);
    pm_runtime_put_autosuspend(port->dev);
}

static void pl011_set_termios(struct uart_port *port,
                               struct ktermios *termios,
                               const struct ktermios *old)
{
    struct pl011_port *uap = to_pl011_port(port);
    u32 lcr_h, cr, baud, quot, ibrd, fbrd;
    unsigned long flags;
    unsigned int bits;

    /* Calculate baud rate divisors */
    baud  = uart_get_baud_rate(port, termios, old, 0, port->uartclk / 16);
    quot  = port->uartclk * 4 / baud;
    ibrd  = quot >> 6;
    fbrd  = quot & 0x3f;

    /* Data bits */
    switch (termios->c_cflag & CSIZE) {
    case CS5: bits = 0; break;
    case CS6: bits = 1; break;
    case CS7: bits = 2; break;
    default:  bits = 3; break; /* CS8 */
    }

    lcr_h = bits << 5 | UART_LCR_FEN;

    if (termios->c_cflag & CSTOPB)
        lcr_h |= BIT(3);
    if (termios->c_cflag & PARENB) {
        lcr_h |= BIT(1);
        if (!(termios->c_cflag & PARODD))
            lcr_h |= BIT(2);
    }

    cr = uap->cr;
    if (termios->c_cflag & CRTSCTS) {
        cr |= UART_CR_CTSEN | UART_CR_RTSEN;
        uap->autorts = true;
    } else {
        cr &= ~(UART_CR_CTSEN | UART_CR_RTSEN);
        uap->autorts = false;
    }

    spin_lock_irqsave(&port->lock, flags);

    uart_update_timeout(port, termios->c_cflag, baud);
    port->read_status_mask = 0;

    /* Disable UART during reconfiguration */
    pl011_write(uap, 0, UARTCR);

    pl011_write(uap, ibrd, UARTIBRD);
    pl011_write(uap, fbrd, UARTFBRD);
    pl011_write(uap, lcr_h, UARTLCR_H);
    pl011_write(uap, cr, UARTCR);

    uap->lcr_h = lcr_h;
    uap->cr    = cr;

    spin_unlock_irqrestore(&port->lock, flags);
}

static const char *pl011_type(struct uart_port *port)
{
    return DRIVER_NAME;
}

static void pl011_config_port(struct uart_port *port, int flags)
{
    if (flags & UART_CONFIG_TYPE)
        port->type = PORT_AMBA;
}

static int pl011_verify_port(struct uart_port *port,
                              struct serial_struct *ser)
{
    if (ser->type != PORT_UNKNOWN && ser->type != PORT_AMBA)
        return -EINVAL;
    return 0;
}

static const struct uart_ops pl011_uart_ops = {
    .tx_empty       = pl011_tx_empty,
    .get_mctrl      = pl011_get_mctrl,
    .set_mctrl      = pl011_set_mctrl,
    .start_tx       = pl011_start_tx,
    .stop_tx        = pl011_stop_tx,
    .stop_rx        = pl011_stop_rx,
    .enable_ms      = pl011_enable_ms,
    .startup        = pl011_startup,
    .shutdown       = pl011_shutdown,
    .set_termios    = pl011_set_termios,
    .type           = pl011_type,
    .config_port    = pl011_config_port,
    .verify_port    = pl011_verify_port,
};

/* ---------------------------------------------------------------
 * uart_driver registration
 * --------------------------------------------------------------- */
static struct uart_driver pl011_uart_driver = {
    .owner          = THIS_MODULE,
    .driver_name    = DRIVER_NAME,
    .dev_name       = "ttyPL",
    .major          = 0,   /* allocated dynamically */
    .minor          = 0,
    .nr             = PL011_NR_UARTS,
};

static struct uart_port pl011_ports[PL011_NR_UARTS];

/* ---------------------------------------------------------------
 * Power management
 * --------------------------------------------------------------- */
static int pl011_runtime_suspend(struct device *dev)
{
    struct pl011_port *uap = dev_get_drvdata(dev);
    clk_disable(uap->clk);
    dev_dbg(dev, "PL011 runtime suspend\n");
    return 0;
}

static int pl011_runtime_resume(struct device *dev)
{
    struct pl011_port *uap = dev_get_drvdata(dev);
    clk_enable(uap->clk);
    dev_dbg(dev, "PL011 runtime resume\n");
    return 0;
}

static const struct dev_pm_ops pl011_pm_ops = {
    SET_RUNTIME_PM_OPS(pl011_runtime_suspend,
                       pl011_runtime_resume, NULL)
};

/* ---------------------------------------------------------------
 * Platform driver probe / remove
 * --------------------------------------------------------------- */
static int pl011_probe(struct platform_device *pdev)
{
    struct pl011_port *uap;
    struct resource *res;
    int i, irq, ret;

    /* Find a free uart_port slot */
    for (i = 0; i < PL011_NR_UARTS; i++) {
        if (!pl011_ports[i].mapbase)
            break;
    }
    if (i == PL011_NR_UARTS)
        return -EBUSY;

    uap = devm_kzalloc(&pdev->dev, sizeof(*uap), GFP_KERNEL);
    if (!uap)
        return -ENOMEM;

    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!res)
        return -ENODEV;

    uap->port.membase = devm_ioremap_resource(&pdev->dev, res);
    if (IS_ERR(uap->port.membase))
        return PTR_ERR(uap->port.membase);

    irq = platform_get_irq(pdev, 0);
    if (irq < 0)
        return irq;

    uap->clk = devm_clk_get(&pdev->dev, NULL);
    if (IS_ERR(uap->clk)) {
        dev_err(&pdev->dev, "clk_get failed\n");
        return PTR_ERR(uap->clk);
    }

    uap->port.dev       = &pdev->dev;
    uap->port.mapbase   = res->start;
    uap->port.membase   = uap->port.membase;
    uap->port.irq       = irq;
    uap->port.iotype    = UPIO_MEM;
    uap->port.fifosize  = 16;
    uap->port.ops       = &pl011_uart_ops;
    uap->port.flags     = UPF_BOOT_AUTOCONF;
    uap->port.line      = i;
    uap->port.type      = PORT_AMBA;

    memcpy(&pl011_ports[i], &uap->port, sizeof(struct uart_port));

    platform_set_drvdata(pdev, uap);

    pm_runtime_set_autosuspend_delay(&pdev->dev, 3000);
    pm_runtime_use_autosuspend(&pdev->dev);
    pm_runtime_set_active(&pdev->dev);
    pm_runtime_enable(&pdev->dev);

    ret = uart_add_one_port(&pl011_uart_driver, &uap->port);
    if (ret) {
        pm_runtime_disable(&pdev->dev);
        return ret;
    }

    dev_info(&pdev->dev, "PL011 UART registered as ttyPL%d\n", i);
    return 0;
}

static int pl011_remove(struct platform_device *pdev)
{
    struct pl011_port *uap = platform_get_drvdata(pdev);

    pm_runtime_disable(&pdev->dev);
    uart_remove_one_port(&pl011_uart_driver, &uap->port);
    pl011_ports[uap->port.line].mapbase = 0;
    return 0;
}

/* ---------------------------------------------------------------
 * OF match table
 * --------------------------------------------------------------- */
static const struct of_device_id pl011_of_match[] = {
    { .compatible = "arm,pl011-sim" },
    { .compatible = "arm,primecell" },
    { /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, pl011_of_match);

static struct platform_driver pl011_platform_driver = {
    .probe  = pl011_probe,
    .remove = pl011_remove,
    .driver = {
        .name           = DRIVER_NAME,
        .of_match_table = pl011_of_match,
        .pm             = &pl011_pm_ops,
    },
};

/* ---------------------------------------------------------------
 * Module init / exit
 * --------------------------------------------------------------- */
static int __init pl011_init(void)
{
    int ret;

    ret = uart_register_driver(&pl011_uart_driver);
    if (ret)
        return ret;

    ret = platform_driver_register(&pl011_platform_driver);
    if (ret) {
        uart_unregister_driver(&pl011_uart_driver);
        return ret;
    }
    return 0;
}

static void __exit pl011_exit(void)
{
    platform_driver_unregister(&pl011_platform_driver);
    uart_unregister_driver(&pl011_uart_driver);
}

module_init(pl011_init);
module_exit(pl011_exit);

MODULE_AUTHOR("BSP Engineer");
MODULE_DESCRIPTION("ARM PL011 UART Driver (QEMU Simulation)");
MODULE_LICENSE("GPL v2");
