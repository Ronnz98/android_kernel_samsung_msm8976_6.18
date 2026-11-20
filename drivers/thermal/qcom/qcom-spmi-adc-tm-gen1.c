// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SPMI PMIC Gen1 VADC Thermal Monitor (BTM) driver
 *
 * Supports PM8950 / PM8916 generation VADC_TM peripherals (typically at 0x3400)
 * which have M0..M7 threshold channels, MULTI_MEAS_EN, LOW/HIGH_THR_INT_EN,
 * and separate high/low threshold interrupts.
 *
 * Based on Qualcomm 3.10 qpnp-adc-tm.c and mainline qcom-spmi-adc-tm5.c.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/iio/adc/qcom-vadc-common.h>
#include <linux/iio/consumer.h>
#include <linux/iio/iio.h>
#include <linux/interrupt.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/unaligned.h>

#include "../thermal_hwmon.h"

#define ADC_TM_GEN1_MAX_CHANNELS		8
#define ADC_TM_GEN1_MAX_ADC_CHAN		0xff

#define ADC_TM_GEN1_REVISION3			0x02
#define ADC_TM_GEN1_REV3_8CH_MIN		2
#define ADC_TM_GEN1_PERPH_TYPE			0x04
#define ADC_TM_GEN1_PERPH_TYPE_ADC		0x08
#define ADC_TM_GEN1_PERPH_SUBTYPE		0x05
#define ADC_TM_GEN1_SUBTYPE_VADC_TM		0x02
#define ADC_TM_GEN1_SUBTYPE_2CH			0x22

#define ADC_TM_GEN1_STATUS1			0x08
#define ADC_TM_GEN1_STATUS1_MEAS_INT_EN		BIT(2)
#define ADC_TM_GEN1_STATUS1_REQ_STS		BIT(1)
#define ADC_TM_GEN1_STATUS1_EOC			BIT(0)
#define ADC_TM_GEN1_STATUS_LOW			0x0a
#define ADC_TM_GEN1_STATUS_HIGH			0x0b

#define ADC_TM_GEN1_MODE_CTL			0x40
#define ADC_TM_GEN1_OP_MODE_SHIFT		3
#define ADC_TM_GEN1_OP_MODE_NORMAL		0
#define ADC_TM_GEN1_OP_MODE_MEAS_INTERVAL	2
#define ADC_TM_GEN1_AMUX_TRIM_EN		BIT(1)
#define ADC_TM_GEN1_ADC_TRIM_EN			BIT(0)

#define ADC_TM_GEN1_MULTI_MEAS_EN		0x41
#define ADC_TM_GEN1_LOW_THR_INT_EN		0x42
#define ADC_TM_GEN1_HIGH_THR_INT_EN		0x43

#define ADC_TM_GEN1_EN_CTL1			0x46
#define ADC_TM_GEN1_EN				BIT(7)

#define ADC_TM_GEN1_ADC_DIG_PARAM		0x50
#define ADC_TM_GEN1_DEC_RATIO_SHIFT		3

#define ADC_TM_GEN1_HW_SETTLE_DELAY		0x51

#define ADC_TM_GEN1_CONV_REQ			0x52
#define ADC_TM_GEN1_CONV_REQ_SET		BIT(7)

#define ADC_TM_GEN1_MEAS_INTERVAL_CTL		0x57
#define ADC_TM_GEN1_TIMER1_3P9MS		3

#define ADC_TM_GEN1_MEAS_INTERVAL_CTL2		0x58
#define ADC_TM_GEN1_TIMER2_MASK			GENMASK(7, 4)
#define ADC_TM_GEN1_TIMER2_1S			10
#define ADC_TM_GEN1_TIMER3_MASK			GENMASK(3, 0)
#define ADC_TM_GEN1_TIMER3_4S			4

#define ADC_TM_GEN1_MEAS_INTERVAL_OP_CTL	0x59
#define ADC_TM_GEN1_MEAS_INTERVAL_OP		BIT(7)
#define ADC_TM_GEN1_TIMER_SEL_MASK		GENMASK(1, 0)
#define ADC_TM_GEN1_TIMER_SEL_1			0
#define ADC_TM_GEN1_TIMER_SEL_2			1
#define ADC_TM_GEN1_TIMER_SEL_3			2

