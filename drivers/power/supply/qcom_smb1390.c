// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define SMB1390_REVISION1_REG			0x1000
#define SMB1390_CORE_STATUS1_REG		0x1006
#define TEMP_ALARM_BIT				BIT(6)
#define VPH_OV_SOFT_BIT				BIT(7)
#define SMB1390_CORE_STATUS2_REG		0x1007
#define SWITCHER_HOLD_OFF_BIT			BIT(0)
#define VPH_OV_HARD_BIT				BIT(1)
#define TSD_BIT					BIT(2)
#define VIN_OV_BIT				BIT(6)
#define SMB1390_CORE_INT_RT_STS_REG		0x1010
#define SMB1390_CORE_CONTROL1_REG		0x1020
#define CMD_EN_SWITCHER_BIT			BIT(0)
#define SMB1390_CORE_FTRIM_ILIM_REG		0x1030
#define CFG_ILIM_MASK				GENMASK(4, 0)
#define SMB1390_ILIM_MIN_UA			1000000
#define SMB1390_ILIM_MAX_UA			3200000
#define SMB1390_ILIM_STEP_UA			100000
#define SMB1390_CORE_FTRIM_LVL_REG		0x1033
#define CFG_WIN_HI_MASK				GENMASK(3, 2)
#define WIN_OV_LVL_1000MV			0x08
#define SMB1390_SAFE_MAX_TEMP_DECIC		400
#define SMB1390_SAFE_MAX_VBAT_UV		4350000
#define SMB1390_MIN_ADAPTER_UV			8000000

struct smb1390_chip {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *cp_psy;
	struct mutex lock;
	struct delayed_work safety_work;
	u32 min_ilim_ua;
	u32 target_ilim_ua;
	bool user_enable;
	bool switcher_on;
	bool suspended;
};

static const struct regmap_config smb1390_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = 0x10ff,
};

static int smb1390_set_ilim_ua(struct smb1390_chip *chip, u32 ilim_ua)
{
	u32 clamped = clamp(ilim_ua, SMB1390_ILIM_MIN_UA, SMB1390_ILIM_MAX_UA);
	unsigned int raw = (clamped - SMB1390_ILIM_MIN_UA) / SMB1390_ILIM_STEP_UA;

	chip->target_ilim_ua = clamped;
	return regmap_update_bits(chip->regmap, SMB1390_CORE_FTRIM_ILIM_REG,
				  CFG_ILIM_MASK, raw);
}

static int smb1390_get_ilim_ua(struct smb1390_chip *chip, int *ilim_ua)
{
	unsigned int raw;
	int rc = regmap_read(chip->regmap, SMB1390_CORE_FTRIM_ILIM_REG, &raw);
	if (rc < 0)
		return rc;
	*ilim_ua = SMB1390_ILIM_MIN_UA + ((raw & CFG_ILIM_MASK) * SMB1390_ILIM_STEP_UA);
	return 0;
}

static bool smb1390_safety_ok(struct smb1390_chip *chip)
{
	struct power_supply *batt_psy, *usb_psy;
	union power_supply_propval pval;
	bool ok = false;
	int rc;

	if (chip->suspended)
		return false;

	batt_psy = power_supply_get_by_reference(dev_fwnode(chip->dev), "monitored-battery_psy");
	if (IS_ERR_OR_NULL(batt_psy))
		batt_psy = power_supply_get_by_name("bq27541-0");
	if (!batt_psy)
		return false;

	usb_psy = power_supply_get_by_reference(dev_fwnode(chip->dev), "power-supplies");
	if (IS_ERR_OR_NULL(usb_psy))
		usb_psy = power_supply_get_by_name("pm8150b-charger");

	rc = power_supply_get_property(batt_psy, POWER_SUPPLY_PROP_TEMP, &pval);
	if (rc < 0 || pval.intval >= SMB1390_SAFE_MAX_TEMP_DECIC || pval.intval < 50)
		goto out_put;

	rc = power_supply_get_property(batt_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &pval);
	if (rc < 0 || pval.intval >= SMB1390_SAFE_MAX_VBAT_UV)
		goto out_put;

	if (usb_psy && !IS_ERR(usb_psy)) {
		rc = power_supply_get_property(usb_psy, POWER_SUPPLY_PROP_STATUS, &pval);
		if (rc == 0 && pval.intval == POWER_SUPPLY_STATUS_NOT_CHARGING)
			goto out_put;
		rc = power_supply_get_property(usb_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &pval);
		if (rc == 0 && pval.intval > 0 && pval.intval < SMB1390_MIN_ADAPTER_UV)
			goto out_put;
	}
	ok = true;
out_put:
	if (usb_psy && !IS_ERR(usb_psy))
		power_supply_put(usb_psy);
	power_supply_put(batt_psy);
	return ok;
}

