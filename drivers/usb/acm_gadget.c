// SPDX-License-Identifier: GPL-2.0
/*
 * USB CDC-ACM Gadget Driver
 * Uses Linux USB composite framework.
 * Implements bulk IN/OUT endpoints.
 * Exposes /dev/ttyACM0 to USB host.
 *
 * Target: ARM64 Linux 6.6 LTS
 * Configured via configfs.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/utsname.h>
#include <linux/usb/ch9.h>
#include <linux/usb/gadget.h>
#include <linux/usb/composite.h>
#include <linux/usb/cdc.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/serial.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>

/* ------------------------------------------------------------------ */
/* Descriptor IDs                                                       */
/* ------------------------------------------------------------------ */
#define CDC_ACM_DATA_INTF_ID        0
#define CDC_ACM_CTRL_INTF_ID        1
#define CDC_ACM_NUM_INTERFACES      2

/* Request pool size */
#define ACM_RX_REQ_MAX              4
#define ACM_TX_REQ_MAX              4
#define ACM_MAX_PACKET_SIZE         512   /* HS bulk */
#define ACM_FS_MAX_PACKET_SIZE      64

/* Notification buffer size */
#define ACM_NOTIFY_MAXPACKET        10
#define ACM_NOTIFY_INTERVAL_MS      32

/* TTY */
#define ACM_TTY_MAJOR               166
#define ACM_TTY_MINORS              4

/* ------------------------------------------------------------------ */
/* USB descriptors                                                      */
/* ------------------------------------------------------------------ */

/* Device descriptor */
static struct usb_device_descriptor acm_device_desc = {
    .bLength            = USB_DT_DEVICE_SIZE,
    .bDescriptorType    = USB_DT_DEVICE,
    .bcdUSB             = cpu_to_le16(0x0200),
    .bDeviceClass       = USB_CLASS_COMM,
    .bDeviceSubClass    = 0,
    .bDeviceProtocol    = 0,
    .bMaxPacketSize0    = 64,
    .idVendor           = cpu_to_le16(0x1D6B),  /* Linux Foundation */
    .idProduct          = cpu_to_le16(0x0104),  /* Multifunction Composite Gadget */
    .bcdDevice          = cpu_to_le16(0x0100),
    .iManufacturer      = 0,
    .iProduct           = 0,
    .iSerialNumber      = 0,
    .bNumConfigurations = 1,
};

/* CDC Header functional descriptor */
static struct usb_cdc_header_desc acm_header_desc = {
    .bLength            = sizeof(acm_header_desc),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_HEADER_TYPE,
    .bcdCDC             = cpu_to_le16(0x0110),
};

/* CDC Call Management functional descriptor */
static struct usb_cdc_call_mgmt_descriptor acm_call_mgmt_descriptor = {
    .bLength            = sizeof(acm_call_mgmt_descriptor),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_CALL_MANAGEMENT_TYPE,
    .bmCapabilities     = 0,
    .bDataInterface     = 1,
};

/* CDC ACM functional descriptor */
static struct usb_cdc_acm_descriptor acm_descriptor = {
    .bLength            = sizeof(acm_descriptor),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_ACM_TYPE,
    .bmCapabilities     = USB_CDC_CAP_LINE,
};

/* CDC Union functional descriptor */
static struct usb_cdc_union_desc acm_union_desc = {
    .bLength            = sizeof(acm_union_desc),
    .bDescriptorType    = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_UNION_TYPE,
    .bMasterInterface0  = 0,
    .bSlaveInterface0   = 1,
};

/* Control Interface descriptor */
static struct usb_interface_descriptor acm_control_interface_desc = {
    .bLength            = USB_DT_INTERFACE_SIZE,
    .bDescriptorType    = USB_DT_INTERFACE,
    .bInterfaceNumber   = CDC_ACM_CTRL_INTF_ID,
    .bAlternateSetting  = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_COMM,
    .bInterfaceSubClass = USB_CDC_SUBCLASS_ACM,
    .bInterfaceProtocol = USB_CDC_ACM_PROTO_AT_V25TER,
};

