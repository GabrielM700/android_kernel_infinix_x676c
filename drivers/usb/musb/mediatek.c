// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 MediaTek Inc.
 *
 * Author:
 *  Min Guo <min.guo@mediatek.com>
 *  Yonglong Wu <yonglong.wu@mediatek.com>
 */

#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/usb/role.h>
#include <linux/usb/usb_phy_generic.h>
#include "musb_core.h"
#include "musb_dma.h"
#include "musb_host.h"

#define USB_L1INTS		0x00a0
#define USB_L1INTM		0x00a4
#define MTK_MUSB_TXFUNCADDR	0x0480

/* MediaTek controller toggle enable and status reg */
#define MUSB_RXTOG		0x80
#define MUSB_RXTOGEN		0x82
#define MUSB_TXTOG		0x84
#define MUSB_TXTOGEN		0x86
#define MTK_TOGGLE_EN		GENMASK(15, 0)

#define TX_INT_STATUS		BIT(0)
#define RX_INT_STATUS		BIT(1)
#define USBCOM_INT_STATUS	BIT(2)
#define DMA_INT_STATUS		BIT(3)

#define DMA_INTR_STATUS_MSK	GENMASK(7, 0)
#define DMA_INTR_UNMASK_SET_MSK	GENMASK(31, 24)

#define MTK_MUSB_CLKS_NUM	3

struct mtk_glue {
	struct device *dev;
	struct musb *musb;
	struct platform_device *musb_pdev;
	struct platform_device *usb_phy;
	struct phy *phy;
	struct usb_phy *xceiv;
	enum phy_mode phy_mode;
	struct clk_bulk_data clks[MTK_MUSB_CLKS_NUM];
	enum usb_role role;
	struct usb_role_switch *role_sw;
	bool device_at_rest;	/* "none" keeps the port a device, PHY on */
	struct delayed_work host_work;
	int host_tries;
	bool host_pm;		/* holds the controller awake */
	bool host_starting;
	/* the system stays up while the port is in use, see mtk_musb_hold() */
	struct wakeup_source *awake;
	struct delayed_work awake_work;
	unsigned int uses;
	bool held;
	bool addressed;		/* a computer has given this device its address */
	struct delayed_work look_work;	/* see mtk_musb_look_work() */
};

#define HOST_TRIES	8
#define HOST_LOOK_MS	1500
#define HOLD_LOOK_MS	5000
#define RX_LOOK_MS	500

static int mtk_musb_clks_get(struct mtk_glue *glue)
{
	struct device *dev = glue->dev;

	glue->clks[0].id = "main";
	glue->clks[1].id = "mcu";
	glue->clks[2].id = "univpll";

	return devm_clk_bulk_get(dev, MTK_MUSB_CLKS_NUM, glue->clks);
}

static bool mtk_musb_host_sees_device(struct musb *musb)
{
	return (musb->port1_status & USB_PORT_STAT_CONNECTION) &&
	       (musb_readb(musb->mregs, MUSB_DEVCTL) & MUSB_DEVCTL_SESSION);
}

/*
 * Nothing answers on the bus while the system sleeps: a computer takes the device for
 * unplugged, finds it again as soon as something wakes the system, and so on, and a
 * mounted stick is gone for the file system. MediaTek's own driver keeps the system up
 * for as long as the port is in use, so do the same. Called with musb->lock held.
 */
static void mtk_musb_hold(struct mtk_glue *glue, unsigned int look_ms)
{
	glue->uses++;
	if (!glue->held) {
		glue->held = true;
		__pm_stay_awake(glue->awake);
	}
	mod_delayed_work(system_wq, &glue->awake_work, msecs_to_jiffies(look_ms));
}

/* is there still a cable with power on it? negative if nothing here can tell */
static int mtk_musb_cable_there(void)
{
	union power_supply_propval val = { 0 };
	struct power_supply *psy = power_supply_get_by_name("usb");
	int ret;

	if (!psy)
		return -ENODEV;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	power_supply_put(psy);
	return ret < 0 ? ret : !!val.intval;
}

/*
 * With the PHY told that there is always a session, the controller never notices that a
 * cable was pulled, and Android went on showing a connected computer. Say it in its place.
 * The pull-up stays, so the next computer is noticed as before. Called with musb->lock held.
 */
static void mtk_musb_unplugged(struct mtk_glue *glue)
{
	struct musb *musb = glue->musb;

	dev_info(glue->dev, "unplugged\n");
	glue->addressed = false;
	musb->address = 0;
	musb_writeb(musb->mregs, MUSB_FADDR, 0);
	musb->int_usb = MUSB_INTR_DISCONNECT;
	musb->int_rx = 0;
	musb->int_tx = 0;
	musb_interrupt(musb);
}

