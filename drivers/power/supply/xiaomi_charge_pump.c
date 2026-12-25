// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi charge-pump charging policy
 *
 * These boards charge through a 2:1 charge pump (SC8551 on most units,
 * LN8000 on others) alongside an ordinary buck charger (BQ25890).
 * The pump is a fixed divider with no output regulation: the battery side
 * sees half of VBUS.  Putting current into the battery therefore means
 * keeping VBUS at roughly twice the battery voltage, which is only possible
 * when the USB-C source speaks PPS.
 *
 * This driver runs the same state machine the vendor firmware runs: it
 * negotiates a PPS contract near twice the battery voltage, closes the buck,
 * starts the pump, and then walks VBUS up as the battery fills, watching the
 * pump's own fault and alarm bits.  When the battery reaches its target it
 * steps aside again and lets the buck finish the constant-voltage stage.
 *
 * Everything here is derived from Xiaomi's drivers/power/supply/
 * pd_policy_manager.c as shipped with the spes source drop (kernel 4.19),
 * reduced to what mainline offers:
 *
 *   - the Qualcomm tcpc API is replaced by mainline TCPM, driven through the
 *     tcpm-source-psy power supply (online / voltage_now / current_now);
 *   - the pmic-voter FCC taper writes the buck's constant_charge_current
 *     directly instead of going through a votable;
 *   - the second pump, the MAXIM/SYV charger-IC split, the IIO channels and
 *     the MIUI netlink notifications are gone, because this platform has no
 *     such hardware.
 *
 * A failed negotiation, a disappearing supply, thermal trouble or any fault
 * bit leaves the pump off and the buck in charge, which is the safe state the
 * phone boots in.
 */

#include <crypto/hash.h>
#include <crypto/sha2.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/usb/tcpm.h>
#include <linux/workqueue.h>

/* How often the state machine re-reads the pump while it is running. */
#define CP_WORK_INTERVAL_MS		300
/*
 * A PPS sink has to renew its Request at least every 10 s (tPPSRequest),
 * otherwise the source is allowed to hard reset and drop VBUS.  Renew well
 * inside that window even when voltage and current have not changed.
 */
#define CP_PPS_RENEW_MS			1000

/* After giving up, wait this long before trying the pump again. */
#define CP_RETRY_DELAY_MS		5000
#define CP_RETRY_DELAY_LONG_MS		60000

/* One tuning step of the PPS voltage, and how many steps may go wrong. */
#define CP_TUNE_STEP_MV			20
#define CP_TUNE_MAX_TRIES		30

/* VBUS is asked for at 2 * Vbat plus this much, to make current flow. */
#define CP_BUS_VOLT_INIT_UP_MV		400

/* Acceptable window around the requested VBUS before leaving the tune loop. */
#define CP_TUNE_TOL_LOW_MV		50
#define CP_TUNE_TOL_HIGH_MV		200

/* Enter the taper stage this far below the target, and leave it after this
 * many consecutive ticks of it.
 */
#define CP_TAPER_VOL_HYS_MV		80
#define CP_TAPER_TIMEOUT		10

/* How close to the target counts as "at the target" for the bus-current
 * taper, and how many ticks between two 100 mA reductions.
 */
#define CP_BQ_TAPER_HYS_MV		10
#define CP_IBUS_CHANGE_TIMEOUT		5

/* The first ten seconds after the pump starts ramp five times as fast. */
#define CP_QUICK_RAISE_INTERVAL_NS	(10ULL * NSEC_PER_SEC)

/* Give up on the pump above this die temperature. */
#define CP_DIE_TEMP_LIMIT		110

/*
 * While the pump is idle the state machine still has to watch the battery
 * temperature, so it wakes up once in a while instead of only on a power
 * supply notification.
 */
#define CP_IDLE_INTERVAL_MS		5000

/*
 * JEITA derating.  The vendor firmware runs an eighteen-step current table
 * driven by the battery temperature; mainline bq25890 only has the chip's own
 * NTC trip points, which sit far above anything the cell should see while
 * charging.  The four steps below are the ones that clamp at or below our own
 * ceiling, taken from nopmi_chg_jeita.c in the spes drop:
 *
 *   below  0 C    charging off
 *    0 -  5 C     950 mA
 *    5 - 10 C    2400 mA
 *   10 - 48 C    no derating
 *   48 - 60 C    2350 mA
 *   above 60 C    charging off
 *
 * CP_JEITA_HYST_DECIC is the margin (in 0.1 C) that has to be cleared before
 * the limit is lifted again, so a cell sitting on a boundary does not toggle.
 */
#define CP_JEITA_HYST_DECIC		10

/*
 * The pump is a fixed 2:1 divider with no output regulation of its own, so
 * the only thing keeping the battery inside its voltage window is this
 * policy running.  Cap it on charge level as well as on voltage: the vendor
 * firmware enables its fast path below 95 % and the hardware ceiling is the
 * same 4.40 V, but stopping earlier costs a few minutes and removes the tail
 * of the charge, which is where a cell heats up the most.
 */
#define CP_MAX_CAPACITY_DEFAULT		80

/*
 * The charge pump chips do not share a property set: the SC8551 exposes the
 * SC_* vendor block, while the LN8000 only has the standard properties and
 * reports the input side through them.  Remember which one we bound to.
 */
enum cp_chip {
	CP_CHIP_SC8551,
	CP_CHIP_LN8000,
};

/* Defaults, overridable from the device tree.  These are the values the
 * vendor device tree carries.
 */
#define CP_FV_MAX_DEFAULT_UV		4400000
#define CP_MIN_VBAT_DEFAULT_UV		3500000
#define CP_BUS_CURR_MAX_DEFAULT_UA	3000000
#define CP_TAPER_CURRENT_DEFAULT_UA	2300000
/*
 * Battery-side fast-charge current in the vendor policy.  With VBUS limited
 * to 3 A on the input side of a 2:1 divider this is the current the battery
 * would see; the bus-current loop is what actually regulates.
 */
#define CP_BATT_FAST_CHG_CURR_MA	5980
/* Ceiling on a PPS request until the source reports its own range. */
#define CP_APDO_MAX_DEFAULT_MV		9000
/*
 * Even when the source offers an 11 V APDO, stay at 10 V: at 2:1 that is
 * already 5 V on the cell, and the extra volt only raises the fault energy.
 */
#define CP_APDO_MAX_MV			10000
/* Independent of the pump bus limit: the buck gets the whole PD contract. */
#define CP_BUCK_INPUT_MAX_MA		3000

/*
 * Xiaomi's fast-charge adapters hide their PPS APDOs behind a UVDM
 * challenge/response exchange on SVID 0x2717.  The key and command payload
 * below are the ones the stock batterysecret daemon uses for the 33 W
 * adapter (product id 0xa478), recovered from its binary and confirmed
 * against a live capture.  Authentication only makes the adapter advertise
 * its APDOs; the PPS contract itself stays ordinary USB PD.
 */
#define CP_XM_SVID			0x2717
#define CP_XM_PID			0xa478

static const u8 cp_xm_auth_key[32] = {
	0x45, 0x54, 0xea, 0x90, 0x7f, 0xc3, 0x25, 0x0d,
	0x20, 0x78, 0xbd, 0x62, 0x77, 0xd6, 0xcf, 0x0c,
	0xb8, 0x23, 0xe6, 0x22, 0x58, 0xd0, 0x87, 0x37,
	0x8a, 0xf2, 0x9c, 0x46, 0x6b, 0x10, 0x10, 0x26,
};

/* cmd 4 ("session seed") payload, observed on the wire as working. */
static const u32 cp_xm_cmd4_payload[4] = {
	0x09604eb9, 0xad37e17b, 0xd6b2a4f2, 0xa3515984,
};

/* The pump is only allowed in this battery temperature window (0.1 C). */
#define CP_TEMP_MIN_DECIC		100
#define CP_TEMP_MAX_DECIC		480
#define CP_TEMP_HYST_DECIC		20

/*
 * Below this the source has not agreed to anything worth respecting: the TCPM
 * reports the 500 mA USB default until a contract is in place, and writing
 * that into the buck would cap charging at 0.5 A for the whole session.
 */
#define CP_MIN_SRC_CURR_MA		1000

/*
 * The pump is a fixed 2:1 divider, so the most the battery may ever see is
 * VBUS/2.  Twice the float voltage plus the tuning headroom is the highest
 * request that can still be safe, and anything above it only heats the cell.
 * This is a hard ceiling on top of the source's own limit: the APDO says what
 * the adapter is willing to give, this says what the battery can take.
 */
