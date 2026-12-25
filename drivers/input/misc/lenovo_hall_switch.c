// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lenovo Tablet Magnetic Folio Hall Switch Driver (ROHM BU52053NVX on TLMM GPIO 121)
 */
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>

struct lenovo_hall_data {
	struct device *dev;
	struct input_dev *input;
	struct gpio_desc *gpiod;
	struct regulator *vddio;
	int irq;
	bool wakeup;
	int lid_closed;
};

static void lenovo_hall_report(struct lenovo_hall_data *hall)
{
	int closed;
	if (!hall->gpiod) return;
	closed = gpiod_get_value_cansleep(hall->gpiod);
	if (closed < 0) return;
	hall->lid_closed = closed;
	if (!closed && hall->wakeup) pm_wakeup_event(hall->dev, 500);
	input_report_switch(hall->input, SW_LID, closed);
	input_sync(hall->input);
}

static irqreturn_t lenovo_hall_irq(int irq, void *data)
{
	lenovo_hall_report(data);
	return IRQ_HANDLED;
}

static ssize_t lid_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct lenovo_hall_data *hall = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%s\n", hall->gpiod ? (hall->lid_closed ? "closed" : "open") : "unbound");
}
static DEVICE_ATTR_RO(lid_state);

static struct attribute *lenovo_hall_attrs[] = { &dev_attr_lid_state.attr, NULL };
ATTRIBUTE_GROUPS(lenovo_hall);

static int lenovo_hall_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct lenovo_hall_data *hall = devm_kzalloc(dev, sizeof(*hall), GFP_KERNEL);
	int rc;
	if (!hall) return -ENOMEM;
	hall->dev = dev;
	hall->wakeup = of_property_read_bool(dev->of_node, "wakeup-source") ||
		       of_property_read_bool(dev->of_node, "linux,wakeup");
	platform_set_drvdata(pdev, hall);
	hall->vddio = devm_regulator_get_optional(dev, "vddio");
	if (!IS_ERR_OR_NULL(hall->vddio))
		rc = regulator_enable(hall->vddio);
	else
		hall->vddio = NULL;

	hall->gpiod = devm_gpiod_get_optional(dev, NULL, GPIOD_IN);
	if (IS_ERR(hall->gpiod))
		return dev_err_probe(dev, PTR_ERR(hall->gpiod), "Failed to get Hall GPIO\n");
	if (!hall->gpiod)
		hall->gpiod = devm_gpiod_get_optional(dev, "linux,gpio-int", GPIOD_IN);
	if (IS_ERR(hall->gpiod))
		hall->gpiod = NULL;

	hall->input = devm_input_allocate_device(dev);
	if (!hall->input) return -ENOMEM;
	hall->input->name = "Lenovo Folio Hall Switch";
	hall->input->phys = "lenovo-hall/input0";
	hall->input->id.bustype = BUS_HOST;
	input_set_capability(hall->input, EV_SW, SW_LID);
	rc = input_register_device(hall->input);
	if (rc < 0) return rc;

	if (hall->gpiod) {
		hall->irq = gpiod_to_irq(hall->gpiod);
		if (hall->irq < 0) return dev_err_probe(dev, hall->irq, "Failed to map Hall IRQ\n");
		rc = devm_request_threaded_irq(dev, hall->irq, NULL, lenovo_hall_irq,
					       IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					       "lenovo-hall", hall);
		if (rc < 0) return dev_err_probe(dev, rc, "Failed to request Hall IRQ\n");
		if (hall->wakeup) device_init_wakeup(dev, true);
		lenovo_hall_report(hall);
	}
	return 0;
}

static int lenovo_hall_suspend(struct device *dev)
{
	struct lenovo_hall_data *hall = dev_get_drvdata(dev);
	if (hall->gpiod && device_may_wakeup(dev)) enable_irq_wake(hall->irq);
	return 0;
}

static int lenovo_hall_resume(struct device *dev)
{
	struct lenovo_hall_data *hall = dev_get_drvdata(dev);
	if (hall->gpiod && device_may_wakeup(dev)) disable_irq_wake(hall->irq);
	lenovo_hall_report(hall);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(lenovo_hall_pm_ops, lenovo_hall_suspend, lenovo_hall_resume);

static const struct of_device_id lenovo_hall_of_match[] = {
	{ .compatible = "lenovo,hall-switch" }, { .compatible = "hall-switch" }, { }
};
MODULE_DEVICE_TABLE(of, lenovo_hall_of_match);

static struct platform_driver lenovo_hall_driver = {
	.probe = lenovo_hall_probe,
	.driver = {
		.name = "lenovo-hall-switch",
		.of_match_table = lenovo_hall_of_match,
		.dev_groups = lenovo_hall_groups,
		.pm = pm_sleep_ptr(&lenovo_hall_pm_ops),
	},
};
module_platform_driver(lenovo_hall_driver);
MODULE_DESCRIPTION("Lenovo Magnetic Folio Cover Hall Switch Driver");
MODULE_LICENSE("GPL");
