// SPDX-License-Identifier: GPL-2.0
/*
 * Maxim MAX77729 battery charger driver
 *
 * Based on the vendor driver, Copyright (C) 2021 Maxim Integrated Products, Inc.
 *
 * The charger lives at I2C address 0x69 and is described as its own device
 * tree node. Its interrupt is line 0 of the MAX77729 PMIC interrupt
 * controller (see drivers/mfd/max77729.c). The OTG boost converter is
 * exposed as a regulator.
 */

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/mfd/max77729-private.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

/* CHG_INT / CHG_INT_MASK */
#define MAX77729_CHG_BYP_I		BIT(0)
#define MAX77729_CHG_BATP_I		BIT(2)
#define MAX77729_CHG_CHG_I		BIT(4)
#define MAX77729_CHG_CHGIN_I		BIT(6)
#define MAX77729_CHG_AICL_I		BIT(7)

/* CHG_INT_OK */
#define MAX77729_CHG_BATP_OK		BIT(2)
#define MAX77729_CHG_CHGIN_OK		BIT(6)
#define MAX77729_CHG_AICL_OK		BIT(7)

/* CHG_DETAILS_00 */
#define MAX77729_CHG_BATP_DTLS		BIT(0)
#define MAX77729_CHG_CHGIN_DTLS		GENMASK(6, 5)
/* CHG_DETAILS_01 */
#define MAX77729_CHG_CHG_DTLS		GENMASK(3, 0)
#define MAX77729_CHG_BAT_DTLS		GENMASK(6, 4)
/* CHG_DETAILS_02 */
#define MAX77729_CHG_BYP_DTLS_OCP	BIT(0)

#define CHG_DTLS_PREQUAL		0x0
#define CHG_DTLS_CC			0x1
#define CHG_DTLS_CV			0x2
#define CHG_DTLS_TOPOFF			0x3
#define CHG_DTLS_DONE			0x4
#define CHG_DTLS_TIMER_FAULT		0x6
#define CHG_DTLS_SUSPEND		0x7
#define CHG_DTLS_OFF			0x8
#define CHG_DTLS_OFF_TEMP		0xa
#define CHG_DTLS_OFF_WATCHDOG		0xb

#define BAT_DTLS_NO_BATTERY		0x0
#define BAT_DTLS_PREQUAL		0x1
#define BAT_DTLS_DEAD			0x2
#define BAT_DTLS_GOOD			0x3
#define BAT_DTLS_LOW			0x4
#define BAT_DTLS_OVERVOLTAGE		0x5
#define BAT_DTLS_OVERCURRENT		0x6

#define CHGIN_DTLS_UVLO			0x0
#define CHGIN_DTLS_INVALID		0x1
#define CHGIN_DTLS_OVLO			0x2
#define CHGIN_DTLS_VALID		0x3

/* CHG_CNFG_00 */
#define MAX77729_CHG_MODE		GENMASK(3, 0)
#define MAX77729_CHG_MODE_CHG		BIT(0)
#define MAX77729_CHG_MODE_OTG		BIT(1)
#define MAX77729_CHG_MODE_BUCK		BIT(2)
#define MAX77729_CHG_MODE_BOOST		BIT(3)
#define MAX77729_CHG_MODE_OTG_ON	(MAX77729_CHG_MODE_OTG | MAX77729_CHG_MODE_BOOST)

/* CHG_CNFG_01: vendor tuned value, PQEN | RSTRT=1 | RECYCLE_EN, no fast charge timer */
#define MAX77729_CHG_CNFG_01_VAL	0xd8

/* CHG_CNFG_02 */
#define MAX77729_CHG_CC			GENMASK(5, 0)
#define MAX77729_CHG_OTG_ILIM		GENMASK(7, 6)

/* CHG_CNFG_03 */
#define MAX77729_CHG_TO_ITH		GENMASK(2, 0)
#define MAX77729_CHG_TO_TIME		GENMASK(5, 3)
#define MAX77729_CHG_AUTO_SHIPMODE	BIT(6)
#define MAX77729_CHG_SYS_TRACK_DIS	BIT(7)

/* CHG_CNFG_04 */
#define MAX77729_CHG_CV_PRM		GENMASK(5, 0)

/* CHG_CNFG_05 */
#define MAX77729_CHG_B2SOVRC		GENMASK(3, 0)

/* CHG_CNFG_06 */
#define MAX77729_CHG_DIS_AICL		BIT(4)
#define MAX77729_CHG_CHGPROT		GENMASK(3, 2)
#define MAX77729_CHG_SLOWEST_LX		GENMASK(6, 5)
#define MAX77729_CHG_B2SOVRC_DTC	BIT(7)

