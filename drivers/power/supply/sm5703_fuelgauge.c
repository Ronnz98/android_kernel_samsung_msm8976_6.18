// SPDX-License-Identifier: GPL-2.0-only
/*
 * Silicon Mitus SM5703 Voltage-Tracking Fuel Gauge Driver
 *
 * Ported from stock 3.10 drivers/battery/sm5703_fuelgauge.c and
 * msm8976-sec-gts210vewifi-eur-battery-r04.dtsi.
 * Copyright (C) 2016 Samsung Electronics Co., Ltd.
 */

#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

/* SM5703 Fuel Gauge 16-bit I2C registers */
#define SM5703_FG_REG_DEVICE_ID		0x00
#define SM5703_FG_REG_CNTL		0x01
#define SM5703_FG_REG_INTFG		0x02
#define SM5703_FG_REG_INTFG_MASK	0x03
#define SM5703_FG_REG_STATUS		0x04
#define SM5703_FG_REG_SOC		0x05
#define SM5703_FG_REG_OCV		0x06
#define SM5703_FG_REG_VOLTAGE		0x07
#define SM5703_FG_REG_CURRENT		0x08
#define SM5703_FG_REG_TEMPERATURE	0x09
#define SM5703_FG_REG_V_ALARM		0x0C
#define SM5703_FG_REG_T_ALARM		0x0D
#define SM5703_FG_REG_SOC_ALARM		0x0E
#define SM5703_FG_REG_OP_STATUS		0x10
#define SM5703_FG_REG_TOPOFFSOC		0x12
#define SM5703_FG_REG_PARAM_CTRL	0x13
#define SM5703_FG_REG_PARAM_RUN_UPDATE	0x14
#define SM5703_FG_REG_VIT_PERIOD	0x1A
#define SM5703_FG_REG_MIX_RATE		0x1B
#define SM5703_FG_REG_MIX_INIT_BLANK	0x1C
#define SM5703_FG_REG_RCE0		0x20
#define SM5703_FG_REG_RCE1		0x21
#define SM5703_FG_REG_RCE2		0x22
#define SM5703_FG_REG_DTCD		0x23
#define SM5703_FG_REG_RS		0x24
#define SM5703_FG_REG_RS_MIX_FACTOR	0x25
#define SM5703_FG_REG_RS_MAX		0x26
#define SM5703_FG_REG_RS_MIN		0x27
#define SM5703_FG_REG_RS_TUNE		0x28
#define SM5703_FG_REG_RS_MAN		0x29
#define SM5703_FG_REG_VOLT_CAL		0x2B
#define SM5703_FG_REG_CURR_CAL		0x2C
#define SM5703_FG_REG_IOCV_MAN		0x2E
#define SM5703_FG_REG_END_V_IDX		0x2F
#define SM5703_FG_REG_IOCV_B_L_MIN	0x30
#define SM5703_FG_REG_IOCV_B_L_MAX	0x37
#define SM5703_FG_REG_IOCV_B_S_MIN	0x40
#define SM5703_FG_REG_IOCV_B_S_MAX	0x43
#define SM5703_FG_REG_MISC		0x90
#define SM5703_FG_REG_TABLE_START	0xA0

/* Parameter unlock/lock and control bits */
#define SM5703_FG_PARAM_UNLOCK_CODE	0x3700
#define SM5703_FG_PARAM_LOCK_CODE	0x0000
#define SM5703_FG_TABLE_LEN		0x0F /* 16 entries - 1 */
#define SM5703_FG_TABLE_ENTRIES		16
#define SM5703_FG_NUM_TABLES		3

#define SM5703_FG_SW_RESET_CODE		0x0008
#define SM5703_FG_CNTL_DEFAULT		0x2008
#define SM5703_FG_INIT_CHECK_MASK	0x00FF
#define SM5703_FG_DISABLE_RE_INIT	0x0007

/* CNTL register flags */
#define SM5703_FG_ENABLE_MIX_MODE	0x8000
#define SM5703_FG_ENABLE_TEMP_MEASURE	0x4000
#define SM5703_FG_ENABLE_TOPOFF_SOC	0x2000
#define SM5703_FG_ENABLE_RS_MAN_MODE	0x0800
#define SM5703_FG_ENABLE_MANUAL_OCV	0x0400
#define SM5703_FG_BATTERY_VERSION_MASK	0x00E0

#define SM5703_FG_ENABLE_SOC_ALARM	0x0008
#define SM5703_FG_ENABLE_T_H_ALARM	0x0004
#define SM5703_FG_ENABLE_T_L_ALARM	0x0002
#define SM5703_FG_ENABLE_V_ALARM	0x0001

#define SM5703_FG_MASK_L_SOC_INT	0x0008
#define SM5703_FG_MASK_H_TEM_INT	0x0004
#define SM5703_FG_MASK_L_TEM_INT	0x0002
#define SM5703_FG_MASK_L_VOL_INT	0x0001

/* Battery ID ADC threshold (SDI <= 30000, ATL > 30000) */
#define SM5703_FG_SDI_ADC_MAX_LIMIT	30000

/* Tab S2 9.7 (SM-T813) battery defaults */
#define SM5703_FG_DEFAULT_CHARGE_FULL_UAH	5870000
#define SM5703_FG_DEFAULT_VMAX_UV		4350000
#define SM5703_FG_DEFAULT_VMIN_UV		3400000
#define SM5703_FG_DEFAULT_TEMP_HIGH		550	/* 55.0 C */
#define SM5703_FG_DEFAULT_TEMP_LOW		(-45)	/* -4.5 C */
#define SM5703_FG_POLL_CHARGING_MS		10000
#define SM5703_FG_POLL_DISCHARGING_MS		30000
#define SM5703_FG_ADC_SAMPLES			5

enum sm5703_fg_table_type {
	SM5703_FG_DISCHARGE_TABLE = 0,
	SM5703_FG_CHARGE_TABLE,
	SM5703_FG_Q_TABLE,
};

enum sm5703_fg_batt_type {
	SM5703_BATT_SDI = 0,
	SM5703_BATT_ATL = 1,
};

enum sm5703_fg_valrt_mode {
	SM5703_FG_NORMAL_MODE = 0,
	SM5703_FG_RECOVERY_MODE,
	SM5703_FG_COLD_MODE,
};

struct sm5703_fg_batt_params {
	u32 battery_type; /* mV, e.g. 4350 */
	u32 battery_table[SM5703_FG_NUM_TABLES][SM5703_FG_TABLE_ENTRIES];
	u32 rce_value[3];
	u32 dtcd_value;
	u32 rs_value[4]; /* rs, mix_factor, max, min */
	u32 vit_period;
	u32 mix_value[2]; /* mix_rate, init_blank */
	u32 enable_topoff_soc;
	u32 topoff_soc;
	u32 volt_cal;
	u32 curr_cal;
	s32 temp_std;
	s32 temp_offset;
	s32 temp_offset_cal;
	s32 charge_offset_cal;
	u32 en_high_temp_cal;
	s32 high_temp_cal_denom;
	s32 high_temp_p_cal_fact;
	s32 high_temp_n_cal_fact;
	u32 en_low_temp_cal;
	s32 low_temp_cal_denom;
	s32 low_temp_p_cal_fact;
	s32 low_temp_n_cal_fact;
	u32 n_tem_poff;
	u32 n_tem_poff_offset;
	u32 l_tem_poff;
	u32 l_tem_poff_offset;
	u32 min_charge_curr;
	u32 v_alarm;
	u32 v_max_now;
	u32 q_max_now;
	u32 data_ver;
};

