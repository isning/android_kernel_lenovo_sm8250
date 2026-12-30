// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>

#define HL6111R_LATCHED_STATUS_REG	0x00
#define HL6111R_OUT_EN_L_BIT		BIT(0)
#define HL6111R_DIE_TEMP_REG		0x03
#define HL6111R_ID_REG			0x0A
#define HL6111R_VOUT_TARGET_REG		0x0E
#define HL6111R_IOUT_LIM_SEL_REG	0x28
#define HL6111R_IOUT_LIM_SEL_MASK	GENMASK(7, 3)
#define HL6111R_IOUT_LIM_SHIFT		3
#define HL6111R_VOUT_RANGE_SEL_REG	0x30
#define HL6111R_VOUT_RANGE_SEL_MASK	GENMASK(7, 6)
#define HL6111R_VOUT_RANGE_SEL_SHIFT	6
#define HL6111R_IOUT_NOW_REG		0x82
#define HL6111R_VOUT_NOW_REG		0x83
#define HL6111R_VOUT_AVG_REG		0x8E
#define HL6111R_IOUT_AVG_REG		0x8F
#define HL6111R_IOUT_NOW_STEP_UA	9180
#define HL6111R_IOUT_AVG_STEP_UA	9171
#define HL6111R_VOUT_STEP_UV		93750
#define HL6111R_DIE_TEMP_DECIC(raw)	((22009000 - ((int)(raw) * 100000)) / 6316)

struct hl6111r_chip {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	unsigned int chip_id;
};

struct hl6111r_vout_range { int min_mv; int max_mv; int step_mv; };
static const struct hl6111r_vout_range hl6111r_vout_ranges[] = {
	{ 3500, 9850, 50 }, { 4200, 11820, 60 }, { 4900, 13790, 70 }, { 5600, 15760, 80 },
};

static const struct regmap_config hl6111r_regmap_config = { .reg_bits = 8, .val_bits = 8, .max_register = 0xFF };

static int hl6111r_get_vout_target_uv(struct hl6111r_chip *chip, int *uv)
{
	const struct hl6111r_vout_range *r;
	unsigned int range_raw, target_raw;
	int rc = regmap_read(chip->regmap, HL6111R_VOUT_RANGE_SEL_REG, &range_raw);
	if (rc < 0) return rc;
	rc = regmap_read(chip->regmap, HL6111R_VOUT_TARGET_REG, &target_raw);
	if (rc < 0) return rc;
	r = &hl6111r_vout_ranges[(range_raw & HL6111R_VOUT_RANGE_SEL_MASK) >> HL6111R_VOUT_RANGE_SEL_SHIFT];
	*uv = (r->min_mv + ((int)(target_raw & 0x7f) * r->step_mv)) * 1000;
	return 0;
}

static int hl6111r_set_vout_target_uv(struct hl6111r_chip *chip, int uv)
{
	int mv = clamp(uv / 1000, 3500, 9850);
	int rc = regmap_update_bits(chip->regmap, HL6111R_VOUT_RANGE_SEL_REG, HL6111R_VOUT_RANGE_SEL_MASK, 0);
	if (rc < 0) return rc;
	return regmap_write(chip->regmap, HL6111R_VOUT_TARGET_REG, (mv - 3500) / 50);
}

static int hl6111r_get_ilim_ua(struct hl6111r_chip *chip, int *ua)
{
	unsigned int raw;
	int rc = regmap_read(chip->regmap, HL6111R_IOUT_LIM_SEL_REG, &raw);
	if (rc < 0) return rc;
	raw = (raw & HL6111R_IOUT_LIM_SEL_MASK) >> HL6111R_IOUT_LIM_SHIFT;
	*ua = ((raw < 16) ? (100 + raw * 50) : (900 + (raw - 16) * 100)) * 1000;
	return 0;
}

static int hl6111r_set_ilim_ua(struct hl6111r_chip *chip, int ua)
{
	int ma = clamp(ua / 1000, 100, 2400);
	unsigned int raw = (ma < 900) ? ((ma - 100) / 50) : (16 + (ma - 900) / 100);
	return regmap_update_bits(chip->regmap, HL6111R_IOUT_LIM_SEL_REG, HL6111R_IOUT_LIM_SEL_MASK, raw << HL6111R_IOUT_LIM_SHIFT);
}

static enum power_supply_property hl6111r_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_MAX, POWER_SUPPLY_PROP_CURRENT_NOW, POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_CURRENT_MAX, POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_MANUFACTURER, POWER_SUPPLY_PROP_MODEL_NAME,
};

static int hl6111r_offline_zero(int rc, int *out)
{
	if (rc == -ENXIO || rc == -EREMOTEIO || rc == -ETIMEDOUT || rc == -EAGAIN) {
		*out = 0;
		return 0;
	}
	return rc;
}