#define ADC_TM_GEN1_FAST_AVG_CTL		0x5a
#define ADC_TM_GEN1_FAST_AVG_EN			0x5b
#define ADC_TM_GEN1_FAST_AVG_ENABLED		BIT(7)

#define ADC_TM_GEN1_POLL_MIN_US			2000
#define ADC_TM_GEN1_POLL_MAX_US			2100
#define ADC_TM_GEN1_POLL_RETRIES		100

struct adc_tm_gen1_ch_regs {
	u16 ch_sel;
	u16 low_thr;
	u16 high_thr;
	u16 meas_interval_ctl;
};

static const struct adc_tm_gen1_ch_regs adc_tm_gen1_regs[ADC_TM_GEN1_MAX_CHANNELS] = {
	[0] = { 0x48, 0x5c, 0x5e, 0x59 },
	[1] = { 0x68, 0x69, 0x6b, 0x6d },
	[2] = { 0x70, 0x71, 0x73, 0x75 },
	[3] = { 0x78, 0x79, 0x7b, 0x7d },
	[4] = { 0x80, 0x81, 0x83, 0x85 },
	[5] = { 0x88, 0x89, 0x8b, 0x8d },
	[6] = { 0x90, 0x91, 0x93, 0x95 },
	[7] = { 0x98, 0x99, 0x9b, 0x9d },
};

struct adc_tm_gen1_chip;

struct adc_tm_gen1_channel {
	unsigned int channel;
	unsigned int adc_channel;
	unsigned int hw_settle_time;
	struct iio_channel *iio;
	struct adc_tm_gen1_chip *chip;
	struct thermal_zone_device *tzd;
};

struct adc_tm_gen1_chip {
	struct regmap *regmap;
	struct device *dev;
	u16 base;
	unsigned int max_channels;
	unsigned int nchannels;
	unsigned int decimation;
	unsigned int avg_samples;
	struct adc_tm_gen1_channel *channels;
	struct iio_channel *vdd_chan;
	struct iio_channel *gnd_chan;
	struct vadc_linear_graph calib_graph;
	bool calibrated;
	struct mutex lock;
};

static int adc_tm_gen1_read(struct adc_tm_gen1_chip *chip, u16 offset, u8 *val)
{
	unsigned int regval;
	int ret;

	ret = regmap_read(chip->regmap, chip->base + offset, &regval);
	if (ret)
		return ret;

	*val = regval;
	return 0;
}

static int adc_tm_gen1_write(struct adc_tm_gen1_chip *chip, u16 offset, u8 val)
{
	return regmap_write(chip->regmap, chip->base + offset, val);
}

static int adc_tm_gen1_write_u16(struct adc_tm_gen1_chip *chip, u16 offset,
				 u16 val)
{
	u8 buf[2];

	put_unaligned_le16(val, buf);
	return regmap_bulk_write(chip->regmap, chip->base + offset, buf,
				 sizeof(buf));
}

static int adc_tm_gen1_update_bits(struct adc_tm_gen1_chip *chip, u16 offset,
				   u8 mask, u8 val)
{
	return regmap_update_bits(chip->regmap, chip->base + offset, mask, val);
}

static void adc_tm_gen1_calibrate(struct adc_tm_gen1_chip *chip)
{
	int vdd_code, gnd_code;
	int ret;

	if (chip->calibrated || !chip->vdd_chan || !chip->gnd_chan)
		return;

	ret = iio_read_channel_raw(chip->vdd_chan, &vdd_code);
	if (ret < 0)
		return;

	ret = iio_read_channel_raw(chip->gnd_chan, &gnd_code);
	if (ret < 0)
		return;

	if (vdd_code > gnd_code) {
		chip->calib_graph.gnd = gnd_code;
		chip->calib_graph.dy = vdd_code - gnd_code;
		chip->calib_graph.dx = VADC_RATIOMETRIC_RANGE;
		chip->calibrated = true;
	}
}

static int adc_tm_gen1_mode_select(struct adc_tm_gen1_chip *chip, u8 op_mode)
{
	u8 val = (op_mode << ADC_TM_GEN1_OP_MODE_SHIFT) |
		 ADC_TM_GEN1_AMUX_TRIM_EN | ADC_TM_GEN1_ADC_TRIM_EN;

	return adc_tm_gen1_write(chip, ADC_TM_GEN1_MODE_CTL, val);
}