/* Stock gts210vewifi SDI battery model defaults */
static const struct sm5703_fg_batt_params gts210vewifi_sdi_defaults = {
	.battery_type = 4350,
	.battery_table = {
		{ 0x1400, 0x1B45, 0x1CF6, 0x1D75, 0x1D8B, 0x1DEF, 0x1E48, 0x1E9E,
		  0x1F0D, 0x1FAA, 0x1FDD, 0x207E, 0x20C5, 0x2165, 0x2268, 0x2400 },
		{ 0x1400, 0x1B45, 0x1CF6, 0x1D75, 0x1D8B, 0x1DEF, 0x1E48, 0x1E9E,
		  0x1F0D, 0x1FAA, 0x1FDD, 0x207E, 0x20C5, 0x2165, 0x2268, 0x2400 },
		{ 0x0000, 0x0048, 0x01B0, 0x02A1, 0x05AE, 0x0934, 0x0F13, 0x14F1,
		  0x19A3, 0x1D29, 0x1F82, 0x21DB, 0x2434, 0x27BA, 0x2CE4, 0x2CFB },
	},
	.rce_value = { 0x0749, 0x0580, 0x0371 },
	.dtcd_value = 0x1,
	.rs_value = { 0x01AE, 0x047A, 0x3800, 0x00A4 },
	.vit_period = 0x3506,
	.mix_value = { 0x0503, 0x0004 },
	.enable_topoff_soc = 0x0,
	.topoff_soc = 0x5,
	.volt_cal = 0x809E,
	.curr_cal = 0x7885,
	.temp_std = 25,
	.temp_offset = 10,
	.temp_offset_cal = 0x01,
	.charge_offset_cal = -2,
	.en_high_temp_cal = 0,
	.high_temp_cal_denom = 10,
	.high_temp_p_cal_fact = 1,
	.high_temp_n_cal_fact = 1,
	.en_low_temp_cal = 1,
	.low_temp_cal_denom = 7,
	.low_temp_p_cal_fact = 1,
	.low_temp_n_cal_fact = 2,
	.n_tem_poff = 3450,
	.n_tem_poff_offset = 50,
	.l_tem_poff = 3350,
	.l_tem_poff_offset = 50,
	.min_charge_curr = 350,
	.v_alarm = 3200,
	.v_max_now = 0x2268,
	.q_max_now = 0x2CE4,
	.data_ver = 0x02,
};

struct sm5703_fg {
	struct i2c_client *client;
	struct device *dev;
	struct power_supply *psy;
	struct iio_channel *temp_adc;
	struct gpio_desc *temp_mux_gpio;
	struct delayed_work monitor_work;
	struct mutex lock;

	struct sm5703_fg_batt_params params;
	enum sm5703_fg_batt_type batt_type;
	const char *charger_name;

	/* Battery thermistor lookup table (optional DT override) */
	u32 *temp_table_adc;
	s32 *temp_table_data;
	int temp_table_len;

	/* Capacity scaling parameters */
	int capacity_max;
	int capacity_max_default;
	int capacity_max_margin;
	int capacity_min;
	int fuel_alert_soc;
	int charge_full_design_uah;
	int temp_high_thresh;
	int temp_low_thresh;

	/* Measurements */
	int vbat_mv;
	int avg_vbat_mv;
	int p_vbat_mv;
	int ocv_mv;
	int curr_ma;
	int avg_curr_ma;
	int p_curr_ma;
	int temp_fg;		/* 0.1 deg C (FG register) */
	int batt_temp;		/* 0.1 deg C (VADC or FG fallback) */
	int raw_soc;		/* 0.1% */
	int capacity;		/* 0..100% */
	int capacity_old;
	int status;
	int health;
	int present;

	/* Internal state */
	bool initialized;
	bool initial_soc_update;
	bool is_charging;
	bool fuel_alerted;
	bool volt_alert_flag;
	u16 irq_ctrl;
	int iocv_error_count;
	enum sm5703_fg_valrt_mode force_dec_mode;
};

static int sm5703_fg_read_word(struct sm5703_fg *fg, u8 reg)
{
	u8 buf[2];
	int ret;

	ret = i2c_smbus_read_i2c_block_data(fg->client, reg, 2, buf);
	if (ret < 0)
		return ret;
	if (ret != 2)
		return -EIO;

	return get_unaligned_le16(buf);
}

static int sm5703_fg_write_word(struct sm5703_fg *fg, u8 reg, u16 val)
{
	u8 buf[2];

	put_unaligned_le16(val, buf);
	return i2c_smbus_write_i2c_block_data(fg->client, reg, 2, buf);
}

static int sm5703_fg_verified_write_word(struct sm5703_fg *fg, u8 reg, u16 val)
{
	int retry, ret = -EIO;

	for (retry = 0; retry < 3; retry++) {
		ret = sm5703_fg_write_word(fg, reg, val);
		if (ret >= 0)
			return 0;
		msleep(50);
	}

	dev_err(fg->dev, "Failed to write reg 0x%02x = 0x%04x (%d)\n",
		reg, val, ret);
	return ret;
}

static struct power_supply *sm5703_fg_get_charger_psy(struct sm5703_fg *fg)
{
	if (!fg->charger_name)
		return NULL;

	return power_supply_get_by_name(fg->charger_name);
}

static void sm5703_fg_query_charger(struct sm5703_fg *fg, int *chg_status,
				    int *chg_health, int *batt_present)
{
	struct power_supply *chg_psy;
	union power_supply_propval val;

	*chg_status = POWER_SUPPLY_STATUS_DISCHARGING;
	*chg_health = POWER_SUPPLY_HEALTH_UNKNOWN;
	*batt_present = 1;

	chg_psy = sm5703_fg_get_charger_psy(fg);
	if (!chg_psy)
		return;

	if (!power_supply_get_property(chg_psy, POWER_SUPPLY_PROP_STATUS, &val))
		*chg_status = val.intval;
	if (!power_supply_get_property(chg_psy, POWER_SUPPLY_PROP_HEALTH, &val))
		*chg_health = val.intval;
	if (!power_supply_get_property(chg_psy, POWER_SUPPLY_PROP_PRESENT, &val))
		*batt_present = val.intval;

	power_supply_put(chg_psy);
}

static int sm5703_fg_read_ocv(struct sm5703_fg *fg)
{
	int ret, ocv;

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_OCV);
	if (ret < 0) {
		dev_err(fg->dev, "Failed to read OCV (%d)\n", ret);
		return fg->ocv_mv ? fg->ocv_mv : 4000;
	}

	ocv = ((ret & 0x0700) >> 8) * 1000;
	ocv += ((ret & 0x00ff) * 1000) / 256;
	fg->ocv_mv = ocv;

	return ocv;
}