static int smb1390_enable_switcher(struct smb1390_chip *chip, bool enable)
{
	int rc;
	if (enable && !smb1390_safety_ok(chip))
		enable = false;
	rc = regmap_update_bits(chip->regmap, SMB1390_CORE_CONTROL1_REG,
				CMD_EN_SWITCHER_BIT, enable ? CMD_EN_SWITCHER_BIT : 0);
	if (rc < 0)
		return rc;
	chip->switcher_on = enable;
	if (enable)
		schedule_delayed_work(&chip->safety_work, msecs_to_jiffies(5000));
	return 0;
}

static void smb1390_safety_work_fn(struct work_struct *work)
{
	struct smb1390_chip *chip = container_of(work, struct smb1390_chip, safety_work.work);
	mutex_lock(&chip->lock);
	if (chip->switcher_on) {
		if (!chip->user_enable || !smb1390_safety_ok(chip)) {
			smb1390_enable_switcher(chip, false);
			power_supply_changed(chip->cp_psy);
		} else {
			schedule_delayed_work(&chip->safety_work, msecs_to_jiffies(5000));
		}
	}
	mutex_unlock(&chip->lock);
}

static int smb1390_get_health(struct smb1390_chip *chip, int *health)
{
	unsigned int s1, s2;
	int rc = regmap_read(chip->regmap, SMB1390_CORE_STATUS1_REG, &s1);
	if (rc < 0) return rc;
	rc = regmap_read(chip->regmap, SMB1390_CORE_STATUS2_REG, &s2);
	if (rc < 0) return rc;
	if (s2 & (VIN_OV_BIT | VPH_OV_HARD_BIT) || (s1 & VPH_OV_SOFT_BIT))
		*health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if ((s2 & TSD_BIT) || (s1 & TEMP_ALARM_BIT))
		*health = POWER_SUPPLY_HEALTH_OVERHEAT;
	else
		*health = POWER_SUPPLY_HEALTH_GOOD;
	return 0;
}

static enum power_supply_property smb1390_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CURRENT_MAX, POWER_SUPPLY_PROP_MANUFACTURER, POWER_SUPPLY_PROP_MODEL_NAME,
};

static int smb1390_get_property(struct power_supply *psy, enum power_supply_property psp, union power_supply_propval *val)
{
	struct smb1390_chip *chip = power_supply_get_drvdata(psy);
	unsigned int s2;
	int rc;
	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		rc = regmap_read(chip->regmap, SMB1390_CORE_STATUS2_REG, &s2);
		if (rc < 0) return rc;
		val->intval = chip->switcher_on && !(s2 & SWITCHER_HOLD_OFF_BIT);
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = chip->switcher_on ? POWER_SUPPLY_STATUS_CHARGING : POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		return smb1390_get_health(chip, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return smb1390_get_ilim_ua(chip, &val->intval);
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Qualcomm"; return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "SMB1390"; return 0;
	default:
		return -EINVAL;
	}
}

static int smb1390_set_property(struct power_supply *psy, enum power_supply_property psp, const union power_supply_propval *val)
{
	struct smb1390_chip *chip = power_supply_get_drvdata(psy);
	int rc;
	mutex_lock(&chip->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		chip->user_enable = !!val->intval;
		rc = smb1390_enable_switcher(chip, chip->user_enable);
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		rc = smb1390_set_ilim_ua(chip, max_t(int, val->intval, chip->min_ilim_ua));
		break;
	default:
		rc = -EINVAL; break;
	}
	mutex_unlock(&chip->lock);
	return rc;
}

static int smb1390_prop_is_writeable(struct power_supply *psy, enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_ONLINE || psp == POWER_SUPPLY_PROP_CURRENT_MAX;
}

static const struct power_supply_desc smb1390_psy_desc = {
	.name = "smb1390-charger", .type = POWER_SUPPLY_TYPE_MAINS,
	.properties = smb1390_props, .num_properties = ARRAY_SIZE(smb1390_props),
	.get_property = smb1390_get_property, .set_property = smb1390_set_property,
	.property_is_writeable = smb1390_prop_is_writeable,
};

