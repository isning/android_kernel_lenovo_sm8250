// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2018, The Linux Foundation. All rights reserved.
 *
 * Inspired by dwc3-of-simple.c
 */

#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/of_clk.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/extcon.h>
#include <linux/interconnect.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/phy/phy.h>
#include <linux/pm_wakeup.h>
#include <linux/usb/of.h>
#include <linux/usb/role.h>
#include <linux/workqueue.h>
#include "core.h"
#include <linux/reset.h>
#include <linux/iopoll.h>
#include <linux/usb/hcd.h>
#include <linux/usb.h>

/* USB QSCRATCH Hardware registers */
#define QSCRATCH_HS_PHY_CTRL			0x10
#define UTMI_OTG_VBUS_VALID			BIT(20)
#define SW_SESSVLD_SEL				BIT(28)

#define QSCRATCH_SS_PHY_CTRL			0x30
#define LANE0_PWR_PRESENT			BIT(24)

#define QSCRATCH_GENERAL_CFG			0x08
#define PIPE_UTMI_CLK_SEL			BIT(0)
#define PIPE3_PHYSTATUS_SW			BIT(3)
#define PIPE_UTMI_CLK_DIS			BIT(8)

#define PWR_EVNT_LPM_IN_L2_MASK			BIT(4)
#define PWR_EVNT_LPM_OUT_L2_MASK		BIT(5)

#define SDM845_QSCRATCH_BASE_OFFSET		0xf8800
#define SDM845_QSCRATCH_SIZE			0x400
#define SDM845_DWC3_CORE_SIZE			0xcd00

/* Interconnect path bandwidths in MBps */
#define USB_MEMORY_AVG_HS_BW MBps_to_icc(240)
#define USB_MEMORY_PEAK_HS_BW MBps_to_icc(700)
#define USB_MEMORY_AVG_SS_BW  MBps_to_icc(1000)
#define USB_MEMORY_PEAK_SS_BW MBps_to_icc(2500)
#define APPS_USB_AVG_BW 0
#define APPS_USB_PEAK_BW MBps_to_icc(40)

/* Qualcomm SoCs with multiport support has up to 4 ports */
#define DWC3_QCOM_MAX_PORTS	4

/* GKI peripheral host-session wakeup grace & check intervals */
#define DWC3_QCOM_J716F_ATTACH_GRACE_MS	5000
#define DWC3_QCOM_J716F_REBIND_GRACE_MS	3000
#define DWC3_QCOM_J716F_GRACE_POLL_MS	250
#define DWC3_QCOM_J716F_ACTIVE_POLL_MS	2000

static const u32 pwr_evnt_irq_stat_reg[DWC3_QCOM_MAX_PORTS] = {
	0x58,
	0x1dc,
	0x228,
	0x238,
};

struct dwc3_qcom_port {
	int			qusb2_phy_irq;
	int			dp_hs_phy_irq;
	int			dm_hs_phy_irq;
	int			ss_phy_irq;
	enum usb_device_speed	usb2_speed;
};

struct dwc3_qcom {
	struct device		*dev;
	void __iomem		*qscratch_base;
	struct platform_device	*dwc3;
	struct clk		**clks;
	int			num_clocks;
	struct reset_control	*resets;
	struct dwc3_qcom_port	ports[DWC3_QCOM_MAX_PORTS];
	u8			num_ports;

	struct extcon_dev	*edev;
	struct extcon_dev	*host_edev;
	struct notifier_block	vbus_nb;
	struct notifier_block	host_nb;

	enum usb_dr_mode	mode;
	bool			is_suspended;
	bool			pm_suspended;
	bool			use_utmi_clk;
	bool			vbus_override;
	struct usb_role_switch	*role_sw;
	struct usb_role_switch	*child_role_sw;
	enum usb_role		current_role;
	struct delayed_work	wakeup_work;
	spinlock_t		wakeup_lock;
	unsigned long		grace_deadline;
	bool			usb_awake_held;
	bool			host_seen;
	struct icc_path		*icc_path_ddr;
	struct icc_path		*icc_path_apps;
};

static DEFINE_MUTEX(dwc3_qcom_utmi_lock);
static struct dwc3_qcom *dwc3_qcom_utmi_inst;
static bool dwc3_qcom_want_utmi_clk;

static inline void dwc3_qcom_setbits(void __iomem *base, u32 offset, u32 val)
{
	u32 reg;

	reg = readl(base + offset);
	reg |= val;
	writel(reg, base + offset);

	/* ensure that above write is through */
	readl(base + offset);
}

static inline void dwc3_qcom_clrbits(void __iomem *base, u32 offset, u32 val)
{
	u32 reg;

	reg = readl(base + offset);
	reg &= ~val;
	writel(reg, base + offset);

	/* ensure that above write is through */
	readl(base + offset);
}

static void dwc3_qcom_vbus_override_enable(struct dwc3_qcom *qcom, bool enable)
{
	qcom->vbus_override = enable;
	if (enable) {
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_SS_PHY_CTRL,
				  LANE0_PWR_PRESENT);
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_HS_PHY_CTRL,
				  UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
	} else {
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_SS_PHY_CTRL,
				  LANE0_PWR_PRESENT);
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_HS_PHY_CTRL,
				  UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
	}
}