static int adc_tm_gen1_stop_bank(struct adc_tm_gen1_chip *chip)
{
	u8 status1;
	int ret, count;

	ret = adc_tm_gen1_mode_select(chip, ADC_TM_GEN1_OP_MODE_NORMAL);
	if (ret)
		return ret;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_EN_CTL1, 0);
	if (ret)
		return ret;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_EN_CTL1, ADC_TM_GEN1_EN);
	if (ret)
		return ret;

	for (count = 0; count < ADC_TM_GEN1_POLL_RETRIES; count++) {
		ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_STATUS1, &status1);
		if (ret)
			return ret;

		if (!(status1 & ADC_TM_GEN1_STATUS1_REQ_STS))
			break;

		usleep_range(ADC_TM_GEN1_POLL_MIN_US, ADC_TM_GEN1_POLL_MAX_US);
	}

	if (count == ADC_TM_GEN1_POLL_RETRIES)
		dev_warn(chip->dev, "conversion still busy when stopping bank\n");

	ret = adc_tm_gen1_mode_select(chip, ADC_TM_GEN1_OP_MODE_MEAS_INTERVAL);
	if (ret)
		return ret;

	return adc_tm_gen1_write(chip, ADC_TM_GEN1_EN_CTL1, 0);
}

static int adc_tm_gen1_restart_if_needed(struct adc_tm_gen1_chip *chip)
{
	u8 meas_en, low_en, high_en;
	int ret;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_MULTI_MEAS_EN, &meas_en);
	if (ret)
		return ret;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_LOW_THR_INT_EN, &low_en);
	if (ret)
		return ret;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_HIGH_THR_INT_EN, &high_en);
	if (ret)
		return ret;

	if (!(meas_en & (low_en | high_en)))
		return 0;

	ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_MEAS_INTERVAL_OP_CTL,
				      ADC_TM_GEN1_MEAS_INTERVAL_OP,
				      ADC_TM_GEN1_MEAS_INTERVAL_OP);
	if (ret)
		return ret;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_EN_CTL1, ADC_TM_GEN1_EN);
	if (ret)
		return ret;

	return adc_tm_gen1_write(chip, ADC_TM_GEN1_CONV_REQ,
				 ADC_TM_GEN1_CONV_REQ_SET);
}

static irqreturn_t adc_tm_gen1_isr(int irq, void *data)
{
	struct adc_tm_gen1_chip *chip = data;
	u8 status_low, status_high, meas_en, low_en, high_en;
	u8 trig_low, trig_high, triggered = 0;
	unsigned int i;
	int ret;

	mutex_lock(&chip->lock);

	ret = adc_tm_gen1_stop_bank(chip);
	if (ret) {
		dev_err(chip->dev, "failed to stop bank in ISR: %d\n", ret);
		goto unlock;
	}

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_STATUS_LOW, &status_low);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_STATUS_HIGH, &status_high);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_LOW_THR_INT_EN, &low_en);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_HIGH_THR_INT_EN, &high_en);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_MULTI_MEAS_EN, &meas_en);
	if (ret)
		goto unlock;

	trig_low = meas_en & low_en & status_low;
	trig_high = meas_en & high_en & status_high;
	triggered = trig_low | trig_high;

	if (trig_low) {
		low_en &= ~trig_low;
		adc_tm_gen1_write(chip, ADC_TM_GEN1_LOW_THR_INT_EN, low_en);
	}

	if (trig_high) {
		high_en &= ~trig_high;
		adc_tm_gen1_write(chip, ADC_TM_GEN1_HIGH_THR_INT_EN, high_en);
	}

	if (triggered) {
		meas_en &= (low_en | high_en);
		adc_tm_gen1_write(chip, ADC_TM_GEN1_MULTI_MEAS_EN, meas_en);
	}

	adc_tm_gen1_restart_if_needed(chip);

unlock:
	mutex_unlock(&chip->lock);

	if (!triggered)
		return IRQ_HANDLED;

	for (i = 0; i < chip->nchannels; i++) {
		struct adc_tm_gen1_channel *ch = &chip->channels[i];

		if (!ch->tzd)
			continue;

		if (triggered & BIT(ch->channel))
			thermal_zone_device_update(ch->tzd,
						   THERMAL_EVENT_UNSPECIFIED);
	}

	return IRQ_HANDLED;
}

