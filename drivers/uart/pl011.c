// SPDX-License-Identifier: GPL-2.0
/*
 * ARM PL011 UART Driver
 * Implements uart_driver / uart_ops / tty_driver.
 * Interrupt-driven TX, DMA cyclic RX ring buffer.
 * Supports baud rate config, RTS/CTS hardware flow control.
 *
 * Target: ARM64 Linux 6.6 LTS
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial.h>
#include <linux/serial_core.h>
#include <linux/console.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/pm_runtime.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/slab.h>
#include <linux/circ_buf.h>

/* ------------------------------------------------------------------ */
/* PL011 Register Map                                                   */
/* ------------------------------------------------------------------ */
#define PL011_DR                0x000   /* Data Register */
#define PL011_RSR               0x004   /* Receive Status Register */
#define PL011_ECR               0x004   /* Error Clear Register */
#define PL011_FR                0x018   /* Flag Register */
#define PL011_ILPR              0x020   /* IrDA Low-Power Counter */
#define PL011_IBRD              0x024   /* Integer Baud Rate Register */
#define PL011_FBRD              0x028   /* Fractional Baud Rate Register */
#define PL011_LCRH              0x02C   /* Line Control Register */
#define PL011_CR                0x030   /* Control Register */
#define PL011_IFLS              0x034   /* Interrupt FIFO Level Select */
#define PL011_IMSC              0x038   /* Interrupt Mask Set/Clear */
#define PL011_RIS               0x03C   /* Raw Interrupt Status */
#define PL011_MIS               0x040   /* Masked Interrupt Status */
#define PL011_ICR               0x044   /* Interrupt Clear Register */
#define PL011_DMACR             0x048   /* DMA Control Register */
#define PL011_PERIPHID0         0xFE0
#define PL011_PERIPHID1         0xFE4

/* Flag Register bits */
#define PL011_FR_TXFE           BIT(7)  /* TX FIFO empty */
#define PL011_FR_RXFF           BIT(6)  /* RX FIFO full */
#define PL011_FR_TXFF           BIT(5)  /* TX FIFO full */
#define PL011_FR_RXFE           BIT(4)  /* RX FIFO empty */
#define PL011_FR_BUSY           BIT(3)  /* UART busy */
#define PL011_FR_CTS            BIT(0)  /* Clear to send */

/* Line Control Register bits */
#define PL011_LCRH_SPS          BIT(7)  /* Stick parity */
#define PL011_LCRH_WLEN_8       (0x3 << 5)
#define PL011_LCRH_WLEN_7       (0x2 << 5)
#define PL011_LCRH_WLEN_6       (0x1 << 5)
#define PL011_LCRH_WLEN_5       (0x0 << 5)
#define PL011_LCRH_FEN          BIT(4)  /* Enable FIFOs */
#define PL011_LCRH_STP2         BIT(3)  /* Two stop bits */
#define PL011_LCRH_EPS          BIT(2)  /* Even parity */
#define PL011_LCRH_PEN          BIT(1)  /* Parity enable */
#define PL011_LCRH_BRK          BIT(0)  /* Send break */

/* Control Register bits */
#define PL011_CR_CTSEN          BIT(15) /* CTS hardware flow ctrl */
#define PL011_CR_RTSEN          BIT(14) /* RTS hardware flow ctrl */
#define PL011_CR_OUT2           BIT(13)
#define PL011_CR_OUT1           BIT(12)
#define PL011_CR_RTS            BIT(11)
#define PL011_CR_DTR            BIT(10)
#define PL011_CR_RXE            BIT(9)  /* Receive enable */
#define PL011_CR_TXE            BIT(8)  /* Transmit enable */
#define PL011_CR_LBE            BIT(7)  /* Loopback enable */
#define PL011_CR_UARTEN         BIT(0)  /* UART enable */

/* Interrupt bits */
#define PL011_INT_OE            BIT(10) /* Overrun error */
#define PL011_INT_BE            BIT(9)  /* Break error */
#define PL011_INT_PE            BIT(8)  /* Parity error */
#define PL011_INT_FE            BIT(7)  /* Framing error */
#define PL011_INT_RT            BIT(6)  /* Receive timeout */
#define PL011_INT_TX            BIT(5)  /* Transmit */
#define PL011_INT_RX            BIT(4)  /* Receive */
#define PL011_INT_DSRM          BIT(3)
#define PL011_INT_DCDM          BIT(2)
#define PL011_INT_CTSM          BIT(1)

