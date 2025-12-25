// SPDX-License-Identifier: GPL-2.0
/*
 * USB CDC-ACM Gadget Driver
 * Implements a virtual serial port over USB using the CDC ACM class.
 *
 * Uses Linux USB composite framework. Exposes /dev/ttyACM0 on the host.
 *
 * Descriptors:
 *   - Device descriptor
 *   - Configuration descriptor
 *   - CDC Communication Interface descriptor
 *   - CDC Union / Call Management functional descriptors
 *   - CDC Data Interface descriptor
 *   - Interrupt IN endpoint (notifications)
 *   - Bulk IN endpoint (data to host)
 *   - Bulk OUT endpoint (data from host)
 *
 * Configfs setup (in userspace):
 *   mkdir /sys/kernel/config/usb_gadget/g1
 *   echo 0x1d6b > .../idVendor
 *   echo 0x0104 > .../idProduct
 *   mkdir .../strings/0x409
 *   echo "BSP Gadget" > .../strings/0x409/manufacturer
 *   mkdir .../configs/c.1
 *   mkdir .../functions/acm.0
 *   ln -s .../functions/acm.0 .../configs/c.1/
 *   echo fe800000.usb > .../UDC
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/usb/composite.h>
#include <linux/usb/ch9.h>
#include <linux/usb/cdc.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/uaccess.h>

#define CDC_ACM_NO_VENDOR_ID    0x1d6b   /* Linux Foundation */
#define CDC_ACM_NO_PRODUCT_ID   0x0104   /* Multifunction Composite Gadget */
#define CDC_ACM_VERSION         0x0200

#define ACM_CTRL_DTR            0x01
#define ACM_CTRL_RTS            0x02
#define ACM_CTRL_DCD            0x01
#define ACM_CTRL_DSR            0x02

#define ACM_HS_MAX_PACKET       512
#define ACM_FS_MAX_PACKET       64
#define ACM_NOTIFY_MAX_PACKET   10
#define ACM_QUEUE_DEPTH         16
#define ACM_BUF_SIZE            4096

/* ----------------------------------------------------------------
 * USB Descriptors
 * --------------------------------------------------------------- */

/* Device descriptor */
static struct usb_device_descriptor acm_device_desc = {
    .bLength            = sizeof(acm_device_desc),
    .bDescriptorType    = USB_DT_DEVICE,
    .bcdUSB             = cpu_to_le16(0x0200),
    .bDeviceClass       = USB_CLASS_COMM,
    .bDeviceSubClass    = 0,
    .bDeviceProtocol    = 0,
    .bMaxPacketSize0    = 64,
    .idVendor           = cpu_to_le16(CDC_ACM_NO_VENDOR_ID),
    .idProduct          = cpu_to_le16(CDC_ACM_NO_PRODUCT_ID),
    .bcdDevice          = cpu_to_le16(CDC_ACM_VERSION),
    .iManufacturer      = 0,
    .iProduct           = 0,
    .iSerialNumber      = 0,
    .bNumConfigurations = 1,
};

/* CDC header functional descriptor */
static struct usb_cdc_header_desc acm_header_desc = {
    .bLength            = sizeof(acm_header_desc),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_HEADER_TYPE,
    .bcdCDC             = cpu_to_le16(0x0110),
};

/* CDC Call Management functional descriptor */
static struct usb_cdc_call_mgmt_descriptor acm_call_mgmt_desc = {
    .bLength            = sizeof(acm_call_mgmt_desc),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_CALL_MANAGEMENT_TYPE,
    .bmCapabilities     = 0,
    .bDataInterface     = 0x01,
};

/* CDC ACM functional descriptor */
static struct usb_cdc_acm_descriptor acm_acm_desc = {
    .bLength            = sizeof(acm_acm_desc),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_ACM_TYPE,
    .bmCapabilities     = USB_CDC_CAP_LINE,
};

/* CDC Union functional descriptor */
static struct usb_cdc_union_desc acm_union_desc = {
    .bLength            = sizeof(acm_union_desc),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_UNION_TYPE,
    .bMasterInterface0  = 0x00,
    .bSlaveInterface0   = 0x01,
};

/* ----------------------------------------------------------------
 * Per-function state
 * --------------------------------------------------------------- */

/**
 * struct f_acm - CDC-ACM function state
 */
struct f_acm {
    struct usb_function         func;
    struct usb_ep              *ep_notify;
    struct usb_ep              *ep_in;
    struct usb_ep              *ep_out;

    struct usb_request         *notify_req;
    struct list_head            tx_queue;   /* pending TX requests */
    struct list_head            rx_queue;   /* pending RX requests */
    spinlock_t                  lock;

    struct tty_driver          *tty_driver;
    struct tty_port             port;
    int                         open_count;

    u8                          ctrl_dtr_rts;
    u8                          notify_serial_state;

    struct work_struct          rx_work;
    wait_queue_head_t           write_wq;

    /* Line coding (baud, stop bits, parity, data bits) */
    struct usb_cdc_line_coding  line_coding;
};

