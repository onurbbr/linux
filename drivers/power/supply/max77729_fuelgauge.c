// SPDX-License-Identifier: GPL-2.0
/*
 * Fuel gauge driver for the Maxim MAX77729 (ModelGauge m5)
 *
 * Ported from the Xiaomi/Maxim vendor driver (Redmi Note 11, "spes").
 *
 * The fuel gauge lives behind its own I2C address (0x36) and uses 16-bit
 * little-endian registers. A custom battery model (48 words) plus a list of
 * "selected" registers can be supplied through the device tree and is
 * programmed into the gauge after a power-on reset or when the stored design
 * parameters do not match.
 *
 * Dropped compared to the vendor driver (all Samsung/Xiaomi user space
 * glue with no mainline equivalent): lost-SoC compensation, dynamic
 * capacity scaling, SoC decimal reporting, shutdown-delay emulation, JIG
 * handling, CISD counters, the DS28E16 authentication hooks, the sysfs
 * register dump and the periodic "adaptation workaround" (it needs a
 * fg_reset_wa_data property that the spes device tree does not provide).
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>

/* Registers (16 bit words) */
#define MAX77729_FG_STATUS		0x00
#define MAX77729_FG_VALRT_TH		0x01
#define MAX77729_FG_TALRT_TH		0x02
#define MAX77729_FG_SALRT_TH		0x03
#define MAX77729_FG_REMCAP_REP		0x05
#define MAX77729_FG_SOCREP		0x06
#define MAX77729_FG_TEMP		0x08
#define MAX77729_FG_VCELL		0x09
#define MAX77729_FG_CURRENT		0x0a
#define MAX77729_FG_AVGCURRENT		0x0b
#define MAX77729_FG_FULLCAP		0x10
#define MAX77729_FG_TTE			0x11
#define MAX77729_FG_QRTABLE10		0x12
#define MAX77729_FG_CYCLES		0x17
#define MAX77729_FG_DESIGNCAP		0x18
#define MAX77729_FG_AVGVCELL		0x19
#define MAX77729_FG_CONFIG		0x1d
#define MAX77729_FG_TTF			0x20
#define MAX77729_FG_QRTABLE20		0x22
#define MAX77729_FG_LEARNCFG		0x28
#define MAX77729_FG_FILTERCFG		0x29
#define MAX77729_FG_MISCCFG		0x2b
#define MAX77729_FG_VEMPTY		0x3a
#define MAX77729_FG_FSTAT		0x3d
#define MAX77729_FG_CONVGCFG		0x49
#define MAX77729_FG_COMMSTAT		0x60
#define MAX77729_FG_MODEL_UNLOCK1	0x62
#define MAX77729_FG_MODEL_UNLOCK2	0x63
#define MAX77729_FG_MODEL_BASE		0x80
#define MAX77729_FG_DATAVER		0xb2
#define MAX77729_FG_CONFIG2		0xbb
#define MAX77729_FG_VFOCV		0xfb
#define MAX77729_FG_MAX_REG		0xff

/* STATUS */
#define MAX77729_FG_STATUS_POR		BIT(1)
#define MAX77729_FG_STATUS_BST		BIT(3)
/* Imn, Imx, dSOCi and the latched Vmn/Tmn/Smn/Bi/Vmx/Tmx/Smx/Br alerts */
#define MAX77729_FG_STATUS_ALERTS	(BIT(2) | BIT(6) | BIT(7) | GENMASK(15, 8))
/* Threshold alerts which stay asserted while the condition holds */
#define MAX77729_FG_STATUS_THRESH	(BIT(2) | BIT(6) | GENMASK(15, 8))

/* CONFIG */
#define MAX77729_FG_CONFIG_AEN		BIT(2)
#define MAX77729_FG_CONFIG_ETHRM	BIT(4)
#define MAX77729_FG_CONFIG_TEN		BIT(8)

/* CONFIG2 */
#define MAX77729_FG_CONFIG2_LDMDL	BIT(5)
#define MAX77729_FG_CONFIG2_DSOCEN	BIT(7)
#define MAX77729_FG_CONFIG2_MASK_INIT	(GENMASK(3, 0) | BIT(5))

/* LEARNCFG / MISCCFG / FSTAT */
#define MAX77729_FG_LEARNCFG_BIT2	BIT(2)
#define MAX77729_FG_MISCCFG_SRC_MASK	GENMASK(1, 0)
#define MAX77729_FG_FSTAT_DNR		BIT(0)