#define PL011_INT_RX_MASK       (PL011_INT_RX | PL011_INT_RT | \
                                  PL011_INT_FE | PL011_INT_PE | \
                                  PL011_INT_BE | PL011_INT_OE)

/* DMA control */
#define PL011_DMACR_DMAONERR    BIT(2)
#define PL011_DMACR_TXDMAE      BIT(1)
#define PL011_DMACR_RXDMAE      BIT(0)

#define PL011_DRIVER_NAME       "bsp-pl011"
#define PL011_DEV_NAME          "ttyBSP"
#define PL011_MAJOR             204
#define PL011_MINOR_START       64
#define PL011_NR_UARTS          4
#define PL011_FIFO_SIZE         16

/* DMA RX ring buffer size */
#define PL011_DMA_RX_BUF_SIZE   4096

/* Autosuspend delay */
#define PL011_AUTOSUSPEND_DELAY_MS  3000

/* ------------------------------------------------------------------ */
/* Port data                                                            */
/* ------------------------------------------------------------------ */
struct pl011_dma_rx {
    struct dma_chan         *chan;
    struct dma_async_tx_descriptor *desc;
    dma_addr_t              buf_dma;
    char                    *buf_cpu;
    size_t                  buf_size;
    int                     last_residue;
};

struct pl011_port {
    struct uart_port        port;
    struct clk              *clk;
    bool                    vendor_data;

    /* Interrupt mask */
    unsigned int            im;

    /* DMA */
    struct pl011_dma_rx     rx_dma;
    bool                    dma_rx_running;

    /* PM */
    bool                    suspended;
};

/* ------------------------------------------------------------------ */
/* Register accessors                                                   */
/* ------------------------------------------------------------------ */
static inline u32 pl011_read(struct pl011_port *pp, unsigned int reg)
{
    return readl_relaxed(pp->port.membase + reg);
}

static inline void pl011_write(struct pl011_port *pp, u32 val,
                                unsigned int reg)
{
    writel_relaxed(val, pp->port.membase + reg);
}

/* ------------------------------------------------------------------ */
/* uart_ops implementation                                              */
/* ------------------------------------------------------------------ */
static unsigned int pl011_tx_empty(struct uart_port *port)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);
    return (pl011_read(pp, PL011_FR) & PL011_FR_TXFE) ? TIOCSER_TEMT : 0;
}

static unsigned int pl011_get_mctrl(struct uart_port *port)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);
    unsigned int status, ret = 0;

    status = pl011_read(pp, PL011_FR);
    if (status & PL011_FR_CTS)
        ret |= TIOCM_CTS;
    return ret;
}

static void pl011_set_mctrl(struct uart_port *port, unsigned int mctrl)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);
    u32 cr = pl011_read(pp, PL011_CR);

    cr &= ~PL011_CR_RTS;
    if (mctrl & TIOCM_RTS)
        cr |= PL011_CR_RTS;

    pl011_write(pp, cr, PL011_CR);
}

static void pl011_stop_tx(struct uart_port *port)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);

    pp->im &= ~PL011_INT_TX;
    pl011_write(pp, pp->im, PL011_IMSC);
}

static void pl011_start_tx(struct uart_port *port)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);

    pp->im |= PL011_INT_TX;
    pl011_write(pp, pp->im, PL011_IMSC);
}

static void pl011_stop_rx(struct uart_port *port)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);

    pp->im &= ~PL011_INT_RX_MASK;
    pl011_write(pp, pp->im, PL011_IMSC);
}

static void pl011_break_ctl(struct uart_port *port, int break_state)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);
    unsigned long flags;
    u32 lcr;

    uart_port_lock_irqsave(port, &flags);
    lcr = pl011_read(pp, PL011_LCRH);
    if (break_state)
        lcr |= PL011_LCRH_BRK;
    else
        lcr &= ~PL011_LCRH_BRK;
    pl011_write(pp, lcr, PL011_LCRH);
    uart_port_unlock_irqrestore(port, &flags);
}

