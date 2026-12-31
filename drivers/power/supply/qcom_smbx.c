// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2019 The Linux Foundation. All rights reserved.
 * Copyright (c) 2023, Linaro Ltd.
 * Author: Casey Connolly <casey.connolly@linaro.org>
 *
 * This driver is for the switch-mode battery charger and boost
 * hardware found in pmi8998 and related PMICs.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/devm-helpers.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regulator/consumer.h>
#include <linux/regmap.h>
#include <linux/types.h>
#include <linux/workqueue.h>

/* clang-format off */
#define BATTERY_CHARGER_STATUS_1			0x06
#define BVR_INITIAL_RAMP_BIT				BIT(7)
#define CC_SOFT_TERMINATE_BIT				BIT(6)
#define STEP_CHARGING_STATUS_SHIFT			3
#define STEP_CHARGING_STATUS_MASK			GENMASK(5, 3)
#define BATTERY_CHARGER_STATUS_MASK			GENMASK(2, 0)

#define BATTERY_CHARGER_STATUS_2			0x07
#define INPUT_CURRENT_LIMITED_BIT			BIT(7)
#define CHARGER_ERROR_STATUS_SFT_EXPIRE_BIT		BIT(6)
#define CHARGER_ERROR_STATUS_BAT_OV_BIT			BIT(5)
#define CHARGER_ERROR_STATUS_BAT_TERM_MISSING_BIT	BIT(4)
#define BAT_TEMP_STATUS_MASK				GENMASK(3, 0)
#define BAT_TEMP_STATUS_SOFT_LIMIT_MASK			GENMASK(3, 2)
#define BAT_TEMP_STATUS_HOT_SOFT_LIMIT_BIT		BIT(3)
#define BAT_TEMP_STATUS_COLD_SOFT_LIMIT_BIT		BIT(2)
#define BAT_TEMP_STATUS_TOO_HOT_BIT			BIT(1)
#define BAT_TEMP_STATUS_TOO_COLD_BIT			BIT(0)

#define BATTERY_CHARGER_STATUS_4			0x0A
#define CHARGE_CURRENT_POST_JEITA_MASK			GENMASK(7, 0)

#define BATTERY_CHARGER_STATUS_7			0x0D
#define ENABLE_TRICKLE_BIT				BIT(7)
#define ENABLE_PRE_CHARGING_BIT				BIT(6)
#define ENABLE_FAST_CHARGING_BIT			BIT(5)
#define ENABLE_FULLON_MODE_BIT				BIT(4)
#define TOO_COLD_ADC_BIT				BIT(3)
#define TOO_HOT_ADC_BIT					BIT(2)
#define HOT_SL_ADC_BIT					BIT(1)
#define COLD_SL_ADC_BIT					BIT(0)

#define CHARGING_ENABLE_CMD				0x42
#define CHARGING_ENABLE_CMD_BIT				BIT(0)

#define CHGR_CFG2					0x51
#define CHG_EN_SRC_BIT					BIT(7)
#define CHG_EN_POLARITY_BIT				BIT(6)
#define PRETOFAST_TRANSITION_CFG_BIT			BIT(5)
#define BAT_OV_ECC_BIT					BIT(4)
#define I_TERM_BIT					BIT(3)
#define AUTO_RECHG_BIT					BIT(2)
#define EN_ANALOG_DROP_IN_VBATT_BIT			BIT(1)
#define CHARGER_INHIBIT_BIT				BIT(0)

#define PRE_CHARGE_CURRENT_CFG				0x60
#define PRE_CHARGE_CURRENT_SETTING_MASK			GENMASK(5, 0)

#define FAST_CHARGE_CURRENT_CFG				0x61
#define FAST_CHARGE_CURRENT_SETTING_MASK		GENMASK(7, 0)

#define FLOAT_VOLTAGE_CFG				0x70
#define FLOAT_VOLTAGE_SETTING_MASK			GENMASK(7, 0)

#define FG_UPDATE_CFG_2_SEL				0x7D
#define SOC_LT_OTG_THRESH_SEL_BIT			BIT(3)
#define SOC_LT_CHG_RECHARGE_THRESH_SEL_BIT		BIT(2)
#define VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT		BIT(1)
#define IBT_LT_CHG_TERM_THRESH_SEL_BIT			BIT(0)

#define JEITA_EN_CFG					0x90
#define JEITA_EN_HARDLIMIT_BIT				BIT(4)
#define JEITA_EN_HOT_SL_FCV_BIT				BIT(3)
#define JEITA_EN_COLD_SL_FCV_BIT			BIT(2)
#define JEITA_EN_HOT_SL_CCC_BIT				BIT(1)
#define JEITA_EN_COLD_SL_CCC_BIT			BIT(0)

#define INT_RT_STS					0x310
#define TYPE_C_CHANGE_RT_STS_BIT			BIT(7)
#define USBIN_ICL_CHANGE_RT_STS_BIT			BIT(6)
#define USBIN_SOURCE_CHANGE_RT_STS_BIT			BIT(5)
#define USBIN_PLUGIN_RT_STS_BIT				BIT(4)
#define USBIN_OV_RT_STS_BIT				BIT(3)
#define USBIN_UV_RT_STS_BIT				BIT(2)
#define USBIN_LT_3P6V_RT_STS_BIT			BIT(1)
#define USBIN_COLLAPSE_RT_STS_BIT			BIT(0)

#define OTG_CFG						0x153
#define OTG_RESERVED_MASK				GENMASK(7, 6)
#define DIS_OTG_ON_TLIM_BIT				BIT(5)
#define QUICKSTART_OTG_FASTROLESWAP_BIT			BIT(4)
#define INCREASE_DFP_TIME_BIT				BIT(3)
#define ENABLE_OTG_IN_DEBUG_MODE_BIT			BIT(2)
#define OTG_EN_SRC_CFG_BIT				BIT(1)
#define CONCURRENT_MODE_CFG_BIT				BIT(0)

#define OTG_ENG_OTG_CFG					0x1C0
#define ENG_BUCKBOOST_HALT1_8_MODE_BIT			BIT(0)

#define APSD_STATUS					0x307
#define APSD_STATUS_7_BIT				BIT(7)
#define HVDCP_CHECK_TIMEOUT_BIT				BIT(6)
#define SLOW_PLUGIN_TIMEOUT_BIT				BIT(5)
#define ENUMERATION_DONE_BIT				BIT(4)
#define VADP_CHANGE_DONE_AFTER_AUTH_BIT			BIT(3)
#define QC_AUTH_DONE_STATUS_BIT				BIT(2)
#define QC_CHARGER_BIT					BIT(1)
#define APSD_DTC_STATUS_DONE_BIT			BIT(0)

#define APSD_RESULT_STATUS				0x308
#define ICL_OVERRIDE_LATCH_BIT				BIT(7)
#define APSD_RESULT_STATUS_MASK				GENMASK(6, 0)
#define QC_3P0_BIT					BIT(6)
#define QC_2P0_BIT					BIT(5)
#define FLOAT_CHARGER_BIT				BIT(4)
#define DCP_CHARGER_BIT					BIT(3)
#define CDP_CHARGER_BIT					BIT(2)
#define OCP_CHARGER_BIT					BIT(1)
#define SDP_CHARGER_BIT					BIT(0)

#define TYPE_C_STATUS_1					0x30B
#define UFP_TYPEC_MASK					GENMASK(7, 5)
#define UFP_TYPEC_RDSTD_BIT				BIT(7)
#define UFP_TYPEC_RD1P5_BIT				BIT(6)
#define UFP_TYPEC_RD3P0_BIT				BIT(5)
#define UFP_TYPEC_FMB_255K_BIT				BIT(4)
#define UFP_TYPEC_FMB_301K_BIT				BIT(3)
#define UFP_TYPEC_FMB_523K_BIT				BIT(2)
#define UFP_TYPEC_FMB_619K_BIT				BIT(1)
#define UFP_TYPEC_OPEN_OPEN_BIT				BIT(0)

#define TYPE_C_STATUS_2					0x30C
#define DFP_RA_OPEN_BIT					BIT(7)
#define TIMER_STAGE_BIT					BIT(6)
#define EXIT_UFP_MODE_BIT				BIT(5)
#define EXIT_DFP_MODE_BIT				BIT(4)
#define DFP_TYPEC_MASK					GENMASK(3, 0)
#define DFP_RD_OPEN_BIT					BIT(3)
#define DFP_RD_RA_VCONN_BIT				BIT(2)
#define DFP_RD_RD_BIT					BIT(1)
#define DFP_RA_RA_BIT					BIT(0)