static inline struct f_acm *func_to_acm(struct usb_function *f)
{
    return container_of(f, struct f_acm, func);
}

/* ----------------------------------------------------------------
 * RX work — push received bytes to TTY layer
 * --------------------------------------------------------------- */
static void acm_rx_work(struct work_struct *work)
{
    struct f_acm *acm = container_of(work, struct f_acm, rx_work);
    struct usb_request *req;
    unsigned long flags;

    spin_lock_irqsave(&acm->lock, flags);
    while (!list_empty(&acm->rx_queue)) {
        req = list_first_entry(&acm->rx_queue,
                                struct usb_request, list);
        list_del(&req->list);
        spin_unlock_irqrestore(&acm->lock, flags);

        if (req->actual > 0 && acm->open_count > 0) {
            tty_insert_flip_string(&acm->port,
                                   req->buf, req->actual);
            tty_flip_buffer_push(&acm->port);
        }

        /* Requeue for next packet */
        req->length = ACM_BUF_SIZE;
        usb_ep_queue(acm->ep_out, req, GFP_ATOMIC);

        spin_lock_irqsave(&acm->lock, flags);
    }
    spin_unlock_irqrestore(&acm->lock, flags);
}

/* ----------------------------------------------------------------
 * USB request callbacks
 * --------------------------------------------------------------- */
static void acm_complete_in(struct usb_ep *ep, struct usb_request *req)
{
    struct f_acm *acm = ep->driver_data;

    if (req->status != 0)
        pr_debug("acm: tx complete status=%d\n", req->status);

    wake_up_interruptible(&acm->write_wq);
    usb_ep_free_request(ep, req);
}

static void acm_complete_out(struct usb_ep *ep, struct usb_request *req)
{
    struct f_acm *acm = ep->driver_data;
    unsigned long flags;

    if (req->status == 0) {
        spin_lock_irqsave(&acm->lock, flags);
        list_add_tail(&req->list, &acm->rx_queue);
        spin_unlock_irqrestore(&acm->lock, flags);
        schedule_work(&acm->rx_work);
    } else {
        /* Requeue on error */
        req->length = ACM_BUF_SIZE;
        usb_ep_queue(ep, req, GFP_ATOMIC);
    }
}

/* ----------------------------------------------------------------
 * Control request handler (SET_LINE_CODING, SET_CONTROL_LINE_STATE)
 * --------------------------------------------------------------- */
static int acm_setup(struct usb_function *f,
                      const struct usb_ctrlrequest *ctrl)
{
    struct f_acm *acm = func_to_acm(f);
    struct usb_composite_dev *cdev = f->config->cdev;
    struct usb_request *req = cdev->req;
    int value = -EOPNOTSUPP;
    u16 wValue  = le16_to_cpu(ctrl->wValue);
    u16 wLength = le16_to_cpu(ctrl->wLength);

    switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {

    /* Host sends line coding (baud, stop, parity, bits) */
    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
        | USB_CDC_SET_LINE_CODING:
        if (wLength != sizeof(acm->line_coding))
            break;
        value = wLength;
        memcpy(&acm->line_coding, req->buf,
               sizeof(acm->line_coding));
        pr_debug("acm: SET_LINE_CODING baud=%u\n",
                 le32_to_cpu(acm->line_coding.dwDTERate));
        break;

    /* Host sends DTR/RTS state */
    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
        | USB_CDC_SET_CONTROL_LINE_STATE:
        acm->ctrl_dtr_rts = (u8)wValue;
        pr_debug("acm: control line state DTR=%d RTS=%d\n",
                 !!(wValue & ACM_CTRL_DTR),
                 !!(wValue & ACM_CTRL_RTS));
        value = 0;
        break;

    /* Host requests line coding */
    case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
        | USB_CDC_GET_LINE_CODING:
        value = min_t(u16, wLength, sizeof(acm->line_coding));
        memcpy(req->buf, &acm->line_coding, value);
        break;
    }

    if (value >= 0) {
        req->zero   = (value < wLength);
        req->length = value;
        usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
    }

    return value;
}

/* ----------------------------------------------------------------
 * usb_function bind/unbind
 * --------------------------------------------------------------- */