/* Data Interface descriptor */
static struct usb_interface_descriptor acm_data_interface_desc = {
    .bLength            = USB_DT_INTERFACE_SIZE,
    .bDescriptorType    = USB_DT_INTERFACE,
    .bInterfaceNumber   = CDC_ACM_DATA_INTF_ID,
    .bAlternateSetting  = 0,
    .bNumEndpoints      = 2,
    .bInterfaceClass    = USB_CLASS_CDC_DATA,
    .bInterfaceSubClass = 0,
    .bInterfaceProtocol = 0,
};

/* Notification endpoint (HS) */
static struct usb_endpoint_descriptor acm_hs_notify_desc = {
    .bLength            = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType    = USB_DT_ENDPOINT,
    .bEndpointAddress   = USB_DIR_IN,
    .bmAttributes       = USB_ENDPOINT_XFER_INT,
    .wMaxPacketSize     = cpu_to_le16(ACM_NOTIFY_MAXPACKET),
    .bInterval          = USB_MS_TO_HS_INTERVAL(ACM_NOTIFY_INTERVAL_MS),
};

/* Bulk IN endpoint (HS) */
static struct usb_endpoint_descriptor acm_hs_in_desc = {
    .bLength            = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType    = USB_DT_ENDPOINT,
    .bEndpointAddress   = USB_DIR_IN,
    .bmAttributes       = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize     = cpu_to_le16(ACM_MAX_PACKET_SIZE),
};

/* Bulk OUT endpoint (HS) */
static struct usb_endpoint_descriptor acm_hs_out_desc = {
    .bLength            = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType    = USB_DT_ENDPOINT,
    .bEndpointAddress   = USB_DIR_OUT,
    .bmAttributes       = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize     = cpu_to_le16(ACM_MAX_PACKET_SIZE),
};

/* HS descriptor array */
static struct usb_descriptor_header *acm_hs_function[] = {
    (struct usb_descriptor_header *) &acm_control_interface_desc,
    (struct usb_descriptor_header *) &acm_header_desc,
    (struct usb_descriptor_header *) &acm_call_mgmt_descriptor,
    (struct usb_descriptor_header *) &acm_descriptor,
    (struct usb_descriptor_header *) &acm_union_desc,
    (struct usb_descriptor_header *) &acm_hs_notify_desc,
    (struct usb_descriptor_header *) &acm_data_interface_desc,
    (struct usb_descriptor_header *) &acm_hs_in_desc,
    (struct usb_descriptor_header *) &acm_hs_out_desc,
    NULL,
};

/* ------------------------------------------------------------------ */
/* ACM port state                                                       */
/* ------------------------------------------------------------------ */
struct acm_port {
    struct usb_function     func;
    struct usb_ep           *notify_ep;
    struct usb_ep           *in_ep;
    struct usb_ep           *out_ep;

    struct usb_request      *notify_req;
    spinlock_t              lock;

    bool                    open;
    bool                    online;

    /* TTY glue */
    struct tty_port         port;
    struct tty_struct       *tty;

    /* RX work */
    struct list_head        rx_pool;
    struct list_head        rx_queue;
    struct work_struct      rx_work;

    /* TX */
    struct list_head        tx_pool;
    struct mutex            tx_lock;

    /* Line coding (CDC) */
    struct usb_cdc_line_coding  line_coding;
    u16                     serial_state;
};

static inline struct acm_port *func_to_acm(struct usb_function *f)
{
    return container_of(f, struct acm_port, func);
}

/* ------------------------------------------------------------------ */
/* Request helpers                                                      */
/* ------------------------------------------------------------------ */
static struct usb_request *acm_alloc_req(struct usb_ep *ep, size_t buf_size,
                                          gfp_t gfp)
{
    struct usb_request *req = usb_ep_alloc_request(ep, gfp);
    if (!req)
        return NULL;

    req->buf = kmalloc(buf_size, gfp);
    if (!req->buf) {
        usb_ep_free_request(ep, req);
        return NULL;
    }
    req->length = buf_size;
    return req;
}

static void acm_free_req(struct usb_ep *ep, struct usb_request *req)
{
    kfree(req->buf);
    usb_ep_free_request(ep, req);
}