static int adc_tm_gen1_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct adc_tm_gen1_channel *channel = thermal_zone_device_priv(tz);
	static const struct u32_fract prescale_1_1 = { 1, 1 };
	struct adc_tm_gen1_chip *chip;
	int raw_code, ret;

	if (!channel || !channel->iio)
		return -EINVAL;

	if (iio_channel_has_info(channel->iio->channel, IIO_CHAN_INFO_PROCESSED))
		return iio_read_channel_processed(channel->iio, temp);

	ret = iio_read_channel_raw(channel->iio, &raw_code);
	if (ret < 0)
		return ret;

	chip = channel->chip;
	mutex_lock(&chip->lock);
	adc_tm_gen1_calibrate(chip);
	ret = qcom_vadc_scale(SCALE_THERM_100K_PULLUP, &chip->calib_graph,
			      &prescale_1_1, false, (u16)raw_code, temp);
	mutex_unlock(&chip->lock);

	return ret;
}

static int adc_tm_gen1_set_trips(struct thermal_zone_device *tz, int low,
				 int high)
{
	struct adc_tm_gen1_channel *channel = thermal_zone_device_priv(tz);
	const struct adc_tm_gen1_ch_regs *regs;
	struct adc_tm_gen1_chip *chip;
	u8 mask;
	int ret;

	if (!channel)
		return -EINVAL;

	chip = channel->chip;
	regs = &adc_tm_gen1_regs[channel->channel];
	mask = BIT(channel->channel);

	dev_dbg(chip->dev, "ch %u: set_trips low=%d high=%d mdegC\n",
		channel->channel, low, high);

	mutex_lock(&chip->lock);

	adc_tm_gen1_calibrate(chip);

	ret = adc_tm_gen1_stop_bank(chip);
	if (ret)
		goto unlock;

	if (high == INT_MAX && low <= -INT_MAX) {
		ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_LOW_THR_INT_EN,
					      mask, 0);
		if (ret)
			goto unlock;

		ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_HIGH_THR_INT_EN,
					      mask, 0);
		if (ret)
			goto unlock;

		ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_MULTI_MEAS_EN,
					      mask, 0);
		if (ret)
			goto unlock;

		ret = adc_tm_gen1_restart_if_needed(chip);
		goto unlock;
	}

	ret = adc_tm_gen1_write(chip, regs->ch_sel, channel->adc_channel);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_ADC_DIG_PARAM,
				chip->decimation << ADC_TM_GEN1_DEC_RATIO_SHIFT);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_HW_SETTLE_DELAY,
				channel->hw_settle_time);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_FAST_AVG_CTL,
				chip->avg_samples);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_FAST_AVG_EN,
				chip->avg_samples ? ADC_TM_GEN1_FAST_AVG_ENABLED : 0);
	if (ret)
		goto unlock;

	/* Select timer2 (1 s) for this channel; preserve bit 7 on M0 (0x59) */
	ret = adc_tm_gen1_update_bits(chip, regs->meas_interval_ctl,
				      ADC_TM_GEN1_TIMER_SEL_MASK,
				      ADC_TM_GEN1_TIMER_SEL_2);
	if (ret)
		goto unlock;

	/* NTC thermistor: higher temp corresponds to lower voltage (LOW_THR) */
	if (high != INT_MAX) {
		u16 low_code = qcom_vadc_temp_volt_scale(&chip->calib_graph,
							 high);

		ret = adc_tm_gen1_write_u16(chip, regs->low_thr, low_code);
		if (ret)
			goto unlock;

		ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_LOW_THR_INT_EN,
					      mask, mask);
		if (ret)
			goto unlock;
	} else {
		ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_LOW_THR_INT_EN,
					      mask, 0);
		if (ret)
			goto unlock;
	}

	/* NTC thermistor: lower temp corresponds to higher voltage (HIGH_THR) */
	if (low > -INT_MAX) {
		u16 high_code = qcom_vadc_temp_volt_scale(&chip->calib_graph,
							  low);

		ret = adc_tm_gen1_write_u16(chip, regs->high_thr, high_code);
		if (ret)
			goto unlock;

		ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_HIGH_THR_INT_EN,
					      mask, mask);
		if (ret)
			goto unlock;
	} else {
		ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_HIGH_THR_INT_EN,
					      mask, 0);
		if (ret)
			goto unlock;
	}

	ret = adc_tm_gen1_update_bits(chip, ADC_TM_GEN1_MULTI_MEAS_EN,
				      mask, mask);
	if (ret)
		goto unlock;

	ret = adc_tm_gen1_restart_if_needed(chip);