static int acm_bind(struct usb_configuration *c, struct usb_function *f)
{
    struct f_acm *acm = func_to_acm(f);
    struct usb_composite_dev *cdev = c->cdev;
    struct usb_ep *ep;
    int ret;

    /* Allocate endpoints */
    ep = usb_ep_autoconfig(cdev->gadget, &(struct usb_endpoint_descriptor){
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = USB_DIR_IN,
        .bmAttributes     = USB_ENDPOINT_XFER_INT,
        .wMaxPacketSize   = cpu_to_le16(ACM_NOTIFY_MAX_PACKET),
        .bInterval        = 6,
    });
    if (!ep) { ret = -ENODEV; goto fail; }
    acm->ep_notify = ep;
    ep->driver_data = acm;

    ep = usb_ep_autoconfig(cdev->gadget, &(struct usb_endpoint_descriptor){
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = USB_DIR_IN,
        .bmAttributes     = USB_ENDPOINT_XFER_BULK,
        .wMaxPacketSize   = cpu_to_le16(ACM_HS_MAX_PACKET),
    });
    if (!ep) { ret = -ENODEV; goto fail; }
    acm->ep_in = ep;
    ep->driver_data = acm;

    ep = usb_ep_autoconfig(cdev->gadget, &(struct usb_endpoint_descriptor){
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = USB_DIR_OUT,
        .bmAttributes     = USB_ENDPOINT_XFER_BULK,
        .wMaxPacketSize   = cpu_to_le16(ACM_HS_MAX_PACKET),
    });
    if (!ep) { ret = -ENODEV; goto fail; }
    acm->ep_out = ep;
    ep->driver_data = acm;

    return 0;
fail:
    dev_err(&cdev->gadget->dev, "acm_bind failed: %d\n", ret);
    return ret;
}

static void acm_unbind(struct usb_configuration *c, struct usb_function *f)
{
    struct f_acm *acm = func_to_acm(f);
    cancel_work_sync(&acm->rx_work);
    pr_debug("acm: unbound\n");
}

static void acm_disable(struct usb_function *f)
{
    struct f_acm *acm = func_to_acm(f);
    usb_ep_disable(acm->ep_in);
    usb_ep_disable(acm->ep_out);
    usb_ep_disable(acm->ep_notify);
}

static int acm_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
    struct f_acm *acm = func_to_acm(f);
    struct usb_composite_dev *cdev = f->config->cdev;
    struct usb_request *req;
    int i, ret;

    if (intf == 0)
        return 0; /* Control interface, nothing to enable */

    /* Enable data endpoints */
    usb_ep_enable(acm->ep_in);
    usb_ep_enable(acm->ep_out);

    /* Queue RX buffers */
    for (i = 0; i < ACM_QUEUE_DEPTH; i++) {
        req = usb_ep_alloc_request(acm->ep_out, GFP_ATOMIC);
        if (!req) break;
        req->buf     = kmalloc(ACM_BUF_SIZE, GFP_ATOMIC);
        req->length  = ACM_BUF_SIZE;
        req->complete = acm_complete_out;
        if (!req->buf) {
            usb_ep_free_request(acm->ep_out, req);
            break;
        }
        ret = usb_ep_queue(acm->ep_out, req, GFP_ATOMIC);
        if (ret) {
            kfree(req->buf);
            usb_ep_free_request(acm->ep_out, req);
            break;
        }
    }

    pr_info("acm: interface %u enabled, alt=%u\n", intf, alt);
    return 0;
}

/* ----------------------------------------------------------------
 * Module-level composite driver registration
 * --------------------------------------------------------------- */
static struct f_acm _acm;

static int bsp_acm_bind(struct usb_composite_dev *cdev)
{
    struct f_acm *acm = &_acm;
    int ret;

    memset(acm, 0, sizeof(*acm));
    spin_lock_init(&acm->lock);
    INIT_LIST_HEAD(&acm->tx_queue);
    INIT_LIST_HEAD(&acm->rx_queue);
    INIT_WORK(&acm->rx_work, acm_rx_work);
    init_waitqueue_head(&acm->write_wq);

    /* Default line coding: 115200 8N1 */
    acm->line_coding.dwDTERate   = cpu_to_le32(115200);
    acm->line_coding.bCharFormat = 0; /* 1 stop bit */
    acm->line_coding.bParityType = 0; /* no parity */
    acm->line_coding.bDataBits   = 8;

    acm->func.name       = "acm";
    acm->func.bind       = acm_bind;
    acm->func.unbind     = acm_unbind;
    acm->func.set_alt    = acm_set_alt;
    acm->func.disable    = acm_disable;
    acm->func.setup      = acm_setup;

    ret = usb_add_config_only(cdev, &(struct usb_configuration){
        .label          = "CDC ACM",
        .bConfigurationValue = 1,
        .bmAttributes   = USB_CONFIG_ATT_ONE | USB_CONFIG_ATT_SELFPOWER,
        .MaxPower       = 250,
    });

    pr_info("BSP ACM gadget bound\n");
    return 0;
}

static int bsp_acm_unbind(struct usb_composite_dev *cdev)
{
    pr_info("BSP ACM gadget unbound\n");
    return 0;
}

static struct usb_composite_driver bsp_acm_driver = {
    .name      = "bsp_acm",
    .dev       = &acm_device_desc,
    .bind      = bsp_acm_bind,
    .unbind    = bsp_acm_unbind,
    .iManufacturer = "BSP Team",
    .iProduct      = "BSP CDC-ACM Gadget",
};

module_usb_composite_driver(bsp_acm_driver);

MODULE_AUTHOR("BSP Team");
MODULE_DESCRIPTION("USB CDC-ACM Gadget for QEMU ARM64");
MODULE_LICENSE("GPL v2");