static int dwc3_qcom_vbus_notifier(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct dwc3_qcom *qcom = container_of(nb, struct dwc3_qcom, vbus_nb);
	bool enable = !!event;

	/* enable vbus override for device mode */
	qcom->vbus_override = enable;
	qcom->mode = enable ? USB_DR_MODE_PERIPHERAL : USB_DR_MODE_HOST;
	if (!READ_ONCE(qcom->is_suspended))
		dwc3_qcom_vbus_override_enable(qcom, enable);

	return NOTIFY_DONE;
}

static int dwc3_qcom_host_notifier(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct dwc3_qcom *qcom = container_of(nb, struct dwc3_qcom, host_nb);
	bool enable = !event;

	/* disable vbus override in host mode */
	qcom->vbus_override = enable;
	qcom->mode = event ? USB_DR_MODE_HOST : USB_DR_MODE_PERIPHERAL;
	if (!READ_ONCE(qcom->is_suspended))
		dwc3_qcom_vbus_override_enable(qcom, enable);

	return NOTIFY_DONE;
}

static int dwc3_qcom_register_extcon(struct dwc3_qcom *qcom)
{
	struct device		*dev = qcom->dev;
	struct extcon_dev	*host_edev;
	int			ret;

	if (!of_property_present(dev->of_node, "extcon"))
		return 0;

	qcom->edev = extcon_get_edev_by_phandle(dev, 0);
	if (IS_ERR(qcom->edev))
		return dev_err_probe(dev, PTR_ERR(qcom->edev),
				     "Failed to get extcon\n");

	qcom->vbus_nb.notifier_call = dwc3_qcom_vbus_notifier;

	qcom->host_edev = extcon_get_edev_by_phandle(dev, 1);
	if (IS_ERR(qcom->host_edev))
		qcom->host_edev = NULL;

	ret = devm_extcon_register_notifier(dev, qcom->edev, EXTCON_USB,
					    &qcom->vbus_nb);
	if (ret < 0) {
		dev_err(dev, "VBUS notifier register failed\n");
		return ret;
	}

	if (qcom->host_edev)
		host_edev = qcom->host_edev;
	else
		host_edev = qcom->edev;

	qcom->host_nb.notifier_call = dwc3_qcom_host_notifier;
	ret = devm_extcon_register_notifier(dev, host_edev, EXTCON_USB_HOST,
					    &qcom->host_nb);
	if (ret < 0) {
		dev_err(dev, "Host notifier register failed\n");
		return ret;
	}

	/* Update initial VBUS override based on extcon state */
	if (extcon_get_state(qcom->edev, EXTCON_USB) ||
	    !extcon_get_state(host_edev, EXTCON_USB_HOST))
		dwc3_qcom_vbus_notifier(&qcom->vbus_nb, true, qcom->edev);
	else
		dwc3_qcom_vbus_notifier(&qcom->vbus_nb, false, qcom->edev);

	return 0;
}

static int dwc3_qcom_interconnect_enable(struct dwc3_qcom *qcom)
{
	int ret;

	ret = icc_enable(qcom->icc_path_ddr);
	if (ret)
		return ret;

	ret = icc_enable(qcom->icc_path_apps);
	if (ret)
		icc_disable(qcom->icc_path_ddr);

	return ret;
}

static int dwc3_qcom_interconnect_disable(struct dwc3_qcom *qcom)
{
	int ret;

	ret = icc_disable(qcom->icc_path_ddr);
	if (ret)
		return ret;

	ret = icc_disable(qcom->icc_path_apps);
	if (ret)
		icc_enable(qcom->icc_path_ddr);

	return ret;
}

/**
 * dwc3_qcom_interconnect_init() - Get interconnect path handles
 * and set bandwidth.
 * @qcom:			Pointer to the concerned usb core.
 *
 */
static int dwc3_qcom_interconnect_init(struct dwc3_qcom *qcom)
{
	enum usb_device_speed max_speed;
	struct device *dev = qcom->dev;
	int ret;

	qcom->icc_path_ddr = of_icc_get(dev, "usb-ddr");
	if (IS_ERR(qcom->icc_path_ddr)) {
		return dev_err_probe(dev, PTR_ERR(qcom->icc_path_ddr),
				     "failed to get usb-ddr path\n");
	}

	qcom->icc_path_apps = of_icc_get(dev, "apps-usb");
	if (IS_ERR(qcom->icc_path_apps)) {
		ret = dev_err_probe(dev, PTR_ERR(qcom->icc_path_apps),
				    "failed to get apps-usb path\n");
		goto put_path_ddr;
	}

	max_speed = usb_get_maximum_speed(&qcom->dwc3->dev);
	if (max_speed >= USB_SPEED_SUPER || max_speed == USB_SPEED_UNKNOWN) {
		ret = icc_set_bw(qcom->icc_path_ddr,
				USB_MEMORY_AVG_SS_BW, USB_MEMORY_PEAK_SS_BW);
	} else {
		ret = icc_set_bw(qcom->icc_path_ddr,
				USB_MEMORY_AVG_HS_BW, USB_MEMORY_PEAK_HS_BW);
	}
	if (ret) {
		dev_err(dev, "failed to set bandwidth for usb-ddr path: %d\n", ret);
		goto put_path_apps;
	}

	ret = icc_set_bw(qcom->icc_path_apps, APPS_USB_AVG_BW, APPS_USB_PEAK_BW);
	if (ret) {
		dev_err(dev, "failed to set bandwidth for apps-usb path: %d\n", ret);
		goto put_path_apps;
	}

	return 0;

put_path_apps:
	icc_put(qcom->icc_path_apps);
put_path_ddr:
	icc_put(qcom->icc_path_ddr);
	return ret;
}