#define MAX77729_FG_MODEL_WORDS		48
#define MAX77729_FG_MODEL_UNLOCK1_VAL	0x0059
#define MAX77729_FG_MODEL_UNLOCK2_VAL	0x00c4
#define MAX77729_FG_MODEL_RETRIES	10

#define MAX77729_FG_DEFAULT_RSENSE_UOHM	2000
#define MAX77729_FG_DEFAULT_ALERT_UV	2800000
#define MAX77729_FG_REARM_MS		10000

#define MAX77729_FG_BATTERY_ID_UNKNOWN	(-1)

struct max77729_fg_reg_val {
	u16 addr;
	u16 data;
};

/* Battery specific parameters taken from a "battery-models" child node */
struct max77729_fg_model {
	u32 v_empty;
	u32 design_cap;
	u32 data_ver;
	u16 words[MAX77729_FG_MODEL_WORDS];
	struct max77729_fg_reg_val *regs;
	unsigned int num_regs;
};

struct max77729_fg {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct power_supply_battery_info *bat_info;
	struct delayed_work rearm_work;
	struct mutex lock;		/* protects qrtable state / alert config */

	struct max77729_fg_model *model;
	int battery_id;
	u32 rsense_uohm;
	u32 alert_soc;
	u32 alert_uv;
	int qr_range;
};

/*
 * Temperature dependent QRTABLE10/20 values. The vendor driver hardcodes
 * these (they are only valid for its "battery 1" profile). The ranges are
 * T > 0 C, -10 C < T <= 0 C and T <= -10 C.
 */
static const struct {
	u16 qr10;
	u16 qr20;
} max77729_fg_qrtable[] = {
	{ 0x5000, 0x2280 },
	{ 0x5808, 0x2800 },
	{ 0x600f, 0x3000 },
};

static const enum power_supply_property max77729_fg_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_TECHNOLOGY,
};

static const struct regmap_config max77729_fg_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.val_format_endian = REGMAP_ENDIAN_LITTLE,
	.max_register = MAX77729_FG_MAX_REG,
	.cache_type = REGCACHE_NONE,
};

/* Convert a raw register value to µAh (LSB = 5 µVh / Rsense) */
static s64 max77729_fg_cap_uah(struct max77729_fg *fg, u32 raw)
{
	return div_u64((u64)raw * 5000000, fg->rsense_uohm);
}

/* Convert a raw signed register value to µA (LSB = 1.5625 µV / Rsense) */
static s64 max77729_fg_cur_ua(struct max77729_fg *fg, s16 raw)
{
	return div_s64((s64)raw * 1562500, fg->rsense_uohm);
}

/* VCELL style registers: 78.125 µV per LSB */
static int max77729_fg_volt_uv(u32 raw)
{
	return div_u64((u64)raw * 78125, 1000);
}

static int max77729_fg_battery_present(struct max77729_fg *fg, int *present)
{
	unsigned int status;
	int ret;

	ret = regmap_read(fg->regmap, MAX77729_FG_STATUS, &status);
	if (ret)
		return ret;

	*present = !(status & MAX77729_FG_STATUS_BST);

	return 0;
}

/* Update QRTABLE registers when the temperature range changes. */
static int max77729_fg_update_qrtable(struct max77729_fg *fg, int temp_deci_c)
{
	int range, ret;

	if (temp_deci_c > 0)
		range = 0;
	else if (temp_deci_c > -100)
		range = 1;
	else
		range = 2;

	guard(mutex)(&fg->lock);

	if (range == fg->qr_range)
		return 0;

	ret = regmap_write(fg->regmap, MAX77729_FG_QRTABLE10,
			   max77729_fg_qrtable[range].qr10);
	if (ret)
		return ret;

	ret = regmap_write(fg->regmap, MAX77729_FG_QRTABLE20,
			   max77729_fg_qrtable[range].qr20);
	if (ret)
		return ret;

	fg->qr_range = range;

	return 0;
}

static int max77729_fg_read_temp(struct max77729_fg *fg, int *temp_deci_c)
{
	unsigned int raw;
	int ret;

	ret = regmap_read(fg->regmap, MAX77729_FG_TEMP, &raw);
	if (ret)
		return ret;

	/* 1/256 degree C per LSB, signed */
	*temp_deci_c = ((s16)raw * 10) / 256;

	return max77729_fg_update_qrtable(fg, *temp_deci_c);
}