/* CHG_CNFG_07 */
#define MAX77729_CHG_SHIPMODE		BIT(0)
#define MAX77729_CHG_FMBST		BIT(2)

/* CHG_CNFG_08 */
#define MAX77729_CHG_FSW		GENMASK(1, 0)

/* CHG_CNFG_09 */
#define MAX77729_CHG_CHGIN_LIM		GENMASK(6, 0)
#define MAX77729_CHG_EN			BIT(7)

/* CHG_CNFG_11 */
#define MAX77729_CHG_VBYPSET		GENMASK(6, 0)

/* CHG_CNFG_12 */
#define MAX77729_CHG_DISKIP		BIT(0)
#define MAX77729_CHG_VCHGIN_REG		GENMASK(4, 3)
#define MAX77729_CHG_CHGINSEL		BIT(5)
#define MAX77729_CHG_WCINSEL		BIT(6)

#define MAX77729_CHG_ILIM_MIN_UA	100000
#define MAX77729_CHG_ILIM_MAX_UA	3200000
#define MAX77729_CHG_ILIM_STEP_UA	25000
#define MAX77729_CHG_ILIM_DEFAULT_UA	500000
#define MAX77729_CHG_FCC_MIN_UA		100000
#define MAX77729_CHG_FCC_MAX_UA		3150000
#define MAX77729_CHG_FCC_STEP_UA	50000
#define MAX77729_AICL_STEP_UA		100000
#define MAX77729_AICL_MIN_UA		300000
#define MAX77729_AICL_DELAY_MS		100
#define MAX77729_CHG_CV_MAX_UV		4510000

#define MAX77729_CHG_PROT_UNLOCKED	0x3

static const unsigned int max77729_otg_ilim_table[] = {
	500000, 900000, 1200000, 1500000,
};

struct max77729_charger {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct regulator_dev *otg_rdev;
	struct delayed_work aicl_work;
	struct mutex lock;		/* protects mode, behaviour and re-init */

	unsigned int behaviour;
	bool otg_on;

	u32 float_voltage_uv;
	u32 max_fcc_ua;
	u32 term_current_ua;
	u32 topoff_time_min;
	u32 b2sovrc_ua;
	u32 b2sovrc_deglitch_ms;
	u32 fsw_hz;
	bool shutdown_shipmode;
};

/* ---------------- helpers ---------------- */

static int max77729_chg_get_ilim(struct max77729_charger *chg, int *ua)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, MAX77729_CHG_REG_CNFG_09, &val);
	if (ret)
		return ret;

	val = FIELD_GET(MAX77729_CHG_CHGIN_LIM, val);
	if (val <= 3)
		*ua = MAX77729_CHG_ILIM_MIN_UA;
	else
		*ua = (val + 1) * MAX77729_CHG_ILIM_STEP_UA;

	return 0;
}

static int max77729_chg_set_ilim(struct max77729_charger *chg, int ua)
{
	ua = clamp(ua, MAX77729_CHG_ILIM_MIN_UA, MAX77729_CHG_ILIM_MAX_UA);

	return regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_09,
				  MAX77729_CHG_CHGIN_LIM,
				  FIELD_PREP(MAX77729_CHG_CHGIN_LIM,
					     ua / MAX77729_CHG_ILIM_STEP_UA - 1));
}

static int max77729_chg_get_fcc(struct max77729_charger *chg, int *ua)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, MAX77729_CHG_REG_CNFG_02, &val);
	if (ret)
		return ret;

	val = FIELD_GET(MAX77729_CHG_CC, val);
	*ua = val <= 2 ? MAX77729_CHG_FCC_MIN_UA : val * MAX77729_CHG_FCC_STEP_UA;

	return 0;
}

static int max77729_chg_set_fcc(struct max77729_charger *chg, int ua)
{
	ua = clamp(ua, MAX77729_CHG_FCC_MIN_UA, MAX77729_CHG_FCC_MAX_UA);

	return regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_02,
				  MAX77729_CHG_CC,
				  FIELD_PREP(MAX77729_CHG_CC,
					     ua / MAX77729_CHG_FCC_STEP_UA));
}

/*
 * Float voltage: 4.00 V..4.20 V in 50 mV steps (0x00..0x04), then 10 mV
 * steps up to 4.51 V (0x23).
 */
static unsigned int max77729_cv_to_reg(unsigned int uv)
{
	unsigned int mv = uv / 1000;

	if (mv <= 4000)
		return 0;
	if (mv <= 4200)
		return (mv - 4000) / 50;
	if (mv >= 4500)
		return 0x23;

	return (mv - 4200) / 10 + 4;
}

static int max77729_reg_to_cv(unsigned int reg)
{
	if (reg <= 4)
		return 4000000 + reg * 50000;

	return 4200000 + (reg - 4) * 10000;
}

