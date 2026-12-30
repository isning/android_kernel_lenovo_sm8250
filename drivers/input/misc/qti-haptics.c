// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SPMI QTI Haptics (PM8150B / PM660) input ff-memless driver
 * Based on Qualcomm msm-4.19 drivers/input/misc/qti-haptics.c
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#define HAP_VMAX_MV_DEFAULT		1800
#define HAP_VMAX_MV_MIN_LRA		116
#define HAP_VMAX_MV_MIN_ERM		1392
#define HAP_VMAX_MV_MAX			3596
#define HAP_VMAX_MV_LSB			116

#define HAP_PLAY_RATE_US_DEFAULT	5715
#define HAP_PLAY_RATE_US_MAX		20475
#define HAP_PLAY_RATE_US_LSB		5

#define HAP_SC_DET_MAX_COUNT		5
#define HAP_SC_DET_TIME_US		1000000

#define REG_HAP_STATUS1			0x0A
#define HAP_SC_DET_BIT			BIT(3)

#define REG_HAP_EN_CTL1			0x46
#define HAP_EN_BIT			BIT(7)

#define REG_HAP_EN_CTL2			0x48
#define HAP_BRAKE_EN_BIT		BIT(0)

#define REG_HAP_EN_CTL3			0x4A
#define HAP_HBRIDGE_EN_BIT		BIT(7)
#define HAP_PWM_SIGNAL_EN_BIT		BIT(6)
#define HAP_ILIM_EN_BIT			BIT(5)
#define HAP_ILIM_CC_EN_BIT		BIT(4)
#define HAP_AUTO_RES_RBIAS_EN_BIT	BIT(3)
#define HAP_DAC_EN_BIT			BIT(2)
#define HAP_PWM_CTL_EN_BIT		BIT(0)

#define REG_HAP_AUTO_RES_CTRL		0x4B
#define HAP_AUTO_RES_EN_BIT		BIT(7)
#define HAP_SEL_AUTO_RES_PERIOD		BIT(6)
#define HAP_AUTO_RES_ERR_RECOVERY_BIT	BIT(3)

#define REG_HAP_CFG1			0x4C
#define ACT_LRA				0
#define ACT_ERM				1

#define REG_HAP_CFG2			0x4D
#define RES_SIG_SINE			0
#define RES_SIG_SQUARE			1

#define REG_HAP_SEL			0x4E
#define HAP_WF_SOURCE_MASK		GENMASK(5, 4)
#define HAP_WF_TRIGGER_BIT		BIT(0)
#define HAP_WF_SOURCE_VMAX		0x00

#define REG_HAP_AUTO_RES_CFG		0x4F
#define HAP_AUTO_RES_MODE_BIT		BIT(7)
#define HAP_AUTO_RES_MODE_SHIFT		7
#define HAP_CAL_EOP_EN_BIT		BIT(3)
#define HAP_CAL_PERIOD_MASK		GENMASK(2, 0)
#define HAP_CAL_OPT3_EVERY_8_PERIOD	2

#define REG_HAP_VMAX_CFG		0x51
#define HAP_VMAX_MV_MASK		GENMASK(5, 1)
#define HAP_VMAX_MV_SHIFT		1

#define REG_HAP_ILIM_CFG		0x52
#define HAP_ILIM_SEL_1000MA		BIT(1)

#define REG_HAP_RATE_CFG1		0x54
#define REG_HAP_RATE_CFG2		0x55

#define REG_HAP_SC_CLR			0x59
#define HAP_SC_CLR_BIT			BIT(0)

#define REG_HAP_ZX_CFG			0x5A
#define HAP_ZX_DET_DEB_MASK		GENMASK(2, 0)
#define ZX_DET_DEB_80US			3

#define REG_HAP_PLAY			0x70
#define HAP_PLAY_BIT			BIT(7)

struct qti_hap_chip {
	struct device		*dev;
	struct regmap		*regmap;
	struct input_dev	*input_dev;
	struct regulator	*vdd_supply;
	struct work_struct	work;
	struct mutex		lock;
	atomic_t		target_mag;
	ktime_t			last_sc_time;
	int			sc_det_count;
	u16			reg_base;
	u16			vmax_mv;
	u16			play_rate_us;
	u8			act_type;
	u8			lra_shape;
	u8			lra_auto_res_mode;
	bool			vdd_enabled;
	bool			active;
	bool			perm_disable;
};

static int qti_hap_write(struct qti_hap_chip *chip, u8 off, u8 val)
{
	return regmap_write(chip->regmap, chip->reg_base + off, val);
}