static void sm5703_fg_fuelalert_init_locked(struct sm5703_fg *fg)
{
	u16 mask, cntl, v_alarm, soc_alarm;

	if (fg->fuel_alert_soc < 0)
		return;

	/* Clear latched interrupts and read status */
	sm5703_fg_read_word(fg, SM5703_FG_REG_INTFG);
	sm5703_fg_read_word(fg, SM5703_FG_REG_STATUS);

	/* Enable voltage and low-SOC alerts, mask FG temperature alerts */
	sm5703_fg_write_word(fg, SM5703_FG_REG_INTFG_MASK, 0x0000);
	mask = SM5703_FG_MASK_H_TEM_INT | SM5703_FG_MASK_L_TEM_INT;
	sm5703_fg_write_word(fg, SM5703_FG_REG_INTFG_MASK, mask);
	fg->irq_ctrl = (~mask) & 0x000F;

	v_alarm = (fg->params.v_alarm << 8) / 1000;
	sm5703_fg_write_word(fg, SM5703_FG_REG_V_ALARM, v_alarm);

	soc_alarm = (fg->fuel_alert_soc & 0xFF) << 8;
	if (!soc_alarm)
		soc_alarm = 0x0100;
	sm5703_fg_write_word(fg, SM5703_FG_REG_SOC_ALARM, soc_alarm);

	sm5703_fg_write_word(fg, SM5703_FG_REG_PARAM_RUN_UPDATE, 0);
	sm5703_fg_write_word(fg, SM5703_FG_REG_PARAM_RUN_UPDATE, 1);

	cntl = sm5703_fg_read_word(fg, SM5703_FG_REG_CNTL);
	cntl |= SM5703_FG_ENABLE_V_ALARM | SM5703_FG_ENABLE_SOC_ALARM;
	cntl &= ~(SM5703_FG_ENABLE_T_H_ALARM | SM5703_FG_ENABLE_T_L_ALARM);
	sm5703_fg_write_word(fg, SM5703_FG_REG_CNTL, cntl);

	fg->fuel_alerted = false;
}

static int sm5703_fg_read_vbat(struct sm5703_fg *fg)
{
	int ret, vbat;

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_VOLTAGE);
	if (ret < 0) {
		dev_err(fg->dev, "Failed to read VBAT (%d)\n", ret);
		return fg->vbat_mv ? fg->vbat_mv : 4000;
	}

	vbat = ((ret & 0x0700) >> 8) * 1000;
	vbat += ((ret & 0x00ff) * 1000) / 256;
	fg->vbat_mv = vbat;

	if (!fg->avg_vbat_mv)
		fg->avg_vbat_mv = vbat;
	else
		fg->avg_vbat_mv = ((fg->avg_vbat_mv * 2) +
				   (fg->p_vbat_mv + vbat)) / 4;

	if ((fg->force_dec_mode == SM5703_FG_COLD_MODE ||
	     fg->volt_alert_flag) && vbat > 3400) {
		fg->force_dec_mode = SM5703_FG_RECOVERY_MODE;
		fg->volt_alert_flag = false;
		sm5703_fg_fuelalert_init_locked(fg);
	}

	return vbat;
}

static int sm5703_fg_read_curr(struct sm5703_fg *fg)
{
	int ret, curr;

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_CURRENT);
	if (ret < 0) {
		dev_err(fg->dev, "Failed to read current (%d)\n", ret);
		return fg->curr_ma;
	}

	curr = ((ret & 0x0700) >> 8) * 1000;
	curr += ((ret & 0x00ff) * 1000) / 256;
	if (ret & 0x8000)
		curr = -curr;

	fg->curr_ma = curr;
	fg->avg_curr_ma = ((fg->avg_curr_ma * 2) + (fg->p_curr_ma + curr)) / 4;

	return curr;
}

static int sm5703_fg_read_internal_temp(struct sm5703_fg *fg)
{
	int ret, temp;

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_TEMPERATURE);
	if (ret < 0) {
		dev_err(fg->dev, "Failed to read internal temp (%d)\n", ret);
		return fg->temp_fg;
	}

	temp = ((ret & 0x7F00) >> 8) * 10;
	temp += ((ret & 0x00ff) * 10) / 256;
	if (ret & 0x8000)
		temp = -temp;

	fg->temp_fg = temp;
	return temp;
}

static int sm5703_fg_adc_to_temp(struct sm5703_fg *fg, int adc)
{
	int low = 0, high, mid;
	int adc_lo, adc_hi, temp_lo, temp_hi;

	if (!fg->temp_table_adc || !fg->temp_table_data ||
	    fg->temp_table_len < 2)
		return fg->temp_fg;

	high = fg->temp_table_len - 1;

	/* Table is sorted by increasing ADC (decreasing temperature) */
	if (adc <= fg->temp_table_adc[0])
		return fg->temp_table_data[0];
	if (adc >= fg->temp_table_adc[high])
		return fg->temp_table_data[high];

	while (low <= high) {
		mid = (low + high) / 2;
		if (fg->temp_table_adc[mid] > adc)
			high = mid - 1;
		else if (fg->temp_table_adc[mid] < adc)
			low = mid + 1;
		else
			return fg->temp_table_data[mid];
	}

	/* Now high < low and adc_table[high] < adc < adc_table[low] */
	adc_lo = fg->temp_table_adc[high];
	adc_hi = fg->temp_table_adc[low];
	temp_lo = fg->temp_table_data[high];
	temp_hi = fg->temp_table_data[low];

	if (adc_hi == adc_lo)
		return temp_lo;

	return temp_lo + ((temp_hi - temp_lo) * (adc - adc_lo)) /
	       (adc_hi - adc_lo);
}

static int sm5703_fg_read_batt_temp(struct sm5703_fg *fg)
{
	int i, raw, min_val = INT_MAX, max_val = INT_MIN, sum = 0;
	int valid = 0, ret;

	sm5703_fg_read_internal_temp(fg);

	if (!fg->temp_adc || fg->temp_table_len < 2) {
		fg->batt_temp = fg->temp_fg;
		return fg->batt_temp;
	}

	if (fg->temp_mux_gpio) {
		gpiod_set_value_cansleep(fg->temp_mux_gpio, 1);
		usleep_range(1000, 2000);
	}

	for (i = 0; i < SM5703_FG_ADC_SAMPLES; i++) {
		ret = iio_read_channel_raw(fg->temp_adc, &raw);
		if (ret < 0)
			continue;
		if (raw < min_val)
			min_val = raw;
		if (raw > max_val)
			max_val = raw;
		sum += raw;
		valid++;
	}

	if (valid >= 3) {
		raw = (sum - min_val - max_val) / (valid - 2);
		fg->batt_temp = sm5703_fg_adc_to_temp(fg, raw);
	} else if (valid > 0) {
		raw = sum / valid;
		fg->batt_temp = sm5703_fg_adc_to_temp(fg, raw);
	} else {
		fg->batt_temp = fg->temp_fg;
	}

	return fg->batt_temp;
}

static bool sm5703_fg_needs_init(struct sm5703_fg *fg)
{
	int ret = sm5703_fg_read_word(fg, SM5703_FG_REG_OP_STATUS);

	if (ret < 0)
		return false;

	return (ret & SM5703_FG_INIT_CHECK_MASK) != SM5703_FG_DISABLE_RE_INIT;
}