static int max77729_chg_set_float_voltage(struct max77729_charger *chg, unsigned int uv)
{
	return regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_04,
				  MAX77729_CHG_CV_PRM,
				  FIELD_PREP(MAX77729_CHG_CV_PRM, max77729_cv_to_reg(uv)));
}

static int max77729_chg_set_term_current(struct max77729_charger *chg, unsigned int ua)
{
	/* 150 mA .. 500 mA in 50 mA steps */
	ua = clamp(ua, 150000U, 500000U);

	return regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_03,
				  MAX77729_CHG_TO_ITH,
				  FIELD_PREP(MAX77729_CHG_TO_ITH, (ua - 150000) / 50000));
}

static int max77729_chg_set_topoff_time(struct max77729_charger *chg, unsigned int min)
{
	/* 0..70 minutes in 10 minute steps */
	min = min(min, 70U);

	return regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_03,
				  MAX77729_CHG_TO_TIME,
				  FIELD_PREP(MAX77729_CHG_TO_TIME, min / 10));
}

static int max77729_chg_set_b2sovrc(struct max77729_charger *chg)
{
	unsigned int val = 0;
	int ret;

	/* 0: disabled, otherwise 4.6 A (0x7) .. 6.2 A (0xf) in 200 mA steps */
	if (chg->b2sovrc_ua)
		val = 0x7 + (clamp(chg->b2sovrc_ua, 4600000U, 6200000U) - 4600000) / 200000;

	ret = regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_05,
				 MAX77729_CHG_B2SOVRC,
				 FIELD_PREP(MAX77729_CHG_B2SOVRC, val));
	if (ret)
		return ret;

	return regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_06,
				  MAX77729_CHG_B2SOVRC_DTC,
				  chg->b2sovrc_deglitch_ms == 100 ?
				  MAX77729_CHG_B2SOVRC_DTC : 0);
}

/* The chip can drop back to the locked state (e.g. after a surge) */
static int max77729_chg_hw_init(struct max77729_charger *chg);

static int max77729_chg_check_unlock(struct max77729_charger *chg)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, MAX77729_CHG_REG_CNFG_06, &val);
	if (ret)
		return ret;

	if (FIELD_GET(MAX77729_CHG_CHGPROT, val) == MAX77729_CHG_PROT_UNLOCKED)
		return 0;

	dev_warn(chg->dev, "charger registers locked, re-initializing\n");

	return max77729_chg_hw_init(chg);
}

/*
 * Compute CNFG_00.MODE from the OTG state and the requested charge behaviour:
 * - OTG on:        boost only (buck and charger off)
 * - AUTO:          buck + charger
 * - INHIBIT:       buck only, battery is not charged
 * - FORCE_DISCHARGE: everything off, battery supplies the system
 */
static int max77729_chg_apply_mode(struct max77729_charger *chg)
{
	unsigned int mode;

	if (chg->otg_on) {
		mode = MAX77729_CHG_MODE_OTG_ON;
	} else {
		switch (chg->behaviour) {
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE:
			mode = MAX77729_CHG_MODE_BUCK;
			break;
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE:
			mode = 0;
			break;
		default:
			mode = MAX77729_CHG_MODE_BUCK | MAX77729_CHG_MODE_CHG;
			break;
		}
	}

	return regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_00,
				  MAX77729_CHG_MODE,
				  FIELD_PREP(MAX77729_CHG_MODE, mode));
}