/*
 * Is a computer talking? It numbers the frames it sends, one each millisecond. Called
 * without the lock; the clocks are on for as long as this is a device.
 */
static bool mtk_musb_frames_run(struct musb *musb)
{
	u16 frame = musb_readw(musb->mregs, MUSB_FRAME);

	usleep_range(3000, 4000);
	return musb_readw(musb->mregs, MUSB_FRAME) != frame;
}

static void mtk_musb_awake_work(struct work_struct *work)
{
	struct mtk_glue *glue = container_of(to_delayed_work(work), struct mtk_glue, awake_work);
	struct musb *musb = glue->musb;
	unsigned int uses = READ_ONCE(glue->uses);
	int cable = mtk_musb_cable_there();
	unsigned long flags;
	bool used, look, heard = false;

	if (!cable && glue->role == USB_ROLE_DEVICE && musb->g.speed != USB_SPEED_UNKNOWN)
		heard = mtk_musb_frames_run(musb);

	spin_lock_irqsave(&musb->lock, flags);
	if (glue->role == USB_ROLE_HOST)
		used = musb->port1_status & USB_PORT_STAT_CONNECTION;
	else if (cable < 0)
		used = !musb->is_suspended;
	else
		used = cable;
	used |= uses != glue->uses;
	look = used;
	/* the speed is known from the first reset by a computer on */
	if (!used && !cable && glue->role == USB_ROLE_DEVICE &&
	    musb->g.speed != USB_SPEED_UNKNOWN) {
		/*
		 * A computer that is there is heard all the time, or has power on the cable.
		 * The controller may end in a reset instead of a suspend when a cable goes,
		 * as the charger then takes the lines, and would not say it was suspended.
		 */
		if (musb->is_suspended || !heard)
			mtk_musb_unplugged(glue);
		else
			look = true;
	}
	if (!used && glue->held) {
		glue->held = false;
		__pm_relax(glue->awake);
	}
	if (look)
		schedule_delayed_work(&glue->awake_work, msecs_to_jiffies(HOLD_LOOK_MS));
	spin_unlock_irqrestore(&musb->lock, flags);
}

/*
 * A large transfer from a computer stopped half way in fastbootd. The cause is known, see
 * musb_ep_restart(); should there be another, this tells.
 */
static void mtk_musb_look_work(struct work_struct *work)
{
	struct mtk_glue *glue = container_of(to_delayed_work(work), struct mtk_glue, look_work);
	struct musb *musb = glue->musb;
	unsigned long flags;

	spin_lock_irqsave(&musb->lock, flags);
	if (glue->role == USB_ROLE_DEVICE && glue->addressed) {
		musb_gadget_look_rx(musb);
		schedule_delayed_work(&glue->look_work, msecs_to_jiffies(RX_LOOK_MS));
	}
	spin_unlock_irqrestore(&musb->lock, flags);
}

/* after each interrupt, with musb->lock held: has the port just come into use? */
static void mtk_musb_hold_if_used(struct mtk_glue *glue, bool reset)
{
	struct musb *musb = glue->musb;

	if (glue->role == USB_ROLE_HOST) {
		if (!glue->held && (musb->port1_status & USB_PORT_STAT_CONNECTION))
			mtk_musb_hold(glue, HOLD_LOOK_MS);
		return;
	}
	if (reset) {
		if (glue->addressed)
			dev_info(glue->dev, "reset by the computer\n");
		glue->addressed = false;
		/* not yet in use, but to be told when it goes away */
		glue->uses++;
		schedule_delayed_work(&glue->awake_work, msecs_to_jiffies(HOLD_LOOK_MS));
	}
	if (musb->address && !glue->addressed) {
		glue->addressed = true;
		mtk_musb_hold(glue, HOLD_LOOK_MS);
		schedule_delayed_work(&glue->look_work, msecs_to_jiffies(RX_LOOK_MS));
	}
}

/*
 * The controller only looks at its ID input when a session begins. So end the one it
 * has as a device, let the PHY report an unplugged cable, and begin a new one with the
 * PHY as a host, in the order of MediaTek's own driver. Setting the session bit first,
 * while still a device, asks the other side for a session instead, and a stick was
 * never seen that way.
 */