static u16 sm5703_fg_calculate_iocv(struct sm5703_fg *fg)
{
	int i, ret;
	int max_v = 0, min_v = 0, sum = 0;
	int l_avg = 0, s_avg = 0, l_minmax_offset = 0;

	for (i = SM5703_FG_REG_IOCV_B_L_MIN; i <= SM5703_FG_REG_IOCV_B_L_MAX; i++) {
		ret = sm5703_fg_read_word(fg, i);
		if (ret < 0)
			ret = 0;
		if (i == SM5703_FG_REG_IOCV_B_L_MIN) {
			max_v = ret;
			min_v = ret;
			sum = ret;
		} else {
			if (ret > max_v)
				max_v = ret;
			else if (ret < min_v)
				min_v = ret;
			sum += ret;
		}
	}
	sum -= max_v + min_v;
	l_minmax_offset = max_v - min_v;
	l_avg = sum / (SM5703_FG_REG_IOCV_B_L_MAX - SM5703_FG_REG_IOCV_B_L_MIN - 1);

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_END_V_IDX);
	if (ret >= 0 && (ret & 0x0030) == 0x0030) {
		for (i = SM5703_FG_REG_IOCV_B_S_MIN;
		     i <= SM5703_FG_REG_IOCV_B_S_MAX; i++) {
			ret = sm5703_fg_read_word(fg, i);
			if (ret < 0)
				ret = 0;
			if (i == SM5703_FG_REG_IOCV_B_S_MIN) {
				max_v = ret;
				min_v = ret;
				sum = ret;
			} else {
				if (ret > max_v)
					max_v = ret;
				else if (ret < min_v)
					min_v = ret;
				sum += ret;
			}
		}
		sum -= max_v + min_v;
		s_avg = sum / (SM5703_FG_REG_IOCV_B_S_MAX -
			       SM5703_FG_REG_IOCV_B_S_MIN - 1);
	}

	if ((abs(l_avg - s_avg) > 0x29 && l_minmax_offset < 0xCC) || s_avg == 0)
		return (u16)l_avg;

	return (u16)s_avg;
}

static void sm5703_fg_reg_init(struct sm5703_fg *fg, bool is_surge)
{
	struct sm5703_fg_batt_params *p = &fg->params;
	u16 write_table[SM5703_FG_NUM_TABLES][SM5703_FG_TABLE_ENTRIES];
	u16 val;
	u8 table_reg;
	int i, j, ret;

	dev_info(fg->dev, "Initializing SM5703 fuel gauge battery model\n");

	/* Unlock parameter registers */
	sm5703_fg_write_word(fg, SM5703_FG_REG_PARAM_CTRL,
			     SM5703_FG_PARAM_UNLOCK_CODE);

	for (i = 0; i < 3; i++)
		sm5703_fg_write_word(fg, SM5703_FG_REG_RCE0 + i,
				     p->rce_value[i]);

	sm5703_fg_write_word(fg, SM5703_FG_REG_DTCD, p->dtcd_value);
	sm5703_fg_write_word(fg, SM5703_FG_REG_RS, p->rs_value[0]);
	sm5703_fg_write_word(fg, SM5703_FG_REG_VIT_PERIOD, p->vit_period);

	/* Unlock table registers with length */
	sm5703_fg_write_word(fg, SM5703_FG_REG_PARAM_CTRL,
			     SM5703_FG_PARAM_UNLOCK_CODE | SM5703_FG_TABLE_LEN);

	for (i = SM5703_FG_NUM_TABLES - 1; i >= 0; i--) {
		for (j = 0; j < SM5703_FG_TABLE_ENTRIES; j++)
			write_table[i][j] = p->battery_table[i][j];

		if (i == SM5703_FG_Q_TABLE && p->q_max_now) {
			write_table[i][SM5703_FG_TABLE_LEN - 1] = p->q_max_now;
			write_table[i][SM5703_FG_TABLE_LEN] =
				p->q_max_now + (p->q_max_now / 1000);
		} else if (i != SM5703_FG_Q_TABLE && p->v_max_now) {
			write_table[i][SM5703_FG_TABLE_LEN - 1] = p->v_max_now;
			if (write_table[i][SM5703_FG_TABLE_LEN - 1] <
			    write_table[i][SM5703_FG_TABLE_LEN - 2]) {
				write_table[i][SM5703_FG_TABLE_LEN - 2] =
					write_table[i][SM5703_FG_TABLE_LEN - 1] - 0x18;
				write_table[SM5703_FG_Q_TABLE][SM5703_FG_TABLE_LEN - 2] =
					(write_table[SM5703_FG_Q_TABLE][SM5703_FG_TABLE_LEN - 1] * 99) / 100;
			}
		}
	}

	for (i = 0; i < SM5703_FG_NUM_TABLES; i++) {
		table_reg = SM5703_FG_REG_TABLE_START + (i << 4);
		for (j = 0; j < SM5703_FG_TABLE_ENTRIES; j++) {
			sm5703_fg_write_word(fg, table_reg + j,
					     write_table[i][j]);
			msleep(10);
			ret = sm5703_fg_read_word(fg, table_reg + j);
			if (ret != write_table[i][j])
				sm5703_fg_write_word(fg, table_reg + j,
						     write_table[i][j]);
		}
	}

	/* Mix mode & RS parameters */
	sm5703_fg_write_word(fg, SM5703_FG_REG_RS_MIX_FACTOR, p->rs_value[1]);
	sm5703_fg_write_word(fg, SM5703_FG_REG_RS_MAX, p->rs_value[2]);
	sm5703_fg_write_word(fg, SM5703_FG_REG_RS_MIN, p->rs_value[3]);
	sm5703_fg_write_word(fg, SM5703_FG_REG_MIX_RATE, p->mix_value[0]);
	sm5703_fg_write_word(fg, SM5703_FG_REG_MIX_INIT_BLANK, p->mix_value[1]);

	/* Calibration registers */
	sm5703_fg_write_word(fg, SM5703_FG_REG_VOLT_CAL, p->volt_cal);
	sm5703_fg_write_word(fg, SM5703_FG_REG_CURR_CAL, p->curr_cal);
	sm5703_fg_write_word(fg, SM5703_FG_REG_TOPOFFSOC, p->topoff_soc);

	/* Control register */
	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_CNTL);
	val = (ret < 0) ? 0 : (u16)ret;
	val &= ~SM5703_FG_ENABLE_TOPOFF_SOC;
	val |= SM5703_FG_ENABLE_MIX_MODE | SM5703_FG_ENABLE_TEMP_MEASURE |
	       SM5703_FG_ENABLE_MANUAL_OCV;
	if (p->enable_topoff_soc)
		val |= SM5703_FG_ENABLE_TOPOFF_SOC;
	val |= (p->data_ver << 5) & SM5703_FG_BATTERY_VERSION_MASK;
	sm5703_fg_write_word(fg, SM5703_FG_REG_CNTL, val);

	/* Lock parameters */
	sm5703_fg_write_word(fg, SM5703_FG_REG_PARAM_CTRL,
			     SM5703_FG_PARAM_LOCK_CODE | SM5703_FG_TABLE_LEN);

	/* Initial OCV */
	if (is_surge && fg->ocv_mv > 0)
		val = (u16)((fg->ocv_mv << 8) / 125);
	else
		val = sm5703_fg_calculate_iocv(fg);

	sm5703_fg_write_word(fg, SM5703_FG_REG_IOCV_MAN, val);
}