/**
 * dwc3_qcom_interconnect_exit() - Release interconnect path handles
 * @qcom:			Pointer to the concerned usb core.
 *
 * This function is used to release interconnect path handle.
 */
static void dwc3_qcom_interconnect_exit(struct dwc3_qcom *qcom)
{
	icc_put(qcom->icc_path_ddr);
	icc_put(qcom->icc_path_apps);
}

/* Only usable in contexts where the role can not change. */
static bool dwc3_qcom_is_host(struct dwc3_qcom *qcom)
{
	struct dwc3 *dwc;

	/*
	 * FIXME: Fix this layering violation.
	 */
	dwc = platform_get_drvdata(qcom->dwc3);

	/* Core driver may not have probed yet. */
	if (!dwc)
		return false;

	return dwc->xhci;
}

static enum usb_device_speed dwc3_qcom_read_usb2_speed(struct dwc3_qcom *qcom, int port_index)
{
	struct dwc3 *dwc = platform_get_drvdata(qcom->dwc3);
	struct usb_device *udev;
	struct usb_hcd __maybe_unused *hcd;

	/*
	 * FIXME: Fix this layering violation.
	 */
	hcd = platform_get_drvdata(dwc->xhci);

#ifdef CONFIG_USB
	udev = usb_hub_find_child(hcd->self.root_hub, port_index + 1);
#else
	udev = NULL;
#endif
	if (!udev)
		return USB_SPEED_UNKNOWN;

	return udev->speed;
}

static void dwc3_qcom_enable_wakeup_irq(int irq, unsigned int polarity)
{
	if (!irq)
		return;

	if (polarity)
		irq_set_irq_type(irq, polarity);

	enable_irq(irq);
	enable_irq_wake(irq);
}

static void dwc3_qcom_disable_wakeup_irq(int irq)
{
	if (!irq)
		return;

	disable_irq_wake(irq);
	disable_irq_nosync(irq);
}

static void dwc3_qcom_disable_port_interrupts(struct dwc3_qcom_port *port)
{
	dwc3_qcom_disable_wakeup_irq(port->qusb2_phy_irq);

	if (port->usb2_speed == USB_SPEED_LOW) {
		dwc3_qcom_disable_wakeup_irq(port->dm_hs_phy_irq);
	} else if ((port->usb2_speed == USB_SPEED_HIGH) ||
			(port->usb2_speed == USB_SPEED_FULL)) {
		dwc3_qcom_disable_wakeup_irq(port->dp_hs_phy_irq);
	} else {
		dwc3_qcom_disable_wakeup_irq(port->dp_hs_phy_irq);
		dwc3_qcom_disable_wakeup_irq(port->dm_hs_phy_irq);
	}

	dwc3_qcom_disable_wakeup_irq(port->ss_phy_irq);
}

static void dwc3_qcom_enable_port_interrupts(struct dwc3_qcom_port *port)
{
	dwc3_qcom_enable_wakeup_irq(port->qusb2_phy_irq, 0);

	/*
	 * Configure DP/DM line interrupts based on the USB2 device attached to
	 * the root hub port. When HS/FS device is connected, configure the DP line
	 * as falling edge to detect both disconnect and remote wakeup scenarios. When
	 * LS device is connected, configure DM line as falling edge to detect both
	 * disconnect and remote wakeup. When no device is connected, configure both
	 * DP and DM lines as rising edge to detect HS/HS/LS device connect scenario.
	 */

	if (port->usb2_speed == USB_SPEED_LOW) {
		dwc3_qcom_enable_wakeup_irq(port->dm_hs_phy_irq,
					    IRQ_TYPE_EDGE_FALLING);
	} else if ((port->usb2_speed == USB_SPEED_HIGH) ||
			(port->usb2_speed == USB_SPEED_FULL)) {
		dwc3_qcom_enable_wakeup_irq(port->dp_hs_phy_irq,
					    IRQ_TYPE_EDGE_FALLING);
	} else {
		dwc3_qcom_enable_wakeup_irq(port->dp_hs_phy_irq,
					    IRQ_TYPE_EDGE_RISING);
		dwc3_qcom_enable_wakeup_irq(port->dm_hs_phy_irq,
					    IRQ_TYPE_EDGE_RISING);
	}

	dwc3_qcom_enable_wakeup_irq(port->ss_phy_irq, 0);
}

static void dwc3_qcom_disable_interrupts(struct dwc3_qcom *qcom)
{
	int i;

	for (i = 0; i < qcom->num_ports; i++)
		dwc3_qcom_disable_port_interrupts(&qcom->ports[i]);
}

static void dwc3_qcom_enable_interrupts(struct dwc3_qcom *qcom)
{
	int i;

	for (i = 0; i < qcom->num_ports; i++)
		dwc3_qcom_enable_port_interrupts(&qcom->ports[i]);
}