static int max77729_chg_hw_init(struct max77729_charger *chg)
{
	struct regmap *rm = chg->regmap;
	int ret;

	/* Unlock the protected registers and select the slowest LX slope */
	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_06,
				 MAX77729_CHG_CHGPROT | MAX77729_CHG_SLOWEST_LX |
				 MAX77729_CHG_DIS_AICL,
				 FIELD_PREP(MAX77729_CHG_CHGPROT, MAX77729_CHG_PROT_UNLOCKED) |
				 FIELD_PREP(MAX77729_CHG_SLOWEST_LX, 3));
	if (ret)
		return ret;

	ret = regmap_write(rm, MAX77729_CHG_REG_CNFG_01, MAX77729_CHG_CNFG_01_VAL);
	if (ret)
		return ret;

	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_02, MAX77729_CHG_OTG_ILIM,
				 FIELD_PREP(MAX77729_CHG_OTG_ILIM, 3));
	if (ret)
		return ret;

	/* System tracking off, top-off current/time */
	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_03,
				 MAX77729_CHG_SYS_TRACK_DIS | MAX77729_CHG_AUTO_SHIPMODE,
				 MAX77729_CHG_SYS_TRACK_DIS);
	if (ret)
		return ret;

	ret = max77729_chg_set_term_current(chg, chg->term_current_ua);
	if (ret)
		return ret;

	ret = max77729_chg_set_topoff_time(chg, chg->topoff_time_min);
	if (ret)
		return ret;

	ret = max77729_chg_set_float_voltage(chg, chg->float_voltage_uv);
	if (ret)
		return ret;

	if (chg->max_fcc_ua) {
		ret = max77729_chg_set_fcc(chg, chg->max_fcc_ua);
		if (ret)
			return ret;
	}

	ret = max77729_chg_set_b2sovrc(chg);
	if (ret)
		return ret;

	/* Boost mode possible in factory mode (vendor setting) */
	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_07,
				 MAX77729_CHG_FMBST | MAX77729_CHG_SHIPMODE,
				 MAX77729_CHG_FMBST);
	if (ret)
		return ret;

	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_08, MAX77729_CHG_FSW,
				 FIELD_PREP(MAX77729_CHG_FSW,
					    chg->fsw_hz == 3000000 ? 0 :
					    chg->fsw_hz == 2000000 ? 1 : 2));
	if (ret)
		return ret;

	/* Conservative input current limit, charge enable */
	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_09,
				 MAX77729_CHG_CHGIN_LIM | MAX77729_CHG_EN,
				 FIELD_PREP(MAX77729_CHG_CHGIN_LIM,
					    MAX77729_CHG_ILIM_DEFAULT_UA /
					    MAX77729_CHG_ILIM_STEP_UA - 1) |
				 MAX77729_CHG_EN);
	if (ret)
		return ret;

	/* VBYPSET = 5.0 V */
	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_11, MAX77729_CHG_VBYPSET, 0);
	if (ret)
		return ret;

	/* Wired input path, VCHGIN regulation 4.5 V, automatic skip mode */
	ret = regmap_update_bits(rm, MAX77729_CHG_REG_CNFG_12,
				 MAX77729_CHG_CHGINSEL | MAX77729_CHG_WCINSEL |
				 MAX77729_CHG_VCHGIN_REG | MAX77729_CHG_DISKIP,
				 MAX77729_CHG_CHGINSEL);
	if (ret)
		return ret;

	return max77729_chg_apply_mode(chg);
}

/* ---------------- power supply ---------------- */

static int max77729_chg_get_status(struct max77729_charger *chg)
{
	unsigned int ok, dtls, mode;

	if (regmap_read(chg->regmap, MAX77729_CHG_REG_INT_OK, &ok) ||
	    regmap_read(chg->regmap, MAX77729_CHG_REG_DETAILS_01, &dtls) ||
	    regmap_read(chg->regmap, MAX77729_CHG_REG_CNFG_00, &mode))
		return POWER_SUPPLY_STATUS_UNKNOWN;

	if (!(ok & MAX77729_CHG_CHGIN_OK))
		return POWER_SUPPLY_STATUS_DISCHARGING;

	switch (FIELD_GET(MAX77729_CHG_CHG_DTLS, dtls)) {
	case CHG_DTLS_PREQUAL:
	case CHG_DTLS_CC:
	case CHG_DTLS_CV:
	case CHG_DTLS_TOPOFF:
		return POWER_SUPPLY_STATUS_CHARGING;
	case CHG_DTLS_DONE:
		return POWER_SUPPLY_STATUS_FULL;
	case CHG_DTLS_TIMER_FAULT:
	case CHG_DTLS_SUSPEND:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	case CHG_DTLS_OFF:
	case CHG_DTLS_OFF_TEMP:
	case CHG_DTLS_OFF_WATCHDOG:
		return (mode & MAX77729_CHG_MODE_CHG) ?
			POWER_SUPPLY_STATUS_DISCHARGING :
			POWER_SUPPLY_STATUS_NOT_CHARGING;
	default:
		return POWER_SUPPLY_STATUS_UNKNOWN;
	}
}

static int max77729_chg_get_charge_type(struct max77729_charger *chg)
{
	unsigned int dtls;

	if (regmap_read(chg->regmap, MAX77729_CHG_REG_DETAILS_01, &dtls))
		return POWER_SUPPLY_CHARGE_TYPE_UNKNOWN;

	switch (FIELD_GET(MAX77729_CHG_CHG_DTLS, dtls)) {
	case CHG_DTLS_PREQUAL:
		return POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	case CHG_DTLS_CC:
	case CHG_DTLS_CV:
		return POWER_SUPPLY_CHARGE_TYPE_FAST;
	case CHG_DTLS_TOPOFF:
		return POWER_SUPPLY_CHARGE_TYPE_STANDARD;
	default:
		return POWER_SUPPLY_CHARGE_TYPE_NONE;
	}
}