/* ------------------------------------------------------------------ */
/* RX complete handler                                                  */
/* ------------------------------------------------------------------ */
static void acm_rx_complete(struct usb_ep *ep, struct usb_request *req)
{
    struct acm_port *acm = ep->driver_data;
    unsigned long flags;

    spin_lock_irqsave(&acm->lock, flags);

    if (req->status == 0 && req->actual && acm->tty) {
        int n = tty_insert_flip_string(&acm->port, req->buf, req->actual);
        if (n)
            tty_flip_buffer_push(&acm->port);
    }

    /* Requeue request */
    if (acm->online) {
        req->length = ACM_MAX_PACKET_SIZE;
        usb_ep_queue(ep, req, GFP_ATOMIC);
    }

    spin_unlock_irqrestore(&acm->lock, flags);
}

/* ------------------------------------------------------------------ */
/* TX complete handler                                                  */
/* ------------------------------------------------------------------ */
static void acm_tx_complete(struct usb_ep *ep, struct usb_request *req)
{
    struct acm_port *acm = ep->driver_data;
    unsigned long flags;

    spin_lock_irqsave(&acm->lock, flags);
    list_add_tail(&req->list, &acm->tx_pool);
    if (acm->tty)
        tty_wakeup(acm->tty);
    spin_unlock_irqrestore(&acm->lock, flags);
}

/* ------------------------------------------------------------------ */
/* usb_function callbacks                                               */
/* ------------------------------------------------------------------ */
static int acm_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
    struct acm_port    *acm   = func_to_acm(f);
    struct usb_gadget  *gadget = f->config->cdev->gadget;
    struct usb_request *req;
    int ret, i;

    if (intf == CDC_ACM_DATA_INTF_ID) {
        /* Enable bulk endpoints */
        ret = config_ep_by_speed(gadget, f, acm->in_ep);
        if (ret)
            return ret;
        ret = usb_ep_enable(acm->in_ep);
        if (ret)
            return ret;
        acm->in_ep->driver_data = acm;

        ret = config_ep_by_speed(gadget, f, acm->out_ep);
        if (ret)
            goto disable_in;
        ret = usb_ep_enable(acm->out_ep);
        if (ret)
            goto disable_in;
        acm->out_ep->driver_data = acm;

        /* Queue RX requests */
        for (i = 0; i < ACM_RX_REQ_MAX; i++) {
            req = acm_alloc_req(acm->out_ep, ACM_MAX_PACKET_SIZE, GFP_ATOMIC);
            if (!req)
                break;
            req->complete = acm_rx_complete;
            usb_ep_queue(acm->out_ep, req, GFP_ATOMIC);
        }

        /* Prepare TX pool */
        for (i = 0; i < ACM_TX_REQ_MAX; i++) {
            req = acm_alloc_req(acm->in_ep, ACM_MAX_PACKET_SIZE, GFP_ATOMIC);
            if (!req)
                break;
            req->complete = acm_tx_complete;
            list_add_tail(&req->list, &acm->tx_pool);
        }

        acm->online = true;
    }
    return 0;

disable_in:
    usb_ep_disable(acm->in_ep);
    return ret;
}

static void acm_disable(struct usb_function *f)
{
    struct acm_port *acm = func_to_acm(f);
    unsigned long flags;

    spin_lock_irqsave(&acm->lock, flags);
    acm->online = false;
    spin_unlock_irqrestore(&acm->lock, flags);

    usb_ep_disable(acm->in_ep);
    usb_ep_disable(acm->out_ep);
}