#define TYPE_C_STATUS_3					0x30D
#define ENABLE_BANDGAP_BIT				BIT(7)
#define U_USB_GND_NOVBUS_BIT				BIT(6)
#define U_USB_FLOAT_NOVBUS_BIT				BIT(5)
#define U_USB_GND_BIT					BIT(4)
#define U_USB_FMB1_BIT					BIT(3)
#define U_USB_FLOAT1_BIT				BIT(2)
#define U_USB_FMB2_BIT					BIT(1)
#define U_USB_FLOAT2_BIT				BIT(0)

#define TYPE_C_STATUS_4					0x30E
#define UFP_DFP_MODE_STATUS_BIT				BIT(7)
#define TYPEC_VBUS_STATUS_BIT				BIT(6)
#define TYPEC_VBUS_ERROR_STATUS_BIT			BIT(5)
#define TYPEC_DEBOUNCE_DONE_STATUS_BIT			BIT(4)
#define TYPEC_UFP_AUDIO_ADAPT_STATUS_BIT		BIT(3)
#define TYPEC_VCONN_OVERCURR_STATUS_BIT			BIT(2)
#define CC_ORIENTATION_BIT				BIT(1)
#define CC_ATTACHED_BIT					BIT(0)

#define TYPE_C_STATUS_5					0x30F
#define TRY_SOURCE_FAILED_BIT				BIT(6)
#define TRY_SINK_FAILED_BIT				BIT(5)
#define TIMER_STAGE_2_BIT				BIT(4)
#define TYPEC_LEGACY_CABLE_STATUS_BIT			BIT(3)
#define TYPEC_NONCOMP_LEGACY_CABLE_STATUS_BIT		BIT(2)
#define TYPEC_TRYSOURCE_DETECT_STATUS_BIT		BIT(1)
#define TYPEC_TRYSINK_DETECT_STATUS_BIT			BIT(0)

#define SMB5_VBATT_GTET_INHIBIT_BIT			BIT(5)
#define SMB5_CHARGER_ERROR_STATUS_BAT_OV_BIT		BIT(1)
#define SMB5_BAT_TEMP_STATUS_HOT_SOFT_BIT		BIT(5)
#define SMB5_BAT_TEMP_STATUS_COLD_SOFT_BIT		BIT(4)
#define SMB5_BAT_TEMP_STATUS_TOO_HOT_BIT		BIT(3)
#define SMB5_BAT_TEMP_STATUS_TOO_COLD_BIT		BIT(2)
#define SMB5_CHARGE_RCHG_SOC_THRESHOLD_CFG		0x07D
#define SMB5_JEITA_EN_MASK				GENMASK(3, 0)
#define SMB5_ICL_STATUS					0x107
#define SMB5_AICL_STATUS				0x108
#define SMB5_POWER_PATH_STATUS				0x10B
#define SMB5_USBIN_CMD_IL				0x340
#define SMB5_USBIN_SUSPEND_BIT				BIT(0)
#define SMB5_USBIN_ADAPTER_ALLOW_CFG			0x360
#define SMB5_USBIN_ADAPTER_ALLOW_MASK			GENMASK(3, 0)
#define SMB5_USBIN_ADAPTER_ALLOW_5V_TO_9V		0x8
#define SMB5_USBIN_ADAPTER_ALLOW_5V_TO_12V		0xc
#define SMB5_AICL_CMD					0x644
#define SMB5_RERUN_AICL_BIT				BIT(0)
#define SMB5_USBIN_AICL_OPTIONS_CFG			0x380
#define SMB5_USBIN_AICL_PERIODIC_RERUN_EN_BIT		BIT(4)
#define SMB5_BC1P2_SRC_DETECT_BIT			BIT(3)

#define CMD_APSD					0x341
#define SMB5_CMD_ICL_OVERRIDE				0x342
#define SMB5_ICL_OVERRIDE_BIT				BIT(0)
#define ICL_OVERRIDE_BIT				BIT(1)
#define APSD_RERUN_BIT					BIT(0)

#define TYPE_C_CFG					0x358
#define APSD_START_ON_CC_BIT				BIT(7)
#define WAIT_FOR_APSD_BIT				BIT(6)
#define FACTORY_MODE_DETECTION_EN_BIT			BIT(5)
#define FACTORY_MODE_ICL_3A_4A_BIT			BIT(4)
#define FACTORY_MODE_DIS_CHGING_CFG_BIT			BIT(3)
#define SUSPEND_NON_COMPLIANT_CFG_BIT			BIT(2)
#define VCONN_OC_CFG_BIT				BIT(1)
#define TYPE_C_OR_U_USB_BIT				BIT(0)

#define TYPE_C_CFG_2					0x359
#define TYPE_C_DFP_CURRSRC_MODE_BIT			BIT(7)
#define DFP_CC_1P4V_OR_1P6V_BIT				BIT(6)
#define VCONN_SOFTSTART_CFG_MASK			GENMASK(5, 4)
#define EN_TRY_SOURCE_MODE_BIT				BIT(3)
#define USB_FACTORY_MODE_ENABLE_BIT			BIT(2)
#define TYPE_C_UFP_MODE_BIT				BIT(1)
#define EN_80UA_180UA_CUR_SOURCE_BIT			BIT(0)

#define TYPE_C_CFG_3					0x35A
#define TVBUS_DEBOUNCE_BIT				BIT(7)
#define TYPEC_LEGACY_CABLE_INT_EN_BIT			BIT(6)
#define TYPEC_NONCOMPLIANT_LEGACY_CABLE_INT_EN_B	BIT(5)
#define TYPEC_TRYSOURCE_DETECT_INT_EN_BIT		BIT(4)
#define TYPEC_TRYSINK_DETECT_INT_EN_BIT			BIT(3)
#define EN_TRYSINK_MODE_BIT				BIT(2)
#define EN_LEGACY_CABLE_DETECTION_BIT			BIT(1)
#define ALLOW_PD_DRING_UFP_TCCDB_BIT			BIT(0)

#define USBIN_OPTIONS_1_CFG				0x362
#define CABLE_R_SEL_BIT					BIT(7)
#define HVDCP_AUTH_ALG_EN_CFG_BIT			BIT(6)
#define HVDCP_AUTONOMOUS_MODE_EN_CFG_BIT		BIT(5)
#define INPUT_PRIORITY_BIT				BIT(4)
#define AUTO_SRC_DETECT_BIT				BIT(3)
#define HVDCP_EN_BIT					BIT(2)
#define VADP_INCREMENT_VOLTAGE_LIMIT_BIT		BIT(1)
#define VADP_TAPER_TIMER_EN_BIT				BIT(0)

#define USBIN_OPTIONS_2_CFG				0x363
#define WIPWR_RST_EUD_CFG_BIT				BIT(7)
#define SWITCHER_START_CFG_BIT				BIT(6)
#define DCD_TIMEOUT_SEL_BIT				BIT(5)
#define OCD_CURRENT_SEL_BIT				BIT(4)
#define SLOW_PLUGIN_TIMER_EN_CFG_BIT			BIT(3)
#define FLOAT_OPTIONS_MASK				GENMASK(2, 0)
#define FLOAT_DIS_CHGING_CFG_BIT			BIT(2)
#define SUSPEND_FLOAT_CFG_BIT				BIT(1)
#define FORCE_FLOAT_SDP_CFG_BIT				BIT(0)

#define TAPER_TIMER_SEL_CFG				0x364
#define TYPEC_SPARE_CFG_BIT				BIT(7)
#define TYPEC_DRP_DFP_TIME_CFG_BIT			BIT(5)
#define TAPER_TIMER_SEL_MASK				GENMASK(1, 0)

#define USBIN_LOAD_CFG					0x365
#define USBIN_OV_CH_LOAD_OPTION_BIT			BIT(7)
#define ICL_OVERRIDE_AFTER_APSD_BIT			BIT(4)

#define USBIN_ICL_OPTIONS				0x366
#define CFG_USB3P0_SEL_BIT				BIT(2)
#define USB51_MODE_BIT					BIT(1)
#define USBIN_MODE_CHG_BIT				BIT(0)

#define TYPE_C_INTRPT_ENB_SOFTWARE_CTRL			0x368
#define EXIT_SNK_BASED_ON_CC_BIT			BIT(7)
#define VCONN_EN_ORIENTATION_BIT			BIT(6)
#define TYPEC_VCONN_OVERCURR_INT_EN_BIT			BIT(5)
#define VCONN_EN_SRC_BIT				BIT(4)
#define VCONN_EN_VALUE_BIT				BIT(3)
#define TYPEC_POWER_ROLE_CMD_MASK			GENMASK(2, 0)
#define UFP_EN_CMD_BIT					BIT(2)
#define DFP_EN_CMD_BIT					BIT(1)
#define TYPEC_DISABLE_CMD_BIT				BIT(0)

#define USBIN_CURRENT_LIMIT_CFG				0x370
#define USBIN_CURRENT_LIMIT_MASK			GENMASK(7, 0)