static int dwc3_qcom_suspend(struct dwc3_qcom *qcom, bool wakeup)
{
	u32 val;
	int i, ret;

	scoped_guard(mutex, &dwc3_qcom_utmi_lock) {
		if (qcom->is_suspended)
			return 0;

		if (dwc3_qcom_is_host(qcom)) {
			for (i = 0; i < qcom->num_ports; i++) {
				val = readl(qcom->qscratch_base + pwr_evnt_irq_stat_reg[i]);
				if (!(val & PWR_EVNT_LPM_IN_L2_MASK))
					dev_err(qcom->dev, "port-%d HS-PHY not in L2\n", i + 1);
			}
		}

		WRITE_ONCE(qcom->is_suspended, true);

		for (i = qcom->num_clocks - 1; i >= 0; i--)
			clk_disable_unprepare(qcom->clks[i]);
	}

	ret = dwc3_qcom_interconnect_disable(qcom);
	if (ret)
		dev_warn(qcom->dev, "failed to disable interconnect: %d\n", ret);

	/*
	 * The role is stable during suspend as role switching is done from a
	 * freezable workqueue.
	 */
	if (dwc3_qcom_is_host(qcom) && wakeup) {
		for (i = 0; i < qcom->num_ports; i++)
			qcom->ports[i].usb2_speed = dwc3_qcom_read_usb2_speed(qcom, i);
		dwc3_qcom_enable_interrupts(qcom);
	}

	return 0;
}

static int dwc3_qcom_resume(struct dwc3_qcom *qcom, bool wakeup)
{
	int ret;
	int i;

	if (!READ_ONCE(qcom->is_suspended))
		return 0;

	if (dwc3_qcom_is_host(qcom) && wakeup)
		dwc3_qcom_disable_interrupts(qcom);

	for (i = 0; i < qcom->num_clocks; i++) {
		ret = clk_prepare_enable(qcom->clks[i]);
		if (ret < 0) {
			while (--i >= 0)
				clk_disable_unprepare(qcom->clks[i]);
			return ret;
		}
	}

	ret = dwc3_qcom_interconnect_enable(qcom);
	if (ret)
		dev_warn(qcom->dev, "failed to enable interconnect: %d\n", ret);

	{
		guard(mutex)(&dwc3_qcom_utmi_lock);
		/* Clear existing events from PHY related to L2 in/out */
		for (i = 0; i < qcom->num_ports; i++) {
			dwc3_qcom_setbits(qcom->qscratch_base,
					  pwr_evnt_irq_stat_reg[i],
					  PWR_EVNT_LPM_IN_L2_MASK | PWR_EVNT_LPM_OUT_L2_MASK);
		}
		dwc3_qcom_vbus_override_enable(qcom, qcom->vbus_override);
		if (qcom->use_utmi_clk) {
			dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
					  PIPE_UTMI_CLK_DIS);
			usleep_range(100, 1000);
			dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
					  PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
			usleep_range(100, 1000);
			dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
					  PIPE_UTMI_CLK_DIS);
		} else {
			dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
					  PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW |
					  PIPE_UTMI_CLK_DIS);
		}
		WRITE_ONCE(qcom->is_suspended, false);
	}

	return 0;
}

static irqreturn_t qcom_dwc3_resume_irq(int irq, void *data)
{
	struct dwc3_qcom *qcom = data;
	struct dwc3	*dwc = platform_get_drvdata(qcom->dwc3);

	/* If pm_suspended then let pm_resume take care of resuming h/w */
	if (qcom->pm_suspended)
		return IRQ_HANDLED;

	/*
	 * This is safe as role switching is done from a freezable workqueue
	 * and the wakeup interrupts are disabled as part of resume.
	 */
	if (dwc3_qcom_is_host(qcom))
		pm_runtime_resume(&dwc->xhci->dev);

	return IRQ_HANDLED;
}

static void dwc3_qcom_apply_utmi_clk(struct dwc3_qcom *qcom, bool use_utmi)
{
	if (!qcom || !qcom->qscratch_base || qcom->is_suspended)
		return;

	/* Gate PIPE/UTMI mux while switching clock source for DWC3 core */
	dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
			  PIPE_UTMI_CLK_DIS);

	usleep_range(100, 1000);

	if (use_utmi)
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
				  PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
	else
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
				  PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);

	usleep_range(100, 1000);

	dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
			  PIPE_UTMI_CLK_DIS);
}

void dwc3_qcom_legacy_set_utmi_clk(bool use_utmi);
void dwc3_qcom_legacy_set_utmi_clk(bool use_utmi)
{
	guard(mutex)(&dwc3_qcom_utmi_lock);

	dwc3_qcom_want_utmi_clk = use_utmi;
	if (!dwc3_qcom_utmi_inst)
		return;

	if (dwc3_qcom_utmi_inst->use_utmi_clk == use_utmi)
		return;

	dwc3_qcom_utmi_inst->use_utmi_clk = use_utmi;
	dwc3_qcom_apply_utmi_clk(dwc3_qcom_utmi_inst, use_utmi);
}
EXPORT_SYMBOL_GPL(dwc3_qcom_legacy_set_utmi_clk);