static int max77729_chg_get_health(struct max77729_charger *chg)
{
	unsigned int d0, d1, ok;

	if (regmap_read(chg->regmap, MAX77729_CHG_REG_DETAILS_00, &d0) ||
	    regmap_read(chg->regmap, MAX77729_CHG_REG_DETAILS_01, &d1) ||
	    regmap_read(chg->regmap, MAX77729_CHG_REG_INT_OK, &ok))
		return POWER_SUPPLY_HEALTH_UNKNOWN;

	if (!(ok & MAX77729_CHG_BATP_OK) && (d0 & MAX77729_CHG_BATP_DTLS))
		return POWER_SUPPLY_HEALTH_NO_BATTERY;

	switch (FIELD_GET(MAX77729_CHG_BAT_DTLS, d1)) {
	case BAT_DTLS_NO_BATTERY:
		return POWER_SUPPLY_HEALTH_NO_BATTERY;
	case BAT_DTLS_DEAD:
		return POWER_SUPPLY_HEALTH_DEAD;
	case BAT_DTLS_OVERVOLTAGE:
		return POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	case BAT_DTLS_OVERCURRENT:
		return POWER_SUPPLY_HEALTH_OVERCURRENT;
	default:
		break;
	}

	if (!(ok & MAX77729_CHG_CHGIN_OK)) {
		switch (FIELD_GET(MAX77729_CHG_CHGIN_DTLS, d0)) {
		case CHGIN_DTLS_OVLO:
			return POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		default:
			break;
		}
	}

	if (FIELD_GET(MAX77729_CHG_CHG_DTLS, d1) == CHG_DTLS_OFF_TEMP)
		return POWER_SUPPLY_HEALTH_OVERHEAT;

	return POWER_SUPPLY_HEALTH_GOOD;
}

static const enum power_supply_property max77729_chg_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int max77729_chg_get_property(struct power_supply *psy,
				     enum power_supply_property psp,
				     union power_supply_propval *val)
{
	struct max77729_charger *chg = power_supply_get_drvdata(psy);
	unsigned int reg;
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = max77729_chg_get_status(chg);
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		ret = regmap_read(chg->regmap, MAX77729_CHG_REG_INT_OK, &reg);
		val->intval = !ret && (reg & MAX77729_CHG_CHGIN_OK);
		ret = 0;
		break;
	case POWER_SUPPLY_PROP_PRESENT: {
		unsigned int d0;

		ret = regmap_read(chg->regmap, MAX77729_CHG_REG_INT_OK, &reg);
		if (!ret)
			ret = regmap_read(chg->regmap, MAX77729_CHG_REG_DETAILS_00, &d0);
		if (!ret)
			val->intval = (reg & MAX77729_CHG_BATP_OK) ||
				      !(d0 & MAX77729_CHG_BATP_DTLS);
		break;
	}
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = max77729_chg_get_charge_type(chg);
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		scoped_guard(mutex, &chg->lock)
			val->intval = chg->behaviour;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = max77729_chg_get_health(chg);
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		ret = max77729_chg_get_fcc(chg, &val->intval);
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = chg->max_fcc_ua ?: MAX77729_CHG_FCC_MAX_UA;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		ret = regmap_read(chg->regmap, MAX77729_CHG_REG_CNFG_04, &reg);
		if (!ret)
			val->intval = max77729_reg_to_cv(FIELD_GET(MAX77729_CHG_CV_PRM, reg));
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		val->intval = chg->float_voltage_uv;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		ret = regmap_read(chg->regmap, MAX77729_CHG_REG_CNFG_03, &reg);
		if (!ret)
			val->intval = 150000 + FIELD_GET(MAX77729_CHG_TO_ITH, reg) * 50000;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = max77729_chg_get_ilim(chg, &val->intval);
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "MAX77729";
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Maxim Integrated";
		break;
	default:
		return -EINVAL;
	}

	return ret;
}

static int max77729_chg_set_property(struct power_supply *psy,
				     enum power_supply_property psp,
				     const union power_supply_propval *val)
{
	struct max77729_charger *chg = power_supply_get_drvdata(psy);
	int ret;

	guard(mutex)(&chg->lock);

	ret = max77729_chg_check_unlock(chg);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		switch (val->intval) {
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO:
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE:
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE:
			break;
		default:
			return -EINVAL;
		}
		chg->behaviour = val->intval;
		return max77729_chg_apply_mode(chg);
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		return max77729_chg_set_fcc(chg, min_t(int, val->intval,
						       chg->max_fcc_ua ?: MAX77729_CHG_FCC_MAX_UA));
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		if (val->intval > chg->float_voltage_uv)
			return -EINVAL;
		return max77729_chg_set_float_voltage(chg, val->intval);
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		return max77729_chg_set_term_current(chg, val->intval);
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = max77729_chg_set_ilim(chg, val->intval);
		if (!ret)
			mod_delayed_work(system_wq, &chg->aicl_work,
					 msecs_to_jiffies(MAX77729_AICL_DELAY_MS));
		return ret;
	default:
		return -EINVAL;
	}
}