#define USBIN_AICL_OPTIONS_CFG				0x380
#define SUSPEND_ON_COLLAPSE_USBIN_BIT			BIT(7)
#define USBIN_AICL_HDC_EN_BIT				BIT(6)
#define USBIN_AICL_START_AT_MAX_BIT			BIT(5)
#define USBIN_AICL_RERUN_EN_BIT				BIT(4)
#define USBIN_AICL_ADC_EN_BIT				BIT(3)
#define USBIN_AICL_EN_BIT				BIT(2)
#define USBIN_HV_COLLAPSE_RESPONSE_BIT			BIT(1)
#define USBIN_LV_COLLAPSE_RESPONSE_BIT			BIT(0)

#define USBIN_5V_AICL_THRESHOLD_CFG			0x381
#define USBIN_5V_AICL_THRESHOLD_CFG_MASK		GENMASK(2, 0)

#define USBIN_CONT_AICL_THRESHOLD_CFG			0x384
#define USBIN_CONT_AICL_THRESHOLD_CFG_MASK		GENMASK(5, 0)

#define DC_ENG_SSUPPLY_CFG2				0x4C1
#define ENG_SSUPPLY_IVREF_OTG_SS_MASK			GENMASK(2, 0)
#define OTG_SS_SLOW					0x3

#define DCIN_AICL_REF_SEL_CFG				0x481
#define DCIN_CONT_AICL_THRESHOLD_CFG_MASK		GENMASK(5, 0)

#define WI_PWR_OPTIONS					0x495
#define CHG_OK_BIT					BIT(7)
#define WIPWR_UVLO_IRQ_OPT_BIT				BIT(6)
#define BUCK_HOLDOFF_ENABLE_BIT				BIT(5)
#define CHG_OK_HW_SW_SELECT_BIT				BIT(4)
#define WIPWR_RST_ENABLE_BIT				BIT(3)
#define DCIN_WIPWR_IRQ_SELECT_BIT			BIT(2)
#define AICL_SWITCH_ENABLE_BIT				BIT(1)
#define ZIN_ICL_ENABLE_BIT				BIT(0)

#define ICL_STATUS					0x607
#define INPUT_CURRENT_LIMIT_MASK			GENMASK(7, 0)

#define POWER_PATH_STATUS				0x60B
#define P_PATH_INPUT_SS_DONE_BIT			BIT(7)
#define P_PATH_USBIN_SUSPEND_STS_BIT			BIT(6)
#define P_PATH_DCIN_SUSPEND_STS_BIT			BIT(5)
#define P_PATH_USE_USBIN_BIT				BIT(4)
#define P_PATH_USE_DCIN_BIT				BIT(3)
#define P_PATH_POWER_PATH_MASK				GENMASK(2, 1)
#define P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT		BIT(0)

#define BARK_BITE_WDOG_PET				0x643
#define BARK_BITE_WDOG_PET_BIT				BIT(0)

#define WD_CFG						0x651
#define WATCHDOG_TRIGGER_AFP_EN_BIT			BIT(7)
#define BARK_WDOG_INT_EN_BIT				BIT(6)
#define BITE_WDOG_INT_EN_BIT				BIT(5)
#define SFT_AFTER_WDOG_IRQ_MASK				GENMASK(4, 3)
#define WDOG_IRQ_SFT_BIT				BIT(2)
#define WDOG_TIMER_EN_ON_PLUGIN_BIT			BIT(1)
#define WDOG_TIMER_EN_BIT				BIT(0)

#define SNARL_BARK_BITE_WD_CFG				0x653
#define BITE_WDOG_DISABLE_CHARGING_CFG_BIT		BIT(7)
#define SNARL_WDOG_TIMEOUT_MASK				GENMASK(6, 4)
#define BARK_WDOG_TIMEOUT_MASK				GENMASK(3, 2)
#define BITE_WDOG_TIMEOUT_MASK				GENMASK(1, 0)

#define AICL_RERUN_TIME_CFG				0x661
#define AICL_RERUN_TIME_MASK				GENMASK(1, 0)

#define STAT_CFG					0x690
#define STAT_SW_OVERRIDE_VALUE_BIT			BIT(7)
#define STAT_SW_OVERRIDE_CFG_BIT			BIT(6)
#define STAT_PARALLEL_OFF_DG_CFG_MASK			GENMASK(5, 4)
#define STAT_POLARITY_CFG_BIT				BIT(3)
#define STAT_PARALLEL_CFG_BIT				BIT(2)
#define STAT_FUNCTION_CFG_BIT				BIT(1)
#define STAT_IRQ_PULSING_EN_BIT				BIT(0)

#define SDP_CURRENT_UA					500000
#define CDP_CURRENT_UA					1500000
#define DCP_CURRENT_UA					1500000
#define CURRENT_MAX_UA					DCP_CURRENT_UA

/* SMB2 (PMI8998/PM660) vs SMB5 (PM8150B) step scaling */
#define CURRENT_SCALE_FACTOR				25000
#define SMB2_FLOAT_VOLTAGE_MIN_UV			3487500
#define SMB2_FLOAT_VOLTAGE_MAX_UV			4920000
#define SMB2_FLOAT_VOLTAGE_STEP_UV			7500

#define SMB5_CURRENT_SCALE_FACTOR			50000
#define SMB5_FLOAT_VOLTAGE_MIN_UV			3600000
#define SMB5_FLOAT_VOLTAGE_MAX_UV			4790000
#define SMB5_FLOAT_VOLTAGE_STEP_UV			10000
#define SMB5_SAFE_MAX_FCC_UA				4200000

struct smb_chip_data {
	const char *name;
	int float_min_uv;
	int float_max_uv;
	int float_step_uv;
	int current_step_ua;
	bool is_smb5;
};
/* clang-format on */

enum charger_status {
	TRICKLE_CHARGE = 0,
	PRE_CHARGE,
	FAST_CHARGE,
	FULLON_CHARGE,
	TAPER_CHARGE,
	TERMINATE_CHARGE,
	INHIBIT_CHARGE,
	DISABLE_CHARGE,
};

struct smb_init_register {
	u16 addr;
	u8 mask;
	u8 val;
};

/**
 * struct smb_chip - smb chip structure
 * @dev:		Device reference for power_supply
 * @name:		The platform device name
 * @base:		Base address for smb registers
 * @regmap:		Register map
 * @batt_info:		Battery data from DT
 * @initial_charge_enable: Charging enable state before hardware setup
 * @status_change_work: Worker to handle plug/unplug events
 * @cable_irq:		USB plugin IRQ
 * @wakeup_enabled:	If the cable IRQ will cause a wakeup
 * @usb_in_i_chan:	USB_IN current measurement channel
 * @usb_in_v_chan:	USB_IN voltage measurement channel
 * @chg_psy:		Charger power supply instance
 */
struct smb_chip {
	struct device *dev;
	const char *name;
	const struct smb_chip_data *data;
	unsigned int base;
	struct regmap *regmap;
	struct power_supply_battery_info *batt_info;
	u8 initial_charge_enable;

	struct delayed_work status_change_work;
	int cable_irq;
	bool wakeup_enabled;

	struct iio_channel *usb_in_i_chan;
	struct iio_channel *usb_in_v_chan;

	struct power_supply *chg_psy;
	struct gpio_desc *pogo_pwr_gpio;
	struct gpio_desc *pogo_en_gpio;
	struct gpio_desc *pogo_boost_gpio;
	struct regulator *pogo_boost_supply;
	bool pogo_boost_enabled;
	struct mutex pogo_lock;
	struct gpio_desc *pogo_det_gpio;
	bool no_batt_therm;
};