static int dwc3_qcom_request_irq(struct dwc3_qcom *qcom, int irq,
				 const char *name)
{
	int ret;

	/* Keep wakeup interrupts disabled until suspend */
	ret = devm_request_threaded_irq(qcom->dev, irq, NULL,
					qcom_dwc3_resume_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					name, qcom);
	if (ret)
		dev_err(qcom->dev, "failed to request irq %s: %d\n", name, ret);

	return ret;
}

static int dwc3_qcom_setup_port_irq(struct platform_device *pdev, int port_index, bool is_multiport)
{
	struct dwc3_qcom *qcom = platform_get_drvdata(pdev);
	const char *irq_name;
	int irq;
	int ret;

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dp_hs_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dp_hs_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].dp_hs_phy_irq = irq;
	}

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dm_hs_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dm_hs_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].dm_hs_phy_irq = irq;
	}

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "ss_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "ss_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].ss_phy_irq = irq;
	}

	if (is_multiport)
		return 0;

	irq = platform_get_irq_byname_optional(pdev, "qusb2_phy");
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, "qusb2_phy");
		if (ret)
			return ret;
		qcom->ports[port_index].qusb2_phy_irq = irq;
	}

	return 0;
}

static int dwc3_qcom_find_num_ports(struct platform_device *pdev)
{
	char irq_name[14];
	int port_num;
	int irq;

	irq = platform_get_irq_byname_optional(pdev, "dp_hs_phy_1");
	if (irq <= 0)
		return 1;

	for (port_num = 2; port_num <= DWC3_QCOM_MAX_PORTS; port_num++) {
		sprintf(irq_name, "dp_hs_phy_%d", port_num);

		irq = platform_get_irq_byname_optional(pdev, irq_name);
		if (irq <= 0)
			return port_num - 1;
	}

	return DWC3_QCOM_MAX_PORTS;
}

static int dwc3_qcom_setup_irq(struct platform_device *pdev)
{
	struct dwc3_qcom *qcom = platform_get_drvdata(pdev);
	bool is_multiport;
	int ret;
	int i;

	qcom->num_ports = dwc3_qcom_find_num_ports(pdev);
	is_multiport = (qcom->num_ports > 1);

	for (i = 0; i < qcom->num_ports; i++) {
		ret = dwc3_qcom_setup_port_irq(pdev, i, is_multiport);
		if (ret)
			return ret;
	}

	return 0;
}

static int dwc3_qcom_clk_init(struct dwc3_qcom *qcom, int count)
{
	struct device		*dev = qcom->dev;
	struct device_node	*np = dev->of_node;
	int			i;

	if (!np || !count)
		return 0;

	if (count < 0)
		return count;

	qcom->num_clocks = count;

	qcom->clks = devm_kcalloc(dev, qcom->num_clocks,
				  sizeof(struct clk *), GFP_KERNEL);
	if (!qcom->clks)
		return -ENOMEM;

	for (i = 0; i < qcom->num_clocks; i++) {
		struct clk	*clk;
		int		ret;

		clk = of_clk_get(np, i);
		if (IS_ERR(clk)) {
			while (--i >= 0)
				clk_put(qcom->clks[i]);
			return PTR_ERR(clk);
		}

		ret = clk_prepare_enable(clk);
		if (ret < 0) {
			while (--i >= 0) {
				clk_disable_unprepare(qcom->clks[i]);
				clk_put(qcom->clks[i]);
			}
			clk_put(clk);

			return ret;
		}

		qcom->clks[i] = clk;
	}

	return 0;
}

static int dwc3_qcom_of_register_core(struct platform_device *pdev)
{
	struct dwc3_qcom	*qcom = platform_get_drvdata(pdev);
	struct device_node	*np = pdev->dev.of_node;
	struct device		*dev = &pdev->dev;
	int			ret;

	struct device_node *dwc3_np __free(device_node) = of_get_compatible_child(np,
										  "snps,dwc3");
	if (!dwc3_np) {
		dev_err(dev, "failed to find dwc3 core child\n");
		return -ENODEV;
	}

	ret = of_platform_populate(np, NULL, NULL, dev);
	if (ret) {
		dev_err(dev, "failed to register dwc3 core - %d\n", ret);
		return ret;
	}

	qcom->dwc3 = of_find_device_by_node(dwc3_np);
	if (!qcom->dwc3) {
		ret = -ENODEV;
		dev_err(dev, "failed to get dwc3 platform device\n");
		of_platform_depopulate(dev);
	}

	return ret;
}


static bool dwc3_qcom_j716f_is_host_connected(struct dwc3_qcom *qcom)
{
	struct dwc3 *dwc;
	unsigned long flags;
	bool connected;

	if (!qcom || !qcom->dwc3)
		return false;

	if (READ_ONCE(qcom->current_role) != USB_ROLE_DEVICE)
		return false;

	dwc = platform_get_drvdata(qcom->dwc3);
	if (!dwc)
		return false;

	spin_lock_irqsave(&dwc->lock, flags);
	connected = dwc->connected;
	spin_unlock_irqrestore(&dwc->lock, flags);

	return connected;
}