static int max77729_chg_property_is_writeable(struct power_supply *psy,
					      enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		return 1;
	default:
		return 0;
	}
}

static const struct power_supply_desc max77729_charger_desc = {
	.name			= "max77729-charger",
	.type			= POWER_SUPPLY_TYPE_USB,
	.properties		= max77729_chg_props,
	.num_properties		= ARRAY_SIZE(max77729_chg_props),
	.get_property		= max77729_chg_get_property,
	.set_property		= max77729_chg_set_property,
	.property_is_writeable	= max77729_chg_property_is_writeable,
};

/* ---------------- OTG regulator ---------------- */

static int max77729_otg_enable(struct regulator_dev *rdev)
{
	struct max77729_charger *chg = rdev_get_drvdata(rdev);
	int ret;

	guard(mutex)(&chg->lock);

	ret = max77729_chg_check_unlock(chg);
	if (ret)
		return ret;

	chg->otg_on = true;
	ret = max77729_chg_apply_mode(chg);
	if (ret)
		chg->otg_on = false;

	return ret;
}

static int max77729_otg_disable(struct regulator_dev *rdev)
{
	struct max77729_charger *chg = rdev_get_drvdata(rdev);

	guard(mutex)(&chg->lock);

	chg->otg_on = false;

	return max77729_chg_apply_mode(chg);
}

static int max77729_otg_is_enabled(struct regulator_dev *rdev)
{
	struct max77729_charger *chg = rdev_get_drvdata(rdev);
	unsigned int mode;
	int ret;

	ret = regmap_read(chg->regmap, MAX77729_CHG_REG_CNFG_00, &mode);
	if (ret)
		return ret;

	return (mode & MAX77729_CHG_MODE_OTG_ON) == MAX77729_CHG_MODE_OTG_ON;
}

static const struct regulator_ops max77729_otg_ops = {
	.enable			= max77729_otg_enable,
	.disable		= max77729_otg_disable,
	.is_enabled		= max77729_otg_is_enabled,
	.set_current_limit	= regulator_set_current_limit_regmap,
	.get_current_limit	= regulator_get_current_limit_regmap,
};

static const struct regulator_desc max77729_otg_desc = {
	.name			= "usb-otg-vbus",
	.of_match		= of_match_ptr("usb-otg-vbus"),
	.regulators_node	= of_match_ptr("regulators"),
	.type			= REGULATOR_VOLTAGE,
	.owner			= THIS_MODULE,
	.ops			= &max77729_otg_ops,
	.fixed_uV		= 5000000,
	.n_voltages		= 1,
	.curr_table		= max77729_otg_ilim_table,
	.n_current_limits	= ARRAY_SIZE(max77729_otg_ilim_table),
	.csel_reg		= MAX77729_CHG_REG_CNFG_02,
	.csel_mask		= MAX77729_CHG_OTG_ILIM,
};

/* ---------------- interrupts ---------------- */

static irqreturn_t max77729_chg_irq(int irq, void *data)
{
	struct max77729_charger *chg = data;

	power_supply_changed(chg->psy);

	return IRQ_HANDLED;
}

static irqreturn_t max77729_chg_byp_irq(int irq, void *data)
{
	struct max77729_charger *chg = data;
	unsigned int dtls;

	if (regmap_read(chg->regmap, MAX77729_CHG_REG_DETAILS_02, &dtls))
		return IRQ_HANDLED;

	if (dtls & MAX77729_CHG_BYP_DTLS_OCP) {
		dev_warn(chg->dev, "bypass over-current\n");

		scoped_guard(mutex, &chg->lock) {
			if (chg->otg_on) {
				chg->otg_on = false;
				max77729_chg_apply_mode(chg);
			}
		}
		regulator_notifier_call_chain(chg->otg_rdev,
					      REGULATOR_EVENT_OVER_CURRENT, NULL);
	}

	return IRQ_HANDLED;
}

static irqreturn_t max77729_chg_aicl_irq(int irq, void *data)
{
	struct max77729_charger *chg = data;

	mod_delayed_work(system_wq, &chg->aicl_work,
			 msecs_to_jiffies(MAX77729_AICL_DELAY_MS));

	return IRQ_HANDLED;
}