static enum power_supply_property smb_properties[] = {
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static int smb_get_prop_usb_online(struct smb_chip *chip, int *val)
{
	unsigned int stat;
	int rc;

	if (chip->data->is_smb5) {
		rc = regmap_read(chip->regmap, chip->base + INT_RT_STS, &stat);
		if (rc < 0) {
			dev_err(chip->dev, "Couldn't read USBIN RT status: %d\n", rc);
			return rc;
		}
		if (stat & USBIN_PLUGIN_RT_STS_BIT) {
			*val = 1;
			return 0;
		}
		rc = regmap_read(chip->regmap, chip->base + SMB5_POWER_PATH_STATUS, &stat);
		if (rc < 0)
			return rc;
		*val = (stat & P_PATH_USE_USBIN_BIT) &&
		       (stat & P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT);
		return 0;
	}

	rc = regmap_read(chip->regmap, chip->base + POWER_PATH_STATUS, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read power path status: %d\n", rc);
		return rc;
	}

	*val = (stat & P_PATH_USE_USBIN_BIT) &&
	       (stat & P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT);
	return 0;
}

static int smb_get_tcpm_pd_current(struct smb_chip *chip, unsigned int *current_ua)
{
	struct power_supply *tcpm_psy;
	union power_supply_propval online = {0}, cmax = {0};
	int rc = -ENODEV;

	tcpm_psy = power_supply_get_by_reference(dev_fwnode(chip->dev),
						 "power-supplies");
	if (IS_ERR_OR_NULL(tcpm_psy))
		return -ENODEV;

	if (!power_supply_get_property(tcpm_psy, POWER_SUPPLY_PROP_ONLINE, &online) &&
	    online.intval &&
	    !power_supply_get_property(tcpm_psy, POWER_SUPPLY_PROP_CURRENT_MAX, &cmax) &&
	    cmax.intval > 0) {
		*current_ua = clamp_t(unsigned int, cmax.intval, SDP_CURRENT_UA, 4200000);
		rc = 0;
	}

	power_supply_put(tcpm_psy);
	return rc;
}

/*
 * Qualcomm "automatic power source detection" aka APSD
 * tells us what type of charger we're connected to.
 */
static int smb_apsd_get_charger_type(struct smb_chip *chip, int *val)
{
	unsigned int apsd_stat, stat, pd_ua;
	int usb_online = 0;
	int rc;

	rc = smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online) {
		*val = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		return rc;
	}

	rc = regmap_read(chip->regmap, chip->base + APSD_STATUS, &apsd_stat);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read apsd status, rc = %d", rc);
		return rc;
	}
	if (!(apsd_stat & APSD_DTC_STATUS_DONE_BIT)) {
		if (chip->data->is_smb5 && smb_get_tcpm_pd_current(chip, &pd_ua) == 0) {
			*val = (pd_ua > SDP_CURRENT_UA) ?
			       POWER_SUPPLY_USB_TYPE_DCP : POWER_SUPPLY_USB_TYPE_SDP;
			return 0;
		}
		dev_dbg(chip->dev, "Apsd not ready");
		return -EAGAIN;
	}

	rc = regmap_read(chip->regmap, chip->base + APSD_RESULT_STATUS, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read apsd result, rc = %d", rc);
		return rc;
	}

	stat &= APSD_RESULT_STATUS_MASK;

	if (stat & CDP_CHARGER_BIT)
		*val = POWER_SUPPLY_USB_TYPE_CDP;
	else if (stat & (DCP_CHARGER_BIT | OCP_CHARGER_BIT | FLOAT_CHARGER_BIT |
			 QC_2P0_BIT | QC_3P0_BIT))
		*val = POWER_SUPPLY_USB_TYPE_DCP;
	else /* SDP_CHARGER_BIT (or others) */
		*val = POWER_SUPPLY_USB_TYPE_SDP;

	return 0;
}

static int smb_get_prop_status(struct smb_chip *chip, int *val)
{
	unsigned char stat[2];
	unsigned int ov_bit;
	int usb_online = 0;
	int rc;

	rc = smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online) {
		*val = POWER_SUPPLY_STATUS_DISCHARGING;
		return rc;
	}

	rc = regmap_bulk_read(chip->regmap,
			      chip->base + BATTERY_CHARGER_STATUS_1, &stat, 2);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read charging status ret=%d\n",
			rc);
		return rc;
	}

	ov_bit = chip->data->is_smb5 ? SMB5_CHARGER_ERROR_STATUS_BAT_OV_BIT :
				       CHARGER_ERROR_STATUS_BAT_OV_BIT;
	if (stat[1] & ov_bit) {
		*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	}

	stat[0] = stat[0] & BATTERY_CHARGER_STATUS_MASK;

	if (chip->data->is_smb5) {
		switch (stat[0]) {
		case 1: /* SMB5_TRICKLE_CHARGE */
		case 2: /* SMB5_PRE_CHARGE */
		case 3: /* SMB5_FULLON_CHARGE */
		case 4: /* SMB5_TAPER_CHARGE */
			*val = POWER_SUPPLY_STATUS_CHARGING;
			return rc;
		case 0: /* SMB5_INHIBIT_CHARGE */
		case 5: /* SMB5_TERMINATE_CHARGE */
			*val = POWER_SUPPLY_STATUS_FULL;
			return rc;
		case 6: /* SMB5_PAUSE_CHARGE */
		case 7: /* SMB5_DISABLE_CHARGE */
			*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
			return rc;
		default:
			*val = POWER_SUPPLY_STATUS_UNKNOWN;
			return rc;
		}
	}

	switch (stat[0]) {
	case TRICKLE_CHARGE:
	case PRE_CHARGE:
	case FAST_CHARGE:
	case FULLON_CHARGE:
	case TAPER_CHARGE:
		*val = POWER_SUPPLY_STATUS_CHARGING;
		return rc;
	case DISABLE_CHARGE:
		*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return rc;
	case TERMINATE_CHARGE:
	case INHIBIT_CHARGE:
		*val = POWER_SUPPLY_STATUS_FULL;
		return rc;
	default:
		*val = POWER_SUPPLY_STATUS_UNKNOWN;
		return rc;
	}
}

static inline int smb_get_current_limit(struct smb_chip *chip,
					 unsigned int *val)
{
	unsigned int reg = chip->data->is_smb5 ? SMB5_ICL_STATUS : ICL_STATUS;
	int rc = regmap_read(chip->regmap, chip->base + reg, val);

	if (rc >= 0 && chip->data->is_smb5 && *val == 0)
		rc = regmap_read(chip->regmap, chip->base + SMB5_AICL_STATUS, val);

	if (rc >= 0)
		*val *= chip->data->current_step_ua;
	return rc;
}

static int smb_set_current_limit(struct smb_chip *chip, unsigned int val)
{
	unsigned int max_ua = chip->data->is_smb5 ? 4950000 : 4800000;
	unsigned char val_raw;

	if (val > max_ua) {
		dev_err(chip->dev,
			"Can't set current limit higher than %uuA\n", max_ua);
		return -EINVAL;
	}
	val_raw = val / chip->data->current_step_ua;

	if (chip->data->is_smb5) {
		regmap_update_bits(chip->regmap, chip->base + SMB5_CMD_ICL_OVERRIDE,
				   SMB5_ICL_OVERRIDE_BIT, SMB5_ICL_OVERRIDE_BIT);
		regmap_update_bits(chip->regmap, chip->base + USBIN_LOAD_CFG,
				   ICL_OVERRIDE_AFTER_APSD_BIT, ICL_OVERRIDE_AFTER_APSD_BIT);
	}
	return regmap_write(chip->regmap, chip->base + USBIN_CURRENT_LIMIT_CFG, val_raw);
}

static void smb_status_change_work(struct work_struct *work)
{
	unsigned int charger_type, current_ua = 0;
	int usb_online = 0;
	int count, rc;
	struct smb_chip *chip;

	chip = container_of(work, struct smb_chip, status_change_work.work);

	smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online)
		return;

	/* Prefer negotiated USB-PD current limit from TCPM when present */
	if (smb_get_tcpm_pd_current(chip, &current_ua) == 0 && current_ua > SDP_CURRENT_UA) {
		smb_set_current_limit(chip, current_ua);
		power_supply_changed(chip->chg_psy);
		return;
	}

	for (count = 0; count < 3; count++) {
		dev_dbg(chip->dev, "get charger type retry %d\n", count);
		rc = smb_apsd_get_charger_type(chip, &charger_type);
		if (rc != -EAGAIN)
			break;
		msleep(100);
	}

	if (rc < 0 && rc != -EAGAIN) {
		dev_err(chip->dev, "get charger type failed: %d\n", rc);
		return;
	}

	if (rc < 0) {
		if (chip->data->is_smb5 || current_ua >= SDP_CURRENT_UA) {
			smb_set_current_limit(chip,
					      max_t(unsigned int, current_ua, SDP_CURRENT_UA));
			power_supply_changed(chip->chg_psy);
			return;
		}
		rc = regmap_update_bits(chip->regmap, chip->base + CMD_APSD,
					APSD_RERUN_BIT, APSD_RERUN_BIT);
		schedule_delayed_work(&chip->status_change_work,
				      msecs_to_jiffies(1000));
		dev_dbg(chip->dev, "get charger type failed, rerun apsd\n");
		return;
	}

	switch (charger_type) {
	case POWER_SUPPLY_USB_TYPE_CDP:
		current_ua = chip->data->is_smb5 ? 4200000 : CDP_CURRENT_UA;
		break;
	case POWER_SUPPLY_USB_TYPE_DCP:
		current_ua = chip->data->is_smb5 ? 4200000 : DCP_CURRENT_UA;
		break;
	case POWER_SUPPLY_USB_TYPE_SDP:
	default:
		current_ua = max_t(unsigned int, current_ua, SDP_CURRENT_UA);
		break;
	}

	smb_set_current_limit(chip, current_ua);
	power_supply_changed(chip->chg_psy);
}