static void dwc3_qcom_j716f_release_wakeup_locked(struct dwc3_qcom *qcom)
{
	qcom->host_seen = false;
	qcom->grace_deadline = 0;
	if (qcom->usb_awake_held) {
		qcom->usb_awake_held = false;
		pm_relax(qcom->dev);
	}
}

static void dwc3_qcom_j716f_stop_wakeup(struct dwc3_qcom *qcom)
{
	unsigned long flags;

	spin_lock_irqsave(&qcom->wakeup_lock, flags);
	dwc3_qcom_j716f_release_wakeup_locked(qcom);
	spin_unlock_irqrestore(&qcom->wakeup_lock, flags);

	cancel_delayed_work_sync(&qcom->wakeup_work);

	spin_lock_irqsave(&qcom->wakeup_lock, flags);
	dwc3_qcom_j716f_release_wakeup_locked(qcom);
	spin_unlock_irqrestore(&qcom->wakeup_lock, flags);
}

static void dwc3_qcom_j716f_start_device_wakeup(struct dwc3_qcom *qcom)
{
	unsigned long flags, expires;

	spin_lock_irqsave(&qcom->wakeup_lock, flags);
	if (!qcom->host_seen) {
		expires = jiffies +
			  msecs_to_jiffies(DWC3_QCOM_J716F_ATTACH_GRACE_MS);
		if (!expires)
			expires = 1;
		qcom->grace_deadline = expires;
	}
	if (!qcom->usb_awake_held) {
		qcom->usb_awake_held = true;
		pm_stay_awake(qcom->dev);
	}
	spin_unlock_irqrestore(&qcom->wakeup_lock, flags);

	mod_delayed_work(system_wq, &qcom->wakeup_work,
			 msecs_to_jiffies(DWC3_QCOM_J716F_GRACE_POLL_MS));
}

static void dwc3_qcom_j716f_wakeup_work(struct work_struct *work)
{
	struct dwc3_qcom *qcom = container_of(work, struct dwc3_qcom,
					      wakeup_work.work);
	unsigned long flags, now = jiffies, next_delay = 0;
	bool connected;

	if (READ_ONCE(qcom->current_role) != USB_ROLE_DEVICE) {
		spin_lock_irqsave(&qcom->wakeup_lock, flags);
		dwc3_qcom_j716f_release_wakeup_locked(qcom);
		spin_unlock_irqrestore(&qcom->wakeup_lock, flags);
		return;
	}

	connected = dwc3_qcom_j716f_is_host_connected(qcom);

	spin_lock_irqsave(&qcom->wakeup_lock, flags);
	if (connected) {
		qcom->host_seen = true;
		qcom->grace_deadline = 0;
		if (!qcom->usb_awake_held) {
			qcom->usb_awake_held = true;
			pm_stay_awake(qcom->dev);
		}
		next_delay = msecs_to_jiffies(DWC3_QCOM_J716F_ACTIVE_POLL_MS);
	} else {
		if (qcom->host_seen) {
			/*
			 * Bridge transient gadget UDC unbind/rebind (such as
			 * `adb root` or USB function switches while screen is
			 * off) before releasing the wakeup source.
			 */
			qcom->host_seen = false;
			qcom->grace_deadline = now +
				msecs_to_jiffies(DWC3_QCOM_J716F_REBIND_GRACE_MS);
			if (!qcom->grace_deadline)
				qcom->grace_deadline = 1;
		}

		if (qcom->grace_deadline &&
		    time_before(now, qcom->grace_deadline)) {
			if (!qcom->usb_awake_held) {
				qcom->usb_awake_held = true;
				pm_stay_awake(qcom->dev);
			}
			next_delay = msecs_to_jiffies(DWC3_QCOM_J716F_GRACE_POLL_MS);
		} else {
			dwc3_qcom_j716f_release_wakeup_locked(qcom);
		}
	}
	spin_unlock_irqrestore(&qcom->wakeup_lock, flags);

	if (next_delay)
		mod_delayed_work(system_wq, &qcom->wakeup_work, next_delay);
}

static int dwc3_qcom_j716f_role_set(struct usb_role_switch *sw, enum usb_role role)
{
	struct dwc3_qcom *qcom = usb_role_switch_get_drvdata(sw);
	bool enable = (role == USB_ROLE_DEVICE);
	int ret = 0;

	if (!qcom)
		return 0;

	if (!qcom->child_role_sw && qcom->dwc3)
		qcom->child_role_sw = usb_role_switch_find_by_fwnode(dev_fwnode(&qcom->dwc3->dev));

	if (!enable) {
		scoped_guard(mutex, &dwc3_qcom_utmi_lock) {
			WRITE_ONCE(qcom->current_role, role);
			qcom->vbus_override = false;
			if (qcom->qscratch_base && !qcom->is_suspended)
				dwc3_qcom_vbus_override_enable(qcom, false);
		}
		dwc3_qcom_j716f_stop_wakeup(qcom);
	}

	if (qcom->child_role_sw)
		ret = usb_role_switch_set_role(qcom->child_role_sw, role);

	if (enable) {
		scoped_guard(mutex, &dwc3_qcom_utmi_lock) {
			WRITE_ONCE(qcom->current_role, role);
			qcom->vbus_override = true;
			if (qcom->qscratch_base && !qcom->is_suspended)
				dwc3_qcom_vbus_override_enable(qcom, true);
		}
		dwc3_qcom_j716f_start_device_wakeup(qcom);
	}

	return ret;
}