unlock:
	mutex_unlock(&chip->lock);
	return ret;
}

static const struct thermal_zone_device_ops adc_tm_gen1_thermal_ops = {
	.get_temp = adc_tm_gen1_get_temp,
	.set_trips = adc_tm_gen1_set_trips,
};

static int adc_tm_gen1_hw_settle_from_dt(u32 value)
{
	if (value > VADC_HW_SETTLE_DELAY_MAX)
		return -EINVAL;

	if ((value <= 1000 && value % 100) || (value > 1000 && value % 2000))
		return -EINVAL;

	if (value <= 1000)
		return value / 100;

	return value / 2000 + 10;
}

static int adc_tm_gen1_avg_samples_from_dt(u32 value)
{
	if (!is_power_of_2(value) || value > VADC_AVG_SAMPLES_MAX)
		return -EINVAL;

	return __ffs(value);
}

static int adc_tm_gen1_check_revision(struct adc_tm_gen1_chip *chip)
{
	u8 type, subtype, rev3;
	int ret;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_PERPH_TYPE, &type);
	if (ret)
		return ret;

	if (type != ADC_TM_GEN1_PERPH_TYPE_ADC) {
		dev_err(chip->dev, "unexpected peripheral type 0x%02x\n", type);
		return -ENODEV;
	}

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_PERPH_SUBTYPE, &subtype);
	if (ret)
		return ret;

	ret = adc_tm_gen1_read(chip, ADC_TM_GEN1_REVISION3, &rev3);
	if (ret)
		return ret;

	if (subtype == ADC_TM_GEN1_SUBTYPE_2CH)
		chip->max_channels = 2;
	else if (subtype == ADC_TM_GEN1_SUBTYPE_VADC_TM &&
		 rev3 < ADC_TM_GEN1_REV3_8CH_MIN)
		chip->max_channels = 5;
	else
		chip->max_channels = ADC_TM_GEN1_MAX_CHANNELS;

	return 0;
}

static int adc_tm_gen1_hw_init(struct adc_tm_gen1_chip *chip)
{
	u8 timer23;
	int ret;

	ret = adc_tm_gen1_stop_bank(chip);
	if (ret)
		return ret;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_HIGH_THR_INT_EN, 0);
	if (ret)
		return ret;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_LOW_THR_INT_EN, 0);
	if (ret)
		return ret;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_MULTI_MEAS_EN, 0);
	if (ret)
		return ret;

	ret = adc_tm_gen1_write(chip, ADC_TM_GEN1_MEAS_INTERVAL_CTL,
				ADC_TM_GEN1_TIMER1_3P9MS);
	if (ret)
		return ret;

	timer23 = FIELD_PREP(ADC_TM_GEN1_TIMER2_MASK, ADC_TM_GEN1_TIMER2_1S) |
		  FIELD_PREP(ADC_TM_GEN1_TIMER3_MASK, ADC_TM_GEN1_TIMER3_4S);

	return adc_tm_gen1_write(chip, ADC_TM_GEN1_MEAS_INTERVAL_CTL2, timer23);
}

static int adc_tm_gen1_btm_reg_to_idx(u32 btm_reg)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(adc_tm_gen1_regs); i++) {
		if (adc_tm_gen1_regs[i].ch_sel == btm_reg)
			return i;
	}

	return -EINVAL;
}

static int adc_tm_gen1_parse_channel(struct adc_tm_gen1_chip *chip,
				     struct adc_tm_gen1_channel *channel,
				     struct device_node *node)
{
	struct device *dev = chip->dev;
	struct of_phandle_args args;
	u32 chan, val;
	int ret;

	if (!of_property_read_u32(node, "qcom,btm-channel-number", &val)) {
		ret = adc_tm_gen1_btm_reg_to_idx(val);
		if (ret < 0) {
			dev_err(dev, "%pOFn: invalid btm-channel-number 0x%x\n",
				node, val);
			return ret;
		}
		chan = ret;
	} else {
		ret = of_property_read_u32(node, "reg", &chan);
		if (ret) {
			dev_err(dev, "%pOFn: missing channel reg\n", node);
			return ret;
		}
	}