static int smb_get_iio_chan(struct smb_chip *chip, struct iio_channel *chan,
			     int *val)
{
	int rc, usb_online = 0;
	union power_supply_propval status;

	if (chip->data->is_smb5) {
		rc = smb_get_prop_usb_online(chip, &usb_online);
		if (rc < 0 || !usb_online) {
			*val = 0;
			return 0;
		}
	} else {
		rc = power_supply_get_property(chip->chg_psy, POWER_SUPPLY_PROP_STATUS,
					       &status);
		if (rc < 0 || status.intval != POWER_SUPPLY_STATUS_CHARGING) {
			*val = 0;
			return 0;
		}
	}

	if (IS_ERR(chan)) {
		dev_err(chip->dev, "Failed to chan, err = %li", PTR_ERR(chan));
		return PTR_ERR(chan);
	}

	return iio_read_channel_processed(chan, val);
}

static int smb_get_prop_health(struct smb_chip *chip, int *val)
{
	int rc;
	unsigned int stat;

	rc = regmap_read(chip->regmap, chip->base + BATTERY_CHARGER_STATUS_2,
			 &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read charger status rc=%d\n", rc);
		return rc;
	}

	if (chip->data->is_smb5) {
		if (stat & SMB5_CHARGER_ERROR_STATUS_BAT_OV_BIT) {
			*val = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
			return 0;
		}
		rc = regmap_read(chip->regmap, chip->base + BATTERY_CHARGER_STATUS_7,
				 &stat);
		if (rc < 0)
			return rc;
		if (stat & SMB5_BAT_TEMP_STATUS_TOO_HOT_BIT)
			*val = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (!chip->no_batt_therm && (stat & SMB5_BAT_TEMP_STATUS_TOO_COLD_BIT))
			*val = POWER_SUPPLY_HEALTH_COLD;
		else if (stat & SMB5_BAT_TEMP_STATUS_HOT_SOFT_BIT)
			*val = POWER_SUPPLY_HEALTH_WARM;
		else if (!chip->no_batt_therm && (stat & SMB5_BAT_TEMP_STATUS_COLD_SOFT_BIT))
			*val = POWER_SUPPLY_HEALTH_COOL;
		else
			*val = POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	}

	if (stat & CHARGER_ERROR_STATUS_BAT_OV_BIT)
		*val = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (!chip->no_batt_therm && (stat & BAT_TEMP_STATUS_TOO_COLD_BIT))
		*val = POWER_SUPPLY_HEALTH_COLD;
	else if (stat & BAT_TEMP_STATUS_TOO_HOT_BIT)
		*val = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (!chip->no_batt_therm && (stat & BAT_TEMP_STATUS_COLD_SOFT_LIMIT_BIT))
		*val = POWER_SUPPLY_HEALTH_COOL;
	else if (stat & BAT_TEMP_STATUS_HOT_SOFT_LIMIT_BIT)
		*val = POWER_SUPPLY_HEALTH_WARM;
	else
		*val = POWER_SUPPLY_HEALTH_GOOD;

	return 0;
}

static int smb_get_property(struct power_supply *psy,
			     enum power_supply_property psp,
			     union power_supply_propval *val)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Qualcomm";
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = chip->name;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return smb_get_current_limit(chip, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return smb_get_iio_chan(chip, chip->usb_in_i_chan,
					 &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return smb_get_iio_chan(chip, chip->usb_in_v_chan,
					 &val->intval);
	case POWER_SUPPLY_PROP_ONLINE:
		return smb_get_prop_usb_online(chip, &val->intval);
	case POWER_SUPPLY_PROP_STATUS:
		return smb_get_prop_status(chip, &val->intval);
	case POWER_SUPPLY_PROP_HEALTH:
		return smb_get_prop_health(chip, &val->intval);
	case POWER_SUPPLY_PROP_USB_TYPE:
		if (smb_apsd_get_charger_type(chip, &val->intval) == -EAGAIN) {
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			return 0;
		}
		return smb_apsd_get_charger_type(chip, &val->intval);
	default:
		dev_err(chip->dev, "invalid property: %d\n", psp);
		return -EINVAL;
	}
}

static int smb_set_property(struct power_supply *psy,
			     enum power_supply_property psp,
			     const union power_supply_propval *val)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return smb_set_current_limit(chip, val->intval);
	case POWER_SUPPLY_PROP_ONLINE: {
		int rc = regmap_update_bits(chip->regmap,
					    chip->base + CHARGING_ENABLE_CMD,
					    CHARGING_ENABLE_CMD_BIT,
					    val->intval ? CHARGING_ENABLE_CMD_BIT : 0);
		if (!rc && chip->chg_psy)
			power_supply_changed(chip->chg_psy);
		return rc;
	}
	default:
		dev_err(chip->dev, "No setter for property: %d\n", psp);
		return -EINVAL;
	}
}

static ssize_t charging_enabled_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = to_power_supply(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);
	unsigned int val = 0;
	int rc;

	rc = regmap_read(chip->regmap, chip->base + CHARGING_ENABLE_CMD, &val);
	if (rc < 0)
		return rc;

	return sysfs_emit(buf, "%d\n", !!(val & CHARGING_ENABLE_CMD_BIT));
}

static ssize_t charging_enabled_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct power_supply *psy = to_power_supply(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);
	bool enable;
	int rc;

	rc = kstrtobool(buf, &enable);
	if (rc < 0)
		return rc;

	rc = regmap_update_bits(chip->regmap, chip->base + CHARGING_ENABLE_CMD,
				CHARGING_ENABLE_CMD_BIT,
				enable ? CHARGING_ENABLE_CMD_BIT : 0);
	if (rc < 0)
		return rc;

	power_supply_changed(psy);
	return count;
}

static DEVICE_ATTR_RW(charging_enabled);

static struct attribute *smb_chg_attrs[] = {
	&dev_attr_charging_enabled.attr,
	NULL,
};
ATTRIBUTE_GROUPS(smb_chg);

static int smb_property_is_writable(struct power_supply *psy,
				     enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_CURRENT_MAX:
	case POWER_SUPPLY_PROP_ONLINE:
		return 1;
	default:
		return 0;
	}
}