static int qti_hap_update_bits(struct qti_hap_chip *chip, u8 off, u8 mask, u8 val)
{
	return regmap_update_bits(chip->regmap, chip->reg_base + off, mask, val);
}

static int qti_hap_set_play_rate(struct qti_hap_chip *chip, u16 rate_us)
{
	u8 val[2];
	u16 code = rate_us / HAP_PLAY_RATE_US_LSB;

	val[0] = code & 0xff;
	val[1] = (code >> 8) & 0x0f;
	return regmap_bulk_write(chip->regmap, chip->reg_base + REG_HAP_RATE_CFG1, val, 2);
}

static int qti_hap_set_vmax(struct qti_hap_chip *chip, u16 mv)
{
	u8 val;

	if (mv > chip->vmax_mv)
		mv = chip->vmax_mv;
	if (mv < HAP_VMAX_MV_LSB)
		mv = HAP_VMAX_MV_LSB;

	val = ((mv / HAP_VMAX_MV_LSB) << HAP_VMAX_MV_SHIFT) & HAP_VMAX_MV_MASK;
	return qti_hap_update_bits(chip, REG_HAP_VMAX_CFG, HAP_VMAX_MV_MASK, val);
}

static int qti_hap_stop_locked(struct qti_hap_chip *chip)
{
	int rc;

	rc = qti_hap_write(chip, REG_HAP_PLAY, 0);
	qti_hap_write(chip, REG_HAP_EN_CTL1, 0);
	chip->active = false;

	if (chip->vdd_supply && chip->vdd_enabled) {
		if (!regulator_disable(chip->vdd_supply))
			chip->vdd_enabled = false;
	}
	return rc;
}

static void qti_hap_work_fn(struct work_struct *work)
{
	struct qti_hap_chip *chip = container_of(work, struct qti_hap_chip, work);
	unsigned int mag = (unsigned int)atomic_read(&chip->target_mag);
	u16 min_mv, span_mv, target_mv;
	int rc;

	mutex_lock(&chip->lock);

	if (mag == 0 || chip->perm_disable) {
		if (chip->active || chip->vdd_enabled)
			qti_hap_stop_locked(chip);
		mutex_unlock(&chip->lock);
		return;
	}

	min_mv = (chip->act_type == ACT_ERM) ?
		 min_t(u16, HAP_VMAX_MV_MIN_ERM, chip->vmax_mv) :
		 HAP_VMAX_MV_MIN_LRA;
	span_mv = (chip->vmax_mv > min_mv) ? (chip->vmax_mv - min_mv) : 0;
	target_mv = min_mv + (u16)((span_mv * (u32)mag) / 0xffffU);

	if (chip->vdd_supply && !chip->vdd_enabled) {
		rc = regulator_enable(chip->vdd_supply);
		if (rc < 0) {
			dev_err(chip->dev, "Failed to enable vdd supply: %d\n", rc);
			mutex_unlock(&chip->lock);
			return;
		}
		chip->vdd_enabled = true;
	}

	qti_hap_set_vmax(chip, target_mv);
	qti_hap_update_bits(chip, REG_HAP_SEL,
			    HAP_WF_SOURCE_MASK | HAP_WF_TRIGGER_BIT,
			    HAP_WF_SOURCE_VMAX);
	if (chip->act_type == ACT_LRA)
		qti_hap_update_bits(chip, REG_HAP_AUTO_RES_CTRL,
				    HAP_AUTO_RES_EN_BIT, HAP_AUTO_RES_EN_BIT);

	rc = qti_hap_write(chip, REG_HAP_EN_CTL1, HAP_EN_BIT);
	if (!rc)
		rc = qti_hap_write(chip, REG_HAP_PLAY, HAP_PLAY_BIT);
	if (!rc)
		chip->active = true;

	mutex_unlock(&chip->lock);
}

static int qti_hap_play_effect(struct input_dev *dev, void *data,
			       struct ff_effect *effect)
{
	struct qti_hap_chip *chip = input_get_drvdata(dev);
	unsigned int mag;

	if (chip->perm_disable)
		return 0;

	mag = max(effect->u.rumble.strong_magnitude,
		  effect->u.rumble.weak_magnitude);
	atomic_set(&chip->target_mag, (int)mag);
	schedule_work(&chip->work);
	return 0;
}

static void qti_hap_close(struct input_dev *dev)
{
	struct qti_hap_chip *chip = input_get_drvdata(dev);

	atomic_set(&chip->target_mag, 0);
	cancel_work_sync(&chip->work);
	mutex_lock(&chip->lock);
	qti_hap_stop_locked(chip);
	mutex_unlock(&chip->lock);
}