	if (chan >= chip->max_channels) {
		dev_err(dev, "%pOFn: channel %u exceeds max %u\n",
			node, chan, chip->max_channels);
		return -EINVAL;
	}
	channel->channel = chan;

	ret = of_parse_phandle_with_fixed_args(node, "io-channels", 1, 0, &args);
	if (ret) {
		dev_err(dev, "%pOFn: failed to parse io-channels: %d\n",
			node, ret);
		return ret;
	}
	of_node_put(args.np);

	if (args.args[0] > ADC_TM_GEN1_MAX_ADC_CHAN) {
		dev_err(dev, "%pOFn: invalid VADC channel 0x%x\n",
			node, args.args[0]);
		return -EINVAL;
	}
	channel->adc_channel = args.args[0];

	channel->iio = devm_fwnode_iio_channel_get_by_name(dev,
							   of_fwnode_handle(node),
							   NULL);
	if (IS_ERR(channel->iio))
		return dev_err_probe(dev, PTR_ERR(channel->iio),
				     "%pOFn: failed to get IIO channel\n", node);

	if (!of_property_read_u32(node, "qcom,hw-settle-time-us", &val) ||
	    !of_property_read_u32(node, "qcom,hw-settle-time", &val)) {
		ret = adc_tm_gen1_hw_settle_from_dt(val);
		if (ret < 0) {
			dev_err(dev, "%pOFn: invalid hw-settle-time %u\n",
				node, val);
			return ret;
		}
		channel->hw_settle_time = ret;
	} else {
		channel->hw_settle_time = 2; /* 200 us */
	}

	channel->chip = chip;
	return 0;
}

static int adc_tm_gen1_parse_dt(struct adc_tm_gen1_chip *chip,
				struct device_node *node)
{
	struct device *dev = chip->dev;
	struct adc_tm_gen1_channel *ch;
	u32 val;
	int ret;

	chip->nchannels = of_get_available_child_count(node);
	if (!chip->nchannels)
		return -EINVAL;

	chip->channels = devm_kcalloc(dev, chip->nchannels,
				      sizeof(*chip->channels), GFP_KERNEL);
	if (!chip->channels)
		return -ENOMEM;

	if (!of_property_read_u32(node, "qcom,decimation", &val)) {
		ret = qcom_vadc_decimation_from_dt(val);
		if (ret < 0) {
			dev_err(dev, "invalid decimation %u\n", val);
			return ret;
		}
		chip->decimation = ret;
	} else {
		chip->decimation = VADC_DEF_DECIMATION;
	}

	if (!of_property_read_u32(node, "qcom,avg-samples", &val)) {
		ret = adc_tm_gen1_avg_samples_from_dt(val);
		if (ret < 0) {
			dev_err(dev, "invalid avg-samples %u\n", val);
			return ret;
		}
		chip->avg_samples = ret;
	} else {
		chip->avg_samples = VADC_DEF_AVG_SAMPLES;
	}

	ch = chip->channels;
	for_each_available_child_of_node_scoped(node, child) {
		ret = adc_tm_gen1_parse_channel(chip, ch, child);
		if (ret)
			return ret;
		ch++;
	}

	return 0;
}

static int adc_tm_gen1_get_irqs(struct platform_device *pdev,
				int *high_irq, int *low_irq)
{
	int h, l;

	h = platform_get_irq_byname_optional(pdev, "high-thr-en-set");
	if (h < 0)
		h = platform_get_irq_byname_optional(pdev, "high-thr");
	if (h < 0)
		h = platform_get_irq(pdev, 0);
	if (h < 0)
		return h;

	l = platform_get_irq_byname_optional(pdev, "low-thr-en-set");
	if (l < 0)
		l = platform_get_irq_byname_optional(pdev, "low-thr");
	if (l < 0)
		l = platform_get_irq(pdev, 1);
	if (l < 0)
		return l;

	*high_irq = h;
	*low_irq = l;
	return 0;
}