#define CP_VBUS_CEILING_MV(cp)						\
	min((cp)->apdo_max_mv,						\
	    (cp)->fv_max_mv * 2 + CP_BUS_VOLT_INIT_UP_MV)

/* sc8551 fault bits, see sc8551_reg.h. */
#define CP_FAULT_BAT_OVP		BIT(0)
#define CP_FAULT_BAT_OCP		BIT(1)
#define CP_FAULT_BUS_OVP		BIT(2)
#define CP_FAULT_BUS_OCP		BIT(3)
#define CP_FAULT_BAT_THERM		BIT(4)
#define CP_FAULT_BUS_THERM		BIT(5)
#define CP_FAULT_DIE_THERM		BIT(6)

/* sc8551 alarm bits.  The first six mirror the fault bits. */
#define CP_ALARM_BAT_OCP		BIT(1)
#define CP_ALARM_BUS_OVP		BIT(2)
#define CP_ALARM_BUS_OCP		BIT(3)

/* sc8551 register 0x0A, the VBUS error comparators. */
#define CP_VBUS_ERRORLO_SHIFT		5
#define CP_VBUS_ERRORHI_SHIFT		4

/* Values of the tcpm-source-psy "online" property. */
#define CP_TCPM_FIXED_ONLINE		1
#define CP_TCPM_PPS_ONLINE		2

enum cp_state {
	CP_STATE_IDLE,
	CP_STATE_ENTRY,
	CP_STATE_ENTER_PUMP,
	CP_STATE_TUNE_VBUS,
	CP_STATE_START_PUMP,
	CP_STATE_RUN,
	CP_STATE_EXIT,
};

enum cp_algo_ret {
	CP_ALGO_OK,
	CP_ALGO_TAPER_DONE,
	CP_ALGO_OTHER_FAULT,
	CP_ALGO_THERM_FAULT,
	CP_ALGO_CHG_DISABLED,
};

/*
 * struct cp_status - one snapshot of the charging chain
 *
 * The pump readings are in the units its driver reports: millivolts,
 * milliamps and degrees Celsius.  The battery current comes from the fuel
 * gauge in microamps, so it is scaled here.
 */
struct cp_status {
	int vbat_mv;
	int capacity;
	int ibat_ma;
	int temp_decic;
	bool temp_valid;
	int vbus_mv;
	int ibus_ma;
	int die_temp;
	u32 fault;
	u32 alarm;
	u32 vbus_error;
	int src_curr_ma;
	int src_online;
	bool pump_on;
	bool buck_on;
};

struct cp_dev {
	struct device *dev;
	struct power_supply *pump_psy;
	struct power_supply *bms_psy;
	struct power_supply *buck_psy;
	struct power_supply *tcpm_psy;

	struct notifier_block psy_nb;
	struct workqueue_struct *wq;
	struct delayed_work work;
	struct mutex lock;		/* serialises the state machine */

	/* Device tree configuration, scaled to mV / mA at probe time. */
	int fv_max_mv;
	int min_vbat_mv;
	int bus_curr_max_ma;
	int taper_current_ma;
	int max_capacity;
	int iin_written_ua;

	enum cp_chip chip;

	enum cp_state state;
	struct cp_status st;

	int request_voltage_mv;
	int request_current_ma;
	int apdo_max_mv;

	int tune_tries;
	int taper_timer;
	int ibus_taper_timer;
	int fcc_taper_ma;

	bool pps_active;
	ktime_t pps_last_request;
	bool recovering;
	bool stop_buck;
	bool suspended;
	/* Set once the adapter has been found to offer no PPS APDO, so the
	 * same fact is not logged on every retry. */
	bool warned_no_pps;

	/*
	 * Set once the policy has decided that the pump in this board is one
	 * it must not drive.  Kept so the message is printed a single time and
	 * the workqueue stops rescheduling itself.
	 */
	bool bypassed;

	/* Opt-in from the device tree, off unless the board asks for it. */
	bool ln8000_ok;
	/* 0 = not tried, 1 = authenticated, 2 = not a known Xiaomi adapter. */
	unsigned int xm_auth_state;
	/* Hysteresis state for the battery temperature window. */
	bool cp_temp_ok;
	/* Last current the temperature derating applied, 0 = never. */
	bool jeita_active;
	int jeita_limit_ma;
	ktime_t pump_start;
	unsigned long retry_at;
};

static int cp_psy_get(struct power_supply *psy,
		      enum power_supply_property prop, int *out)
{
	union power_supply_propval val = { 0 };
	int ret;

	if (!psy)
		return -ENODEV;

	ret = power_supply_get_property(psy, prop, &val);
	if (ret)
		return ret;

	*out = val.intval;
	return 0;
}

static int cp_psy_set(struct power_supply *psy,
		      enum power_supply_property prop, int value)
{
	union power_supply_propval val = { .intval = value };

	if (!psy)
		return -ENODEV;

	return power_supply_set_property(psy, prop, &val);
}

struct cp_find_tcpm {
	char name[64];
};

static int cp_match_tcpm(struct power_supply *psy, void *data)
{
	struct cp_find_tcpm *find = data;

	if (strstarts(psy->desc->name, "tcpm-source-psy-")) {
		strscpy(find->name, psy->desc->name, sizeof(find->name));
		return 1;
	}

	return 0;
}

/*
 * The USB-C port's supply is named after its i2c address
 * (tcpm-source-psy-2-004e), which is not something to hardcode here.  Find
 * it by prefix, then take a refcount on it by name so the pointer stays
 * valid.
 */
static struct power_supply *cp_find_tcpm_psy(void)
{
	struct cp_find_tcpm find = { };

	power_supply_for_each_psy(&find, cp_match_tcpm);
	if (!find.name[0])
		return NULL;

	return power_supply_get_by_name(find.name);
}

/*
 * Whether the policy may drive the pump this board carries.
 *
 * The LN8000 speaks only the standard power supply properties: it has no
 * fault or alarm block, so the short-circuits in cp_tune_step() would never
 * fire, and the driver it binds to neither stops the pump on suspend nor runs
 * its watchdog.  Until those are fixed the policy stays out of the way on
 * those boards and lets the buck charge on its own - which is exactly what
 * happens on a plain USB supply, so nothing is lost and nothing can go
 * wrong.  A board that wants the policy anyway can say so in its device tree
 * with "xiaomi,cp-enable-on-ln8000".
 */
static bool cp_policy_applies(struct cp_dev *cp)
{
	if (cp->chip == CP_CHIP_SC8551)
		return true;

	return cp->ln8000_ok;
}

static int cp_resolve_psys(struct cp_dev *cp)
{
	int val;

	if (!cp->pump_psy)
		cp->pump_psy = power_supply_get_by_name("sc8551-standalone");
	if (!cp->pump_psy)
		cp->pump_psy = power_supply_get_by_name("ln8000_master");
	if (!cp->pump_psy)
		cp->pump_psy = power_supply_get_by_name("ln8000_standalone");
	if (!cp->bms_psy)
		cp->bms_psy = power_supply_get_by_name("bms");
	if (!cp->buck_psy)
		cp->buck_psy = power_supply_get_by_name("bq25890-charger-0");
	if (!cp->tcpm_psy)
		cp->tcpm_psy = cp_find_tcpm_psy();

	if (!cp->pump_psy || !cp->bms_psy || !cp->buck_psy || !cp->tcpm_psy)
		return -EPROBE_DEFER;

	/*
	 * Only the SC8551 answers the vendor block.  Probing the property once
	 * is enough and tells us how to talk to the pump from here on.
	 */
	if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_SC_BUS_VOLTAGE, &val))
		cp->chip = CP_CHIP_SC8551;
	else
		cp->chip = CP_CHIP_LN8000;

	return 0;
}