static void mtk_musb_host_start(struct mtk_glue *glue)
{
	struct musb *musb = glue->musb;
	unsigned long flags;

	spin_lock_irqsave(&musb->lock, flags);
	glue->host_starting = true;
	musb_writeb(musb->mregs, MUSB_POWER,
		    musb_readb(musb->mregs, MUSB_POWER) & ~MUSB_POWER_SOFTCONN);
	musb_writeb(musb->mregs, MUSB_DEVCTL,
		    musb_readb(musb->mregs, MUSB_DEVCTL) & ~MUSB_DEVCTL_SESSION);
	musb->xceiv->otg->state = OTG_STATE_A_WAIT_BCON;
	MUSB_HST_MODE(musb);
	spin_unlock_irqrestore(&musb->lock, flags);

	phy_set_mode(glue->phy, PHY_MODE_INVALID);
	msleep(20);

	spin_lock_irqsave(&musb->lock, flags);
	musb_writeb(musb->mregs, MUSB_DEVCTL,
		    musb_readb(musb->mregs, MUSB_DEVCTL) | MUSB_DEVCTL_SESSION);
	spin_unlock_irqrestore(&musb->lock, flags);
	glue->phy_mode = PHY_MODE_USB_HOST;
	phy_set_mode(glue->phy, PHY_MODE_USB_HOST);

	spin_lock_irqsave(&musb->lock, flags);
	musb->port1_status &= ~USB_PORT_STAT_CONNECTION;
	/* interrupts on, high speed allowed, session on */
	musb_start(musb);
	glue->host_starting = false;
	spin_unlock_irqrestore(&musb->lock, flags);
}

static void mtk_musb_host_work(struct work_struct *work)
{
	struct mtk_glue *glue = container_of(to_delayed_work(work), struct mtk_glue, host_work);
	struct musb *musb = glue->musb;

	if (glue->role != USB_ROLE_HOST)
		return;
	if (!glue->host_pm) {
		pm_runtime_get_sync(musb->controller);
		glue->host_pm = true;
	}
	if (mtk_musb_host_sees_device(musb)) {
		dev_info(glue->dev, "host: device there, devctl %02x, after %d starts\n",
			 musb_readb(musb->mregs, MUSB_DEVCTL), glue->host_tries);
		return;
	}
	if (glue->host_tries)
		dev_info(glue->dev, "host: nothing yet, devctl %02x power %02x ints %02x frame %04x\n",
			 musb_readb(musb->mregs, MUSB_DEVCTL),
			 musb_readb(musb->mregs, MUSB_POWER),
			 musb_readb(musb->mregs, MUSB_INTRUSBE),
			 musb_readw(musb->mregs, MUSB_FRAME));
	/* an adapter without anything in it is left with the last session on */
	if (glue->host_tries >= HOST_TRIES)
		return;
	glue->host_tries++;
	mtk_musb_host_start(glue);
	schedule_delayed_work(&glue->host_work, msecs_to_jiffies(HOST_LOOK_MS));
}

/* back to a device; whatever hung on the port is gone and may not have said so */
static void mtk_musb_host_stop(struct mtk_glue *glue)
{
	struct musb *musb = glue->musb;
	unsigned long flags;

	cancel_delayed_work_sync(&glue->host_work);
	spin_lock_irqsave(&musb->lock, flags);
	if (musb->port1_status & USB_PORT_STAT_CONNECTION) {
		musb_host_resume_root_hub(musb);
		musb_root_disconnect(musb);
	}
	musb_writeb(musb->mregs, MUSB_DEVCTL, 0);
	spin_unlock_irqrestore(&musb->lock, flags);
	phy_set_mode(glue->phy, PHY_MODE_INVALID);
	msleep(32);
	/* what the hub had to say is said */
	synchronize_irq(musb->nIrq);
}