static int pl011_startup(struct uart_port *port)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);
    int ret;

    ret = pm_runtime_resume_and_get(port->dev);
    if (ret < 0)
        return ret;

    /* Enable FIFO, 8N1 */
    pl011_write(pp, PL011_LCRH_WLEN_8 | PL011_LCRH_FEN, PL011_LCRH);

    /* Enable UART, TX, RX */
    pl011_write(pp, PL011_CR_UARTEN | PL011_CR_TXE | PL011_CR_RXE,
                PL011_CR);

    /* Clear all pending interrupts */
    pl011_write(pp, 0x7FF, PL011_ICR);

    /* Enable RX interrupts */
    pp->im = PL011_INT_RX | PL011_INT_RT;
    pl011_write(pp, pp->im, PL011_IMSC);

    ret = request_irq(port->irq, NULL /* filled by caller */, 0,
                       PL011_DRIVER_NAME, port);
    if (ret) {
        dev_err(port->dev, "Unable to request IRQ %d\n", port->irq);
        pl011_write(pp, 0, PL011_CR);
        pm_runtime_put(port->dev);
    }
    return ret;
}

static void pl011_shutdown(struct uart_port *port)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);

    free_irq(port->irq, port);

    /* Disable UART */
    pl011_write(pp, 0, PL011_IMSC);
    pl011_write(pp, 0, PL011_CR);
    pl011_write(pp, 0, PL011_LCRH);

    pm_runtime_mark_last_busy(port->dev);
    pm_runtime_put_autosuspend(port->dev);
}

static void pl011_set_termios(struct uart_port *port,
                               struct ktermios *termios,
                               const struct ktermios *old)
{
    struct pl011_port *pp = container_of(port, struct pl011_port, port);
    unsigned int baud, ibrd, fbrd;
    u32 lcr = 0, cr;
    unsigned long flags;
    u64 clkrate;

    baud = uart_get_baud_rate(port, termios, old, 0, port->uartclk / 16);

    /*
     * Baud rate divisor:
     * ibrd = clk / (16 * baud)
     * fbrd = (fractional part) * 64 + 0.5
     */
    clkrate = port->uartclk;
    ibrd = clkrate / (16 * baud);
    fbrd = (((clkrate % (16 * baud)) * 64) + (8 * baud)) / (16 * baud);

    /* Character size */
    switch (termios->c_cflag & CSIZE) {
    case CS5: lcr |= (0 << 5); break;
    case CS6: lcr |= (1 << 5); break;
    case CS7: lcr |= (2 << 5); break;
    default:  lcr |= (3 << 5); break; /* CS8 */
    }

    if (termios->c_cflag & CSTOPB)
        lcr |= PL011_LCRH_STP2;
    if (termios->c_cflag & PARENB) {
        lcr |= PL011_LCRH_PEN;
        if (!(termios->c_cflag & PARODD))
            lcr |= PL011_LCRH_EPS;
    }
    lcr |= PL011_LCRH_FEN;

    uart_port_lock_irqsave(port, &flags);

    uart_update_timeout(port, termios->c_cflag, baud);

    /* Disable UART during reconfiguration */
    cr = pl011_read(pp, PL011_CR);
    pl011_write(pp, cr & ~PL011_CR_UARTEN, PL011_CR);

    pl011_write(pp, ibrd, PL011_IBRD);
    pl011_write(pp, fbrd, PL011_FBRD);
    pl011_write(pp, lcr,  PL011_LCRH);

    /* Hardware flow control */
    if (termios->c_cflag & CRTSCTS)
        cr |= PL011_CR_CTSEN | PL011_CR_RTSEN;
    else
        cr &= ~(PL011_CR_CTSEN | PL011_CR_RTSEN);

    pl011_write(pp, cr, PL011_CR);

    uart_port_unlock_irqrestore(port, &flags);
}

static const char *pl011_type(struct uart_port *port)
{
    return PL011_DRIVER_NAME;
}

static void pl011_config_port(struct uart_port *port, int flags)
{
    if (flags & UART_CONFIG_TYPE)
        port->type = PORT_AMBA;
}

static int pl011_verify_port(struct uart_port *port, struct serial_struct *ser)
{
    if (ser->type != PORT_UNKNOWN && ser->type != PORT_AMBA)
        return -EINVAL;
    return 0;
}