static int cp_update_status(struct cp_dev *cp)
{
	struct cp_status *st = &cp->st;
	int val, ret;

	/*
	 * Battery voltage and state of charge come from the fuel gauge on both
	 * boards: it is the only source that is wired up and always present.
	 * Reading them is mandatory -- a state machine that runs on a stale or
	 * zero battery voltage could hold the pump on far too long -- so a
	 * failed read aborts the tick.
	 */
	ret = cp_psy_get(cp->bms_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val);
	if (ret)
		return ret;
	st->vbat_mv = val / 1000;

	ret = cp_psy_get(cp->bms_psy, POWER_SUPPLY_PROP_CAPACITY, &val);
	if (ret)
		return ret;
	st->capacity = val;

	/*
	 * The battery current is the sum of both charging paths, which is what
	 * the loops want, so it also comes from the gauge.
	 */
	st->ibat_ma = 0;
	if (!cp_psy_get(cp->bms_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &val))
		st->ibat_ma = val / 1000;

	/*
	 * Battery temperature in 0.1 C, used by the derating and the pump
	 * temperature gate below.  A failed read is recorded explicitly; the
	 * pump then refuses to run rather than assuming a safe temperature.
	 */
	st->temp_decic = 0;
	st->temp_valid = false;
	if (!cp_psy_get(cp->bms_psy, POWER_SUPPLY_PROP_TEMP, &val)) {
		st->temp_decic = val;
		st->temp_valid = true;
	}

	/* Pump telemetry: the two chips do not share a property set. */
	st->vbus_mv = 0;
	st->ibus_ma = 0;
	st->die_temp = 0;
	st->fault = 0;
	st->alarm = 0;
	st->vbus_error = 0;
	st->pump_on = false;

	if (cp->chip == CP_CHIP_SC8551) {
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_SC_BUS_VOLTAGE,
				&val))
			st->vbus_mv = val;
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_SC_BUS_CURRENT,
				&val))
			st->ibus_ma = val;
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_SC_DIE_TEMPERATURE,
				&val))
			st->die_temp = val;
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_SC_FAULT_STATUS,
				&val))
			st->fault = val;
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_SC_ALARM_STATUS,
				&val))
			st->alarm = val;
		if (!cp_psy_get(cp->pump_psy,
				POWER_SUPPLY_PROP_SC_VBUS_ERROR_STATUS, &val))
			st->vbus_error = val;
		if (!cp_psy_get(cp->pump_psy,
				POWER_SUPPLY_PROP_CHARGING_ENABLED, &val))
			st->pump_on = val;
	} else {
		/*
		 * The LN8000 reports input voltage, input current and its die
		 * temperature and nothing else: no fault or alarm register is
		 * exposed, so the loops have to run without them and the
		 * protection is the voltage ceiling and the buck.
		 */
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW,
				&val))
			st->vbus_mv = val;
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_CURRENT_NOW,
				&val))
			st->ibus_ma = val;
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_TEMP, &val))
			st->die_temp = val;
		if (!cp_psy_get(cp->pump_psy, POWER_SUPPLY_PROP_ONLINE, &val))
			st->pump_on = val;
	}

	st->buck_on = false;
	if (!cp_psy_get(cp->buck_psy, POWER_SUPPLY_PROP_ONLINE, &val))
		st->buck_on = val;

	if (!cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_ONLINE, &val))
		cp->pps_active = (val == CP_TCPM_PPS_ONLINE);

	/* What the source has agreed to deliver, needed for the buck input. */
	st->src_curr_ma = 0;
	if (!cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_CURRENT_MAX, &val))
		st->src_curr_ma = val / 1000;

	st->src_online = 0;
	if (!cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_ONLINE, &val))
		st->src_online = val;

	/*
	 * While PPS is active TCPM reports the source APDO's maximum
	 * voltage, which is where our VBUS ceiling comes from.  Outside PPS
	 * VOLTAGE_MAX is just the fixed contract voltage, so keep the
	 * conservative default until PPS is really up.
	 */
	if (cp->pps_active) {
		if (!cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_VOLTAGE_MAX,
				&val) && val / 1000 >= 5000)
			cp->apdo_max_mv = min(val / 1000, CP_APDO_MAX_MV);
	} else {
		cp->apdo_max_mv = CP_APDO_MAX_DEFAULT_MV;
	}

	return 0;
}

static bool cp_vbus_low(struct cp_dev *cp)
{
	return ((cp->st.vbus_error >> CP_VBUS_ERRORLO_SHIFT) & 1);
}

static bool cp_vbus_high(struct cp_dev *cp)
{
	return ((cp->st.vbus_error >> CP_VBUS_ERRORHI_SHIFT) & 1);
}

static void cp_buck_enable(struct cp_dev *cp, bool enable)
{
	cp_psy_set(cp->buck_psy, POWER_SUPPLY_PROP_ONLINE, enable ? 1 : 0);
}

/*
 * Returns the error so the caller can react: a pump that would not turn off
 * is a safety problem, not a cosmetic one.
 */
static int cp_pump_enable(struct cp_dev *cp, bool enable)
{
	enum power_supply_property prop = cp->chip == CP_CHIP_SC8551 ?
		POWER_SUPPLY_PROP_CHARGING_ENABLED : POWER_SUPPLY_PROP_ONLINE;
	int val;

	/*
	 * On SC8551, PRESENT=1 re-runs the chip init sequence, so do it
	 * before enabling the pump, never while it is running.  That gives
	 * the part its protection and ADC setup from the device tree before
	 * it is allowed to switch.
	 */
	if (enable && cp->chip == CP_CHIP_SC8551) {
		if (cp_psy_set(cp->pump_psy, POWER_SUPPLY_PROP_PRESENT, 1))
			return -EIO;
	}

	if (cp_psy_set(cp->pump_psy, prop, enable ? 1 : 0))
		return -EIO;

	/* Read the state back: the LN8000 in particular ignores writes. */
	val = -1;
	if (cp_psy_get(cp->pump_psy, prop, &val))
		return -EIO;
	if (!!val != enable)
		return -EIO;

	return 0;
}

/*
 * Ask the source for a PPS contract.  The order matters: TCPM refuses a new
 * voltage while PPS is not active, and refuses a contract whose power is
 * below what the port already promised, so the current goes up before the
 * voltage.  TCPM returns -EAGAIN until the port is ready to accept a request.
 */
static int cp_tcpm_retry_set(struct cp_dev *cp,
			     enum power_supply_property prop, int value,
			     bool allow_einval)
{
	int ret = 0, tries;

	for (tries = 0; tries < 20; tries++) {
		ret = cp_psy_set(cp->tcpm_psy, prop, value);
		if (!ret)
			break;
		if (ret != -EAGAIN && !(allow_einval && ret == -EINVAL))
			return ret;
		usleep_range(2000, 5000);
	}

	return ret;
}

/*
 * Ask the source for a PPS contract.  Every write to CURRENT_NOW and
 * VOLTAGE_NOW makes TCPM run a full POWER_NEGOTIATION AMS, and back-to-back
 * requests overlap badly (the adapter eventually answers a stray Accept in
 * SNK_READY, which TCPM turns into a soft reset that cuts VBUS).  Read the
 * current contract first and only send a request when something actually
 * changed; the steady-state tick then sends nothing at all.
 */
static int cp_pps_request(struct cp_dev *cp, int mv, int ma)
{
	int cur_uv = 0, cur_ua = 0;
	bool wrote = false, renew;
	int ret;

	if (!cp->st.src_online)
		return -ENODEV;

	if (!cp->tcpm_psy)
		return -ENODEV;

	if (!cp->pps_active) {
		ret = cp_psy_set(cp->tcpm_psy, POWER_SUPPLY_PROP_ONLINE,
				 CP_TCPM_PPS_ONLINE);
		if (ret)
			return ret;
		cp->pps_active = true;

		/* Learn the APDO range as soon as PPS is selected. */
		cur_uv = 0;
		if (!cp_psy_get(cp->tcpm_psy,
				POWER_SUPPLY_PROP_VOLTAGE_MAX, &cur_uv) &&
		    cur_uv / 1000 >= 5000) {
			cp->apdo_max_mv = min(cur_uv / 1000,
					      CP_APDO_MAX_MV);
			cur_uv = 0;
		}
	}

	/*
	 * The source may have lowered its limits since the last request (for
	 * example by sending fresh Source_Caps after a thermal event).  Clip
	 * what we ask for to what the port currently says it can give, so a
	 * reduced contract keeps the pump running at the lower current
	 * instead of failing every retry with -EINVAL.
	 */
	{
		int val;

		if (!cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_CURRENT_MAX,
				&val) && val > 0)
			ma = min(ma, val / 1000);
		if (!cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_VOLTAGE_MAX,
				&val) && val > 0) {
			mv = min(mv, val / 1000);
			if (val / 1000 >= 5000)
				cp->apdo_max_mv = min(val / 1000,
						      CP_APDO_MAX_MV);
		}
		cp->request_current_ma = ma;
	}

	mv = min(mv, cp->apdo_max_mv);

	renew = !cp->pps_last_request ||
		ktime_ms_delta(ktime_get(), cp->pps_last_request) >=
		CP_PPS_RENEW_MS;

	if (cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &cur_ua) ||
	    cur_ua / 1000 != ma) {
		ret = cp_tcpm_retry_set(cp, POWER_SUPPLY_PROP_CURRENT_NOW,
					ma * 1000, false);
		if (ret)
			return ret;
		wrote = true;
	}

	if (cp_psy_get(cp->tcpm_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &cur_uv) ||
	    cur_uv / 1000 != mv) {
		ret = cp_tcpm_retry_set(cp, POWER_SUPPLY_PROP_VOLTAGE_NOW,
					mv * 1000, true);
		if (ret)
			return ret;
		wrote = true;
	}

	/*
	 * Nothing changed, but the PPS contract is only valid for the
	 * source's request timeout.  Send the same voltage again to renew
	 * the Request before that timeout expires.
	 */
	if (!wrote && renew) {
		ret = cp_tcpm_retry_set(cp, POWER_SUPPLY_PROP_VOLTAGE_NOW,
					mv * 1000, true);
		if (ret)
			return ret;
		wrote = true;
	}

	if (wrote)
		cp->pps_last_request = ktime_get();

	return 0;
}