static int mtk_otg_switch_set(struct mtk_glue *glue, enum usb_role role)
{
	struct musb *musb = glue->musb;
	enum usb_role old = glue->role;
	unsigned long flags;

	if (role == USB_ROLE_NONE && glue->device_at_rest) {
		role = USB_ROLE_DEVICE;
		/* the charger's driver knows soon, and decides; see mtk_musb_cable_there() */
		if (old == role)
			mod_delayed_work(system_wq, &glue->awake_work, msecs_to_jiffies(500));
	}
	if (role == old)
		return 0;

	dev_info(glue->dev, "USB role %s\n", usb_role_string(role));

	if (role != USB_ROLE_HOST && role != USB_ROLE_DEVICE && role != USB_ROLE_NONE) {
		dev_err(glue->dev, "Invalid State\n");
		return -EINVAL;
	}
	glue->role = role;
	if (old == USB_ROLE_HOST)
		mtk_musb_host_stop(glue);
	if (old == USB_ROLE_NONE)
		phy_power_on(glue->phy);

	switch (role) {
	case USB_ROLE_HOST:
		glue->phy_mode = PHY_MODE_USB_HOST;
		glue->host_tries = 0;
		spin_lock_irqsave(&musb->lock, flags);
		mtk_musb_hold(glue, HOST_TRIES * HOST_LOOK_MS);
		spin_unlock_irqrestore(&musb->lock, flags);
		/* the 5 V of the port have just been switched on */
		schedule_delayed_work(&glue->host_work, msecs_to_jiffies(100));
		return 0;
	case USB_ROLE_DEVICE:
		glue->phy_mode = PHY_MODE_USB_DEVICE;
		phy_set_mode(glue->phy, glue->phy_mode);
		spin_lock_irqsave(&musb->lock, flags);
		musb->xceiv->otg->state = OTG_STATE_B_IDLE;
		MUSB_DEV_MODE(musb);
		if (musb->gadget_driver) {
			musb_start(musb);
			if (musb->softconnect)
				musb_writeb(musb->mregs, MUSB_POWER,
					    musb_readb(musb->mregs, MUSB_POWER) |
					    MUSB_POWER_SOFTCONN);
		} else {
			musb_stop(musb);
		}
		spin_unlock_irqrestore(&musb->lock, flags);
		break;
	default:
		glue->phy_mode = PHY_MODE_USB_OTG;
		musb_writeb(musb->mregs, MUSB_DEVCTL,
			    musb_readb(musb->mregs, MUSB_DEVCTL) & ~MUSB_DEVCTL_SESSION);
		phy_set_mode(glue->phy, glue->phy_mode);
		phy_power_off(glue->phy);
		break;
	}
	if (glue->host_pm) {
		glue->host_pm = false;
		pm_runtime_mark_last_busy(musb->controller);
		pm_runtime_put_autosuspend(musb->controller);
	}
	return 0;
}

/* called when something started the controller anew: see that a host still is one */
static void mtk_musb_enable(struct musb *musb)
{
	struct mtk_glue *glue = dev_get_drvdata(musb->controller->parent);

	if (glue->role != USB_ROLE_HOST || glue->host_starting)
		return;
	glue->host_tries = 0;
	mod_delayed_work(system_wq, &glue->host_work, msecs_to_jiffies(200));
}

static int musb_usb_role_sx_set(struct usb_role_switch *sw, enum usb_role role)
{
	return mtk_otg_switch_set(usb_role_switch_get_drvdata(sw), role);
}

static enum usb_role musb_usb_role_sx_get(struct usb_role_switch *sw)
{
	struct mtk_glue *glue = usb_role_switch_get_drvdata(sw);

	return glue->role;
}

static int mtk_otg_switch_init(struct mtk_glue *glue)
{
	struct usb_role_switch_desc role_sx_desc = { 0 };

	role_sx_desc.set = musb_usb_role_sx_set;
	role_sx_desc.get = musb_usb_role_sx_get;
	role_sx_desc.allow_userspace_control = true;
	role_sx_desc.fwnode = dev_fwnode(glue->dev);
	role_sx_desc.driver_data = glue;
	glue->role_sw = usb_role_switch_register(glue->dev, &role_sx_desc);

	return PTR_ERR_OR_ZERO(glue->role_sw);
}

static void mtk_otg_switch_exit(struct mtk_glue *glue)
{
	return usb_role_switch_unregister(glue->role_sw);
}

static irqreturn_t generic_interrupt(int irq, void *__hci)
{
	unsigned long flags;
	irqreturn_t retval = IRQ_NONE;
	struct musb *musb = __hci;
	bool reset;

	spin_lock_irqsave(&musb->lock, flags);
	musb->int_usb = musb_clearb(musb->mregs, MUSB_INTRUSB);
	musb->int_rx = musb_clearw(musb->mregs, MUSB_INTRRX);
	musb->int_tx = musb_clearw(musb->mregs, MUSB_INTRTX);

	reset = musb->int_usb & MUSB_INTR_RESET;
	if (reset && !is_host_active(musb)) {
		/* ep0 FADDR must be 0 when (re)entering peripheral mode */
		musb_ep_select(musb->mregs, 0);
		musb_writeb(musb->mregs, MUSB_FADDR, 0);
	}

	if (musb->int_usb || musb->int_tx || musb->int_rx)
		retval = musb_interrupt(musb);
	mtk_musb_hold_if_used(dev_get_drvdata(musb->controller->parent), reset);

	spin_unlock_irqrestore(&musb->lock, flags);

	return retval;
}