static int max77729_fg_read_capacity(struct max77729_fg *fg, int *capacity)
{
	unsigned int raw;
	int ret, soc;

	ret = regmap_read(fg->regmap, MAX77729_FG_SOCREP, &raw);
	if (ret)
		return ret;

	/* 0.01 % units */
	soc = (raw * 100) >> 8;

	/* The vendor driver rounds 99.5 % and above up to 100 % */
	*capacity = soc >= 9950 ? 100 : soc / 100;

	return 0;
}

static int max77729_fg_write_model(struct max77729_fg *fg)
{
	struct max77729_fg_model *m = fg->model;
	struct regmap *map = fg->regmap;
	unsigned int val;
	int i, retry, ret;

	/*
	 * Wait for the gauge to finish its own initialisation (FSTAT.DNR).
	 * The vendor driver waited a single 10 ms; poll for a bit longer.
	 */
	ret = regmap_read_poll_timeout(map, MAX77729_FG_FSTAT, val,
				       !(val & MAX77729_FG_FSTAT_DNR),
				       10000, 1000000);
	if (ret)
		dev_warn(fg->dev, "gauge data not ready, loading model anyway\n");

	for (retry = 0; retry < MAX77729_FG_MODEL_RETRIES; retry++) {
		ret = regmap_write(map, MAX77729_FG_MODEL_UNLOCK1,
				   MAX77729_FG_MODEL_UNLOCK1_VAL);
		if (ret)
			return ret;
		ret = regmap_write(map, MAX77729_FG_MODEL_UNLOCK2,
				   MAX77729_FG_MODEL_UNLOCK2_VAL);
		if (ret)
			return ret;

		usleep_range(10000, 11000);

		for (i = 0; i < MAX77729_FG_MODEL_WORDS; i++) {
			ret = regmap_write(map, MAX77729_FG_MODEL_BASE + i,
					   m->words[i]);
			if (ret)
				return ret;
		}

		for (i = 0; i < MAX77729_FG_MODEL_WORDS; i++) {
			ret = regmap_read(map, MAX77729_FG_MODEL_BASE + i, &val);
			if (ret)
				return ret;
			if (val != m->words[i])
				break;
		}

		if (i == MAX77729_FG_MODEL_WORDS)
			break;
	}

	if (retry == MAX77729_FG_MODEL_RETRIES)
		dev_warn(fg->dev, "battery model verification failed\n");

	/* Lock the model area again */
	ret = regmap_write(map, MAX77729_FG_MODEL_UNLOCK1, 0);
	if (ret)
		return ret;
	ret = regmap_write(map, MAX77729_FG_MODEL_UNLOCK2, 0);
	if (ret)
		return ret;

	msleep(350);

	for (i = 0; i < m->num_regs; i++) {
		ret = regmap_write(map, m->regs[i].addr, m->regs[i].data);
		if (ret)
			return ret;
		ret = regmap_read(map, m->regs[i].addr, &val);
		if (ret)
			return ret;
		if (val != m->regs[i].data)
			dev_warn(fg->dev, "reg 0x%02x: wrote 0x%04x, read 0x%04x\n",
				 m->regs[i].addr, m->regs[i].data, val);
	}

	/* Refresh the gauge with the new model and wait for it to finish */
	ret = regmap_set_bits(map, MAX77729_FG_CONFIG2, MAX77729_FG_CONFIG2_LDMDL);
	if (ret)
		return ret;

	ret = regmap_read_poll_timeout(map, MAX77729_FG_CONFIG2, val,
				       !(val & MAX77729_FG_CONFIG2_LDMDL),
				       100000, 1000000);
	if (ret)
		dev_warn(fg->dev, "model refresh did not complete\n");

	/* Clear the power-on-reset flag */
	return regmap_clear_bits(map, MAX77729_FG_STATUS, MAX77729_FG_STATUS_POR);
}