static void cp_set_fastcharge_mode(struct cp_dev *cp, bool enable)
{
	if (cp->bms_psy)
		cp_psy_set(cp->bms_psy, POWER_SUPPLY_PROP_FASTCHARGE_MODE,
			   enable ? 1 : 0);
}

/*
 * Returns 0 when the port is back on a fixed contract (or was never on PPS).
 * The caller must not assume PPS is gone when this fails.
 */
static int cp_pps_exit(struct cp_dev *cp)
{
	int ret;

	if (!cp->tcpm_psy || !cp->pps_active)
		return 0;

	/*
	 * Back to a fixed contract.  TCPM then re-picks the best fixed PDO,
	 * at most 9 V here.  The caller has already stopped the pump.
	 */
	ret = cp_psy_set(cp->tcpm_psy, POWER_SUPPLY_PROP_ONLINE,
			 CP_TCPM_FIXED_ONLINE);
	if (!ret) {
		cp->pps_active = false;
		cp->pps_last_request = 0;
	}

	return ret;
}

static void cp_set_state(struct cp_dev *cp, enum cp_state state);

/*
 * Bring the charging chain back to the state the phone boots in.  The pump
 * must be confirmed off before returning to a fixed PDO or turning the buck
 * on: at 9 V a 2:1 divider would put close to 4.5 V on a cell that may be
 * far below that, and the buck would make it worse.
 */
static void cp_safe_exit(struct cp_dev *cp)
{
	int ret = 0;

	if (cp->pump_psy)
		ret = cp_pump_enable(cp, false);
	if (ret) {
		dev_err(cp->dev, "pump refused to stop, keeping buck off\n");
		cp->stop_buck = true;
		return;
	}

	cp_pps_exit(cp);
	cp_set_fastcharge_mode(cp, false);
	cp->stop_buck = false;
	cp->recovering = false;
	cp_set_state(cp, CP_STATE_IDLE);
	cp_buck_enable(cp, true);
}

/* All of the following run with cp->lock held. */

static void cp_set_state(struct cp_dev *cp, enum cp_state state)
{
	dev_dbg(cp->dev, "state %d -> %d (vbat %d mV, vbus %d mV, ibat %d mA)\n",
		cp->state, state, cp->st.vbat_mv, cp->st.vbus_mv,
		cp->st.ibat_ma);
	cp->state = state;
}

static bool cp_battery_temp_ok(struct cp_dev *cp)
{
	int temp = cp->st.temp_decic;

	if (!cp->st.temp_valid)
		return false;

	/* Coming back needs the hysteresis margin; leaving does not. */
	if (cp->cp_temp_ok) {
		if (temp < CP_TEMP_MIN_DECIC - CP_TEMP_HYST_DECIC ||
		    temp > CP_TEMP_MAX_DECIC + CP_TEMP_HYST_DECIC)
			cp->cp_temp_ok = false;
	} else {
		if (temp >= CP_TEMP_MIN_DECIC &&
		    temp <= CP_TEMP_MAX_DECIC)
			cp->cp_temp_ok = true;
	}

	return cp->cp_temp_ok;
}

static bool cp_thermal_ok(struct cp_dev *cp)
{
	/*
	 * The pump's own BAT/BUS thermistor monitors are enabled in the DT
	 * and can report a fault, but the vendor policy also gates the pump
	 * on the fuel gauge's battery temperature (10..48 C).  The buck
	 * keeps its wider JEITA range while the pump is off.
	 */
	if (cp->st.fault & (CP_FAULT_DIE_THERM | CP_FAULT_BAT_THERM |
			    CP_FAULT_BUS_THERM))
		return false;

	if (!cp_battery_temp_ok(cp))
		return false;

	return cp->st.die_temp < CP_DIE_TEMP_LIMIT;
}

static bool cp_has_fault(struct cp_dev *cp)
{
	return cp->st.fault & (CP_FAULT_BAT_OVP | CP_FAULT_BAT_OCP |
			       CP_FAULT_BUS_OVP | CP_FAULT_BUS_OCP);
}

/*
 * The tuning loop, lifted from the vendor driver: three proportional loops
 * (battery voltage, battery current, bus current) plus a hardware-alarm
 * loop, and the smallest of them decides the next step.  Everything is in
 * units of one CP_TUNE_STEP_MV.
 */
static enum cp_algo_ret cp_tune_step(struct cp_dev *cp)
{
	int ibus_limit = cp->fcc_taper_ma / 2;
	int ibus_total = cp->st.ibus_ma;
	int step_vbat = 0, step_ibat = 0, step_ibus = 0;
	int sw_steps, hw_steps, steps;
	int diff_ibat, diff_ibus;
	u64 delta;

	if (cp->st.fault & CP_FAULT_BAT_THERM)
		return CP_ALGO_THERM_FAULT;

	if (!cp_thermal_ok(cp))
		return CP_ALGO_CHG_DISABLED;

	if (cp_has_fault(cp))
		return CP_ALGO_OTHER_FAULT;

	if (!cp->st.pump_on && (cp_vbus_low(cp) || cp_vbus_high(cp)))
		return CP_ALGO_CHG_DISABLED;

	/* Pull the bus-current limit down once the battery nears its target. */
	if (cp->st.vbat_mv > cp->fv_max_mv - CP_BQ_TAPER_HYS_MV) {
		if (cp->ibus_taper_timer++ > CP_IBUS_CHANGE_TIMEOUT) {
			cp->ibus_taper_timer = 0;
			ibus_limit -= 100;
			if (!cp->jeita_active &&
			    cp->fcc_taper_ma - 200 >= 2000)
				cp->fcc_taper_ma -= 200;
		}
	} else {
		cp->ibus_taper_timer = 0;
	}

	if (cp->st.vbat_mv > cp->fv_max_mv)
		step_vbat = -1;
	else if (cp->st.vbat_mv < cp->fv_max_mv - 10)
		step_vbat = 1;

	if (cp->st.ibat_ma < cp->fcc_taper_ma)
		step_ibat = 1;
	else if (cp->st.ibat_ma > cp->fcc_taper_ma + 100)
		step_ibat = -1;

	if (ibus_total < ibus_limit - 130)
		step_ibus = 1;
	else if (ibus_total > ibus_limit - 80)
		step_ibus = -1;

	sw_steps = min(min(step_vbat, step_ibus), step_ibat);

	if (cp->st.alarm & (CP_ALARM_BAT_OCP | CP_ALARM_BUS_OCP |
			    CP_ALARM_BUS_OVP))
		hw_steps = -1;
	else
		hw_steps = 1;

	/* Stop once the battery sits at target and the current has faded. */
	if (cp->st.vbat_mv > cp->fv_max_mv - CP_TAPER_VOL_HYS_MV &&
	    cp->st.ibat_ma < cp->taper_current_ma) {
		if (cp->taper_timer++ > CP_TAPER_TIMEOUT) {
			cp->taper_timer = 0;
			return CP_ALGO_TAPER_DONE;
		}
	} else {
		cp->taper_timer = 0;
	}

	steps = min(sw_steps, hw_steps);