static irqreturn_t mtk_musb_interrupt(int irq, void *dev_id)
{
	irqreturn_t retval = IRQ_NONE;
	struct musb *musb = (struct musb *)dev_id;
	u32 l1_ints;

	l1_ints = musb_readl(musb->mregs, USB_L1INTS) &
			musb_readl(musb->mregs, USB_L1INTM);

	if (l1_ints & (TX_INT_STATUS | RX_INT_STATUS | USBCOM_INT_STATUS))
		retval = generic_interrupt(irq, musb);

#if defined(CONFIG_USB_INVENTRA_DMA)
	if (l1_ints & DMA_INT_STATUS)
		retval = dma_controller_irq(irq, musb->dma_controller);
#endif
	return retval;
}

static u32 mtk_musb_busctl_offset(u8 epnum, u16 offset)
{
	return MTK_MUSB_TXFUNCADDR + offset + 8 * epnum;
}

static u8 mtk_musb_clearb(void __iomem *addr, unsigned int offset)
{
	u8 data;

	/* W1C */
	data = musb_readb(addr, offset);
	musb_writeb(addr, offset, data);
	return data;
}

static u16 mtk_musb_clearw(void __iomem *addr, unsigned int offset)
{
	u16 data;

	/* W1C */
	data = musb_readw(addr, offset);
	musb_writew(addr, offset, data);
	return data;
}

static int mtk_musb_set_mode(struct musb *musb, u8 mode)
{
	struct device *dev = musb->controller;
	struct mtk_glue *glue = dev_get_drvdata(dev->parent);
	enum phy_mode new_mode;
	enum usb_role new_role;

	switch (mode) {
	case MUSB_HOST:
		new_mode = PHY_MODE_USB_HOST;
		new_role = USB_ROLE_HOST;
		break;
	case MUSB_PERIPHERAL:
		new_mode = PHY_MODE_USB_DEVICE;
		new_role = USB_ROLE_DEVICE;
		break;
	case MUSB_OTG:
		new_mode = PHY_MODE_USB_OTG;
		new_role = USB_ROLE_NONE;
		break;
	default:
		dev_err(glue->dev, "Invalid mode request\n");
		return -EINVAL;
	}

	if (glue->phy_mode == new_mode)
		return 0;

	if (musb->port_mode != MUSB_OTG) {
		dev_err(glue->dev, "Does not support changing modes\n");
		return -EINVAL;
	}

	mtk_otg_switch_set(glue, new_role);
	return 0;
}

static int mtk_musb_init(struct musb *musb)
{
	struct device *dev = musb->controller;
	struct mtk_glue *glue = dev_get_drvdata(dev->parent);
	int ret;

	glue->musb = musb;
	musb->phy = glue->phy;
	musb->xceiv = glue->xceiv;
	musb->is_host = false;
	musb->isr = mtk_musb_interrupt;

	/* Set TX/RX toggle enable */
	musb_writew(musb->mregs, MUSB_TXTOGEN, MTK_TOGGLE_EN);
	musb_writew(musb->mregs, MUSB_RXTOGEN, MTK_TOGGLE_EN);

	if (musb->port_mode == MUSB_OTG) {
		ret = mtk_otg_switch_init(glue);
		if (ret)
			return ret;
	}

	ret = phy_init(glue->phy);
	if (ret)
		goto err_phy_init;

	ret = phy_power_on(glue->phy);
	if (ret)
		goto err_phy_power_on;

	phy_set_mode(glue->phy, glue->phy_mode);

#if defined(CONFIG_USB_INVENTRA_DMA)
	musb_writel(musb->mregs, MUSB_HSDMA_INTR,
		    DMA_INTR_STATUS_MSK | DMA_INTR_UNMASK_SET_MSK);
#endif
	musb_writel(musb->mregs, USB_L1INTM, TX_INT_STATUS | RX_INT_STATUS |
		    USBCOM_INT_STATUS | DMA_INT_STATUS);
	/*
	 * Never let the core put the controller to rest at run time. That saves nothing here,
	 * as the clocks and registers stay on, and afterwards it writes back every register,
	 * without a lock: a packet that came in just then is thrown away after the computer
	 * was told that it arrived.
	 */
	pm_runtime_get_noresume(dev);
	return 0;

err_phy_power_on:
	phy_exit(glue->phy);
err_phy_init:
	if (musb->port_mode == MUSB_OTG)
		mtk_otg_switch_exit(glue);
	return ret;
}

