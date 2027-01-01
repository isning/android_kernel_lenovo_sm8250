// SPDX-License-Identifier: GPL-2.0-only
/*
 * Warm-reboot DRAM-backed Reboot Escrow character device (/dev/reboot_escrow)
 * for Android IRebootEscrow HAL (64 KiB Hadamard-encoded key buffer).
 */

#include <linux/fs.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>

struct reboot_escrow_ram {
	void *virt;
	size_t size;
	struct mutex lock;
	struct miscdevice misc;
};

static struct reboot_escrow_ram *g_escrow;

static ssize_t reboot_escrow_read(struct file *filp, char __user *buf,
				  size_t count, loff_t *ppos)
{
	struct reboot_escrow_ram *priv = g_escrow;
	ssize_t ret;

	if (!priv)
		return -ENODEV;

	mutex_lock(&priv->lock);
	ret = simple_read_from_buffer(buf, count, ppos, priv->virt, priv->size);
	mutex_unlock(&priv->lock);
	return ret;
}

static ssize_t reboot_escrow_write(struct file *filp, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	struct reboot_escrow_ram *priv = g_escrow;
	ssize_t ret;

	if (!priv)
		return -ENODEV;

	mutex_lock(&priv->lock);
	ret = simple_write_to_buffer(priv->virt, priv->size, ppos, buf, count);
	/* Ensure DRAM lines are flushed out of CPU caches before warm reset. */
	if (ret > 0)
		mb();
	mutex_unlock(&priv->lock);
	return ret;
}

static const struct file_operations reboot_escrow_fops = {
	.owner = THIS_MODULE,
	.read = reboot_escrow_read,
	.write = reboot_escrow_write,
	.llseek = default_llseek,
};

static int reboot_escrow_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reboot_escrow_ram *priv;
	struct device_node *mem_np;
	struct resource res;
	int rc;

	mem_np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!mem_np)
		return dev_err_probe(dev, -ENODEV, "missing memory-region phandle\n");

	rc = of_address_to_resource(mem_np, 0, &res);
	of_node_put(mem_np);
	if (rc)
		return dev_err_probe(dev, rc, "failed to resolve memory-region\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->size = resource_size(&res);
	priv->virt = devm_memremap(dev, res.start, priv->size, MEMREMAP_WC);
	if (IS_ERR(priv->virt))
		return dev_err_probe(dev, PTR_ERR(priv->virt), "memremap failed\n");

	mutex_init(&priv->lock);
	priv->misc.minor = MISC_DYNAMIC_MINOR;
	priv->misc.name = "reboot_escrow";
	priv->misc.fops = &reboot_escrow_fops;
	priv->misc.parent = dev;

	g_escrow = priv;
	rc = misc_register(&priv->misc);
	if (rc) {
		g_escrow = NULL;
		return dev_err_probe(dev, rc, "misc_register failed\n");
	}

	platform_set_drvdata(pdev, priv);
	dev_info(dev, "registered /dev/reboot_escrow (%zu bytes at %pa)\n",
		 priv->size, &res.start);
	return 0;
}

static void reboot_escrow_remove(struct platform_device *pdev)
{
	struct reboot_escrow_ram *priv = platform_get_drvdata(pdev);

	misc_deregister(&priv->misc);
	g_escrow = NULL;
}

static const struct of_device_id reboot_escrow_of_match[] = {
	{ .compatible = "linux,reboot-escrow-ram" },
	{ }
};
MODULE_DEVICE_TABLE(of, reboot_escrow_of_match);

static struct platform_driver reboot_escrow_driver = {
	.probe = reboot_escrow_probe,
	.remove = reboot_escrow_remove,
	.driver = {
		.name = "reboot-escrow-ram",
		.of_match_table = reboot_escrow_of_match,
	},
};
module_platform_driver(reboot_escrow_driver);

MODULE_DESCRIPTION("Warm-reboot DRAM Reboot Escrow driver");
MODULE_LICENSE("GPL");