	/* Ramp quickly for the first few seconds to reach the target. */
	delta = ktime_to_ns(ktime_sub(ktime_get(), cp->pump_start));
	if (cp->st.ibat_ma > 0 && ibus_total > 0 &&
	    delta < CP_QUICK_RAISE_INTERVAL_NS) {
		diff_ibat = abs(cp->st.ibat_ma - cp->fcc_taper_ma);
		diff_ibus = abs(ibus_total - ibus_limit);
		if (diff_ibat > 1200 && diff_ibus > 500)
			steps *= 5;
		else if (diff_ibat > 500 && diff_ibat <= 1200 &&
			 diff_ibus <= 500 && diff_ibus > 250)
			steps *= 3;
	}

	cp->request_voltage_mv += steps * CP_TUNE_STEP_MV;
	if (cp->request_voltage_mv > CP_VBUS_CEILING_MV(cp))
		cp->request_voltage_mv = CP_VBUS_CEILING_MV(cp);
	if (cp->request_voltage_mv < cp->min_vbat_mv * 2)
		cp->request_voltage_mv = cp->min_vbat_mv * 2;

	return CP_ALGO_OK;
}

/*
 * One tick of the state machine.  Returns true when it wants to be called
 * again; false means the charge pump is done and the buck has the battery.
 */
/*
 * The buck driver picks its input limit from the USB charger type it detects,
 * and a USB PD contract is not one of those types: the limit lands on the
 * 500 mA SDP default even when the source has agreed to three amps.  Keep it
 * in step with the contract so the ordinary charging path is not stuck at
 * half an amp.  This only raises the limit, and only below the capacity where
 * the battery is still taking a real charge.
 */
/*
 * The current the battery may take at a given temperature, capped at what the
 * charger itself allows.  Values and boundaries are the vendor's.
 */
static int cp_jeita_limit_ma(int temp_decic, int ceiling_ma)
{
	if (temp_decic < 0)
		return 0;
	if (temp_decic < 50)
		return min(950, ceiling_ma);
	if (temp_decic < 100)
		return min(2400, ceiling_ma);
	if (temp_decic < 480)
		return ceiling_ma;
	if (temp_decic < 600)
		return min(2350, ceiling_ma);
	return 0;
}

/*
 * Keep the charge current inside the temperature window.  The buck is the only
 * source that matters here: the pump is a fixed divider and stops on its own
 * voltage and fault checks, while the buck happily pushes its full current
 * into a hot cell.  Nothing else in the kernel derates it.
 *
 * Derating is applied as soon as a boundary is crossed; lifting it again waits
 * for CP_JEITA_HYST_DECIC of margin, so the value does not oscillate.
 */
static void cp_jeita_apply(struct cp_dev *cp)
{
	int ceiling_ua = 0, cur_ua = 0;
	int limit_ma, ceiling_ma;
	int temp = cp->st.temp_decic;

	if (!cp->st.temp_valid)
		return;

	if (cp_psy_get(cp->buck_psy,
		       POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, &ceiling_ua))
		return;
	if (ceiling_ua <= 0)
		return;

	ceiling_ma = ceiling_ua / 1000;

	/* Coming back up needs the margin; going down does not. */
	if (cp->jeita_active)
		temp += CP_JEITA_HYST_DECIC;

	limit_ma = cp_jeita_limit_ma(temp, ceiling_ma);

	if (!cp->jeita_active && limit_ma >= ceiling_ma)
		return;

	if (cp->jeita_active && cp->jeita_limit_ma == limit_ma) {
		if (limit_ma >= ceiling_ma)
			cp->jeita_active = false;
		return;
	}

	if (cp_psy_get(cp->buck_psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
		       &cur_ua))
		return;

	if (cur_ua / 1000 != limit_ma &&
	    cp_psy_set(cp->buck_psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
		       limit_ma * 1000))
		return;

	if (cur_ua / 1000 != limit_ma)
		dev_info(cp->dev,
			 "battery at %d.%d C, charge current limited to %d mA\n",
			 temp / 10, temp % 10, limit_ma);

	cp->jeita_limit_ma = limit_ma;
	cp->jeita_active = limit_ma < ceiling_ma;
}

static void cp_buck_input_follow(struct cp_dev *cp)
{
	int target_ua, cur_ua;

	/*
	 * Nothing is negotiated while the cable is out, and the TCPM reports the
	 * 500 mA USB default until a contract exists.  Writing that would leave the
	 * buck capped at 0.5 A even after the contract comes up.
	 */
	if (!cp->st.src_online || cp->st.src_curr_ma < CP_MIN_SRC_CURR_MA)
		return;

	/*
	 * bus_curr_max is the pump's PPS bus limit, not the buck's.  When
	 * the pump is off the buck should use the full PD contract so it
	 * does not lose power just because the PPS test limit is low.
	 */
	target_ua = min(cp->st.src_curr_ma, CP_BUCK_INPUT_MAX_MA) * 1000;

	/*
	 * The charger does not always keep the limit: a cable replug resets parts
	 * of its register file.  Compare against what the chip holds now instead
	 * of against what was written last, so the limit is restored when it slips.
	 */
	cur_ua = 0;
	if (cp_psy_get(cp->buck_psy, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, &cur_ua))
		return;

	/* Allow both raising and following a lower contract. */
	if (abs(cur_ua - target_ua) <= 100000)
		return;

	if (cp_psy_set(cp->buck_psy, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, target_ua))
		return;

	cp->iin_written_ua = target_ua;
	dev_info(cp->dev, "buck input limit set to %d mA (was %d mA)\n",
		 target_ua / 1000, cur_ua / 1000);
}

static int cp_xm_hmac_sha256(const u8 *key, size_t key_len,
			     const u8 *msg, size_t msg_len, u8 *out)
{
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	int ret;

	tfm = crypto_alloc_shash("hmac(sha256)", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);

	desc = kzalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc) {
		crypto_free_shash(tfm);
		return -ENOMEM;
	}

	desc->tfm = tfm;
	ret = crypto_shash_setkey(tfm, key, key_len);
	if (!ret)
		ret = crypto_shash_digest(desc, msg, msg_len, out);

	kfree(desc);
	crypto_free_shash(tfm);
	return ret;
}

/*
 * Authenticate a Xiaomi fast-charge adapter so it will advertise its PPS
 * APDOs.  The adapter answers cmd 1..3 with its version/voltage/temperature,
 * expects a fixed 16-byte cmd 4 payload, and proves it knows the shared key
 * by returning HMAC-SHA256(key, challenge || product_id) in the cmd 5 reply.
 * Once verified we tell it so (cmd 6, cmd 7) and ask for fresh source
 * capabilities, which then carry the PPS APDOs.
 */