static u16 mtk_musb_get_toggle(struct musb_qh *qh, int is_out)
{
	struct musb *musb = qh->hw_ep->musb;
	u8 epnum = qh->hw_ep->epnum;
	u16 toggle;

	toggle = musb_readw(musb->mregs, is_out ? MUSB_TXTOG : MUSB_RXTOG);
	return toggle & (1 << epnum);
}

static u16 mtk_musb_set_toggle(struct musb_qh *qh, int is_out, struct urb *urb)
{
	struct musb *musb = qh->hw_ep->musb;
	u8 epnum = qh->hw_ep->epnum;
	u16 value, toggle;

	toggle = usb_gettoggle(urb->dev, qh->epnum, is_out);

	if (is_out) {
		value = musb_readw(musb->mregs, MUSB_TXTOG);
		value |= toggle << epnum;
		musb_writew(musb->mregs, MUSB_TXTOG, value);
	} else {
		value = musb_readw(musb->mregs, MUSB_RXTOG);
		value |= toggle << epnum;
		musb_writew(musb->mregs, MUSB_RXTOG, value);
	}

	return 0;
}

static int mtk_musb_exit(struct musb *musb)
{
	struct device *dev = musb->controller;
	struct mtk_glue *glue = dev_get_drvdata(dev->parent);

	mtk_otg_switch_exit(glue);
	glue->role = USB_ROLE_NONE;
	cancel_delayed_work_sync(&glue->host_work);
	cancel_delayed_work_sync(&glue->awake_work);
	glue->addressed = false;
	cancel_delayed_work_sync(&glue->look_work);
	pm_runtime_put_noidle(dev);
	if (glue->held)
		__pm_relax(glue->awake);
	glue->held = false;
	phy_power_off(glue->phy);
	phy_exit(glue->phy);
	clk_bulk_disable_unprepare(MTK_MUSB_CLKS_NUM, glue->clks);

	pm_runtime_put_sync(dev);
	pm_runtime_disable(dev);
	return 0;
}

static const struct musb_platform_ops mtk_musb_ops = {
	.quirks = MUSB_DMA_INVENTRA | MUSB_HOST_FIRST,
	.init = mtk_musb_init,
	.get_toggle = mtk_musb_get_toggle,
	.set_toggle = mtk_musb_set_toggle,
	.exit = mtk_musb_exit,
#ifdef CONFIG_USB_INVENTRA_DMA
	.dma_init = musbhs_dma_controller_create_noirq,
	.dma_exit = musbhs_dma_controller_destroy,
#endif
	.clearb = mtk_musb_clearb,
	.clearw = mtk_musb_clearw,
	.busctl_offset = mtk_musb_busctl_offset,
	.set_mode = mtk_musb_set_mode,
	.enable = mtk_musb_enable,
};

#define MTK_MUSB_MAX_EP_NUM	8
#define MTK_MUSB_RAM_BITS	11

static const struct musb_fifo_cfg mtk_musb_mode_cfg[] = {
	{ .hw_ep_num = 1, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 1, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 2, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 2, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 3, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 3, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 4, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 4, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 5, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 5, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 6, .style = FIFO_TX, .maxpacket = 1024, },
	{ .hw_ep_num = 6, .style = FIFO_RX, .maxpacket = 1024, },
	{ .hw_ep_num = 7, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 7, .style = FIFO_RX, .maxpacket = 64, },
};

static const struct musb_hdrc_config mtk_musb_hdrc_config = {
	.fifo_cfg = mtk_musb_mode_cfg,
	.fifo_cfg_size = ARRAY_SIZE(mtk_musb_mode_cfg),
	.multipoint = true,
	.dyn_fifo = true,
	.num_eps = MTK_MUSB_MAX_EP_NUM,
	.ram_bits = MTK_MUSB_RAM_BITS,
};

static const struct platform_device_info mtk_dev_info = {
	.name = "musb-hdrc",
	/* Android expects the UDC to be called "musb-hdrc" */
	.id = PLATFORM_DEVID_NONE,
	.dma_mask = DMA_BIT_MASK(32),
};

#ifdef CONFIG_ARM64_SEA_FB_LOG
/* Bring-up: print what decides whether the host sees the D+ pull-up. */
static struct delayed_work sea_dbg_work;
static int sea_dbg_left = 12;