static int sm5703_fg_chip_init(struct sm5703_fg *fg, bool is_surge)
{
	int ret;
	u16 cntl;

	fg->initialized = false;
	fg->iocv_error_count = 0;

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_DEVICE_ID);
	if (ret < 0) {
		dev_err(fg->dev, "Failed to read device ID (%d)\n", ret);
		return ret;
	}
	dev_info(fg->dev, "SM5703 fuel gauge found (device id: 0x%04x, batt=%s)\n",
		 ret, fg->batt_type == SM5703_BATT_ATL ? "ATL" : "SDI");

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_CNTL);
	if (ret >= 0) {
		cntl = ret & ~SM5703_FG_ENABLE_TOPOFF_SOC;
		if (fg->params.enable_topoff_soc)
			cntl |= SM5703_FG_ENABLE_TOPOFF_SOC;
		sm5703_fg_write_word(fg, SM5703_FG_REG_CNTL, cntl);
	}

	if (sm5703_fg_needs_init(fg))
		sm5703_fg_reg_init(fg, is_surge);

	fg->avg_vbat_mv = sm5703_fg_read_vbat(fg);
	fg->p_vbat_mv = fg->avg_vbat_mv;
	fg->temp_fg = sm5703_fg_read_internal_temp(fg);
	fg->ocv_mv = sm5703_fg_read_ocv(fg);
	fg->initialized = true;

	return 0;
}

static void sm5703_fg_abnormal_reset_check(struct sm5703_fg *fg)
{
	int status, cntl;

	if (!fg->initialized)
		return;

	status = sm5703_fg_read_word(fg, SM5703_FG_REG_OP_STATUS);
	if (status < 0 ||
	    (status & SM5703_FG_INIT_CHECK_MASK) == SM5703_FG_DISABLE_RE_INIT)
		return;

	cntl = sm5703_fg_read_word(fg, SM5703_FG_REG_CNTL);
	if (cntl != SM5703_FG_CNTL_DEFAULT)
		return;

	dev_warn(fg->dev, "Abnormal FG reset detected, re-initializing\n");
	sm5703_fg_verified_write_word(fg, SM5703_FG_REG_MISC,
				      SM5703_FG_SW_RESET_CODE);
	msleep(200);
	sm5703_fg_chip_init(fg, true);
}

static void sm5703_fg_set_rs_manual(struct sm5703_fg *fg, u16 rs_val)
{
	int cntl;

	sm5703_fg_write_word(fg, SM5703_FG_REG_RS_MAN, rs_val);
	sm5703_fg_write_word(fg, SM5703_FG_REG_PARAM_RUN_UPDATE, 0);
	sm5703_fg_write_word(fg, SM5703_FG_REG_PARAM_RUN_UPDATE, 1);

	cntl = sm5703_fg_read_word(fg, SM5703_FG_REG_CNTL);
	if (cntl >= 0) {
		cntl |= SM5703_FG_ENABLE_MIX_MODE | SM5703_FG_ENABLE_RS_MAN_MODE;
		sm5703_fg_write_word(fg, SM5703_FG_REG_CNTL, (u16)cntl);
	}
}

static void sm5703_fg_set_rs_auto(struct sm5703_fg *fg)
{
	int cntl;

	cntl = sm5703_fg_read_word(fg, SM5703_FG_REG_CNTL);
	if (cntl >= 0) {
		cntl = (cntl | SM5703_FG_ENABLE_MIX_MODE) &
		       ~SM5703_FG_ENABLE_RS_MAN_MODE;
		sm5703_fg_write_word(fg, SM5703_FG_REG_CNTL, (u16)cntl);
	}
}

static void sm5703_fg_vbatocv_check(struct sm5703_fg *fg, bool ta_exist)
{
	struct sm5703_fg_batt_params *p = &fg->params;
	u32 poff, poff_off;
	u16 rs_adj;

	if (abs(fg->curr_ma) < 40 ||
	    (ta_exist && abs(fg->curr_ma) < (int)p->min_charge_curr)) {
		if (abs(fg->ocv_mv - fg->vbat_mv) > 30)
			fg->iocv_error_count++;
		if (fg->iocv_error_count > 5)
			fg->iocv_error_count = 6;
	} else {
		fg->iocv_error_count = 0;
	}

	if (fg->iocv_error_count > 5) {
		if (abs(fg->p_vbat_mv - fg->vbat_mv) > 15)
			fg->iocv_error_count = 0;
		else
			sm5703_fg_set_rs_manual(fg, p->rs_value[0]);
	} else {
		if ((fg->batt_temp / 10) > 15) {
			poff = p->n_tem_poff;
			poff_off = p->n_tem_poff_offset;
		} else {
			poff = p->l_tem_poff;
			poff_off = p->l_tem_poff_offset;
		}

		if (!ta_exist && fg->p_vbat_mv < (int)poff &&
		    fg->vbat_mv < (int)poff) {
			/* gts210vewifi RS manual scaling from stock 3.10 */
			u32 rs_base = (p->rs_value[0] > 120) ?
				      (p->rs_value[0] - 120) : p->rs_value[0];

			if (fg->p_vbat_mv < (int)(poff - poff_off) &&
			    fg->vbat_mv < (int)(poff - poff_off))
				rs_adj = rs_base >> 2;
			else
				rs_adj = rs_base >> 1;

			sm5703_fg_set_rs_manual(fg, rs_adj);
		} else {
			sm5703_fg_set_rs_auto(fg);
		}
	}

	fg->p_vbat_mv = fg->vbat_mv;
	fg->p_curr_ma = fg->curr_ma;
}

static int sm5703_fg_read_raw_soc(struct sm5703_fg *fg, bool ta_exist)
{
	struct sm5703_fg_batt_params *p = &fg->params;
	int ret, soc, curr_cal, temp_cal_fact, temp_gap;

	sm5703_fg_abnormal_reset_check(fg);
	sm5703_fg_vbatocv_check(fg, ta_exist);

	curr_cal = p->curr_cal;
	if (ta_exist)
		curr_cal += p->charge_offset_cal << 8;

	if (p->temp_offset) {
		temp_cal_fact = (p->temp_std - (fg->temp_fg / 10)) /
				p->temp_offset;
		temp_cal_fact *= p->temp_offset_cal;
		curr_cal += temp_cal_fact << 8;
	}

	temp_gap = (fg->batt_temp / 10) - p->temp_std;
	if (p->en_high_temp_cal && temp_gap > 0 && p->high_temp_cal_denom) {
		int fact = ta_exist ? p->high_temp_p_cal_fact :
				      p->high_temp_n_cal_fact;
		curr_cal += ((temp_gap / p->high_temp_cal_denom) * fact) << 8;
	} else if (p->en_low_temp_cal && temp_gap < 0 && p->low_temp_cal_denom) {
		int fact = ta_exist ? p->low_temp_p_cal_fact :
				      p->low_temp_n_cal_fact;
		curr_cal += (((-temp_gap) / p->low_temp_cal_denom) * fact) << 8;
	}

	sm5703_fg_write_word(fg, SM5703_FG_REG_CURR_CAL, (u16)curr_cal);

	ret = sm5703_fg_read_word(fg, SM5703_FG_REG_SOC);
	if (ret < 0) {
		dev_err(fg->dev, "Failed to read SOC (%d)\n", ret);
		return fg->raw_soc ? fg->raw_soc : 500;
	}

	soc = ((ret & 0xFF00) >> 8) * 10;
	soc += ((ret & 0x00FF) * 10) / 256;
	fg->raw_soc = soc;

	if (fg->volt_alert_flag && fg->batt_temp < -100) {
		fg->raw_soc = 0;
		return 0;
	}

	return soc;
}