static irqreturn_t smb1390_irq_handler(int irq, void *data)
{
	struct smb1390_chip *chip = data;
	unsigned int rt_sts = 0;
	regmap_read(chip->regmap, SMB1390_CORE_INT_RT_STS_REG, &rt_sts);
	if (rt_sts) schedule_delayed_work(&chip->safety_work, 0);
	if (chip->cp_psy) power_supply_changed(chip->cp_psy);
	return IRQ_HANDLED;
}

static int smb1390_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct smb1390_chip *chip;
	unsigned int rev = 0;
	int rc;
	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip) return -ENOMEM;
	chip->dev = &client->dev;
	mutex_init(&chip->lock);
	INIT_DELAYED_WORK(&chip->safety_work, smb1390_safety_work_fn);
	i2c_set_clientdata(client, chip);
	chip->regmap = devm_regmap_init_i2c(client, &smb1390_regmap_config);
	if (IS_ERR(chip->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(chip->regmap), "Failed to init regmap\n");
	rc = regmap_read(chip->regmap, SMB1390_REVISION1_REG, &rev);
	if (rc < 0)
		return dev_err_probe(&client->dev, rc, "SMB1390 not responding\n");
	chip->min_ilim_ua = SMB1390_ILIM_MIN_UA;
	of_property_read_u32(client->dev.of_node, "qcom,min-ilim-ua", &chip->min_ilim_ua);
	regmap_update_bits(chip->regmap, SMB1390_CORE_CONTROL1_REG, CMD_EN_SWITCHER_BIT, 0);
	regmap_update_bits(chip->regmap, SMB1390_CORE_FTRIM_LVL_REG, CFG_WIN_HI_MASK, WIN_OV_LVL_1000MV);
	smb1390_set_ilim_ua(chip, 1600000);
	psy_cfg.drv_data = chip;
	psy_cfg.fwnode = dev_fwnode(&client->dev);
	chip->cp_psy = devm_power_supply_register(&client->dev, &smb1390_psy_desc, &psy_cfg);
	if (IS_ERR(chip->cp_psy))
		return dev_err_probe(&client->dev, PTR_ERR(chip->cp_psy), "Failed to register smb1390\n");
	if (client->irq > 0) {
		int irq_rc = devm_request_threaded_irq(&client->dev, client->irq, NULL, smb1390_irq_handler, IRQF_ONESHOT, "smb1390", chip);
		if (irq_rc)
			dev_warn(&client->dev, "smb1390 irq request failed: %d\n", irq_rc);
	}
	return 0;
}

static void smb1390_remove(struct i2c_client *client)
{
	struct smb1390_chip *chip = i2c_get_clientdata(client);
	cancel_delayed_work_sync(&chip->safety_work);
	regmap_update_bits(chip->regmap, SMB1390_CORE_CONTROL1_REG, CMD_EN_SWITCHER_BIT, 0);
}

static int smb1390_suspend(struct device *dev)
{
	struct smb1390_chip *chip = dev_get_drvdata(dev);
	mutex_lock(&chip->lock);
	chip->suspended = true;
	smb1390_enable_switcher(chip, false);
	mutex_unlock(&chip->lock);
	return 0;
}

static int smb1390_resume(struct device *dev)
{
	struct smb1390_chip *chip = dev_get_drvdata(dev);
	mutex_lock(&chip->lock);
	chip->suspended = false;
	if (chip->user_enable) smb1390_enable_switcher(chip, true);
	mutex_unlock(&chip->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(smb1390_pm_ops, smb1390_suspend, smb1390_resume);

static const struct of_device_id smb1390_of_match[] = {
	{ .compatible = "qcom,smb1390" }, { .compatible = "qcom,smb1390-charger-psy" }, { }
};
MODULE_DEVICE_TABLE(of, smb1390_of_match);

static struct i2c_driver smb1390_i2c_driver = {
	.driver = { .name = "qcom-smb1390", .of_match_table = smb1390_of_match, .pm = pm_sleep_ptr(&smb1390_pm_ops) },
	.probe = smb1390_probe, .remove = smb1390_remove,
};
module_i2c_driver(smb1390_i2c_driver);
MODULE_DESCRIPTION("Qualcomm SMB1390 parallel charge pump driver");
MODULE_LICENSE("GPL");