static int max77729_fg_model_load(struct max77729_fg *fg)
{
	struct max77729_fg_model *m = fg->model;
	struct regmap *map = fg->regmap;
	unsigned int val;
	bool force_update = false;
	int ret;

	ret = regmap_set_bits(map, MAX77729_FG_LEARNCFG, MAX77729_FG_LEARNCFG_BIT2);
	if (ret)
		return ret;

	if (!m)
		return 0;

	ret = regmap_read(map, MAX77729_FG_VEMPTY, &val);
	if (ret)
		return ret;
	if (val != m->v_empty)
		force_update = true;

	ret = regmap_read(map, MAX77729_FG_DESIGNCAP, &val);
	if (ret)
		return ret;
	if (val != m->design_cap)
		force_update = true;

	/* An unidentified battery is never force-updated, as in the vendor driver */
	if (fg->battery_id == MAX77729_FG_BATTERY_ID_UNKNOWN)
		force_update = false;

	ret = regmap_read(map, MAX77729_FG_STATUS, &val);
	if (ret)
		return ret;

	if ((val & MAX77729_FG_STATUS_POR) || force_update) {
		dev_info(fg->dev, "loading battery model (POR=%d, mismatch=%d)\n",
			 !!(val & MAX77729_FG_STATUS_POR), force_update);
		ret = max77729_fg_write_model(fg);
		if (ret)
			return ret;
	} else {
		dev_dbg(fg->dev, "gauge already holds the battery model\n");
	}

	ret = regmap_read(map, MAX77729_FG_DATAVER, &val);
	if (!ret && val != m->data_ver)
		dev_warn(fg->dev, "model data version mismatch (0x%x != 0x%x)\n",
			 val, m->data_ver);

	/* Hidden-register tuning done by the vendor driver after every probe */
	ret = regmap_write(map, MAX77729_FG_COMMSTAT, 0x0080);
	if (ret)
		return ret;
	ret = regmap_write(map, MAX77729_FG_CONVGCFG, 0x3141);
	if (ret)
		return ret;
	ret = regmap_write(map, MAX77729_FG_COMMSTAT, 0x0000);
	if (ret)
		return ret;
	ret = regmap_write(map, MAX77729_FG_MISCCFG, 0x38f0);
	if (ret)
		return ret;

	return regmap_write(map, MAX77729_FG_FILTERCFG, 0xcea6);
}

static int max77729_fg_init_config(struct max77729_fg *fg)
{
	unsigned int cfg2;
	int ret;

	ret = regmap_read(fg->regmap, MAX77729_FG_CONFIG2, &cfg2);
	if (ret)
		return ret;

	if ((cfg2 & GENMASK(3, 0)) != 5) {
		cfg2 &= ~(MAX77729_FG_CONFIG2_MASK_INIT);
		cfg2 |= 5;
	}
	cfg2 |= MAX77729_FG_CONFIG2_DSOCEN;

	ret = regmap_write(fg->regmap, MAX77729_FG_CONFIG2, cfg2);
	if (ret)
		return ret;

	/* Temperature comes from the gauge's own thermistor input */
	return regmap_update_bits(fg->regmap, MAX77729_FG_CONFIG,
				  MAX77729_FG_CONFIG_TEN | MAX77729_FG_CONFIG_ETHRM,
				  MAX77729_FG_CONFIG_ETHRM);
}

static int max77729_fg_alert_init(struct max77729_fg *fg)
{
	struct regmap *map = fg->regmap;
	int ret;

	/* Use RepSOC for the SOC alert */
	ret = regmap_clear_bits(map, MAX77729_FG_MISCCFG, MAX77729_FG_MISCCFG_SRC_MASK);
	if (ret)
		return ret;

	/* Voltage alert: min = threshold in 20 mV units, max disabled */
	ret = regmap_write(map, MAX77729_FG_VALRT_TH,
			   0xff00 | min(fg->alert_uv / 20000, 0xffu));
	if (ret)
		return ret;

	/* SOC alert: min = threshold in percent, max disabled */
	ret = regmap_write(map, MAX77729_FG_SALRT_TH,
			   0xff00 | min(fg->alert_soc, 0xffu));
	if (ret)
		return ret;

	/* Temperature alert disabled */
	ret = regmap_write(map, MAX77729_FG_TALRT_TH, 0x7f80);
	if (ret)
		return ret;

	return regmap_set_bits(map, MAX77729_FG_CONFIG, MAX77729_FG_CONFIG_AEN);
}

static void max77729_fg_rearm_work(struct work_struct *work)
{
	struct max77729_fg *fg = container_of(work, struct max77729_fg,
					      rearm_work.work);
	int ret;

	ret = max77729_fg_alert_init(fg);
	if (ret)
		dev_err(fg->dev, "failed to re-arm alerts: %d\n", ret);
}