static int cp_xiaomi_auth(struct cp_dev *cp)
{
	u16 vid = 0, pid = 0;
	u32 resp[8];
	unsigned int rcnt;
	u32 data[4], words[4];
	u8 challenge[16], id_be[4], msg[20], digest[SHA256_DIGEST_SIZE];
	int i, ret;

	if (!cp->tcpm_psy)
		return -ENODEV;

	/* Identity discovery runs asynchronously right after PD attach. */
	for (i = 0; i < 20; i++) {
		ret = tcpm_get_partner_identity(cp->tcpm_psy, &vid, &pid);
		if (!ret)
			break;
		if (ret != -ENODATA)
			return ret;
		msleep(50);
	}
	if (ret)
		return ret;

	if (vid != CP_XM_SVID || pid != CP_XM_PID) {
		dev_info(cp->dev,
			 "adapter identity %04x:%04x is not a known Xiaomi fast-charge adapter\n",
			 vid, pid);
		return -EOPNOTSUPP;
	}

	dev_info(cp->dev, "authenticating Xiaomi adapter %04x:%04x for PPS\n",
		 vid, pid);

	for (i = 1; i <= 3; i++) {
		rcnt = 0;
		ret = tcpm_uvdm_xfer(cp->tcpm_psy, CP_XM_SVID, i, NULL, 0,
				     resp, &rcnt, 500);
		if (ret) {
			dev_warn(cp->dev, "UVDM query %d failed (%d)\n", i, ret);
			return ret;
		}
		if (rcnt > 1)
			dev_dbg(cp->dev, "UVDM query %d: 0x%08x\n", i, resp[1]);
	}

	rcnt = 0;
	ret = tcpm_uvdm_xfer(cp->tcpm_psy, CP_XM_SVID, 4,
			     cp_xm_cmd4_payload,
			     ARRAY_SIZE(cp_xm_cmd4_payload),
			     resp, &rcnt, 500);
	if (ret) {
		dev_warn(cp->dev, "UVDM cmd 4 failed (%d)\n", ret);
		return ret;
	}

	for (i = 0; i < 4; i++) {
		words[i] = get_random_u32();
		put_unaligned_be32(words[i], &challenge[i * 4]);
	}
	rcnt = 0;
	ret = tcpm_uvdm_xfer(cp->tcpm_psy, CP_XM_SVID, 5, words, 4,
			     resp, &rcnt, 1000);
	if (ret) {
		dev_warn(cp->dev, "UVDM challenge failed (%d)\n", ret);
		return ret;
	}
	if (rcnt < 5) {
		dev_warn(cp->dev, "UVDM challenge reply too short (%u words)\n",
			 rcnt);
		return -EIO;
	}

	put_unaligned_be32(pid, id_be);
	memcpy(msg, challenge, 16);
	memcpy(&msg[16], id_be, 4);
	ret = cp_xm_hmac_sha256(cp_xm_auth_key, sizeof(cp_xm_auth_key),
				msg, sizeof(msg), digest);
	if (ret) {
		dev_warn(cp->dev, "UVDM HMAC failed (%d)\n", ret);
		return ret;
	}

	for (i = 0; i < 4; i++) {
		u32 expected = get_unaligned_be32(&digest[i * 4]);

		if (resp[i + 1] != expected) {
			dev_warn(cp->dev,
				 "Xiaomi adapter digest mismatch at %d: got 0x%08x, expected 0x%08x\n",
				 i, resp[i + 1], expected);
			return -EACCES;
		}
	}
	dev_info(cp->dev, "Xiaomi adapter authenticated\n");

	data[0] = 1;
	rcnt = 0;
	ret = tcpm_uvdm_xfer(cp->tcpm_psy, CP_XM_SVID, 6, data, 1,
			     resp, &rcnt, 500);
	if (ret)
		dev_dbg(cp->dev, "UVDM cmd 6 failed (%d)\n", ret);
	rcnt = 0;
	ret = tcpm_uvdm_xfer(cp->tcpm_psy, CP_XM_SVID, 7, data, 1,
			     resp, &rcnt, 500);
	if (ret)
		dev_dbg(cp->dev, "UVDM cmd 7 failed (%d)\n", ret);

	ret = tcpm_request_source_caps(cp->tcpm_psy, 2000);
	if (ret) {
		dev_warn(cp->dev,
			 "source capabilities refresh after auth failed (%d)\n",
			 ret);
		return ret;
	}

	dev_info(cp->dev, "adapter unlocked PPS capabilities\n");
	return 0;
}