static int adc_tm_gen1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	struct adc_tm_gen1_chip *chip;
	struct regmap *regmap;
	int high_irq, low_irq, ret;
	unsigned int i;
	u32 reg;

	regmap = dev_get_regmap(dev->parent, NULL);
	if (!regmap)
		return -ENODEV;

	ret = of_property_read_u32(node, "reg", &reg);
	if (ret)
		return ret;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->regmap = regmap;
	chip->dev = dev;
	chip->base = reg;
	mutex_init(&chip->lock);

	/* Nominal gen1 15-bit VADC ratiometric range (0x6000..0xa800) */
	chip->calib_graph.gnd = VADC_MIN_ADC_CODE;
	chip->calib_graph.dy = VADC_MAX_ADC_CODE - VADC_MIN_ADC_CODE;
	chip->calib_graph.dx = VADC_RATIOMETRIC_RANGE;

	ret = adc_tm_gen1_check_revision(chip);
	if (ret)
		return ret;

	ret = adc_tm_gen1_get_irqs(pdev, &high_irq, &low_irq);
	if (ret)
		return ret;

	/* Optional reference channels for live ratiometric calibration */
	chip->vdd_chan = devm_iio_channel_get(dev, "vdd");
	if (IS_ERR(chip->vdd_chan)) {
		ret = PTR_ERR(chip->vdd_chan);
		if (ret == -EPROBE_DEFER)
			return ret;
		chip->vdd_chan = NULL;
	}

	chip->gnd_chan = devm_iio_channel_get(dev, "gnd");
	if (IS_ERR(chip->gnd_chan)) {
		ret = PTR_ERR(chip->gnd_chan);
		if (ret == -EPROBE_DEFER)
			return ret;
		chip->gnd_chan = NULL;
	}

	ret = adc_tm_gen1_parse_dt(chip, node);
	if (ret)
		return ret;

	adc_tm_gen1_calibrate(chip);

	ret = adc_tm_gen1_hw_init(chip);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, chip);

	for (i = 0; i < chip->nchannels; i++) {
		struct thermal_zone_device *tzd;

		tzd = devm_thermal_of_zone_register(dev,
						    chip->channels[i].channel,
						    &chip->channels[i],
						    &adc_tm_gen1_thermal_ops);
		if (IS_ERR(tzd)) {
			if (PTR_ERR(tzd) == -ENODEV)
				continue;

			return dev_err_probe(dev, PTR_ERR(tzd),
					     "failed to register TZ for ch %u\n",
					     chip->channels[i].channel);
		}

		chip->channels[i].tzd = tzd;
		devm_thermal_add_hwmon_sysfs(dev, tzd);
	}

	ret = devm_request_threaded_irq(dev, high_irq, NULL, adc_tm_gen1_isr,
					IRQF_ONESHOT, "pm-adc-tm-gen1-high",
					chip);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request high-thr IRQ\n");

	ret = devm_request_threaded_irq(dev, low_irq, NULL, adc_tm_gen1_isr,
					IRQF_ONESHOT, "pm-adc-tm-gen1-low",
					chip);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request low-thr IRQ\n");

	return 0;
}

static void adc_tm_gen1_shutdown(struct platform_device *pdev)
{
	struct adc_tm_gen1_chip *chip = platform_get_drvdata(pdev);

	mutex_lock(&chip->lock);
	adc_tm_gen1_stop_bank(chip);
	adc_tm_gen1_write(chip, ADC_TM_GEN1_HIGH_THR_INT_EN, 0);
	adc_tm_gen1_write(chip, ADC_TM_GEN1_LOW_THR_INT_EN, 0);
	adc_tm_gen1_write(chip, ADC_TM_GEN1_MULTI_MEAS_EN, 0);
	mutex_unlock(&chip->lock);
}

static const struct of_device_id adc_tm_gen1_match_table[] = {
	{ .compatible = "qcom,spmi-adc-tm-gen1" },
	{ .compatible = "qcom,qpnp-adc-tm" },
	{ }
};
MODULE_DEVICE_TABLE(of, adc_tm_gen1_match_table);

static struct platform_driver adc_tm_gen1_driver = {
	.driver = {
		.name = "qcom-spmi-adc-tm-gen1",
		.of_match_table = adc_tm_gen1_match_table,
	},
	.probe = adc_tm_gen1_probe,
	.shutdown = adc_tm_gen1_shutdown,
};
module_platform_driver(adc_tm_gen1_driver);

MODULE_DESCRIPTION("Qualcomm SPMI PMIC Gen1 VADC Thermal Monitor driver");
MODULE_LICENSE("GPL");