static irqreturn_t smb_handle_batt_overvoltage(int irq, void *data)
{
	struct smb_chip *chip = data;
	unsigned int status;
	int rc;

	rc = regmap_read(chip->regmap,
			 chip->base + BATTERY_CHARGER_STATUS_2, &status);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read charger status: %d\n", rc);
		return IRQ_HANDLED;
	}

	if (status & (chip->data->is_smb5 ? SMB5_CHARGER_ERROR_STATUS_BAT_OV_BIT :
					    CHARGER_ERROR_STATUS_BAT_OV_BIT)) {
		/* The hardware stops charging automatically */
		dev_err(chip->dev, "battery overvoltage detected\n");
	}

	power_supply_changed(chip->chg_psy);

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_usb_plugin(int irq, void *data)
{
	struct smb_chip *chip = data;

	power_supply_changed(chip->chg_psy);

	schedule_delayed_work(&chip->status_change_work,
			      msecs_to_jiffies(1500));

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_usb_icl_change(int irq, void *data)
{
	struct smb_chip *chip = data;

	power_supply_changed(chip->chg_psy);

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_wdog_bark(int irq, void *data)
{
	struct smb_chip *chip = data;
	int rc;

	power_supply_changed(chip->chg_psy);

	rc = regmap_write(chip->regmap, chip->base + BARK_BITE_WDOG_PET,
			  BARK_BITE_WDOG_PET_BIT);
	if (rc < 0)
		dev_err(chip->dev, "Couldn't pet the dog rc=%d\n", rc);

	return IRQ_HANDLED;
}

static void smb_external_power_changed(struct power_supply *psy)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	schedule_delayed_work(&chip->status_change_work, msecs_to_jiffies(100));
}

static const struct power_supply_desc smb_psy_desc = {
	.name = "pmi8998_charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN),
	.properties = smb_properties,
	.num_properties = ARRAY_SIZE(smb_properties),
	.get_property = smb_get_property,
	.set_property = smb_set_property,
	.property_is_writeable = smb_property_is_writable,
	.external_power_changed = smb_external_power_changed,
};

/* Init sequence derived from vendor downstream driver */
static const struct smb_init_register smb_init_seq[] = {
	{ .addr = AICL_RERUN_TIME_CFG, .mask = AICL_RERUN_TIME_MASK, .val = 0 },
	/*
	 * By default configure us as an upstream facing port
	 * FIXME: This will be handled by the type-c driver
	 */
	{ .addr = TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
	  .mask = TYPEC_POWER_ROLE_CMD_MASK | VCONN_EN_SRC_BIT |
		  VCONN_EN_VALUE_BIT,
	  .val = VCONN_EN_SRC_BIT },
	/*
	 * Disable Type-C factory mode and stay in Attached.SRC state when VCONN
	 * over-current happens
	 */
	{ .addr = TYPE_C_CFG,
	  .mask = FACTORY_MODE_DETECTION_EN_BIT | VCONN_OC_CFG_BIT,
	  .val = 0 },
	/* Configure VBUS for software control */
	{ .addr = OTG_CFG, .mask = OTG_EN_SRC_CFG_BIT, .val = 0 },
	/*
	 * Use VBAT to determine the recharge threshold when battery is full
	 * rather than the state of charge.
	 */
	{ .addr = FG_UPDATE_CFG_2_SEL,
	  .mask = SOC_LT_CHG_RECHARGE_THRESH_SEL_BIT |
		  VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT,
	  .val = VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT },
	{ .addr = USBIN_OPTIONS_1_CFG, .mask = HVDCP_EN_BIT, .val = 0 },
	/*
	 * Match downstream defaults
	 * CHG_EN_SRC_BIT - charger enable is controlled by software
	 * CHG_EN_POLARITY_BIT - polarity of charge enable pin when in HW control
	 *                       pulled low on OnePlus 6 and SHIFT6mq
	 * PRETOFAST_TRANSITION_CFG_BIT -
	 * BAT_OV_ECC_BIT -
	 * I_TERM_BIT - Current termination ?? 0 = enabled
	 * AUTO_RECHG_BIT - Enable automatic recharge when battery is full
	 *                  0 = enabled
	 * EN_ANALOG_DROP_IN_VBATT_BIT
	 * CHARGER_INHIBIT_BIT - Inhibit charging based on battery voltage
	 *                       instead of ??
	 */
	{ .addr = CHGR_CFG2,
	  .mask = CHG_EN_SRC_BIT | CHG_EN_POLARITY_BIT |
		  PRETOFAST_TRANSITION_CFG_BIT | BAT_OV_ECC_BIT | I_TERM_BIT |
		  AUTO_RECHG_BIT | EN_ANALOG_DROP_IN_VBATT_BIT |
		  CHARGER_INHIBIT_BIT,
	  .val = CHARGER_INHIBIT_BIT },
	/*
	 * Set the enable command only once CHGR_CFG2 has selected software
	 * control, or a charger its watchdog has disabled stays disabled.
	 */
	{ .addr = CHARGING_ENABLE_CMD,
	  .mask = CHARGING_ENABLE_CMD_BIT,
	  .val = CHARGING_ENABLE_CMD_BIT },
	/* STAT pin software override, match downstream. Parallel charging? */
	{ .addr = STAT_CFG,
	  .mask = STAT_SW_OVERRIDE_CFG_BIT,
	  .val = STAT_SW_OVERRIDE_CFG_BIT },
	/* Set the default SDP charger type to a 500ma USB 2.0 port */
	{ .addr = USBIN_ICL_OPTIONS,
	  .mask = USB51_MODE_BIT | USBIN_MODE_CHG_BIT,
	  .val = USB51_MODE_BIT },
	/* Disable watchdog */
	{ .addr = SNARL_BARK_BITE_WD_CFG, .mask = 0xff, .val = 0 },
	{ .addr = WD_CFG,
	  .mask = WATCHDOG_TRIGGER_AFP_EN_BIT | WDOG_TIMER_EN_ON_PLUGIN_BIT |
		  BARK_WDOG_INT_EN_BIT,
	  .val = 0 },
	/* These bits aren't documented anywhere */
	{ .addr = USBIN_5V_AICL_THRESHOLD_CFG,
	  .mask = USBIN_5V_AICL_THRESHOLD_CFG_MASK,
	  .val = 0x3 },
	{ .addr = USBIN_CONT_AICL_THRESHOLD_CFG,
	  .mask = USBIN_CONT_AICL_THRESHOLD_CFG_MASK,
	  .val = 0x3 },
	/*
	 * Enable Automatic Input Current Limit, this will slowly ramp up the current
	 * When connected to a wall charger, and automatically stop when it detects
	 * the charger current limit (voltage drop?) or it reaches the programmed limit.
	 */
	{ .addr = USBIN_AICL_OPTIONS_CFG,
	  .mask = USBIN_AICL_START_AT_MAX_BIT | USBIN_AICL_ADC_EN_BIT |
		  USBIN_AICL_EN_BIT | SUSPEND_ON_COLLAPSE_USBIN_BIT |
		  USBIN_HV_COLLAPSE_RESPONSE_BIT |
		  USBIN_LV_COLLAPSE_RESPONSE_BIT,
	  .val = USBIN_HV_COLLAPSE_RESPONSE_BIT |
		 USBIN_LV_COLLAPSE_RESPONSE_BIT | USBIN_AICL_EN_BIT },
	/*
	 * Set pre charge current to default, the OnePlus 6 bootloader
	 * sets this very conservatively.
	 */
};

static const struct smb_init_register smb5_init_seq[] = {
	{ .addr = SMB5_USBIN_CMD_IL,
	  .mask = SMB5_USBIN_SUSPEND_BIT,
	  .val = SMB5_USBIN_SUSPEND_BIT },
	{ .addr = SMB5_USBIN_ADAPTER_ALLOW_CFG,
	  .mask = SMB5_USBIN_ADAPTER_ALLOW_MASK,
	  .val = SMB5_USBIN_ADAPTER_ALLOW_5V_TO_12V },
	{ .addr = AICL_RERUN_TIME_CFG, .mask = AICL_RERUN_TIME_MASK, .val = 0x3 },
	{ .addr = OTG_CFG, .mask = OTG_EN_SRC_CFG_BIT, .val = 0 },
	{ .addr = SMB5_CHARGE_RCHG_SOC_THRESHOLD_CFG, .mask = 0xff, .val = 98 },
	{ .addr = SMB5_USBIN_AICL_OPTIONS_CFG,
	  .mask = SMB5_USBIN_AICL_PERIODIC_RERUN_EN_BIT,
	  .val = SMB5_USBIN_AICL_PERIODIC_RERUN_EN_BIT },
	{ .addr = SMB5_USBIN_CMD_IL,
	  .mask = SMB5_USBIN_SUSPEND_BIT,
	  .val = 0 },
	{ .addr = CHGR_CFG2,
	  .mask = I_TERM_BIT | AUTO_RECHG_BIT | CHARGER_INHIBIT_BIT,
	  .val = CHARGER_INHIBIT_BIT },
	{ .addr = USBIN_OPTIONS_1_CFG,
	  .mask = HVDCP_AUTH_ALG_EN_CFG_BIT | HVDCP_AUTONOMOUS_MODE_EN_CFG_BIT |
		  SMB5_BC1P2_SRC_DETECT_BIT | HVDCP_EN_BIT,
	  .val = SMB5_BC1P2_SRC_DETECT_BIT },
	{ .addr = USBIN_ICL_OPTIONS,
	  .mask = USB51_MODE_BIT | USBIN_MODE_CHG_BIT,
	  .val = USBIN_MODE_CHG_BIT },
	{ .addr = SMB5_CMD_ICL_OVERRIDE,
	  .mask = SMB5_ICL_OVERRIDE_BIT,
	  .val = SMB5_ICL_OVERRIDE_BIT },
	{ .addr = USBIN_LOAD_CFG,
	  .mask = ICL_OVERRIDE_AFTER_APSD_BIT,
	  .val = ICL_OVERRIDE_AFTER_APSD_BIT },
	{ .addr = SNARL_BARK_BITE_WD_CFG, .mask = 0xff, .val = 0 },
	{ .addr = WD_CFG,
	  .mask = WATCHDOG_TRIGGER_AFP_EN_BIT | WDOG_TIMER_EN_ON_PLUGIN_BIT |
		  BARK_WDOG_INT_EN_BIT | WDOG_TIMER_EN_BIT,
	  .val = 0 },
	{ .addr = USBIN_AICL_OPTIONS_CFG,
	  .mask = SUSPEND_ON_COLLAPSE_USBIN_BIT | USBIN_AICL_RERUN_EN_BIT |
		  USBIN_AICL_ADC_EN_BIT | USBIN_AICL_EN_BIT,
	  .val = SUSPEND_ON_COLLAPSE_USBIN_BIT |
		 USBIN_AICL_ADC_EN_BIT | USBIN_AICL_EN_BIT },
	{ .addr = SMB5_USBIN_CMD_IL, .mask = SMB5_USBIN_SUSPEND_BIT, .val = 0 },
	{ .addr = CHARGING_ENABLE_CMD,
	  .mask = CHARGING_ENABLE_CMD_BIT,
	  .val = CHARGING_ENABLE_CMD_BIT },
};

static int smb_init_hw(struct smb_chip *chip)
{
	const struct smb_init_register *seq = chip->data->is_smb5 ?
					      smb5_init_seq : smb_init_seq;
	size_t seq_len = chip->data->is_smb5 ?
			 ARRAY_SIZE(smb5_init_seq) : ARRAY_SIZE(smb_init_seq);
	int rc, i;

	for (i = 0; i < seq_len; i++) {
		dev_dbg(chip->dev, "%d: Writing 0x%02x to 0x%02x\n", i,
			seq[i].val, seq[i].addr);
		rc = regmap_update_bits(chip->regmap,
					chip->base + seq[i].addr,
					seq[i].mask,
					seq[i].val);
		if (rc < 0)
			return dev_err_probe(chip->dev, rc,
					     "%s: init command %d failed\n",
					     __func__, i);
	}

	if (chip->data->is_smb5 && chip->no_batt_therm) {
		rc = regmap_update_bits(chip->regmap, chip->base + JEITA_EN_CFG,
					SMB5_JEITA_EN_MASK, 0);
		if (rc < 0)
			return rc;
	}

	rc = regmap_update_bits(chip->regmap,
				chip->base + PRE_CHARGE_CURRENT_CFG,
				PRE_CHARGE_CURRENT_SETTING_MASK,
				500000 / chip->data->current_step_ua);
	if (rc < 0)
		return rc;

	return regmap_update_bits(chip->regmap,
				  chip->base + FAST_CHARGE_CURRENT_CFG,
				  FAST_CHARGE_CURRENT_SETTING_MASK,
				  1000000 / chip->data->current_step_ua);
}

static void smb_restore_charge_enable(void *data)
{
	struct smb_chip *chip = data;
	int rc;

	rc = regmap_update_bits(chip->regmap,
				chip->base + CHARGING_ENABLE_CMD,
				CHARGING_ENABLE_CMD_BIT,
				chip->initial_charge_enable);
	if (rc < 0)
		dev_err(chip->dev, "Couldn't restore charging state: %d\n", rc);
}

static int smb_init_irq(struct smb_chip *chip, int *irq, const char *name,
			 irqreturn_t (*handler)(int irq, void *data))
{
	int irqnum;
	int rc;

	irqnum = platform_get_irq_byname(to_platform_device(chip->dev), name);
	if (irqnum < 0)
		return irqnum;

	rc = devm_request_threaded_irq(chip->dev, irqnum, NULL, handler,
				       IRQF_ONESHOT, name, chip);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't request irq %s\n",
				     name);

	if (irq)
		*irq = irqnum;

	return 0;
}