static enum usb_role dwc3_qcom_j716f_role_get(struct usb_role_switch *sw)
{
	struct dwc3_qcom *qcom = usb_role_switch_get_drvdata(sw);

	if (!qcom)
		return USB_ROLE_NONE;
	if (!qcom->child_role_sw && qcom->dwc3)
		qcom->child_role_sw = usb_role_switch_find_by_fwnode(dev_fwnode(&qcom->dwc3->dev));
	if (qcom->child_role_sw)
		return usb_role_switch_get_role(qcom->child_role_sw);
	return qcom->current_role;
}

static int dwc3_qcom_j716f_setup_role_switch(struct dwc3_qcom *qcom)
{
	struct usb_role_switch_desc sw_desc = {};

	sw_desc.fwnode = dev_fwnode(qcom->dev);
	sw_desc.set = dwc3_qcom_j716f_role_set;
	sw_desc.get = dwc3_qcom_j716f_role_get;
	sw_desc.allow_userspace_control = true;
	sw_desc.driver_data = qcom;
	sw_desc.name = "j716f-usb1-role-sw";

	qcom->current_role = USB_ROLE_DEVICE;
	qcom->role_sw = usb_role_switch_register(qcom->dev, &sw_desc);
	if (IS_ERR(qcom->role_sw))
		return PTR_ERR(qcom->role_sw);
	return 0;
}

static int dwc3_qcom_probe(struct platform_device *pdev)
{
	struct device_node	*np = pdev->dev.of_node;
	struct device		*dev = &pdev->dev;
	struct dwc3_qcom	*qcom;
	int			ret, i;
	bool			ignore_pipe_clk;
	bool			wakeup_source;

	qcom = devm_kzalloc(&pdev->dev, sizeof(*qcom), GFP_KERNEL);
	if (!qcom)
		return -ENOMEM;

	platform_set_drvdata(pdev, qcom);
	qcom->dev = &pdev->dev;
	spin_lock_init(&qcom->wakeup_lock);
	INIT_DELAYED_WORK(&qcom->wakeup_work, dwc3_qcom_j716f_wakeup_work);

	qcom->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(qcom->resets)) {
		return dev_err_probe(&pdev->dev, PTR_ERR(qcom->resets),
				     "failed to get resets\n");
	}

	ret = reset_control_assert(qcom->resets);
	if (ret) {
		dev_err(&pdev->dev, "failed to assert resets, err=%d\n", ret);
		return ret;
	}

	usleep_range(10, 1000);

	ret = reset_control_deassert(qcom->resets);
	if (ret) {
		dev_err(&pdev->dev, "failed to deassert resets, err=%d\n", ret);
		goto reset_assert;
	}

	ret = dwc3_qcom_clk_init(qcom, of_clk_get_parent_count(np));
	if (ret) {
		dev_err_probe(dev, ret, "failed to get clocks\n");
		goto reset_assert;
	}

	qcom->qscratch_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(qcom->qscratch_base)) {
		ret = PTR_ERR(qcom->qscratch_base);
		goto clk_disable;
	}

	ret = dwc3_qcom_setup_irq(pdev);
	if (ret) {
		dev_err(dev, "failed to setup IRQs, err=%d\n", ret);
		goto clk_disable;
	}

	/*
	 * Disable pipe_clk requirement if specified. Used when dwc3
	 * operates without SSPHY and only HS/FS/LS modes are supported.
	 */
	ignore_pipe_clk = device_property_read_bool(dev,
				"qcom,select-utmi-as-pipe-clk");
	qcom->is_suspended = false;
	{
		guard(mutex)(&dwc3_qcom_utmi_lock);
		dwc3_qcom_utmi_inst = qcom;
		qcom->use_utmi_clk = ignore_pipe_clk || dwc3_qcom_want_utmi_clk;
		if (qcom->use_utmi_clk)
			dwc3_qcom_apply_utmi_clk(qcom, true);
	}

	dwc3_qcom_vbus_override_enable(qcom, true);
	ret = dwc3_qcom_of_register_core(pdev);
	if (ret) {
		dev_err(dev, "failed to register DWC3 Core, err=%d\n", ret);
		goto clear_utmi_inst;
	}

	ret = dwc3_qcom_interconnect_init(qcom);
	if (ret)
		goto depopulate;

	qcom->mode = usb_get_dr_mode(&qcom->dwc3->dev);

	/* enable vbus override for device mode */
	if (qcom->mode != USB_DR_MODE_HOST)
		dwc3_qcom_vbus_override_enable(qcom, true);

	wakeup_source = of_property_read_bool(dev->of_node, "wakeup-source");
	device_init_wakeup(&pdev->dev, wakeup_source);
	device_init_wakeup(&qcom->dwc3->dev, wakeup_source);

	/* register extcon to override sw_vbus on Vbus change later */
	ret = dwc3_qcom_register_extcon(qcom);
	if (ret)
		goto wakeup_exit;

	ret = dwc3_qcom_j716f_setup_role_switch(qcom);
	if (ret)
		goto wakeup_exit;

	dwc3_qcom_j716f_role_set(qcom->role_sw, USB_ROLE_DEVICE);

	qcom->is_suspended = false;
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_forbid(dev);

	return 0;

