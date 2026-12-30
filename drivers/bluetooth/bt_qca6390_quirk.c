// SPDX-License-Identifier: GPL-2.0-only
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

static struct delayed_work qca6390_quirk_work;
static unsigned int qca6390_scan_attempts;
static int (*qca6390_orig_post_init)(struct hci_dev *hdev);
static struct hci_dev *qca6390_hooked_hdev;

static void qca6390_apply_flags(struct hci_dev *hdev)
{
	hci_set_quirk(hdev, HCI_QUIRK_BROKEN_EXT_SCAN);
	hci_set_quirk(hdev, HCI_QUIRK_BROKEN_EXT_CREATE_CONN);
	hci_clear_quirk(hdev, HCI_QUIRK_SIMULTANEOUS_DISCOVERY);
	hdev->le_features[1] &= ~HCI_LE_EXT_ADV;
}

static int qca6390_quirk_post_init(struct hci_dev *hdev)
{
	int ret = 0;

	if (qca6390_orig_post_init)
		ret = qca6390_orig_post_init(hdev);
	qca6390_apply_flags(hdev);
	bt_info("%s: QCA6390 LE ext scan/adv quirk applied", hdev->name);
	return ret;
}

static int match_hci_child(struct device *dev, const void *data)
{
	const char *n = dev_name(dev);

	return n && strncmp(n, "hci", 3) == 0;
}

static int find_serdev_recursive(struct device *dev, void *data)
{
	struct device_node *bt_np = data;
	struct device *hci_d;
	struct hci_dev *hdev;

	if (dev->of_node == bt_np) {
		hci_d = device_find_child(dev, NULL, match_hci_child);
		if (!hci_d)
			return 0;
		hdev = to_hci_dev(hci_d);
		if (qca6390_hooked_hdev != hdev) {
			qca6390_orig_post_init = hdev->post_init;
			hdev->post_init = qca6390_quirk_post_init;
			qca6390_hooked_hdev = hdev;
		}
		qca6390_apply_flags(hdev);
		bt_info("%s: QCA6390 HCI quirk registered", hdev->name);
		put_device(hci_d);
		return 1;
	}
	return device_for_each_child(dev, bt_np, find_serdev_recursive);
}

static int match_uart_of_node(struct device *dev, const void *data)
{
	return dev->of_node == data;
}

static bool qca6390_try_hook(void)
{
	struct device_node *bt_np, *uart_np;
	struct device *uart_dev;
	int found = 0;

	bt_np = of_find_compatible_node(NULL, NULL, "qcom,qca6390-bt");
	if (!bt_np)
		return true;
	uart_np = of_get_parent(bt_np);
	if (uart_np) {
		uart_dev = bus_find_device(&platform_bus_type, NULL, uart_np, match_uart_of_node);
		if (uart_dev) {
			found = device_for_each_child(uart_dev, bt_np, find_serdev_recursive);
			put_device(uart_dev);
		}
		of_node_put(uart_np);
	}
	of_node_put(bt_np);
	return found > 0;
}

static void qca6390_quirk_work_fn(struct work_struct *work)
{
	if (qca6390_try_hook())
		return;
	if (++qca6390_scan_attempts < 40)
		schedule_delayed_work(&qca6390_quirk_work, msecs_to_jiffies(500));
}

static int __init bt_qca6390_quirk_init(void)
{
	INIT_DELAYED_WORK(&qca6390_quirk_work, qca6390_quirk_work_fn);
	if (!qca6390_try_hook())
		schedule_delayed_work(&qca6390_quirk_work, msecs_to_jiffies(500));
	return 0;
}

static void __exit bt_qca6390_quirk_exit(void)
{
	cancel_delayed_work_sync(&qca6390_quirk_work);
	if (qca6390_hooked_hdev &&
	    qca6390_hooked_hdev->post_init == qca6390_quirk_post_init)
		qca6390_hooked_hdev->post_init = qca6390_orig_post_init;
	qca6390_hooked_hdev = NULL;
}

module_init(bt_qca6390_quirk_init);
module_exit(bt_qca6390_quirk_exit);

MODULE_SOFTDEP("pre: bluetooth hci_uart btqca");
MODULE_DESCRIPTION("Qualcomm QCA6390 Bluetooth HCI quirk");
MODULE_LICENSE("GPL");