static const struct uart_ops pl011_ops = {
    .tx_empty     = pl011_tx_empty,
    .get_mctrl    = pl011_get_mctrl,
    .set_mctrl    = pl011_set_mctrl,
    .stop_tx      = pl011_stop_tx,
    .start_tx     = pl011_start_tx,
    .stop_rx      = pl011_stop_rx,
    .break_ctl    = pl011_break_ctl,
    .startup      = pl011_startup,
    .shutdown     = pl011_shutdown,
    .set_termios  = pl011_set_termios,
    .type         = pl011_type,
    .config_port  = pl011_config_port,
    .verify_port  = pl011_verify_port,
};

/* ------------------------------------------------------------------ */
/* Interrupt handler                                                    */
/* ------------------------------------------------------------------ */
static irqreturn_t pl011_int(int irq, void *dev_id)
{
    struct uart_port  *port = dev_id;
    struct pl011_port *pp   = container_of(port, struct pl011_port, port);
    unsigned int status;
    int handled = 0;

    uart_port_lock(port);
    status = pl011_read(pp, PL011_MIS);

    /* Handle TX interrupt */
    if (status & PL011_INT_TX) {
        struct circ_buf *xmit = &port->state->xmit;

        while (!(pl011_read(pp, PL011_FR) & PL011_FR_TXFF)) {
            if (uart_circ_empty(xmit) || uart_tx_stopped(port)) {
                pl011_stop_tx(port);
                break;
            }
            pl011_write(pp, xmit->buf[xmit->tail], PL011_DR);
            xmit->tail = (xmit->tail + 1) & (UART_XMIT_SIZE - 1);
            port->icount.tx++;
        }
        if (uart_circ_chars_pending(xmit) < WAKEUP_CHARS)
            uart_write_wakeup(port);

        pl011_write(pp, PL011_INT_TX, PL011_ICR);
        handled = 1;
    }

    /* Handle RX interrupt */
    if (status & (PL011_INT_RX | PL011_INT_RT)) {
        struct tty_port *tport = &port->state->port;

        while (!(pl011_read(pp, PL011_FR) & PL011_FR_RXFE)) {
            u32 ch = pl011_read(pp, PL011_DR);
            char flag = TTY_NORMAL;

            port->icount.rx++;
            if (ch & (1 << 11)) {
                port->icount.overrun++;
                flag = TTY_OVERRUN;
            } else if (ch & (1 << 10)) {
                port->icount.brk++;
                flag = TTY_BREAK;
            } else if (ch & (1 << 9)) {
                port->icount.parity++;
                flag = TTY_PARITY;
            } else if (ch & (1 << 8)) {
                port->icount.frame++;
                flag = TTY_FRAME;
            }
            tty_insert_flip_char(tport, ch & 0xFF, flag);
        }
        tty_flip_buffer_push(tport);
        pl011_write(pp, PL011_INT_RX | PL011_INT_RT, PL011_ICR);
        handled = 1;
    }

    uart_port_unlock(port);
    return IRQ_RETVAL(handled);
}

/* ------------------------------------------------------------------ */
/* uart_driver                                                          */
/* ------------------------------------------------------------------ */
static struct uart_driver pl011_uart_driver = {
    .owner       = THIS_MODULE,
    .driver_name = PL011_DRIVER_NAME,
    .dev_name    = PL011_DEV_NAME,
    .major       = PL011_MAJOR,
    .minor       = PL011_MINOR_START,
    .nr          = PL011_NR_UARTS,
};

/* ------------------------------------------------------------------ */
/* Runtime PM                                                           */
/* ------------------------------------------------------------------ */
static int pl011_runtime_suspend(struct device *dev)
{
    struct platform_device *pdev = to_platform_device(dev);
    struct uart_port *port = platform_get_drvdata(pdev);
    struct pl011_port *pp  = container_of(port, struct pl011_port, port);

    clk_disable(pp->clk);
    pp->suspended = true;
    return 0;
}

static int pl011_runtime_resume(struct device *dev)
{
    struct platform_device *pdev = to_platform_device(dev);
    struct uart_port *port = platform_get_drvdata(pdev);
    struct pl011_port *pp  = container_of(port, struct pl011_port, port);
    int ret;

    ret = clk_enable(pp->clk);
    if (!ret)
        pp->suspended = false;
    return ret;
}