static int sm5703_fg_compute_capacity(struct sm5703_fg *fg, int raw_soc)
{
	int scaled, cap;

	if (raw_soc <= fg->capacity_min ||
	    fg->capacity_max <= fg->capacity_min) {
		scaled = 0;
	} else {
		scaled = (raw_soc - fg->capacity_min) * 1000 /
			 (fg->capacity_max - fg->capacity_min);
	}

	scaled = clamp(scaled, 0, 1000);
	cap = scaled / 10;

	if ((!fg->is_charging || (fg->is_charging && fg->curr_ma < 0)) &&
	    fg->force_dec_mode == SM5703_FG_COLD_MODE) {
		cap = 0;
	} else if (fg->force_dec_mode == SM5703_FG_RECOVERY_MODE &&
		   cap == fg->capacity_old) {
		fg->force_dec_mode = SM5703_FG_NORMAL_MODE;
	}

	if (cap > fg->fuel_alert_soc && fg->fuel_alerted)
		sm5703_fg_fuelalert_init_locked(fg);

	if (fg->initial_soc_update &&
	    fg->force_dec_mode == SM5703_FG_NORMAL_MODE) {
		fg->capacity_old = cap;
		fg->initial_soc_update = false;
		return cap;
	}

	/* Atomic +/-1% step smoothing and suppress upward jump on discharge */
	if (fg->capacity_old < cap) {
		if (!fg->is_charging)
			cap = fg->capacity_old;
		else
			cap = fg->capacity_old + 1;
	} else if (fg->capacity_old > cap) {
		cap = fg->capacity_old - 1;
	}

	fg->capacity_old = cap;
	return cap;
}

static void sm5703_fg_update_all(struct sm5703_fg *fg)
{
	int chg_status, chg_health, batt_present;
	int raw_soc, new_cap, new_health;
	bool ta_exist, changed = false;

	mutex_lock(&fg->lock);

	sm5703_fg_query_charger(fg, &chg_status, &chg_health, &batt_present);
	fg->is_charging = (chg_status == POWER_SUPPLY_STATUS_CHARGING ||
			   chg_status == POWER_SUPPLY_STATUS_FULL);

	sm5703_fg_read_batt_temp(fg);
	sm5703_fg_read_vbat(fg);
	sm5703_fg_read_ocv(fg);
	sm5703_fg_read_curr(fg);

	ta_exist = ((chg_health == POWER_SUPPLY_HEALTH_GOOD) ||
		    fg->is_charging) && (fg->curr_ma > 30);

	raw_soc = sm5703_fg_read_raw_soc(fg, ta_exist);

	/* Dynamic max-capacity ceiling calibration when full */
	if (chg_status == POWER_SUPPLY_STATUS_FULL && raw_soc > 0) {
		int cap_max = clamp(raw_soc,
				    fg->capacity_max_default - fg->capacity_max_margin,
				    fg->capacity_max_default + fg->capacity_max_margin);
		fg->capacity_max = (cap_max * 99) / 100;
	}

	new_cap = sm5703_fg_compute_capacity(fg, raw_soc);

	if (fg->batt_temp >= fg->temp_high_thresh)
		new_health = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (fg->batt_temp <= fg->temp_low_thresh)
		new_health = POWER_SUPPLY_HEALTH_COLD;
	else if (chg_health == POWER_SUPPLY_HEALTH_OVERVOLTAGE)
		new_health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else
		new_health = POWER_SUPPLY_HEALTH_GOOD;

	if (new_cap != fg->capacity || chg_status != fg->status ||
	    new_health != fg->health || batt_present != fg->present)
		changed = true;

	fg->capacity = new_cap;
	fg->status = chg_status;
	fg->health = new_health;
	fg->present = batt_present;

	mutex_unlock(&fg->lock);

	if (changed && fg->psy)
		power_supply_changed(fg->psy);
}

static void sm5703_fg_monitor_work(struct work_struct *work)
{
	struct sm5703_fg *fg =
		container_of(work, struct sm5703_fg, monitor_work.work);
	unsigned long interval;

	sm5703_fg_update_all(fg);

	interval = fg->is_charging ? SM5703_FG_POLL_CHARGING_MS :
				     SM5703_FG_POLL_DISCHARGING_MS;
	schedule_delayed_work(&fg->monitor_work, msecs_to_jiffies(interval));
}

static void sm5703_fg_external_power_changed(struct power_supply *psy)
{
	struct sm5703_fg *fg = power_supply_get_drvdata(psy);

	mutex_lock(&fg->lock);
	if (fg->force_dec_mode != SM5703_FG_NORMAL_MODE) {
		fg->force_dec_mode = SM5703_FG_NORMAL_MODE;
		fg->initial_soc_update = true;
		sm5703_fg_fuelalert_init_locked(fg);
	}
	mutex_unlock(&fg->lock);

	mod_delayed_work(system_wq, &fg->monitor_work, 0);
}

static int sm5703_fg_capacity_level(struct sm5703_fg *fg)
{
	if (fg->status == POWER_SUPPLY_STATUS_FULL || fg->capacity >= 100)
		return POWER_SUPPLY_CAPACITY_LEVEL_FULL;
	if (fg->capacity >= 80)
		return POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
	if (fg->capacity >= 15)
		return POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
	if (fg->capacity >= 5)
		return POWER_SUPPLY_CAPACITY_LEVEL_LOW;

	return POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
}

static enum power_supply_property sm5703_fg_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int sm5703_fg_get_property(struct power_supply *psy,
				  enum power_supply_property psp,
				  union power_supply_propval *val)
{
	struct sm5703_fg *fg = power_supply_get_drvdata(psy);

	mutex_lock(&fg->lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = fg->status;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = fg->health;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = fg->present;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = fg->capacity;
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		val->intval = sm5703_fg_capacity_level(fg);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = fg->vbat_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_AVG:
		val->intval = fg->avg_vbat_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		val->intval = fg->ocv_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = fg->params.battery_type * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = SM5703_FG_DEFAULT_VMIN_UV;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = fg->curr_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		val->intval = fg->avg_curr_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = fg->batt_temp;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = fg->charge_full_design_uah;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = (int)div_s64((s64)fg->charge_full_design_uah *
					   fg->raw_soc, 1000);
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "SM5703";
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = fg->batt_type == SM5703_BATT_ATL ? "ATL" : "SDI";
		break;
	default:
		mutex_unlock(&fg->lock);
		return -EINVAL;
	}

	mutex_unlock(&fg->lock);
	return 0;
}

static const struct power_supply_desc sm5703_fg_psy_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = sm5703_fg_props,
	.num_properties = ARRAY_SIZE(sm5703_fg_props),
	.get_property = sm5703_fg_get_property,
	.external_power_changed = sm5703_fg_external_power_changed,
};

static irqreturn_t sm5703_fg_irq_thread(int irq, void *data)
{
	struct sm5703_fg *fg = data;
	int intfg, status;

	mutex_lock(&fg->lock);

	intfg = sm5703_fg_read_word(fg, SM5703_FG_REG_INTFG);
	if (intfg >= 0 && (intfg & fg->irq_ctrl)) {
		status = sm5703_fg_read_word(fg, SM5703_FG_REG_STATUS);
		if (status >= 0 && (status & fg->irq_ctrl)) {
			fg->fuel_alerted = true;
			if (status & SM5703_FG_ENABLE_V_ALARM) {
				dev_warn(fg->dev,
					 "Low-voltage alert triggered\n");
				fg->volt_alert_flag = true;
				fg->force_dec_mode = SM5703_FG_COLD_MODE;
			}
		}
	}

	mutex_unlock(&fg->lock);

	mod_delayed_work(system_wq, &fg->monitor_work, 0);

	return IRQ_HANDLED;
}