/* Lower the input current limit step by step while the AICL loop is active */
static void max77729_chg_aicl_work(struct work_struct *work)
{
	struct max77729_charger *chg =
		container_of(work, struct max77729_charger, aicl_work.work);
	unsigned int ok;
	int ilim;

	guard(mutex)(&chg->lock);

	if (max77729_chg_check_unlock(chg))
		return;

	if (regmap_read(chg->regmap, MAX77729_CHG_REG_INT_OK, &ok) ||
	    (ok & MAX77729_CHG_AICL_OK) || !(ok & MAX77729_CHG_CHGIN_OK))
		return;

	if (max77729_chg_get_ilim(chg, &ilim) || ilim <= MAX77729_AICL_MIN_UA)
		return;

	ilim = max(ilim - MAX77729_AICL_STEP_UA, MAX77729_AICL_MIN_UA);
	if (max77729_chg_set_ilim(chg, ilim))
		return;

	dev_dbg(chg->dev, "AICL: input current limit lowered to %d uA\n", ilim);
	schedule_delayed_work(&chg->aicl_work, msecs_to_jiffies(MAX77729_AICL_DELAY_MS));
}

static const struct regmap_irq max77729_chg_irqs[] = {
	REGMAP_IRQ_REG_LINE(0, BITS_PER_BYTE),	/* BYP */
	REGMAP_IRQ_REG_LINE(1, BITS_PER_BYTE),	/* INP_LIMIT */
	REGMAP_IRQ_REG_LINE(2, BITS_PER_BYTE),	/* BATP */
	REGMAP_IRQ_REG_LINE(3, BITS_PER_BYTE),	/* BAT */
	REGMAP_IRQ_REG_LINE(4, BITS_PER_BYTE),	/* CHG */
	REGMAP_IRQ_REG_LINE(5, BITS_PER_BYTE),	/* WCIN */
	REGMAP_IRQ_REG_LINE(6, BITS_PER_BYTE),	/* CHGIN */
	REGMAP_IRQ_REG_LINE(7, BITS_PER_BYTE),	/* AICL */
};

static const struct regmap_irq_chip max77729_chg_irq_chip = {
	.name		= "max77729-charger",
	.status_base	= MAX77729_CHG_REG_INT,
	.mask_base	= MAX77729_CHG_REG_INT_MASK,
	.num_regs	= 1,
	.irqs		= max77729_chg_irqs,
	.num_irqs	= ARRAY_SIZE(max77729_chg_irqs),
};

enum {
	MAX77729_CHG_IRQ_BYP,
	MAX77729_CHG_IRQ_BATP = 2,
	MAX77729_CHG_IRQ_CHG = 4,
	MAX77729_CHG_IRQ_CHGIN = 6,
	MAX77729_CHG_IRQ_AICL,
};

static int max77729_chg_request_irq(struct max77729_charger *chg,
				    struct regmap_irq_chip_data *data,
				    int line, irq_handler_t handler, const char *name)
{
	int virq = regmap_irq_get_virq(data, line);

	if (virq < 0)
		return virq;

	return devm_request_threaded_irq(chg->dev, virq, NULL, handler,
					 IRQF_ONESHOT, name, chg);
}

/* ---------------- probe ---------------- */

static const struct regmap_config max77729_chg_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = MAX77729_CHG_REG_SAFEOUT_CTRL,
};

static void max77729_chg_parse_props(struct max77729_charger *chg)
{
	struct device *dev = chg->dev;
	struct power_supply_battery_info *info;

	chg->float_voltage_uv = 4200000;
	chg->term_current_ua = 250000;

	if (!power_supply_get_battery_info(chg->psy, &info)) {
		if (info->constant_charge_voltage_max_uv > 0)
			chg->float_voltage_uv = info->constant_charge_voltage_max_uv;
		else if (info->voltage_max_design_uv > 0)
			chg->float_voltage_uv = info->voltage_max_design_uv;

		if (info->constant_charge_current_max_ua > 0)
			chg->max_fcc_ua = info->constant_charge_current_max_ua;
		if (info->charge_term_current_ua > 0)
			chg->term_current_ua = info->charge_term_current_ua;

		power_supply_put_battery_info(chg->psy, info);
	}

	chg->float_voltage_uv = min(chg->float_voltage_uv, MAX77729_CHG_CV_MAX_UV);

	/* The vendor driver always programmed a 0 minute top-off timer */
	chg->topoff_time_min = 0;
	device_property_read_u32(dev, "maxim,topoff-time-minutes", &chg->topoff_time_min);

	/* Bat-to-sys over-current protection */
	chg->b2sovrc_ua = 4600000;
	device_property_read_u32(dev, "maxim,bat2sys-ocp-microamp", &chg->b2sovrc_ua);
	chg->b2sovrc_deglitch_ms = 6;
	device_property_read_u32(dev, "maxim,bat2sys-ocp-deglitch-ms",
				 &chg->b2sovrc_deglitch_ms);

	chg->fsw_hz = 1500000;
	device_property_read_u32(dev, "maxim,switching-frequency-hz", &chg->fsw_hz);

	chg->shutdown_shipmode = device_property_read_bool(dev, "maxim,shutdown-auto-shipmode");
}