static int hl6111r_get_property(struct power_supply *psy, enum power_supply_property psp, union power_supply_propval *val)
{
	struct hl6111r_chip *chip = power_supply_get_drvdata(psy);
	unsigned int raw;
	int rc;
	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		rc = regmap_read(chip->regmap, HL6111R_LATCHED_STATUS_REG, &raw);
		val->intval = (rc < 0) ? 0 : !!(raw & HL6111R_OUT_EN_L_BIT);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		rc = regmap_read(chip->regmap, HL6111R_VOUT_NOW_REG, &raw);
		if (rc < 0) return hl6111r_offline_zero(rc, &val->intval);
		val->intval = raw * HL6111R_VOUT_STEP_UV; return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_AVG:
		rc = regmap_read(chip->regmap, HL6111R_VOUT_AVG_REG, &raw);
		if (rc < 0) return hl6111r_offline_zero(rc, &val->intval);
		val->intval = raw * HL6111R_VOUT_STEP_UV; return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		rc = hl6111r_get_vout_target_uv(chip, &val->intval);
		return (rc < 0) ? hl6111r_offline_zero(rc, &val->intval) : 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		rc = regmap_read(chip->regmap, HL6111R_IOUT_NOW_REG, &raw);
		if (rc < 0) return hl6111r_offline_zero(rc, &val->intval);
		val->intval = raw * HL6111R_IOUT_NOW_STEP_UA; return 0;
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		rc = regmap_read(chip->regmap, HL6111R_IOUT_AVG_REG, &raw);
		if (rc < 0) return hl6111r_offline_zero(rc, &val->intval);
		val->intval = raw * HL6111R_IOUT_AVG_STEP_UA; return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		rc = hl6111r_get_ilim_ua(chip, &val->intval);
		return (rc < 0) ? hl6111r_offline_zero(rc, &val->intval) : 0;
	case POWER_SUPPLY_PROP_TEMP:
		rc = regmap_read(chip->regmap, HL6111R_DIE_TEMP_REG, &raw);
		if (rc < 0) return hl6111r_offline_zero(rc, &val->intval);
		val->intval = HL6111R_DIE_TEMP_DECIC(raw); return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Halo Microelectronics"; return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "HL6111R"; return 0;
	default:
		return -EINVAL;
	}
}

static int hl6111r_set_property(struct power_supply *psy, enum power_supply_property psp, const union power_supply_propval *val)
{
	struct hl6111r_chip *chip = power_supply_get_drvdata(psy);
	if (psp == POWER_SUPPLY_PROP_VOLTAGE_MAX) return hl6111r_set_vout_target_uv(chip, val->intval);
	if (psp == POWER_SUPPLY_PROP_CURRENT_MAX) return hl6111r_set_ilim_ua(chip, val->intval);
	return -EINVAL;
}

static int hl6111r_prop_is_writeable(struct power_supply *psy, enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_VOLTAGE_MAX || psp == POWER_SUPPLY_PROP_CURRENT_MAX;
}

static const struct power_supply_desc hl6111r_psy_desc = {
	.name = "hl6111r-wireless", .type = POWER_SUPPLY_TYPE_WIRELESS,
	.properties = hl6111r_props, .num_properties = ARRAY_SIZE(hl6111r_props),
	.get_property = hl6111r_get_property, .set_property = hl6111r_set_property,
	.property_is_writeable = hl6111r_prop_is_writeable,
};

static int hl6111r_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct hl6111r_chip *chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip) return -ENOMEM;
	chip->dev = &client->dev;
	i2c_set_clientdata(client, chip);
	chip->regmap = devm_regmap_init_i2c(client, &hl6111r_regmap_config);
	if (IS_ERR(chip->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(chip->regmap), "Failed to init regmap\n");
	regmap_read(chip->regmap, HL6111R_ID_REG, &chip->chip_id);
	psy_cfg.drv_data = chip;
	psy_cfg.fwnode = dev_fwnode(&client->dev);
	chip->psy = devm_power_supply_register(&client->dev, &hl6111r_psy_desc, &psy_cfg);
	if (IS_ERR(chip->psy))
		return dev_err_probe(&client->dev, PTR_ERR(chip->psy), "Failed to register HL6111R\n");
	return 0;
}

static const struct of_device_id hl6111r_of_match[] = { { .compatible = "halo,hl6111r" }, { } };
MODULE_DEVICE_TABLE(of, hl6111r_of_match);

static struct i2c_driver hl6111r_i2c_driver = {
	.driver = { .name = "hl6111r", .of_match_table = hl6111r_of_match },
	.probe = hl6111r_probe,
};
module_i2c_driver(hl6111r_i2c_driver);
MODULE_DESCRIPTION("Halo HL6111R wireless / Pogo-dock power driver");
MODULE_LICENSE("GPL");