static ssize_t pogo_attached_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct smb_chip *chip = dev_get_drvdata(dev);
	int val = (chip && chip->pogo_det_gpio) ?
		  gpiod_get_value_cansleep(chip->pogo_det_gpio) : -ENODEV;

	return sysfs_emit(buf, "%d\n", val >= 0 ? val : 0);
}
static DEVICE_ATTR_RO(pogo_attached);

static void smb_pogo_set_boost_locked(struct smb_chip *chip, bool enable)
{
	if (chip->pogo_boost_supply) {
		if (enable && !chip->pogo_boost_enabled) {
			if (regulator_enable(chip->pogo_boost_supply) == 0)
				chip->pogo_boost_enabled = true;
		} else if (!enable && chip->pogo_boost_enabled) {
			regulator_disable(chip->pogo_boost_supply);
			chip->pogo_boost_enabled = false;
		}
	} else if (chip->pogo_boost_gpio) {
		gpiod_set_value_cansleep(chip->pogo_boost_gpio, enable ? 1 : 0);
	}
}

static void smb_pogo_cleanup_boost(void *data)
{
	struct smb_chip *chip = data;

	mutex_lock(&chip->pogo_lock);
	smb_pogo_set_boost_locked(chip, false);
	mutex_unlock(&chip->pogo_lock);
}

static irqreturn_t smb_handle_pogo_det(int irq, void *data)
{
	struct smb_chip *chip = data;
	bool pogo_on;

	msleep(50);
	mutex_lock(&chip->pogo_lock);
	/*
	 * pogo-det tracks Pogo charging-cradle VBUS_IN only; keep pogo_pwr_gpio
	 * asserted so the on-board Pogo MCU and keyboard stay powered off-cradle.
	 */
	pogo_on = chip->pogo_det_gpio &&
		  gpiod_get_value_cansleep(chip->pogo_det_gpio) > 0;
	smb_pogo_set_boost_locked(chip, pogo_on);
	mutex_unlock(&chip->pogo_lock);

	if (chip->chg_psy)
		power_supply_changed(chip->chg_psy);

	return IRQ_HANDLED;
}

static ssize_t pogo_reset_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct smb_chip *chip = dev_get_drvdata(dev);
	bool pogo_on;

	if (!chip || (!chip->pogo_pwr_gpio && !chip->pogo_en_gpio))
		return -ENODEV;

	mutex_lock(&chip->pogo_lock);
	if (chip->pogo_en_gpio)
		gpiod_set_value_cansleep(chip->pogo_en_gpio, 0);
	smb_pogo_set_boost_locked(chip, false);
	if (chip->pogo_pwr_gpio)
		gpiod_set_value_cansleep(chip->pogo_pwr_gpio, 0);
	msleep(250);
	if (chip->pogo_pwr_gpio)
		gpiod_set_value_cansleep(chip->pogo_pwr_gpio, 1);
	pogo_on = chip->pogo_det_gpio &&
		  gpiod_get_value_cansleep(chip->pogo_det_gpio) > 0;
	if (pogo_on)
		smb_pogo_set_boost_locked(chip, true);
	mutex_unlock(&chip->pogo_lock);
	dev_info(dev, "Power-cycled Lenovo Pogo Host MCU & keyboard rail\n");
	return count;
}
static DEVICE_ATTR_WO(pogo_reset);

static struct attribute *smb_pogo_attrs[] = {
	&dev_attr_pogo_attached.attr,
	&dev_attr_pogo_reset.attr,
	NULL,
};
ATTRIBUTE_GROUPS(smb_pogo);