static u32 sea_peek(phys_addr_t pa)
{
	void __iomem *p = ioremap(pa, 4);
	u32 val = p ? readl(p) : 0xdeadbeef;

	if (p)
		iounmap(p);
	return val;
}

static struct mtk_glue *sea_glue;

static void sea_dbg(struct work_struct *work)
{
	struct musb *musb = sea_glue->musb;
	void __iomem *m;

	if (musb && musb->mregs) {
		m = musb->mregs;
		/* no INTR* reads: they are cleared by software elsewhere */
		dev_info(sea_glue->dev,
			 "USBDBG pwr %02x devctl %02x frame %04x l1 %x/%x en %02x\n",
			 musb_readb(m, MUSB_POWER), musb_readb(m, MUSB_DEVCTL),
			 musb_readw(m, MUSB_FRAME), musb_readl(m, USB_L1INTS),
			 musb_readl(m, USB_L1INTM), musb_readb(m, MUSB_INTRUSBE));
		dev_info(sea_glue->dev,
			 "USBDBG phy 00:%08x 18:%08x 68:%08x 6c:%08x\n",
			 sea_peek(0x11ca0300), sea_peek(0x11ca0318),
			 sea_peek(0x11ca0368), sea_peek(0x11ca036c));
		dev_info(sea_glue->dev,
			 "USBDBG mux %08x cg0 %08x cg2 %08x ap20 %08x\n",
			 sea_peek(0x100000a0), sea_peek(0x10001090),
			 sea_peek(0x100010ac), sea_peek(0x1000c020));
	}
	if (--sea_dbg_left > 0)
		schedule_delayed_work(&sea_dbg_work, 5 * HZ);
}
#endif

static void mtk_musb_awake_drop(void *awake)
{
	wakeup_source_unregister(awake);
}

static int mtk_musb_probe(struct platform_device *pdev)
{
	struct musb_hdrc_platform_data *pdata;
	struct mtk_glue *glue;
	struct platform_device_info pinfo;
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	int ret;

	glue = devm_kzalloc(dev, sizeof(*glue), GFP_KERNEL);
	if (!glue)
		return -ENOMEM;

	glue->dev = dev;
	INIT_DELAYED_WORK(&glue->host_work, mtk_musb_host_work);
	INIT_DELAYED_WORK(&glue->awake_work, mtk_musb_awake_work);
	INIT_DELAYED_WORK(&glue->look_work, mtk_musb_look_work);
	glue->awake = wakeup_source_register(dev, "USB suspend lock");
	if (!glue->awake)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, mtk_musb_awake_drop, glue->awake);
	if (ret)
		return ret;
	pdata = devm_kzalloc(dev, sizeof(*pdata), GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	ret = of_platform_populate(np, NULL, NULL, dev);
	if (ret)
		return dev_err_probe(dev, ret,
				"failed to create child devices at %p\n", np);

	ret = mtk_musb_clks_get(glue);
	if (ret)
		return ret;

	pdata->config = &mtk_musb_hdrc_config;
	pdata->platform_ops = &mtk_musb_ops;
	pdata->mode = usb_get_dr_mode(dev);

	if (IS_ENABLED(CONFIG_USB_MUSB_HOST))
		pdata->mode = USB_DR_MODE_HOST;
	else if (IS_ENABLED(CONFIG_USB_MUSB_GADGET))
		pdata->mode = USB_DR_MODE_PERIPHERAL;

	switch (pdata->mode) {
	case USB_DR_MODE_HOST:
		glue->phy_mode = PHY_MODE_USB_HOST;
		glue->role = USB_ROLE_HOST;
		break;
	case USB_DR_MODE_PERIPHERAL:
		glue->phy_mode = PHY_MODE_USB_DEVICE;
		glue->role = USB_ROLE_DEVICE;
		break;
	case USB_DR_MODE_OTG:
		glue->phy_mode = PHY_MODE_USB_OTG;
		glue->role = USB_ROLE_NONE;
		/*
		 * Works as a device before, and without, a Type-C driver that
		 * tells the role.
		 */
		if (usb_get_role_switch_default_mode(dev) == USB_DR_MODE_PERIPHERAL) {
			glue->phy_mode = PHY_MODE_USB_DEVICE;
			glue->role = USB_ROLE_DEVICE;
			glue->device_at_rest = true;
		}
		break;
	default:
		return dev_err_probe(&pdev->dev, -EINVAL,
				"Error 'dr_mode' property\n");
	}

	glue->phy = devm_of_phy_get_by_index(dev, np, 0);
	if (IS_ERR(glue->phy))
		return dev_err_probe(dev, PTR_ERR(glue->phy),
				"fail to getting phy\n");

	glue->usb_phy = usb_phy_generic_register();
	if (IS_ERR(glue->usb_phy))
		return dev_err_probe(dev, PTR_ERR(glue->usb_phy),
				"fail to registering usb-phy\n");

	glue->xceiv = devm_usb_get_phy(dev, USB_PHY_TYPE_USB2);
	if (IS_ERR(glue->xceiv)) {
		ret = PTR_ERR(glue->xceiv);
		dev_err(dev, "fail to getting usb-phy %d\n", ret);
		goto err_unregister_usb_phy;
	}

	platform_set_drvdata(pdev, glue);
	pm_runtime_enable(dev);
	pm_runtime_get_sync(dev);

	ret = clk_bulk_prepare_enable(MTK_MUSB_CLKS_NUM, glue->clks);
	if (ret)
		goto err_enable_clk;

	pinfo = mtk_dev_info;
	pinfo.parent = dev;
	pinfo.res = pdev->resource;
	pinfo.num_res = pdev->num_resources;
	pinfo.data = pdata;
	pinfo.size_data = sizeof(*pdata);
	pinfo.fwnode = of_fwnode_handle(np);
	pinfo.of_node_reused = true;

	glue->musb_pdev = platform_device_register_full(&pinfo);
	if (IS_ERR(glue->musb_pdev)) {
		ret = PTR_ERR(glue->musb_pdev);
		dev_err(dev, "failed to register musb device: %d\n", ret);
		goto err_device_register;
	}

#ifdef CONFIG_ARM64_SEA_FB_LOG
	sea_glue = glue;
	INIT_DELAYED_WORK(&sea_dbg_work, sea_dbg);
	schedule_delayed_work(&sea_dbg_work, 18 * HZ);
#endif

	return 0;

err_device_register:
	clk_bulk_disable_unprepare(MTK_MUSB_CLKS_NUM, glue->clks);
err_enable_clk:
	pm_runtime_put_sync(dev);
	pm_runtime_disable(dev);
err_unregister_usb_phy:
	usb_phy_generic_unregister(glue->usb_phy);
	return ret;
}