static enum sm5703_fg_batt_type sm5703_fg_detect_batt_id(struct sm5703_fg *fg)
{
	struct iio_channel *id_adc;
	struct gpio_desc *id_mux;
	int raw = 0, ret;

	id_adc = iio_channel_get(fg->dev, "batt-id");
	if (IS_ERR(id_adc))
		return SM5703_BATT_SDI;

	/*
	 * Acquire the BATT_ID/EAR_ADC mux GPIO only briefly during probe so
	 * the audio earjack driver can claim it without conflict afterwards.
	 */
	id_mux = gpiod_get_optional(fg->dev, "batt-id-mux", GPIOD_OUT_HIGH);
	if (!IS_ERR_OR_NULL(id_mux))
		usleep_range(1000, 2000);

	ret = iio_read_channel_raw(id_adc, &raw);

	if (!IS_ERR_OR_NULL(id_mux)) {
		gpiod_set_value_cansleep(id_mux, 0);
		gpiod_put(id_mux);
	}
	iio_channel_release(id_adc);

	if (ret < 0)
		return SM5703_BATT_SDI;

	dev_info(fg->dev, "Battery ID ADC = %d\n", raw);
	return (raw > SM5703_FG_SDI_ADC_MAX_LIMIT) ?
	       SM5703_BATT_ATL : SM5703_BATT_SDI;
}

static void sm5703_fg_parse_batt_params(struct sm5703_fg *fg,
					struct device_node *np)
{
	struct sm5703_fg_batt_params *p = &fg->params;
	char prop[64];
	u32 tmp8[8], tmp4[4], tmp3[3], tmp2[2];
	u32 id = fg->batt_type;
	int i;

	*p = gts210vewifi_sdi_defaults;
	if (id == SM5703_BATT_ATL) {
		p->n_tem_poff = 3400;
		p->charge_offset_cal = 2;
		p->curr_cal = 0x7D85;
	}

	if (!np)
		return;

	snprintf(prop, sizeof(prop), "battery%u,battery-type", id);
	of_property_read_u32(np, prop, &p->battery_type);

	for (i = 0; i < SM5703_FG_NUM_TABLES; i++) {
		snprintf(prop, sizeof(prop), "battery%u,battery-table%d", id, i);
		of_property_read_u32_array(np, prop, p->battery_table[i],
					   SM5703_FG_TABLE_ENTRIES);
	}

	snprintf(prop, sizeof(prop), "battery%u,rce-value", id);
	if (!of_property_read_u32_array(np, prop, tmp3, 3))
		memcpy(p->rce_value, tmp3, sizeof(tmp3));

	snprintf(prop, sizeof(prop), "battery%u,dtcd-value", id);
	of_property_read_u32(np, prop, &p->dtcd_value);

	snprintf(prop, sizeof(prop), "battery%u,rs-value", id);
	if (!of_property_read_u32_array(np, prop, tmp4, 4))
		memcpy(p->rs_value, tmp4, sizeof(tmp4));

	snprintf(prop, sizeof(prop), "battery%u,vit-period", id);
	of_property_read_u32(np, prop, &p->vit_period);

	snprintf(prop, sizeof(prop), "battery%u,mix-value", id);
	if (!of_property_read_u32_array(np, prop, tmp2, 2))
		memcpy(p->mix_value, tmp2, sizeof(tmp2));

	snprintf(prop, sizeof(prop), "battery%u,topoff-soc", id);
	if (!of_property_read_u32_array(np, prop, tmp2, 2)) {
		p->enable_topoff_soc = tmp2[0];
		p->topoff_soc = tmp2[1];
	}

	snprintf(prop, sizeof(prop), "battery%u,volt-cal", id);
	of_property_read_u32(np, prop, &p->volt_cal);

	snprintf(prop, sizeof(prop), "battery%u,curr-cal", id);
	of_property_read_u32(np, prop, &p->curr_cal);

	snprintf(prop, sizeof(prop), "battery%u,temp-std", id);
	of_property_read_s32(np, prop, &p->temp_std);

	snprintf(prop, sizeof(prop), "battery%u,temp-offset", id);
	of_property_read_s32(np, prop, &p->temp_offset);

	snprintf(prop, sizeof(prop), "battery%u,temp-offset-cal", id);
	of_property_read_s32(np, prop, &p->temp_offset_cal);

	snprintf(prop, sizeof(prop), "battery%u,charge-offset-cal", id);
	of_property_read_s32(np, prop, &p->charge_offset_cal);

	snprintf(prop, sizeof(prop), "battery%u,min-charge-curr", id);
	of_property_read_u32(np, prop, &p->min_charge_curr);

	snprintf(prop, sizeof(prop), "battery%u,ext-temp-cal", id);
	if (!of_property_read_u32_array(np, prop, tmp8, 8)) {
		p->en_high_temp_cal = tmp8[0];
		p->high_temp_cal_denom = (s32)tmp8[1];
		p->high_temp_p_cal_fact = (s32)tmp8[2];
		p->high_temp_n_cal_fact = (s32)tmp8[3];
		p->en_low_temp_cal = tmp8[4];
		p->low_temp_cal_denom = (s32)tmp8[5];
		p->low_temp_p_cal_fact = (s32)tmp8[6];
		p->low_temp_n_cal_fact = (s32)tmp8[7];
	}

	snprintf(prop, sizeof(prop), "battery%u,tem-poff", id);
	if (!of_property_read_u32_array(np, prop, tmp4, 4)) {
		p->n_tem_poff = tmp4[0];
		p->n_tem_poff_offset = tmp4[1];
		p->l_tem_poff = tmp4[2];
		p->l_tem_poff_offset = tmp4[3];
	}

	snprintf(prop, sizeof(prop), "battery%u,v-alarm", id);
	of_property_read_u32(np, prop, &p->v_alarm);

	snprintf(prop, sizeof(prop), "battery%u,v-max-table", id);
	of_property_read_u32_index(np, prop, 0, &p->v_max_now);

	snprintf(prop, sizeof(prop), "battery%u,q-max-table", id);
	of_property_read_u32_index(np, prop, 0, &p->q_max_now);

	snprintf(prop, sizeof(prop), "battery%u,data-ver", id);
	of_property_read_u32(np, prop, &p->data_ver);
}