static irqreturn_t max77729_fg_irq_thread(int irq, void *data)
{
	struct max77729_fg *fg = data;
	unsigned int status;
	int ret;

	ret = regmap_read(fg->regmap, MAX77729_FG_STATUS, &status);
	if (ret || !(status & MAX77729_FG_STATUS_ALERTS))
		return IRQ_HANDLED;

	/*
	 * Threshold alerts re-trigger on every gauge update while the
	 * condition holds. Stop alerting for a while, like the vendor driver
	 * did, and re-arm from a delayed work.
	 */
	if (status & MAX77729_FG_STATUS_THRESH) {
		regmap_clear_bits(fg->regmap, MAX77729_FG_CONFIG, MAX77729_FG_CONFIG_AEN);
		schedule_delayed_work(&fg->rearm_work,
				      msecs_to_jiffies(MAX77729_FG_REARM_MS));
	}

	regmap_clear_bits(fg->regmap, MAX77729_FG_STATUS, MAX77729_FG_STATUS_ALERTS);

	power_supply_changed(fg->psy);

	return IRQ_HANDLED;
}

static int max77729_fg_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct max77729_fg *fg = power_supply_get_drvdata(psy);
	unsigned int raw;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		return max77729_fg_battery_present(fg, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = regmap_read(fg->regmap, MAX77729_FG_VCELL, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_volt_uv(raw);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_AVG:
		ret = regmap_read(fg->regmap, MAX77729_FG_AVGVCELL, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_volt_uv(raw);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		ret = regmap_read(fg->regmap, MAX77729_FG_VFOCV, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_volt_uv(raw);
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = regmap_read(fg->regmap, MAX77729_FG_CURRENT, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_cur_ua(fg, (s16)raw);
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		ret = regmap_read(fg->regmap, MAX77729_FG_AVGCURRENT, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_cur_ua(fg, (s16)raw);
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = max77729_fg_read_capacity(fg, &val->intval);
		if (ret)
			return ret;
		/* The vendor driver refreshed the QRTABLE on every SoC read */
		return max77729_fg_read_temp(fg, &raw);
	case POWER_SUPPLY_PROP_TEMP:
		return max77729_fg_read_temp(fg, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		ret = regmap_read(fg->regmap, MAX77729_FG_REMCAP_REP, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_cap_uah(fg, raw);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		ret = regmap_read(fg->regmap, MAX77729_FG_FULLCAP, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_cap_uah(fg, raw);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (fg->bat_info && fg->bat_info->charge_full_design_uah > 0) {
			val->intval = fg->bat_info->charge_full_design_uah;
			return 0;
		}
		ret = regmap_read(fg->regmap, MAX77729_FG_DESIGNCAP, &raw);
		if (ret)
			return ret;
		val->intval = max77729_fg_cap_uah(fg, raw);
		return 0;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		ret = regmap_read(fg->regmap, MAX77729_FG_CYCLES, &raw);
		if (ret)
			return ret;
		val->intval = raw / 100;
		return 0;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW:
	case POWER_SUPPLY_PROP_TIME_TO_FULL_NOW:
		ret = regmap_read(fg->regmap,
				  psp == POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW ?
				  MAX77729_FG_TTE : MAX77729_FG_TTF, &raw);
		if (ret)
			return ret;
		if (raw == 0xffff)
			return -ENODATA;
		/* 5.625 s per LSB */
		val->intval = (raw * 5625) / 1000;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		if (fg->bat_info &&
		    fg->bat_info->technology != POWER_SUPPLY_TECHNOLOGY_UNKNOWN)
			val->intval = fg->bat_info->technology;
		else
			val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO;
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc max77729_fg_desc = {
	.name = "max77729-fuelgauge",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = max77729_fg_props,
	.num_properties = ARRAY_SIZE(max77729_fg_props),
	.get_property = max77729_fg_get_property,
};

/*
 * Pick the "battery-models" child matching the detected battery. When the
 * battery could not be identified the first child is used, which mirrors the
 * vendor behaviour of falling back to its profile 1.
 */
static int max77729_fg_parse_model(struct max77729_fg *fg)
{
	struct device *dev = fg->dev;
	struct fwnode_handle *selected = NULL;
	struct fwnode_handle *first = NULL;
	struct max77729_fg_model *m;
	u32 id, *tmp;
	int count, ret, i;

	struct fwnode_handle *models __free(fwnode_handle) =
		device_get_named_child_node(dev, "battery-models");
	if (!models)
		return 0;

	fwnode_for_each_available_child_node_scoped(models, child) {
		if (!first)
			first = fwnode_handle_get(child);
		if (fg->battery_id != MAX77729_FG_BATTERY_ID_UNKNOWN &&
		    !fwnode_property_read_u32(child, "maxim,battery-id", &id) &&
		    id == fg->battery_id) {
			selected = fwnode_handle_get(child);
			break;
		}
	}

	if (!selected && fg->battery_id == MAX77729_FG_BATTERY_ID_UNKNOWN) {
		selected = first;
		first = NULL;
	}
	fwnode_handle_put(first);

	if (!selected) {
		dev_warn(dev, "no battery model for battery id %d\n", fg->battery_id);
		return 0;
	}

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m) {
		fwnode_handle_put(selected);
		return -ENOMEM;
	}

	ret = fwnode_property_read_u32(selected, "maxim,v-empty-raw", &m->v_empty);
	if (!ret)
		ret = fwnode_property_read_u32(selected, "maxim,design-capacity-raw",
					       &m->design_cap);
	if (ret) {
		ret = dev_err_probe(dev, ret, "missing v-empty/design-capacity\n");
		goto out;
	}

	if (fwnode_property_read_u32(selected, "maxim,data-version", &m->data_ver))
		m->data_ver = 0xff;

	count = fwnode_property_count_u32(selected, "maxim,model-data");
	if (count != MAX77729_FG_MODEL_WORDS) {
		ret = dev_err_probe(dev, -EINVAL, "maxim,model-data needs %d words\n",
				    MAX77729_FG_MODEL_WORDS);
		goto out;
	}

	tmp = kcalloc(MAX77729_FG_MODEL_WORDS, sizeof(*tmp), GFP_KERNEL);
	if (!tmp) {
		ret = -ENOMEM;
		goto out;
	}
	ret = fwnode_property_read_u32_array(selected, "maxim,model-data", tmp,
					     MAX77729_FG_MODEL_WORDS);
	if (!ret)
		for (i = 0; i < MAX77729_FG_MODEL_WORDS; i++)
			m->words[i] = tmp[i];
	kfree(tmp);
	if (ret)
		goto out;

	count = fwnode_property_count_u32(selected, "maxim,selected-regs");
	if (count > 0) {
		if (count % 2) {
			ret = dev_err_probe(dev, -EINVAL,
					    "maxim,selected-regs needs <addr data> pairs\n");
			goto out;
		}

		tmp = kcalloc(count, sizeof(*tmp), GFP_KERNEL);
		m->regs = devm_kcalloc(dev, count / 2, sizeof(*m->regs), GFP_KERNEL);
		if (!tmp || !m->regs) {
			kfree(tmp);
			ret = -ENOMEM;
			goto out;
		}

		ret = fwnode_property_read_u32_array(selected, "maxim,selected-regs",
						     tmp, count);
		if (!ret) {
			m->num_regs = count / 2;
			for (i = 0; i < m->num_regs; i++) {
				m->regs[i].addr = tmp[2 * i];
				m->regs[i].data = tmp[2 * i + 1];
			}
		}
		kfree(tmp);
		if (ret)
			goto out;
	}

	fg->model = m;
	ret = 0;
out:
	fwnode_handle_put(selected);

	return ret;
}

static int max77729_fg_detect_battery_id(struct max77729_fg *fg)
{
	struct gpio_desc *gpio;
	u32 id;

	fg->battery_id = MAX77729_FG_BATTERY_ID_UNKNOWN;

	/* 0: BAT_ID pulled low, 1: BAT_ID open (vendor semantics) */
	gpio = devm_gpiod_get_optional(fg->dev, "maxim,battery-id", GPIOD_IN);
	if (IS_ERR(gpio))
		return dev_err_probe(fg->dev, PTR_ERR(gpio), "battery-id gpio\n");
	if (gpio) {
		fg->battery_id = gpiod_get_value_cansleep(gpio);
		return 0;
	}

	if (!device_property_read_u32(fg->dev, "maxim,battery-id", &id))
		fg->battery_id = id;

	return 0;
}

static void max77729_fg_put_battery_info(void *data)
{
	struct max77729_fg *fg = data;

	power_supply_put_battery_info(fg->psy, fg->bat_info);
}

static int max77729_fg_probe(struct i2c_client *client)
{
	struct power_supply_config psycfg = { };
	struct device *dev = &client->dev;
	struct max77729_fg *fg;
	unsigned int val;
	int ret;

	fg = devm_kzalloc(dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;

	fg->dev = dev;
	fg->qr_range = -1;
	i2c_set_clientdata(client, fg);

	ret = devm_mutex_init(dev, &fg->lock);
	if (ret)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &fg->rearm_work, max77729_fg_rearm_work);
	if (ret)
		return ret;

	fg->rsense_uohm = MAX77729_FG_DEFAULT_RSENSE_UOHM;
	device_property_read_u32(dev, "maxim,rsense-micro-ohms", &fg->rsense_uohm);
	if (!fg->rsense_uohm)
		return dev_err_probe(dev, -EINVAL, "invalid sense resistor value\n");

	fg->alert_uv = MAX77729_FG_DEFAULT_ALERT_UV;
	device_property_read_u32(dev, "maxim,fuel-alert-microvolt", &fg->alert_uv);
	fg->alert_soc = 0;
	device_property_read_u32(dev, "maxim,fuel-alert-soc-percent", &fg->alert_soc);

	fg->regmap = devm_regmap_init_i2c(client, &max77729_fg_regmap_config);
	if (IS_ERR(fg->regmap))
		return dev_err_probe(dev, PTR_ERR(fg->regmap), "regmap init failed\n");

	ret = regmap_read(fg->regmap, MAX77729_FG_STATUS, &val);
	if (ret)
		return dev_err_probe(dev, ret, "gauge not responding\n");

	ret = max77729_fg_detect_battery_id(fg);
	if (ret)
		return ret;

	ret = max77729_fg_parse_model(fg);
	if (ret)
		return ret;

	ret = max77729_fg_model_load(fg);
	if (ret)
		return dev_err_probe(dev, ret, "failed to load battery model\n");

	ret = max77729_fg_init_config(fg);
	if (ret)
		return dev_err_probe(dev, ret, "failed to configure gauge\n");

	ret = max77729_fg_alert_init(fg);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set up alerts\n");

	psycfg.drv_data = fg;
	psycfg.fwnode = dev_fwnode(dev);

	fg->psy = devm_power_supply_register(dev, &max77729_fg_desc, &psycfg);
	if (IS_ERR(fg->psy))
		return dev_err_probe(dev, PTR_ERR(fg->psy), "failed to register psy\n");

	/* Optional: describes the cell (full design capacity, technology) */
	ret = power_supply_get_battery_info(fg->psy, &fg->bat_info);
	if (ret) {
		if (ret != -ENODEV && ret != -ENOENT)
			dev_warn(dev, "battery info unavailable: %d\n", ret);
		fg->bat_info = NULL;
	} else {
		ret = devm_add_action_or_reset(dev, max77729_fg_put_battery_info, fg);
		if (ret)
			return ret;
	}

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						max77729_fg_irq_thread,
						IRQF_ONESHOT, "max77729-fg", fg);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request alert irq\n");
	}

	return 0;
}

static int max77729_fg_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);

	if (client->irq > 0)
		enable_irq_wake(client->irq);

	return 0;
}

static int max77729_fg_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);

	if (client->irq > 0)
		disable_irq_wake(client->irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(max77729_fg_pm_ops, max77729_fg_suspend,
				max77729_fg_resume);

static const struct of_device_id max77729_fg_of_match[] = {
	{ .compatible = "maxim,max77729-fg" },
	{ }
};
MODULE_DEVICE_TABLE(of, max77729_fg_of_match);

static const struct i2c_device_id max77729_fg_id[] = {
	{ "max77729-fg" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, max77729_fg_id);

static struct i2c_driver max77729_fg_driver = {
	.driver = {
		.name = "max77729-fg",
		.of_match_table = max77729_fg_of_match,
		.pm = pm_sleep_ptr(&max77729_fg_pm_ops),
	},
	.probe = max77729_fg_probe,
	.id_table = max77729_fg_id,
};
module_i2c_driver(max77729_fg_driver);

MODULE_DESCRIPTION("Maxim MAX77729 ModelGauge m5 fuel gauge driver");
MODULE_LICENSE("GPL");