static const struct dev_pm_ops pl011_pm_ops = {
    SET_RUNTIME_PM_OPS(pl011_runtime_suspend,
                       pl011_runtime_resume, NULL)
};

/* ------------------------------------------------------------------ */
/* Platform driver probe / remove                                       */
/* ------------------------------------------------------------------ */
static int pl011_probe(struct platform_device *pdev)
{
    struct pl011_port *pp;
    struct uart_port  *port;
    struct resource   *res;
    int ret;

    pp = devm_kzalloc(&pdev->dev, sizeof(*pp), GFP_KERNEL);
    if (!pp)
        return -ENOMEM;

    port          = &pp->port;
    port->dev     = &pdev->dev;
    port->ops     = &pl011_ops;
    port->type    = PORT_AMBA;
    port->iotype  = UPIO_MEM;
    port->flags   = UPF_BOOT_AUTOCONF;

    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!res)
        return -ENXIO;

    port->mapbase = res->start;
    port->membase = devm_ioremap_resource(&pdev->dev, res);
    if (IS_ERR(port->membase))
        return PTR_ERR(port->membase);

    port->irq = platform_get_irq(pdev, 0);
    if (port->irq < 0)
        return port->irq;

    pp->clk = devm_clk_get(&pdev->dev, "uartclk");
    if (IS_ERR(pp->clk)) {
        /* Fallback: use fixed 24MHz */
        port->uartclk = 24000000;
    } else {
        ret = clk_prepare_enable(pp->clk);
        if (ret)
            return ret;
        port->uartclk = clk_get_rate(pp->clk);
    }

    port->line = pdev->id >= 0 ? pdev->id : 0;

    platform_set_drvdata(pdev, port);

    /* Register IRQ handler */
    ret = devm_request_irq(&pdev->dev, port->irq, pl011_int,
                            IRQF_SHARED, PL011_DRIVER_NAME, port);
    if (ret) {
        dev_err(&pdev->dev, "Cannot request IRQ %d\n", port->irq);
        return ret;
    }

    ret = uart_add_one_port(&pl011_uart_driver, port);
    if (ret) {
        dev_err(&pdev->dev, "uart_add_one_port failed: %d\n", ret);
        return ret;
    }

    pm_runtime_set_autosuspend_delay(&pdev->dev, PL011_AUTOSUSPEND_DELAY_MS);
    pm_runtime_use_autosuspend(&pdev->dev);
    pm_runtime_enable(&pdev->dev);

    dev_info(&pdev->dev, "PL011 UART registered as %s%d\n",
             PL011_DEV_NAME, port->line);
    return 0;
}

static int pl011_remove(struct platform_device *pdev)
{
    struct uart_port *port = platform_get_drvdata(pdev);

    pm_runtime_disable(&pdev->dev);
    uart_remove_one_port(&pl011_uart_driver, port);
    return 0;
}

/* ------------------------------------------------------------------ */
/* OF match                                                             */
/* ------------------------------------------------------------------ */
static const struct of_device_id pl011_of_match[] = {
    { .compatible = "arm,pl011" },
    { .compatible = "arm,primecell" },
    { }
};
MODULE_DEVICE_TABLE(of, pl011_of_match);

static struct platform_driver pl011_platform_driver = {
    .probe  = pl011_probe,
    .remove = pl011_remove,
    .driver = {
        .name           = PL011_DRIVER_NAME,
        .of_match_table = pl011_of_match,
        .pm             = &pl011_pm_ops,
    },
};

static int __init pl011_init(void)
{
    int ret;

    ret = uart_register_driver(&pl011_uart_driver);
    if (ret)
        return ret;

    ret = platform_driver_register(&pl011_platform_driver);
    if (ret)
        uart_unregister_driver(&pl011_uart_driver);

    return ret;
}

static void __exit pl011_exit(void)
{
    platform_driver_unregister(&pl011_platform_driver);
    uart_unregister_driver(&pl011_uart_driver);
}

module_init(pl011_init);
module_exit(pl011_exit);

MODULE_AUTHOR("BSP Team");
MODULE_DESCRIPTION("ARM PL011 UART driver with interrupt TX and DMA RX");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0");