wakeup_exit:
	dwc3_qcom_j716f_stop_wakeup(qcom);
	device_init_wakeup(&qcom->dwc3->dev, false);
	device_init_wakeup(&pdev->dev, false);
	dwc3_qcom_interconnect_exit(qcom);
depopulate:
	of_platform_depopulate(&pdev->dev);
	platform_device_put(qcom->dwc3);
clear_utmi_inst:
	{
		guard(mutex)(&dwc3_qcom_utmi_lock);
		if (dwc3_qcom_utmi_inst == qcom)
			dwc3_qcom_utmi_inst = NULL;
	}
clk_disable:
	for (i = qcom->num_clocks - 1; i >= 0; i--) {
		clk_disable_unprepare(qcom->clks[i]);
		clk_put(qcom->clks[i]);
	}
reset_assert:
	reset_control_assert(qcom->resets);

	return ret;
}

static void dwc3_qcom_remove(struct platform_device *pdev)
{
	struct dwc3_qcom *qcom = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	int i;

	{
		guard(mutex)(&dwc3_qcom_utmi_lock);
		if (dwc3_qcom_utmi_inst == qcom)
			dwc3_qcom_utmi_inst = NULL;
	}

	if (qcom->role_sw)
		usb_role_switch_unregister(qcom->role_sw);
	if (qcom->child_role_sw)
		usb_role_switch_put(qcom->child_role_sw);

	WRITE_ONCE(qcom->current_role, USB_ROLE_NONE);
	dwc3_qcom_j716f_stop_wakeup(qcom);
	device_init_wakeup(&qcom->dwc3->dev, false);
	device_init_wakeup(&pdev->dev, false);

	of_platform_depopulate(&pdev->dev);
	platform_device_put(qcom->dwc3);

	for (i = qcom->num_clocks - 1; i >= 0; i--) {
		clk_disable_unprepare(qcom->clks[i]);
		clk_put(qcom->clks[i]);
	}
	qcom->num_clocks = 0;

	dwc3_qcom_interconnect_exit(qcom);
	reset_control_assert(qcom->resets);

	pm_runtime_allow(dev);
	pm_runtime_disable(dev);
}

static int __maybe_unused dwc3_qcom_pm_prepare(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);
	unsigned long flags;

	if (dwc3_qcom_j716f_is_host_connected(qcom)) {
		spin_lock_irqsave(&qcom->wakeup_lock, flags);
		qcom->host_seen = true;
		qcom->grace_deadline = 0;
		if (!qcom->usb_awake_held) {
			qcom->usb_awake_held = true;
			pm_stay_awake(qcom->dev);
		}
		spin_unlock_irqrestore(&qcom->wakeup_lock, flags);

		mod_delayed_work(system_wq, &qcom->wakeup_work,
				 msecs_to_jiffies(DWC3_QCOM_J716F_ACTIVE_POLL_MS));
		return -EBUSY;
	}

	return 0;
}

static int __maybe_unused dwc3_qcom_pm_suspend(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);
	bool wakeup = device_may_wakeup(dev);
	int ret;

	ret = dwc3_qcom_suspend(qcom, wakeup);
	if (ret)
		return ret;

	qcom->pm_suspended = true;

	return 0;
}

static int __maybe_unused dwc3_qcom_pm_resume(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);
	bool wakeup = device_may_wakeup(dev);
	int ret;

	ret = dwc3_qcom_resume(qcom, wakeup);
	if (ret)
		return ret;

	qcom->pm_suspended = false;

	if (READ_ONCE(qcom->current_role) == USB_ROLE_DEVICE)
		mod_delayed_work(system_wq, &qcom->wakeup_work,
				 msecs_to_jiffies(DWC3_QCOM_J716F_GRACE_POLL_MS));

	return 0;
}

static int __maybe_unused dwc3_qcom_runtime_suspend(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);

	return dwc3_qcom_suspend(qcom, true);
}

static int __maybe_unused dwc3_qcom_runtime_resume(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);

	return dwc3_qcom_resume(qcom, true);
}

static const struct dev_pm_ops dwc3_qcom_dev_pm_ops = {
	.prepare = pm_sleep_ptr(dwc3_qcom_pm_prepare),
	SET_SYSTEM_SLEEP_PM_OPS(dwc3_qcom_pm_suspend, dwc3_qcom_pm_resume)
	SET_RUNTIME_PM_OPS(dwc3_qcom_runtime_suspend, dwc3_qcom_runtime_resume,
			   NULL)
};


static const struct of_device_id dwc3_qcom_of_match[] = {
	{ .compatible = "lenovo,j716f-dwc3" },
	{ }
};
MODULE_DEVICE_TABLE(of, dwc3_qcom_of_match);

static struct platform_driver dwc3_qcom_driver = {
	.probe		= dwc3_qcom_probe,
	.remove		= dwc3_qcom_remove,
	.driver		= {
		.name	= "dwc3-qcom-j716f",
		.pm	= &dwc3_qcom_dev_pm_ops,
		.of_match_table	= dwc3_qcom_of_match,
	},
};

module_platform_driver(dwc3_qcom_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("DesignWare DWC3 QCOM legacy glue Driver");