static bool cp_state_machine(struct cp_dev *cp)
{
	int ret;

	switch (cp->state) {
	case CP_STATE_IDLE:
		return false;

	case CP_STATE_ENTRY:
		cp->stop_buck = false;
		cp->recovering = false;

		/*
		 * The pump is only worth using up to the state of charge where
		 * the charge curve flattens out: past it the extra current buys
		 * almost nothing and only heats the battery.  Leave the rest to
		 * the buck, which is the same hand-over the stock firmware does.
		 */
		if (cp->st.capacity >= cp->max_capacity) {
			cp_set_state(cp, CP_STATE_IDLE);
			return false;
		}

		if (!cp->st.src_online) {
			cp_set_state(cp, CP_STATE_IDLE);
			return false;
		}

		if (cp->st.vbat_mv < cp->min_vbat_mv)
			return true;

		if (cp->st.vbat_mv > cp->fv_max_mv - 100) {
			/*
			 * Within 100 mV of where the pump would stop, so there
			 * is nothing left for it to do and the buck is the one
			 * that has to finish.  This is a steady state, not a
			 * transient: wait a full minute before looking again,
			 * otherwise a battery sitting at 4.30 V under charge
			 * produces a retry and two log lines every few
			 * seconds for the rest of the session.
			 */
			cp_set_state(cp, CP_STATE_IDLE);
			cp->retry_at = jiffies +
				       msecs_to_jiffies(CP_RETRY_DELAY_LONG_MS);
			return false;
		}

		if (!cp_thermal_ok(cp)) {
			cp_set_state(cp, CP_STATE_IDLE);
			cp->retry_at = jiffies +
				       msecs_to_jiffies(CP_RETRY_DELAY_MS);
			return false;
		}

		dev_info(cp->dev,
			 "starting PPS charge pump at %d mV, %d%% battery\n",
			 cp->st.vbat_mv, cp->st.capacity);
		cp_set_state(cp, CP_STATE_ENTER_PUMP);
		return true;

	case CP_STATE_ENTER_PUMP:
		/*
		 * Negotiate the PPS contract before touching the buck.  The pump
		 * only halves the bus voltage, so until VBUS comes up there is
		 * nothing for it to do, and cutting the buck first would stop
		 * charging for as long as the negotiation takes - or for good,
		 * if the adapter never agrees.
		 */
		cp->request_voltage_mv = cp->st.vbat_mv * 2 +
					 CP_BUS_VOLT_INIT_UP_MV;
		if (cp->request_voltage_mv > CP_VBUS_CEILING_MV(cp))
			cp->request_voltage_mv = CP_VBUS_CEILING_MV(cp);
		cp->request_current_ma = cp->bus_curr_max_ma;
		ret = cp_pps_request(cp, cp->request_voltage_mv,
				     cp->request_current_ma);
		if (ret == -EOPNOTSUPP && cp->xm_auth_state != 2) {
			int aret = cp_xiaomi_auth(cp);
			int retry_ms = CP_RETRY_DELAY_LONG_MS;

			if (!aret) {
				cp->xm_auth_state = 1;
				ret = cp_pps_request(cp, cp->request_voltage_mv,
						     cp->request_current_ma);
				retry_ms = ret == -EOPNOTSUPP ?
					   CP_RETRY_DELAY_LONG_MS :
					   CP_RETRY_DELAY_MS;
			} else if (aret == -EOPNOTSUPP || aret == -EACCES) {
				cp->xm_auth_state = 2;
				retry_ms = CP_RETRY_DELAY_LONG_MS;
			} else if (aret == -ENODATA || aret == -EAGAIN) {
				retry_ms = CP_RETRY_DELAY_MS;
			} else {
				dev_warn(cp->dev,
					 "Xiaomi adapter authentication failed (%d)\n",
					 aret);
				retry_ms = CP_RETRY_DELAY_MS;
			}
			if (ret) {
				/* Keep the backoff chosen by the auth attempt. */
				cp->retry_at = jiffies +
					       msecs_to_jiffies(retry_ms);
			}
		}
		if (ret) {
			/*
			 * The adapter cannot give us a PPS contract right now.
			 * That is the normal state of a plain 5 V supply, and of
			 * any adapter whose source capabilities carry only fixed
			 * PDOs, so do not hammer it: back off and let the buck
			 * keep charging.  Say so once per adapter, not per retry.
			 */
			if (!cp->warned_no_pps) {
				dev_info(cp->dev,
					 "adapter offers no PPS contract (%d), the buck stays in charge\n",
					 ret);
				cp->warned_no_pps = true;
			}
			if (time_before(cp->retry_at,
					jiffies + msecs_to_jiffies(CP_RETRY_DELAY_MS)))
				cp->retry_at = jiffies +
					msecs_to_jiffies(ret == -EOPNOTSUPP ?
							 CP_RETRY_DELAY_LONG_MS :
							 CP_RETRY_DELAY_MS);
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		cp->warned_no_pps = false;

		/*
		 * Stop the buck before tuning: while it charges, battery
		 * voltage is loaded and VBUS sags; as soon as the buck turns
		 * off the resting voltage is lower and the tuned target would
		 * be hundreds of millivolts too high.
		 */
		cp_buck_enable(cp, false);
		cp->tune_tries = 0;
		cp_set_state(cp, CP_STATE_TUNE_VBUS);
		return true;

	case CP_STATE_TUNE_VBUS: {
		int target = cp->st.vbat_mv * 2 + CP_BUS_VOLT_INIT_UP_MV;
		int diff;

		if (!cp->st.src_online) {
			dev_info(cp->dev,
				 "USB source gone while tuning VBUS, stopping\n");
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		if (!cp->pps_active) {
			dev_info(cp->dev,
				 "PPS contract dropped while tuning, renegotiating\n");
			cp_set_state(cp, CP_STATE_ENTER_PUMP);
			return true;
		}

		cp->tune_tries++;

		if (cp->st.buck_on) {
			cp_buck_enable(cp, false);
			return true;
		}

		diff = target - cp->st.vbus_mv;
		if (!cp_vbus_low(cp) && !cp_vbus_high(cp) &&
		    diff <= CP_TUNE_TOL_LOW_MV &&
		    diff >= -CP_TUNE_TOL_HIGH_MV) {
			dev_info(cp->dev,
				 "VBUS settled at %d mV (requested %d mV)\n",
				 cp->st.vbus_mv, cp->request_voltage_mv);
			cp_set_state(cp, CP_STATE_START_PUMP);
			return true;
		}

		if (cp_vbus_low(cp))
			diff = max(diff, CP_TUNE_STEP_MV);
		else if (cp_vbus_high(cp))
			diff = min(diff, -CP_TUNE_STEP_MV);

		cp->request_voltage_mv += clamp(diff, -200, 200) / 20 * 20;

		if (cp->tune_tries > CP_TUNE_MAX_TRIES) {
			dev_info(cp->dev, "VBUS did not settle, giving up\n");
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		if (cp->request_voltage_mv > CP_VBUS_CEILING_MV(cp))
			cp->request_voltage_mv = CP_VBUS_CEILING_MV(cp);
		if (cp->request_voltage_mv < cp->min_vbat_mv * 2)
			cp->request_voltage_mv = cp->min_vbat_mv * 2;

		ret = cp_pps_request(cp, cp->request_voltage_mv,
				     cp->request_current_ma);
		if (ret) {
			dev_warn_ratelimited(cp->dev,
					     "PPS request failed while tuning (%d)\n",
					     ret);
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}
		return true;
	}

	case CP_STATE_START_PUMP:
		/*
		 * The contract is up and tuned.  Do not turn the pump on unless
		 * PPS is still active: a fallback to a fixed 9 V PDO would put
		 * about 4.5 V on the cell through the unregulated divider.
		 */
		if (!cp->st.src_online) {
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}
		if (!cp->pps_active) {
			dev_info(cp->dev,
				 "PPS contract dropped before pump start, renegotiating\n");
			cp_set_state(cp, CP_STATE_ENTER_PUMP);
			return true;
		}

		if (cp->st.buck_on) {
			cp_buck_enable(cp, false);
			return true;
		}

		if (!cp->st.pump_on) {
			if (cp_pump_enable(cp, true)) {
				dev_err(cp->dev,
					"pump did not start (VBUS %d mV, battery %d mV, vbus_error %d), back to the buck\n",
					cp->st.vbus_mv, cp->st.vbat_mv,
					cp->st.vbus_error);
				cp->recovering = true;
				/* Temporary debugging back-off. */
				cp->retry_at = jiffies +
					       msecs_to_jiffies(CP_RETRY_DELAY_LONG_MS);
				cp_set_state(cp, CP_STATE_EXIT);
				return true;
			}
			return true;
		}

		/*
		 * The battery-side target is the source's fast-charge current
		 * (twice the bus limit for a 2:1 divider), capped at the
		 * vendor's 5.98 A.  It must not come from the buck's current
		 * register: that register is the buck-path ceiling and is
		 * much lower.
		 */
		cp->fcc_taper_ma = min(cp->bus_curr_max_ma * 2,
				       CP_BATT_FAST_CHG_CURR_MA);
		cp_set_fastcharge_mode(cp, true);
		dev_info(cp->dev,
			 "charge pump started: VBUS %d mV, battery %d mV %d mA\n",
			 cp->st.vbus_mv, cp->st.vbat_mv, cp->st.ibat_ma);

		cp->pump_start = ktime_get();
		cp->taper_timer = 0;
		cp->ibus_taper_timer = 0;
		cp_set_state(cp, CP_STATE_RUN);
		return true;

	case CP_STATE_RUN:
		if (!cp->st.src_online) {
			dev_info(cp->dev, "USB source gone, stopping pump\n");
			cp->recovering = false;
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		if (!cp->pps_active) {
			dev_warn(cp->dev,
				 "PPS contract dropped, stopping pump\n");
			cp->recovering = true;
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		if (!cp->st.pump_on) {
			dev_warn(cp->dev,
				 "pump stopped unexpectedly, back to buck\n");
			cp->recovering = true;
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		/* Re-checked every tick: the gauge climbs while we charge. */
		if (cp->st.capacity >= cp->max_capacity) {
			dev_info(cp->dev, "reached %d%%, buck finishes the charge\n",
				 cp->st.capacity);
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		/*
		 * No fixed runtime cap: the pump stops on its own when the
		 * battery tapers, reaches the capacity limit, or the thermal
		 * and fault checks trip.
		 */
		ret = cp_tune_step(cp);

		switch (ret) {
		case CP_ALGO_OK:
			ret = cp_pps_request(cp, cp->request_voltage_mv,
					     cp->request_current_ma);
			if (ret) {
				dev_warn_ratelimited(cp->dev,
						     "PPS request failed, stopping pump (%d)\n",
						     ret);
				cp->recovering = cp->st.src_online;
				cp_set_state(cp, CP_STATE_EXIT);
			}
			return true;
		case CP_ALGO_THERM_FAULT:
			dev_warn(cp->dev, "pump thermistor fault, stopping\n");
			cp->stop_buck = true;
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		case CP_ALGO_CHG_DISABLED:
			dev_info(cp->dev, "pump disabled, will retry\n");
			cp->recovering = true;
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		case CP_ALGO_OTHER_FAULT:
			dev_warn(cp->dev, "pump fault 0x%08x, stopping\n",
				 cp->st.fault);
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		case CP_ALGO_TAPER_DONE:
			dev_info(cp->dev, "pump taper done, buck takes over\n");
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}
		return true;

	case CP_STATE_EXIT:
		/*
		 * Stop the pump before touching the PPS contract or enabling
		 * the buck.  If the pump will not switch off, keep the PPS
		 * voltage where it is and the buck off so the two paths cannot
		 * add up, and stay in EXIT to retry the stop.
		 */
		if (cp_pump_enable(cp, false)) {
			dev_err_ratelimited(cp->dev,
					    "pump refused to stop, keeping buck off\n");
			cp->stop_buck = true;
			cp->recovering = false;
			cp_set_state(cp, CP_STATE_EXIT);
			return true;
		}

		ret = cp_pps_exit(cp);
		if (ret)
			dev_warn_ratelimited(cp->dev,
					     "could not return to a fixed PDO (%d)\n",
					     ret);

		cp_set_fastcharge_mode(cp, false);
		cp_buck_enable(cp, !cp->stop_buck);

		/*
		 * Do not jump straight back to ENTRY after a failure: a pump
		 * that stops on its own or a PPS contract that keeps dropping
		 * would otherwise cycle continuously.  Every exit goes through
		 * the same back-off.
		 */

		/*
		 * Keep a longer back-off that ENTER_PUMP already asked for: an
		 * adapter without PPS would otherwise be probed again after five
		 * seconds, because this line used to overwrite the 60 s delay.
		 */
		if (time_before(cp->retry_at,
				jiffies + msecs_to_jiffies(CP_RETRY_DELAY_MS)))
			cp->retry_at = jiffies +
				       msecs_to_jiffies(CP_RETRY_DELAY_MS);
		cp_set_state(cp, CP_STATE_IDLE);
		return false;
	}

	return false;
}

static void cp_work_fn(struct work_struct *work)
{
	struct cp_dev *cp = container_of(to_delayed_work(work), struct cp_dev,
					 work);
	static ktime_t last;
	ktime_t t0 = ktime_get();
	bool again = false;
	bool idle = false;

	mutex_lock(&cp->lock);

	if (cp->state == CP_STATE_RUN && last &&
	    ktime_ms_delta(t0, last) > 2000)
		dev_warn(cp->dev, "tick gap %lld ms\n", ktime_ms_delta(t0, last));
	last = t0;

	if (cp->suspended) {
		mutex_unlock(&cp->lock);
		return;
	}

	if (cp_resolve_psys(cp)) {
		mutex_unlock(&cp->lock);
		queue_delayed_work(cp->wq, &cp->work,
				   msecs_to_jiffies(CP_IDLE_INTERVAL_MS));
		return;
	}

	if (!cp_policy_applies(cp) && !cp->bypassed) {
		cp->bypassed = true;
		dev_info(cp->dev,
			 "pump has no usable fault reporting, leaving the charge policy to the buck\n");
	}

	/*
	 * Nothing may run on a stale battery reading: if the gauge cannot be
	 * read, unwind whatever the pump is doing and let the buck take over.
	 */
	if (cp_update_status(cp)) {
		dev_warn_ratelimited(cp->dev,
				     "cannot read the battery, leaving the buck in charge\n");
		if (cp->state != CP_STATE_IDLE) {
			cp->recovering = false;
			cp_set_state(cp, CP_STATE_EXIT);
			again = cp_state_machine(cp);
		}
		/* Never let a transient I2C failure silence the worker. */
		if (!again)
			idle = true;
		goto unlock;
	}

	if (!cp->st.src_online) {
		cp->xm_auth_state = 0;
		/*
		 * A thermistor fault leaves the buck in HIZ while the pump
		 * exits.  With no source attached there is nothing to protect
		 * against, so restore the buck so the next cable replug can
		 * charge normally instead of staying in HIZ forever.
		 */
		if (cp->state == CP_STATE_IDLE && cp->stop_buck) {
			cp->stop_buck = false;
			cp_buck_enable(cp, true);
		}
	}

	cp_jeita_apply(cp);
	cp_buck_input_follow(cp);

	/*
	 * Start a run only when there is a source to charge from and the
	 * battery is still below the hand-over point; otherwise the poll just
	 * keeps watching until something changes.
	 */
	if (cp->state == CP_STATE_IDLE && cp_policy_applies(cp) &&
	    cp->st.buck_on && cp->st.capacity < cp->max_capacity &&
	    time_after_eq(jiffies, cp->retry_at))
		cp_set_state(cp, CP_STATE_ENTRY);

	again = cp_state_machine(cp);
	if (cp->state == CP_STATE_IDLE) {
		again = false;
		/*
		 * Keep waking up while the buck is charging: the temperature
		 * derating above only works if somebody looks at it, and the
		 * gauge's notifications are not frequent enough to rely on.
		 */
		idle = cp->st.buck_on;
	}

unlock:
	if (ktime_ms_delta(ktime_get(), t0) > 1000)
		dev_warn(cp->dev, "tick took %lld ms (state %d)\n",
			 ktime_ms_delta(ktime_get(), t0), cp->state);
	mutex_unlock(&cp->lock);

	if (again)
		queue_delayed_work(cp->wq, &cp->work,
				   msecs_to_jiffies(CP_WORK_INTERVAL_MS));
	else if (idle)
		queue_delayed_work(cp->wq, &cp->work,
				   msecs_to_jiffies(CP_IDLE_INTERVAL_MS));
}

static int cp_psy_notifier(struct notifier_block *nb, unsigned long event,
			   void *data)
{
	struct cp_dev *cp = container_of(nb, struct cp_dev, psy_nb);

	/*
	 * A source appearing or disappearing is the interesting event.  While
	 * a run is in progress the state machine has its own timer, so only
	 * kick it when it is idle; that keeps a chatty fuel gauge from
	 * turning every tick into a PPS request.
	 */
	if (!READ_ONCE(cp->suspended) &&
	    READ_ONCE(cp->state) == CP_STATE_IDLE)
		queue_delayed_work(cp->wq, &cp->work, 0);

	return NOTIFY_OK;
}

static int cp_parse_dt(struct cp_dev *cp)
{
	struct device *dev = cp->dev;
	u32 val;

	if (!of_property_read_u32(dev->of_node, "xiaomi,fv-max-uv", &val))
		cp->fv_max_mv = val / 1000;
	else
		cp->fv_max_mv = CP_FV_MAX_DEFAULT_UV / 1000;

	if (!of_property_read_u32(dev->of_node, "xiaomi,cp-min-vbat-uv", &val))
		cp->min_vbat_mv = val / 1000;
	else
		cp->min_vbat_mv = CP_MIN_VBAT_DEFAULT_UV / 1000;

	if (!of_property_read_u32(dev->of_node, "xiaomi,cp-bus-curr-max-ua",
				  &val))
		cp->bus_curr_max_ma = val / 1000;
	else
		cp->bus_curr_max_ma = CP_BUS_CURR_MAX_DEFAULT_UA / 1000;

	if (!of_property_read_u32(dev->of_node, "xiaomi,cp-taper-current-ua",
				  &val))
		cp->taper_current_ma = val / 1000;
	else
		cp->taper_current_ma = CP_TAPER_CURRENT_DEFAULT_UA / 1000;

	if (!of_property_read_u32(dev->of_node, "xiaomi,cp-max-capacity", &val))
		cp->max_capacity = val;
	else
		cp->max_capacity = CP_MAX_CAPACITY_DEFAULT;

	/*
	 * Boards with an LN8000 stay on the buck unless they ask otherwise;
	 * see cp_policy_applies() for why.
	 */
	cp->ln8000_ok = of_property_read_bool(dev->of_node,
					      "xiaomi,cp-enable-on-ln8000");

	return 0;
}

static int cp_probe(struct platform_device *pdev)
{
	struct cp_dev *cp;
	int ret;

	cp = devm_kzalloc(&pdev->dev, sizeof(*cp), GFP_KERNEL);
	if (!cp)
		return -ENOMEM;

	cp->dev = &pdev->dev;
	mutex_init(&cp->lock);
	INIT_DELAYED_WORK(&cp->work, cp_work_fn);
	cp->state = CP_STATE_IDLE;
	cp->apdo_max_mv = CP_APDO_MAX_DEFAULT_MV;
	cp->retry_at = jiffies;

	cp_parse_dt(cp);

	cp->wq = alloc_ordered_workqueue("xiaomi-cp", WQ_MEM_RECLAIM);
	if (!cp->wq)
		return -ENOMEM;

	platform_set_drvdata(pdev, cp);

	/*
	 * The supplies are registered by other drivers and may not all be
	 * there yet.  Do not fail on that: the notifier below fires when they
	 * appear, and the workqueue retries the lookup on every kick.
	 */
	ret = cp_resolve_psys(cp);
	if (ret)
		dev_info(cp->dev, "charging chain not complete yet\n");

	cp->psy_nb.notifier_call = cp_psy_notifier;
	power_supply_reg_notifier(&cp->psy_nb);

	queue_delayed_work(cp->wq, &cp->work, 0);

	dev_info(cp->dev,
		 "ready: fv %d mV, min vbat %d mV, bus current max %d mA\n",
		 cp->fv_max_mv, cp->min_vbat_mv, cp->bus_curr_max_ma);

	return 0;
}

static void cp_remove(struct platform_device *pdev)
{
	struct cp_dev *cp = platform_get_drvdata(pdev);

	power_supply_unreg_notifier(&cp->psy_nb);
	cancel_delayed_work_sync(&cp->work);

	mutex_lock(&cp->lock);
	cp_safe_exit(cp);
	mutex_unlock(&cp->lock);

	destroy_workqueue(cp->wq);

	if (cp->pump_psy)
		power_supply_put(cp->pump_psy);
	if (cp->bms_psy)
		power_supply_put(cp->bms_psy);
	if (cp->buck_psy)
		power_supply_put(cp->buck_psy);
	if (cp->tcpm_psy)
		power_supply_put(cp->tcpm_psy);
}

static void cp_shutdown(struct platform_device *pdev)
{
	struct cp_dev *cp = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&cp->work);
	mutex_lock(&cp->lock);
	cp_safe_exit(cp);
	mutex_unlock(&cp->lock);
}

static int cp_suspend(struct device *dev)
{
	struct cp_dev *cp = dev_get_drvdata(dev);

	WRITE_ONCE(cp->suspended, true);
	cancel_delayed_work_sync(&cp->work);
	mutex_lock(&cp->lock);
	cp_safe_exit(cp);
	mutex_unlock(&cp->lock);

	return 0;
}

static int cp_resume(struct device *dev)
{
	struct cp_dev *cp = dev_get_drvdata(dev);

	WRITE_ONCE(cp->suspended, false);
	queue_delayed_work(cp->wq, &cp->work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cp_pm_ops, cp_suspend, cp_resume);

static const struct of_device_id cp_of_match[] = {
	{ .compatible = "xiaomi,charge-pump" },
	{ }
};
MODULE_DEVICE_TABLE(of, cp_of_match);

static struct platform_driver cp_driver = {
	.probe = cp_probe,
	.remove = cp_remove,
	.shutdown = cp_shutdown,
	.driver = {
		.name = "xiaomi-charge-pump",
		.of_match_table = cp_of_match,
		.pm = &cp_pm_ops,
	},
};
module_platform_driver(cp_driver);

MODULE_DESCRIPTION("Xiaomi charge-pump charging policy");
MODULE_LICENSE("GPL");