static irqreturn_t qti_hap_sc_irq(int irq, void *data)
{
	struct qti_hap_chip *chip = data;
	unsigned int val = 0;
	ktime_t now;

	mutex_lock(&chip->lock);
	if (regmap_read(chip->regmap, chip->reg_base + REG_HAP_STATUS1, &val) ||
	    !(val & HAP_SC_DET_BIT)) {
		mutex_unlock(&chip->lock);
		return IRQ_HANDLED;
	}

	now = ktime_get();
	if (ktime_us_delta(now, chip->last_sc_time) > HAP_SC_DET_TIME_US)
		chip->sc_det_count = 0;
	else
		chip->sc_det_count++;
	chip->last_sc_time = now;

	qti_hap_write(chip, REG_HAP_SC_CLR, HAP_SC_CLR_BIT);
	if (chip->sc_det_count > HAP_SC_DET_MAX_COUNT) {
		dev_crit(chip->dev, "Short circuit persists, disabling haptics\n");
		chip->perm_disable = true;
		qti_hap_stop_locked(chip);
	}
	mutex_unlock(&chip->lock);
	return IRQ_HANDLED;
}

static int qti_hap_hw_init(struct qti_hap_chip *chip)
{
	int rc;
	u8 val;

	qti_hap_write(chip, REG_HAP_PLAY, 0);
	qti_hap_write(chip, REG_HAP_EN_CTL1, 0);

	rc = qti_hap_write(chip, REG_HAP_CFG1, chip->act_type);
	if (rc < 0)
		return rc;

	rc = qti_hap_write(chip, REG_HAP_ILIM_CFG, HAP_ILIM_SEL_1000MA);
	if (rc < 0)
		return rc;

	val = HAP_HBRIDGE_EN_BIT | HAP_PWM_SIGNAL_EN_BIT | HAP_ILIM_EN_BIT |
	      HAP_ILIM_CC_EN_BIT | HAP_AUTO_RES_RBIAS_EN_BIT |
	      HAP_DAC_EN_BIT | HAP_PWM_CTL_EN_BIT;
	rc = qti_hap_write(chip, REG_HAP_EN_CTL3, val);
	if (rc < 0)
		return rc;

	rc = qti_hap_update_bits(chip, REG_HAP_ZX_CFG,
				 HAP_ZX_DET_DEB_MASK, ZX_DET_DEB_80US);
	if (rc < 0)
		return rc;

	rc = qti_hap_set_play_rate(chip, chip->play_rate_us);
	if (rc < 0)
		return rc;

	rc = qti_hap_update_bits(chip, REG_HAP_SEL,
				 HAP_WF_SOURCE_MASK | HAP_WF_TRIGGER_BIT,
				 HAP_WF_SOURCE_VMAX);
	if (rc < 0)
		return rc;

	if (chip->act_type == ACT_ERM) {
		qti_hap_update_bits(chip, REG_HAP_AUTO_RES_CTRL,
				    HAP_AUTO_RES_EN_BIT, 0);
		qti_hap_update_bits(chip, REG_HAP_EN_CTL2,
				    HAP_BRAKE_EN_BIT, 0);
		return 0;
	}

	rc = qti_hap_write(chip, REG_HAP_CFG2, chip->lra_shape);
	if (rc < 0)
		return rc;

	val = (chip->lra_auto_res_mode << HAP_AUTO_RES_MODE_SHIFT) |
	      HAP_CAL_EOP_EN_BIT | HAP_CAL_OPT3_EVERY_8_PERIOD;
	rc = qti_hap_update_bits(chip, REG_HAP_AUTO_RES_CFG,
				 HAP_AUTO_RES_MODE_BIT | HAP_CAL_EOP_EN_BIT |
				 HAP_CAL_PERIOD_MASK, val);
	if (rc < 0)
		return rc;

	val = HAP_AUTO_RES_EN_BIT | HAP_SEL_AUTO_RES_PERIOD |
	      (2 << 4) | HAP_AUTO_RES_ERR_RECOVERY_BIT | 4;
	return qti_hap_write(chip, REG_HAP_AUTO_RES_CTRL, val);
}

