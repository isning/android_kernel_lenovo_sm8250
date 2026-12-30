// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lenovo TB-J716F Elan 04F3:3164 clickpad input filter
 */

#include <linux/input.h>
#include <linux/module.h>

static bool j716f_clickpad_match(struct input_handler *handler,
				 struct input_dev *dev)
{
	if (test_bit(INPUT_PROP_BUTTONPAD, dev->propbit) &&
	    test_bit(BTN_RIGHT, dev->keybit)) {
		__clear_bit(BTN_RIGHT, dev->keybit);
		dev_info(&dev->dev,
			 "j716f-clickpad: cleared bogus BTN_RIGHT on 04F3:3164 buttonpad\n");
	}
	/* No persistent input_handle attachment required once keybit is fixed. */
	return false;
}

static int j716f_clickpad_connect(struct input_handler *handler,
				  struct input_dev *dev,
				  const struct input_device_id *id)
{
	return -ENODEV;
}

static void j716f_clickpad_disconnect(struct input_handle *handle)
{
}

static const struct input_device_id j716f_clickpad_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_BUS |
			 INPUT_DEVICE_ID_MATCH_VENDOR |
			 INPUT_DEVICE_ID_MATCH_PRODUCT,
		.bustype = BUS_I2C,
		.vendor = 0x04f3,
		.product = 0x3164,
	},
	{ }
};
MODULE_DEVICE_TABLE(input, j716f_clickpad_ids);

static struct input_handler j716f_clickpad_handler = {
	.name		= "hid_lenovo_j716f",
	.match		= j716f_clickpad_match,
	.connect	= j716f_clickpad_connect,
	.disconnect	= j716f_clickpad_disconnect,
	.id_table	= j716f_clickpad_ids,
};

static int __init hid_lenovo_j716f_init(void)
{
	return input_register_handler(&j716f_clickpad_handler);
}

static void __exit hid_lenovo_j716f_exit(void)
{
	input_unregister_handler(&j716f_clickpad_handler);
}

module_init(hid_lenovo_j716f_init);
module_exit(hid_lenovo_j716f_exit);

MODULE_DESCRIPTION("Lenovo TB-J716F Elan 04F3:3164 Clickpad BTN_RIGHT Filter");
MODULE_LICENSE("GPL");