static int max77729_chg_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct power_supply_config psy_cfg = {};
	struct regulator_config rcfg = {};
	struct regmap_irq_chip_data *irq_data;
	struct max77729_charger *chg;
	int ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->dev = dev;
	chg->behaviour = POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
	i2c_set_clientdata(i2c, chg);

	ret = devm_mutex_init(dev, &chg->lock);
	if (ret)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &chg->aicl_work, max77729_chg_aicl_work);
	if (ret)
		return ret;

	chg->regmap = devm_regmap_init_i2c(i2c, &max77729_chg_regmap_config);
	if (IS_ERR(chg->regmap))
		return dev_err_probe(dev, PTR_ERR(chg->regmap), "regmap init failed\n");

	psy_cfg.drv_data = chg;
	psy_cfg.fwnode = dev_fwnode(dev);
	chg->psy = devm_power_supply_register(dev, &max77729_charger_desc, &psy_cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy), "failed to register power supply\n");

	max77729_chg_parse_props(chg);

	scoped_guard(mutex, &chg->lock)
		ret = max77729_chg_hw_init(chg);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize charger\n");

	rcfg.dev = dev;
	rcfg.driver_data = chg;
	rcfg.regmap = chg->regmap;
	chg->otg_rdev = devm_regulator_register(dev, &max77729_otg_desc, &rcfg);
	if (IS_ERR(chg->otg_rdev))
		return dev_err_probe(dev, PTR_ERR(chg->otg_rdev),
				     "failed to register OTG regulator\n");

	if (i2c->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing interrupt\n");

	ret = devm_regmap_add_irq_chip(dev, chg->regmap, i2c->irq, IRQF_ONESHOT, 0,
				       &max77729_chg_irq_chip, &irq_data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add IRQ chip\n");

	ret = max77729_chg_request_irq(chg, irq_data, MAX77729_CHG_IRQ_CHGIN,
				       max77729_chg_irq, "chgin");
	if (!ret)
		ret = max77729_chg_request_irq(chg, irq_data, MAX77729_CHG_IRQ_CHG,
					       max77729_chg_irq, "chg");
	if (!ret)
		ret = max77729_chg_request_irq(chg, irq_data, MAX77729_CHG_IRQ_BATP,
					       max77729_chg_irq, "batp");
	if (!ret)
		ret = max77729_chg_request_irq(chg, irq_data, MAX77729_CHG_IRQ_BYP,
					       max77729_chg_byp_irq, "bypass");
	if (!ret)
		ret = max77729_chg_request_irq(chg, irq_data, MAX77729_CHG_IRQ_AICL,
					       max77729_chg_aicl_irq, "aicl");
	if (ret)
		return dev_err_probe(dev, ret, "failed to request interrupts\n");

	return 0;
}

static void max77729_chg_shutdown(struct i2c_client *i2c)
{
	struct max77729_charger *chg = i2c_get_clientdata(i2c);

	guard(mutex)(&chg->lock);

	/* Buck only, charger off, conservative input limit, wired path */
	chg->otg_on = false;
	chg->behaviour = POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
	max77729_chg_apply_mode(chg);
	max77729_chg_set_ilim(chg, MAX77729_CHG_ILIM_DEFAULT_UA);
	regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_12,
			   MAX77729_CHG_CHGINSEL | MAX77729_CHG_WCINSEL,
			   MAX77729_CHG_CHGINSEL | MAX77729_CHG_WCINSEL);

	/* Auto ship mode works below 2.6 V and avoids draining the battery */
	if (chg->shutdown_shipmode)
		regmap_update_bits(chg->regmap, MAX77729_CHG_REG_CNFG_03,
				   MAX77729_CHG_AUTO_SHIPMODE, MAX77729_CHG_AUTO_SHIPMODE);
}

static const struct of_device_id max77729_chg_of_match[] = {
	{ .compatible = "maxim,max77729-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, max77729_chg_of_match);

static struct i2c_driver max77729_charger_driver = {
	.driver = {
		.name		= "max77729-charger",
		.of_match_table	= max77729_chg_of_match,
	},
	.probe = max77729_chg_probe,
	.shutdown = max77729_chg_shutdown,
};
module_i2c_driver(max77729_charger_driver);

MODULE_DESCRIPTION("Maxim MAX77729 battery charger driver");
MODULE_LICENSE("GPL");