static int smb_probe(struct platform_device *pdev)
{
	struct power_supply_config supply_config = {};
	struct power_supply_desc *desc;
	struct smb_chip *chip;
	unsigned int charge_enable;
	unsigned int float_voltage_sel;
	int float_voltage_uv;
	int rc, irq;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	chip->name = pdev->name;
	chip->data = device_get_match_data(chip->dev);
	if (!chip->data)
		return -EINVAL;
	platform_set_drvdata(pdev, chip);
	mutex_init(&chip->pogo_lock);
	chip->no_batt_therm = device_property_read_bool(chip->dev, "lenovo,no-batt-therm");
	chip->pogo_det_gpio = devm_gpiod_get_optional(chip->dev, "pogo-det", GPIOD_IN);
	if (IS_ERR(chip->pogo_det_gpio))
		return dev_err_probe(chip->dev, PTR_ERR(chip->pogo_det_gpio), "Couldn't get pogo-det GPIO\n");
	{
		bool pogo_on = chip->pogo_det_gpio &&
			       gpiod_get_value_cansleep(chip->pogo_det_gpio) > 0;
		enum gpiod_flags boost_flag = pogo_on ? GPIOD_OUT_HIGH : GPIOD_OUT_LOW;

		/* Keep pogo-pwr (TLMM GPIO 25) HIGH so Pogo Host MCU (4-0061) & keyboard work off-cradle */
		chip->pogo_pwr_gpio = devm_gpiod_get_optional(chip->dev, "pogo-pwr", GPIOD_OUT_HIGH);
		if (IS_ERR(chip->pogo_pwr_gpio))
			return dev_err_probe(chip->dev, PTR_ERR(chip->pogo_pwr_gpio), "Couldn't get pogo-pwr GPIO\n");
		/* pogo-en selects Pogo charging input vs Type-C USBIN; keep LOW so Type-C VBUS stays connected */
		chip->pogo_en_gpio = devm_gpiod_get_optional(chip->dev, "pogo-en", GPIOD_OUT_LOW);
		if (IS_ERR(chip->pogo_en_gpio))
			return dev_err_probe(chip->dev, PTR_ERR(chip->pogo_en_gpio), "Couldn't get pogo-en GPIO\n");
		chip->pogo_boost_supply = devm_regulator_get_optional(chip->dev, "pogo-boost");
		if (IS_ERR(chip->pogo_boost_supply)) {
			if (PTR_ERR(chip->pogo_boost_supply) == -ENODEV)
				chip->pogo_boost_supply = NULL;
			else
				return dev_err_probe(chip->dev, PTR_ERR(chip->pogo_boost_supply),
						     "Couldn't get pogo-boost supply\n");
		}
		if (!chip->pogo_boost_supply) {
			chip->pogo_boost_gpio = devm_gpiod_get_optional(chip->dev, "pogo-boost", boost_flag);
			if (IS_ERR(chip->pogo_boost_gpio))
				return dev_err_probe(chip->dev, PTR_ERR(chip->pogo_boost_gpio),
						     "Couldn't get pogo-boost GPIO\n");
		} else {
			rc = devm_add_action_or_reset(chip->dev, smb_pogo_cleanup_boost, chip);
			if (rc)
				return rc;
			mutex_lock(&chip->pogo_lock);
			smb_pogo_set_boost_locked(chip, pogo_on);
			mutex_unlock(&chip->pogo_lock);
		}
		if (chip->pogo_det_gpio) {
			int pogo_irq = gpiod_to_irq(chip->pogo_det_gpio);

			if (pogo_irq > 0) {
				rc = devm_request_threaded_irq(chip->dev, pogo_irq, NULL,
							       smb_handle_pogo_det,
							       IRQF_TRIGGER_RISING |
							       IRQF_TRIGGER_FALLING |
							       IRQF_ONESHOT,
							       "pogo-det", chip);
				if (rc < 0)
					dev_warn(chip->dev, "Couldn't request pogo-det irq: %d\n", rc);
			}
		}
	}

	chip->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!chip->regmap)
		return dev_err_probe(chip->dev, -ENODEV,
				     "failed to locate the regmap\n");

	rc = device_property_read_u32(chip->dev, "reg", &chip->base);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc,
				     "Couldn't read base address\n");

	chip->usb_in_v_chan = devm_iio_channel_get(chip->dev, "usbin_v");
	if (IS_ERR(chip->usb_in_v_chan))
		return dev_err_probe(chip->dev, PTR_ERR(chip->usb_in_v_chan),
				     "Couldn't get usbin_v IIO channel\n");

	chip->usb_in_i_chan = devm_iio_channel_get(chip->dev, "usbin_i");
	if (IS_ERR(chip->usb_in_i_chan)) {
		return dev_err_probe(chip->dev, PTR_ERR(chip->usb_in_i_chan),
				     "Couldn't get usbin_i IIO channel\n");
	}

	rc = regmap_read(chip->regmap, chip->base + CHARGING_ENABLE_CMD,
			 &charge_enable);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc,
				     "Couldn't read charging state\n");

	chip->initial_charge_enable = charge_enable & CHARGING_ENABLE_CMD_BIT;
	rc = devm_add_action_or_reset(chip->dev, smb_restore_charge_enable, chip);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Couldn't register charging state rollback\n");

	rc = smb_init_hw(chip);
	if (rc < 0)
		return rc;

	supply_config.drv_data = chip;
	supply_config.fwnode = dev_fwnode(&pdev->dev);
	supply_config.attr_grp = smb_chg_groups;

	desc = devm_kzalloc(chip->dev, sizeof(smb_psy_desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	memcpy(desc, &smb_psy_desc, sizeof(smb_psy_desc));
	desc->name =
		devm_kasprintf(chip->dev, GFP_KERNEL, "%s-charger",
			       chip->data->name);
	if (!desc->name)
		return -ENOMEM;

	chip->chg_psy =
		devm_power_supply_register(chip->dev, desc, &supply_config);
	if (IS_ERR(chip->chg_psy))
		return dev_err_probe(chip->dev, PTR_ERR(chip->chg_psy),
				     "failed to register power supply\n");

	rc = power_supply_get_battery_info(chip->chg_psy, &chip->batt_info);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to get battery info\n");

	rc = devm_delayed_work_autocancel(chip->dev, &chip->status_change_work,
					  smb_status_change_work);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to init status change work\n");

	if (chip->batt_info &&
	    chip->batt_info->constant_charge_voltage_max_uv >= 0) {
		float_voltage_uv =
			chip->batt_info->constant_charge_voltage_max_uv;
	} else if (chip->batt_info &&
		   chip->batt_info->voltage_max_design_uv >= 0) {
		float_voltage_uv = chip->batt_info->voltage_max_design_uv;
	} else {
		dev_warn(chip->dev, "No battery float voltage; preserving hardware setting\n");
		goto skip_float_voltage;
	}

	if (float_voltage_uv < chip->data->float_min_uv ||
	    float_voltage_uv > chip->data->float_max_uv)
		return dev_err_probe(chip->dev, -EINVAL,
				     "float voltage %d uV outside %d-%d uV\n",
				     float_voltage_uv,
				     chip->data->float_min_uv,
				     chip->data->float_max_uv);

	float_voltage_sel =
		(float_voltage_uv - chip->data->float_min_uv) /
		chip->data->float_step_uv;
	rc = regmap_update_bits(chip->regmap, chip->base + FLOAT_VOLTAGE_CFG,
				FLOAT_VOLTAGE_SETTING_MASK, float_voltage_sel);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't set vbat max\n");

	if (chip->batt_info &&
	    chip->batt_info->constant_charge_current_max_ua >= 0) {
		int fcc_ua = min(chip->batt_info->constant_charge_current_max_ua,
				 SMB5_SAFE_MAX_FCC_UA);

		if (fcc_ua >= chip->data->current_step_ua) {
			rc = regmap_update_bits(chip->regmap,
						chip->base + FAST_CHARGE_CURRENT_CFG,
						FAST_CHARGE_CURRENT_SETTING_MASK,
						fcc_ua / chip->data->current_step_ua);
			if (rc < 0)
				return dev_err_probe(chip->dev, rc, "Couldn't set fast charge current\n");
		}
	}

skip_float_voltage:
	rc = smb_init_irq(chip, &irq, "bat-ov", smb_handle_batt_overvoltage);
	if (rc < 0)
		return rc;

	rc = smb_init_irq(chip, &chip->cable_irq, "usb-plugin",
			   smb_handle_usb_plugin);
	if (rc < 0)
		return rc;

	rc = smb_init_irq(chip, &irq, "usbin-icl-change",
			   smb_handle_usb_icl_change);
	if (rc < 0)
		return rc;
	rc = smb_init_irq(chip, &irq, "wdog-bark", smb_handle_wdog_bark);
	if (rc < 0)
		return rc;

	devm_device_init_wakeup(chip->dev);

	rc = devm_pm_set_wake_irq(chip->dev, chip->cable_irq);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't set wake irq\n");

	devm_remove_action(chip->dev, smb_restore_charge_enable, chip);

	platform_set_drvdata(pdev, chip);

	/* Initialise charger state */
	schedule_delayed_work(&chip->status_change_work, 0);

	return 0;
}

static const struct smb_chip_data smb2_pmi8998_data = {
	.name = "pmi8998",
	.float_min_uv = SMB2_FLOAT_VOLTAGE_MIN_UV,
	.float_max_uv = SMB2_FLOAT_VOLTAGE_MAX_UV,
	.float_step_uv = SMB2_FLOAT_VOLTAGE_STEP_UV,
	.current_step_ua = CURRENT_SCALE_FACTOR,
};

static const struct smb_chip_data smb2_pm660_data = {
	.name = "pm660",
	.float_min_uv = SMB2_FLOAT_VOLTAGE_MIN_UV,
	.float_max_uv = SMB2_FLOAT_VOLTAGE_MAX_UV,
	.float_step_uv = SMB2_FLOAT_VOLTAGE_STEP_UV,
	.current_step_ua = CURRENT_SCALE_FACTOR,
};

static const struct smb_chip_data smb5_pm8150b_data = {
	.name = "pm8150b",
	.float_min_uv = SMB5_FLOAT_VOLTAGE_MIN_UV,
	.float_max_uv = SMB5_FLOAT_VOLTAGE_MAX_UV,
	.float_step_uv = SMB5_FLOAT_VOLTAGE_STEP_UV,
	.current_step_ua = SMB5_CURRENT_SCALE_FACTOR,
	.is_smb5 = true,
};

static const struct of_device_id smb_match_id_table[] = {
	{ .compatible = "qcom,pmi8998-charger", .data = &smb2_pmi8998_data },
	{ .compatible = "qcom,pm660-charger", .data = &smb2_pm660_data },
	{ .compatible = "qcom,pm8150b-charger", .data = &smb5_pm8150b_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, smb_match_id_table);

static struct platform_driver qcom_spmi_smb = {
	.probe = smb_probe,
	.driver = {
		.name = "qcom-smbx-charger",
		.of_match_table = smb_match_id_table,
		.dev_groups = smb_pogo_groups,
	},
};

module_platform_driver(qcom_spmi_smb);

MODULE_AUTHOR("Casey Connolly <casey.connolly@linaro.org>");
MODULE_DESCRIPTION("Qualcomm SMB2 Charger Driver");
MODULE_LICENSE("GPL");