static int sm5703_fg_parse_dt(struct sm5703_fg *fg)
{
	struct device_node *np = fg->dev->of_node;
	struct device_node *params_np;
	int adc_len, data_len, ret;

	fg->capacity_max_default = 990;
	fg->capacity_max_margin = 60;
	fg->capacity_min = 0;
	fg->fuel_alert_soc = 1;
	fg->charge_full_design_uah = SM5703_FG_DEFAULT_CHARGE_FULL_UAH;
	fg->temp_high_thresh = SM5703_FG_DEFAULT_TEMP_HIGH;
	fg->temp_low_thresh = SM5703_FG_DEFAULT_TEMP_LOW;
	fg->charger_name = "sm5703-charger";

	if (np) {
		of_property_read_s32(np, "siliconmitus,capacity-max",
				     &fg->capacity_max_default);
		of_property_read_s32(np, "siliconmitus,capacity-max-margin",
				     &fg->capacity_max_margin);
		of_property_read_s32(np, "siliconmitus,capacity-min",
				     &fg->capacity_min);
		of_property_read_s32(np, "siliconmitus,fuel-alert-soc",
				     &fg->fuel_alert_soc);
		of_property_read_s32(np, "charge-full-design-microamp-hours",
				     &fg->charge_full_design_uah);
		of_property_read_s32(np, "siliconmitus,temp-high-threshold",
				     &fg->temp_high_thresh);
		of_property_read_s32(np, "siliconmitus,temp-low-threshold",
				     &fg->temp_low_thresh);
		of_property_read_string(np, "siliconmitus,charger-name",
					&fg->charger_name);

		adc_len = of_property_count_u32_elems(np, "siliconmitus,temp-table-adc");
		data_len = of_property_count_u32_elems(np, "siliconmitus,temp-table-data");
		if (adc_len > 1 && adc_len == data_len) {
			fg->temp_table_adc = devm_kcalloc(fg->dev, adc_len,
							  sizeof(u32), GFP_KERNEL);
			fg->temp_table_data = devm_kcalloc(fg->dev, data_len,
							   sizeof(s32), GFP_KERNEL);
			if (!fg->temp_table_adc || !fg->temp_table_data)
				return -ENOMEM;

			ret = of_property_read_u32_array(np,
					"siliconmitus,temp-table-adc",
					fg->temp_table_adc, adc_len);
			if (!ret)
				ret = of_property_read_u32_array(np,
					"siliconmitus,temp-table-data",
					(u32 *)fg->temp_table_data, data_len);
			if (!ret)
				fg->temp_table_len = adc_len;
		}
	}

	fg->capacity_max = fg->capacity_max_default;
	fg->batt_type = sm5703_fg_detect_batt_id(fg);

	params_np = np ? of_get_child_by_name(np, "battery-params") : NULL;
	sm5703_fg_parse_batt_params(fg, params_np ? params_np : np);
	of_node_put(params_np);

	return 0;
}

static int sm5703_fg_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct sm5703_fg *fg;
	int ret;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_I2C_BLOCK))
		return -EIO;

	fg = devm_kzalloc(&client->dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;

	fg->client = client;
	fg->dev = &client->dev;
	fg->batt_temp = 250;
	fg->temp_fg = 250;
	fg->status = POWER_SUPPLY_STATUS_DISCHARGING;
	fg->health = POWER_SUPPLY_HEALTH_GOOD;
	fg->present = 1;
	fg->initial_soc_update = true;
	fg->force_dec_mode = SM5703_FG_NORMAL_MODE;

	mutex_init(&fg->lock);
	i2c_set_clientdata(client, fg);

	/* Optional VADC battery thermistor channel (defer if VADC not up yet) */
	fg->temp_adc = devm_iio_channel_get(fg->dev, "batt-temp");
	if (IS_ERR(fg->temp_adc)) {
		ret = PTR_ERR(fg->temp_adc);
		if (ret == -EPROBE_DEFER)
			return ret;
		dev_warn(fg->dev,
			 "batt-temp IIO channel unavailable (%d), using FG internal temp\n",
			 ret);
		fg->temp_adc = NULL;
	}

	fg->temp_mux_gpio = devm_gpiod_get_optional(fg->dev, "temp-mux",
						    GPIOD_OUT_HIGH);
	if (IS_ERR(fg->temp_mux_gpio))
		return dev_err_probe(fg->dev, PTR_ERR(fg->temp_mux_gpio),
				     "Failed to request temp-mux GPIO\n");

	ret = sm5703_fg_parse_dt(fg);
	if (ret)
		return ret;

	mutex_lock(&fg->lock);
	ret = sm5703_fg_chip_init(fg, false);
	if (ret) {
		mutex_unlock(&fg->lock);
		return dev_err_probe(fg->dev, ret,
				     "Failed to initialize SM5703 fuel gauge\n");
	}
	sm5703_fg_fuelalert_init_locked(fg);
	mutex_unlock(&fg->lock);

	/* Take initial measurement before registering the power supply */
	sm5703_fg_update_all(fg);

	ret = devm_delayed_work_autocancel(fg->dev, &fg->monitor_work,
					   sm5703_fg_monitor_work);
	if (ret)
		return ret;

	psy_cfg.fwnode = dev_fwnode(fg->dev);
	psy_cfg.drv_data = fg;

	fg->psy = devm_power_supply_register(fg->dev, &sm5703_fg_psy_desc,
					     &psy_cfg);
	if (IS_ERR(fg->psy))
		return dev_err_probe(fg->dev, PTR_ERR(fg->psy),
				     "Failed to register battery power supply\n");

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(fg->dev, client->irq, NULL,
						sm5703_fg_irq_thread,
						IRQF_TRIGGER_FALLING |
						IRQF_TRIGGER_RISING |
						IRQF_ONESHOT,
						"sm5703-fuelgauge", fg);
		if (ret)
			return dev_err_probe(fg->dev, ret,
					     "Failed to request fuel gauge IRQ\n");
	}

	device_init_wakeup(fg->dev, true);

	schedule_delayed_work(&fg->monitor_work,
			      msecs_to_jiffies(SM5703_FG_POLL_CHARGING_MS));

	dev_info(fg->dev,
		 "SM5703 fuel gauge ready (soc=%d%%, vbat=%dmV, temp=%d.%dC)\n",
		 fg->capacity, fg->vbat_mv, fg->batt_temp / 10,
		 abs(fg->batt_temp % 10));

	return 0;
}

static int sm5703_fg_suspend(struct device *dev)
{
	struct sm5703_fg *fg = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&fg->monitor_work);
	if (device_may_wakeup(dev) && fg->client->irq > 0)
		enable_irq_wake(fg->client->irq);

	return 0;
}

static int sm5703_fg_resume(struct device *dev)
{
	struct sm5703_fg *fg = dev_get_drvdata(dev);

	if (device_may_wakeup(dev) && fg->client->irq > 0)
		disable_irq_wake(fg->client->irq);

	mutex_lock(&fg->lock);
	fg->initial_soc_update = true;
	mutex_unlock(&fg->lock);

	schedule_delayed_work(&fg->monitor_work, msecs_to_jiffies(500));

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sm5703_fg_pm_ops,
				sm5703_fg_suspend, sm5703_fg_resume);

static const struct i2c_device_id sm5703_fg_id[] = {
	{ "sm5703-fuelgauge" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sm5703_fg_id);

static const struct of_device_id sm5703_fg_of_match[] = {
	{ .compatible = "siliconmitus,sm5703-fuelgauge" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm5703_fg_of_match);

static struct i2c_driver sm5703_fg_driver = {
	.driver = {
		.name = "sm5703-fuelgauge",
		.of_match_table = sm5703_fg_of_match,
		.pm = pm_sleep_ptr(&sm5703_fg_pm_ops),
	},
	.probe = sm5703_fg_probe,
	.id_table = sm5703_fg_id,
};
module_i2c_driver(sm5703_fg_driver);

MODULE_DESCRIPTION("Silicon Mitus SM5703 battery fuel gauge driver");
MODULE_LICENSE("GPL");