static int acm_setup(struct usb_function *f,
                      const struct usb_ctrlrequest *ctrl)
{
    struct acm_port        *acm  = func_to_acm(f);
    struct usb_composite_dev *cdev = f->config->cdev;
    struct usb_request     *req  = cdev->req;
    int    value = -EOPNOTSUPP;
    u16    w_index = le16_to_cpu(ctrl->wIndex);
    u16    w_value = le16_to_cpu(ctrl->wValue);
    u16    w_length = le16_to_cpu(ctrl->wLength);

    switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
          | USB_CDC_REQ_SET_LINE_CODING:
        if (w_length != sizeof(acm->line_coding) || w_index != CDC_ACM_CTRL_INTF_ID)
            break;
        value = w_length;
        memcpy(&acm->line_coding, req->buf, value);
        break;

    case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
          | USB_CDC_REQ_GET_LINE_CODING:
        value = min_t(u16, w_length, sizeof(acm->line_coding));
        memcpy(req->buf, &acm->line_coding, value);
        break;

    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
          | USB_CDC_REQ_SET_CONTROL_LINE_STATE:
        value = 0;
        acm->open = !!(w_value & 0x01); /* DTR */
        break;
    }

    if (value >= 0) {
        req->zero   = 0;
        req->length = value;
        value = usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
        if (value < 0)
            dev_err(&cdev->gadget->dev, "acm setup response err %d\n", value);
    }
    return value;
}

static int acm_bind(struct usb_configuration *c, struct usb_function *f)
{
    struct usb_composite_dev *cdev = c->cdev;
    struct acm_port *acm = func_to_acm(f);
    int id, ret;

    /* Allocate interface IDs */
    id = usb_interface_id(c, f);
    if (id < 0)
        return id;
    acm_control_interface_desc.bInterfaceNumber = id;
    acm_union_desc.bMasterInterface0 = id;

    id = usb_interface_id(c, f);
    if (id < 0)
        return id;
    acm_data_interface_desc.bInterfaceNumber = id;
    acm_union_desc.bSlaveInterface0  = id;
    acm_call_mgmt_descriptor.bDataInterface = id;

    /* Claim endpoints */
    acm->notify_ep = usb_ep_autoconfig(cdev->gadget, &acm_hs_notify_desc);
    if (!acm->notify_ep)
        return -ENODEV;

    acm->in_ep = usb_ep_autoconfig(cdev->gadget, &acm_hs_in_desc);
    if (!acm->in_ep)
        return -ENODEV;

    acm->out_ep = usb_ep_autoconfig(cdev->gadget, &acm_hs_out_desc);
    if (!acm->out_ep)
        return -ENODEV;

    f->hs_descriptors = acm_hs_function;

    ret = usb_assign_descriptors(f, NULL, acm_hs_function, NULL, NULL);
    return ret;
}

static void acm_unbind(struct usb_configuration *c, struct usb_function *f)
{
    usb_free_all_descriptors(f);
}

/* ------------------------------------------------------------------ */
/* Module init / exit                                                   */
/* ------------------------------------------------------------------ */
static struct acm_port *g_acm_port;

static int acm_gadget_init(void)
{
    struct acm_port *acm;

    acm = kzalloc(sizeof(*acm), GFP_KERNEL);
    if (!acm)
        return -ENOMEM;

    spin_lock_init(&acm->lock);
    mutex_init(&acm->tx_lock);
    INIT_LIST_HEAD(&acm->rx_pool);
    INIT_LIST_HEAD(&acm->rx_queue);
    INIT_LIST_HEAD(&acm->tx_pool);

    /* Default line coding: 115200 8N1 */
    acm->line_coding.dwDTERate   = cpu_to_le32(115200);
    acm->line_coding.bCharFormat = USB_CDC_1_STOP_BITS;
    acm->line_coding.bParityType = USB_CDC_NO_PARITY;
    acm->line_coding.bDataBits   = 8;

    acm->func.name         = "acm";
    acm->func.bind         = acm_bind;
    acm->func.unbind       = acm_unbind;
    acm->func.set_alt      = acm_set_alt;
    acm->func.disable      = acm_disable;
    acm->func.setup        = acm_setup;

    g_acm_port = acm;
    pr_info("USB CDC-ACM gadget initialized\n");
    return 0;
}

static void acm_gadget_exit(void)
{
    kfree(g_acm_port);
    g_acm_port = NULL;
}

module_init(acm_gadget_init);
module_exit(acm_gadget_exit);

MODULE_AUTHOR("BSP Team");
MODULE_DESCRIPTION("USB CDC-ACM Gadget Driver using composite framework");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0");