static int qti_hap_parse_dt(struct qti_hap_chip *chip)
{
	struct device_node *np = chip->dev->of_node;
	const char *str;
	u32 tmp;
	int rc;

	rc = of_property_read_u32(np, "reg", &tmp);
	if (rc < 0)
		return rc;
	chip->reg_base = (u16)tmp;

	chip->act_type = ACT_LRA;
	if (!of_property_read_string(np, "qcom,actuator-type", &str)) {
		if (!strcmp(str, "erm"))
			chip->act_type = ACT_ERM;
		else if (!strcmp(str, "lra"))
			chip->act_type = ACT_LRA;
		else
			return -EINVAL;
	}

	chip->vmax_mv = HAP_VMAX_MV_DEFAULT;
	if (!of_property_read_u32(np, "qcom,vmax-mv", &tmp))
		chip->vmax_mv = (u16)min_t(u32, tmp, HAP_VMAX_MV_MAX);

	chip->play_rate_us = HAP_PLAY_RATE_US_DEFAULT;
	if (!of_property_read_u32(np, "qcom,play-rate-us", &tmp))
		chip->play_rate_us = (u16)min_t(u32, tmp, HAP_PLAY_RATE_US_MAX);

	chip->lra_shape = RES_SIG_SINE;
	if (!of_property_read_string(np, "qcom,lra-resonance-sig-shape", &str) &&
	    !strcmp(str, "square"))
		chip->lra_shape = RES_SIG_SQUARE;

	chip->lra_auto_res_mode = 0;
	if (!of_property_read_string(np, "qcom,lra-auto-resonance-mode", &str) &&
	    !strcmp(str, "qwd"))
		chip->lra_auto_res_mode = 1;

	if (of_find_property(np, "vdd-supply", NULL)) {
		chip->vdd_supply = devm_regulator_get(chip->dev, "vdd");
		if (IS_ERR(chip->vdd_supply))
			return dev_err_probe(chip->dev, PTR_ERR(chip->vdd_supply),
					     "Failed to get vdd supply\n");
	}
	return 0;
}

static int qti_hap_probe(struct platform_device *pdev)
{
	struct qti_hap_chip *chip;
	struct input_dev *input_dev;
	int sc_irq, rc;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	chip->regmap = dev_get_regmap(chip->dev->parent, NULL);
	if (!chip->regmap)
		return -ENODEV;

	mutex_init(&chip->lock);
	INIT_WORK(&chip->work, qti_hap_work_fn);

	rc = qti_hap_parse_dt(chip);
	if (rc < 0)
		return rc;

	rc = qti_hap_hw_init(chip);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Failed to init QTI haptics\n");

	sc_irq = platform_get_irq_byname_optional(pdev, "hap-sc-irq");
	if (sc_irq > 0) {
		rc = devm_request_threaded_irq(chip->dev, sc_irq, NULL,
					       qti_hap_sc_irq, IRQF_ONESHOT,
					       "hap_sc_irq", chip);
		if (rc < 0)
			return dev_err_probe(chip->dev, rc, "Failed to request sc_irq\n");
	}

	input_dev = devm_input_allocate_device(chip->dev);
	if (!input_dev)
		return -ENOMEM;

	input_dev->name = "qti-haptics";
	input_dev->id.bustype = BUS_HOST;
	input_dev->id.version = 1;
	input_dev->close = qti_hap_close;
	input_set_drvdata(input_dev, chip);
	input_set_capability(input_dev, EV_FF, FF_RUMBLE);

	rc = input_ff_create_memless(input_dev, NULL, qti_hap_play_effect);
	if (rc < 0)
		return rc;

	rc = input_register_device(input_dev);
	if (rc < 0)
		return rc;

	chip->input_dev = input_dev;
	platform_set_drvdata(pdev, chip);
	dev_info(chip->dev, "QTI SPMI haptics ready (%s, vmax=%u mV)\n",
		 chip->act_type == ACT_ERM ? "ERM" : "LRA", chip->vmax_mv);
	return 0;
}

static void qti_hap_remove(struct platform_device *pdev)
{
	struct qti_hap_chip *chip = platform_get_drvdata(pdev);

	atomic_set(&chip->target_mag, 0);
	cancel_work_sync(&chip->work);
	mutex_lock(&chip->lock);
	qti_hap_stop_locked(chip);
	mutex_unlock(&chip->lock);
}

static void qti_hap_shutdown(struct platform_device *pdev)
{
	qti_hap_remove(pdev);
}

static const struct of_device_id qti_hap_match_table[] = {
	{ .compatible = "qcom,pm8150b-haptics" },
	{ .compatible = "qcom,pm660-haptics" },
	{ .compatible = "qcom,haptics" },
	{},
};
MODULE_DEVICE_TABLE(of, qti_hap_match_table);

static struct platform_driver qti_hap_driver = {
	.driver = {
		.name = "qti-haptics",
		.of_match_table = qti_hap_match_table,
	},
	.probe = qti_hap_probe,
	.remove = qti_hap_remove,
	.shutdown = qti_hap_shutdown,
};
module_platform_driver(qti_hap_driver);

MODULE_DESCRIPTION("Qualcomm SPMI QTI Haptics ff-memless driver");
MODULE_LICENSE("GPL");