static void mtk_musb_remove(struct platform_device *pdev)
{
	struct mtk_glue *glue = platform_get_drvdata(pdev);
	struct platform_device *usb_phy = glue->usb_phy;

	platform_device_unregister(glue->musb_pdev);
	usb_phy_generic_unregister(usb_phy);
}

/*
 * Nothing hangs on the port when the system goes to sleep, see mtk_musb_hold(). With the
 * clocks of the controller running, the firmware keeps the oscillator and the memory at
 * work for them the whole time. The controller itself is suspended before and resumed
 * after this.
 */
static int mtk_musb_glue_suspend(struct device *dev)
{
	struct mtk_glue *glue = dev_get_drvdata(dev);

	if (glue->role != USB_ROLE_NONE)
		phy_power_off(glue->phy);
	clk_bulk_disable_unprepare(MTK_MUSB_CLKS_NUM, glue->clks);
	return 0;
}

static int mtk_musb_glue_resume(struct device *dev)
{
	struct mtk_glue *glue = dev_get_drvdata(dev);
	int ret = clk_bulk_prepare_enable(MTK_MUSB_CLKS_NUM, glue->clks);

	if (ret)
		return ret;
	if (glue->role == USB_ROLE_NONE)
		return 0;
	ret = phy_power_on(glue->phy);
	return ret ?: phy_set_mode(glue->phy, glue->phy_mode);
}

static const struct dev_pm_ops mtk_musb_pm_ops = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(mtk_musb_glue_suspend, mtk_musb_glue_resume)
};

#ifdef CONFIG_OF
static const struct of_device_id mtk_musb_match[] = {
	{.compatible = "mediatek,mtk-musb",},
	{},
};
MODULE_DEVICE_TABLE(of, mtk_musb_match);
#endif

static struct platform_driver mtk_musb_driver = {
	.probe = mtk_musb_probe,
	.remove = mtk_musb_remove,
	.driver = {
		   .name = "musb-mtk",
		   .pm = pm_sleep_ptr(&mtk_musb_pm_ops),
		   .of_match_table = of_match_ptr(mtk_musb_match),
	},
};

module_platform_driver(mtk_musb_driver);

MODULE_DESCRIPTION("MediaTek MUSB Glue Layer");
MODULE_AUTHOR("Min Guo <min.guo@mediatek.com>");
MODULE_LICENSE("GPL v2");
