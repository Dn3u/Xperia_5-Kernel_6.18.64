// SPDX-License-Identifier: GPL-2.0-only
/*
 * PM8150B fuel gauge telemetry and battery profile loading.
 */
#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#include "qcom-bahamut-charge.h"
#include "qcom-bahamut-fg.h"
#include "qcom-bahamut-fg-data.h"

#define FG_PERPH_SUBTYPE	0x05
#define FG_SOC_SUBTYPE		0x10
#define FG_INFO_SUBTYPE		0x11
#define FG_MEMIF_SUBTYPE	0x0d
#define FG_SOC_INT_RT_STS	0x10
#define FG_SOC_READY		BIT(1)
#define FG_SOC_ENABLE_CTL	0x46
#define FG_SOC_ALGORITHM_EN	BIT(7)
#define FG_MONOTONIC_SOC	0x09
#define FG_VOLTAGE		0xa0
#define FG_VOLTAGE_COPY		0xa6
#define FG_CURRENT		0xa2
#define FG_CURRENT_COPY		0xa8

#define FG_MEMIF_INT_RT_STS	0x10
#define FG_MEMIF_DMA_GRANT	BIT(3)
#define FG_MEMIF_ARB_CFG	0x40
#define FG_MEMIF_ARB_REQ	BIT(0)
#define FG_MEMIF_ARB_LOW_LATENCY BIT(1)
#define FG_MEMIF_CFG		0x50
#define FG_MEMIF_ACCESS_REQ	BIT(7)
#define FG_MEMIF_IACS_SELECT	BIT(5)
#define FG_MEMIF_DMA_CTL	0x71
#define FG_MEMIF_DMA_CLEAR_LOG	BIT(0)
#define FG_MEMIF_PARTITION_ADDR	BIT(1)
#define FG_MEMIF_DMA_STS	0x70
#define FG_MEMIF_DMA_WRITE_ERROR BIT(1)
#define FG_MEMIF_DMA_READ_ERROR	BIT(2)

/* Gen4 SRAM is word addressed, with two bytes per word. */
#define FG_SRAM_NOM_CAP		271
#define FG_SRAM_ACT_CAP		287
#define FG_SRAM_BATT_TEMP	328
#define FG_SRAM_BATT_SOC	455

static const struct {
	unsigned int last_word;
	unsigned int addr;
} pm8150b_fg_sram_partitions[] = {
	{ 63,  0x4420 },
	{ 169, 0x4520 },
	{ 274, 0x4620 },
	{ 299, 0x4720 },
	{ 405, 0x4820 },
	{ 486, 0x4920 },
};

#define FG_SDAM_COOKIE		0xa5
#define FG_SDAM_CAP_OFFSET	(0x91 - 0x80)

/* These fixed offsets are specific to the PM8150B SMB5 block. */
#define SMB5_CHARGER_STATE	0x1006
#define SMB5_CHARGER_STATE_MASK	GENMASK(2, 0)
#define SMB5_POWER_PATH		0x110b
#define SMB5_EXTERNAL_INPUT	(BIT(4) | BIT(3))
#define SMB5_VALID_INPUT	BIT(0)
#define SMB5_BATTERY_RT_STS	0x1210
#define SMB5_BATTERY_MISSING	(BIT(5) | BIT(4))

enum pm8150b_charger_state {
	PM8150B_CHG_INHIBIT,
	PM8150B_CHG_TRICKLE,
	PM8150B_CHG_PRE,
	PM8150B_CHG_FAST,
	PM8150B_CHG_TAPER,
	PM8150B_CHG_TERMINATE,
	PM8150B_CHG_PAUSE,
	PM8150B_CHG_DISABLED,
};

struct pm8150b_fg {
	struct regmap *regmap;
	struct mutex memif_lock;
	struct completion profile_soc_ready;
	int profile_ready_irq;
	struct device *dev;
	u32 soc;
	u32 info;
	u32 memif;
};

static int pm8150b_fg_read_shadow(struct pm8150b_fg *fg, unsigned int addr,
				  unsigned int shadow)
{
	u8 sample[2], copy[2];
	int ret;

	for (int n = 0; n < 5; n++) {
		ret = regmap_bulk_read(fg->regmap, addr, sample, sizeof(sample));
		if (ret)
			return ret;
		ret = regmap_bulk_read(fg->regmap, shadow, copy, sizeof(copy));
		if (ret)
			return ret;
		if (get_unaligned_le16(sample) == get_unaligned_le16(copy))
			return get_unaligned_le16(sample);
	}

	return -EAGAIN;
}

static int pm8150b_fg_capacity(struct pm8150b_fg *fg, int *capacity)
{
	unsigned int control, status;
	u8 soc[2];
	int ret;

	ret = regmap_read(fg->regmap, fg->soc + FG_SOC_ENABLE_CTL, &control);
	if (ret)
		return ret;
	ret = regmap_read(fg->regmap, fg->soc + FG_SOC_INT_RT_STS, &status);
	if (ret)
		return ret;
	if (!(control & FG_SOC_ALGORITHM_EN) || !(status & FG_SOC_READY))
		return -ENODATA;

	for (int n = 0; n < 5; n++) {
		ret = regmap_bulk_read(fg->regmap, fg->soc + FG_MONOTONIC_SOC,
				       soc, sizeof(soc));
		if (ret)
			return ret;
		if (soc[0] == soc[1]) {
			*capacity = DIV_ROUND_CLOSEST(soc[0] * 100, 255);
			return 0;
		}
	}

	return -EAGAIN;
}

/* Called with the memory interface granted for the entire read. */
static int pm8150b_fg_xfer_partitions(struct pm8150b_fg *fg, unsigned int word,
				      u8 *sample, size_t len, bool write)
{
	unsigned int first_word = 0;

	for (int i = 0; i < ARRAY_SIZE(pm8150b_fg_sram_partitions); i++) {
		unsigned int last_word = pm8150b_fg_sram_partitions[i].last_word;
		unsigned int addr = pm8150b_fg_sram_partitions[i].addr;
		size_t count;
		int ret;

		if (word <= last_word) {
			count = min_t(size_t, len, (last_word - word + 1) * 2);
			addr += (word - first_word) * 2;
			if (write)
				ret = regmap_bulk_write(fg->regmap, addr, sample, count);
			else
				ret = regmap_bulk_read(fg->regmap, addr, sample, count);
			if (ret)
				return ret;
			len -= count;
			if (!len)
				return 0;
			sample += count;
			word = last_word + 1;
		}
		first_word = last_word + 1;
	}

	return -EINVAL;
}

static int pm8150b_fg_sram_xfer(struct pm8150b_fg *fg, unsigned int word,
			       void *sample, size_t len, bool write)
{
	const unsigned int last_word = pm8150b_fg_sram_partitions[
		ARRAY_SIZE(pm8150b_fg_sram_partitions) - 1].last_word;
	unsigned int arb, cfg, dma, status, dma_status;
	int ret, cleanup;

	if (!fg->memif)
		return -ENODATA;
	if (!len || word > last_word || len > (last_word - word + 1) * 2)
		return -EINVAL;

	lockdep_assert_held(&fg->memif_lock);

	ret = regmap_read(fg->regmap, fg->memif + FG_MEMIF_ARB_CFG, &arb);
	if (ret)
		return ret;
	ret = regmap_read(fg->regmap, fg->memif + FG_MEMIF_CFG, &cfg);
	if (ret)
		return ret;
	if ((arb & FG_MEMIF_ARB_REQ) || (cfg & FG_MEMIF_ACCESS_REQ))
		return -EBUSY;

	ret = regmap_read(fg->regmap, fg->memif + FG_MEMIF_DMA_CTL, &dma);
	if (ret)
		return ret;
	ret = regmap_set_bits(fg->regmap, fg->memif + FG_MEMIF_DMA_CTL,
			      FG_MEMIF_PARTITION_ADDR);
	if (ret)
		return ret;
	ret = regmap_set_bits(fg->regmap, fg->memif + FG_MEMIF_ARB_CFG,
			      FG_MEMIF_ARB_REQ | FG_MEMIF_ARB_LOW_LATENCY);
	if (ret)
		goto restore_dma;

	ret = regmap_update_bits(fg->regmap, fg->memif + FG_MEMIF_CFG,
				 FG_MEMIF_ACCESS_REQ | FG_MEMIF_IACS_SELECT,
				 FG_MEMIF_ACCESS_REQ);
	if (!ret) {
		fsleep(40);
		ret = regmap_read_poll_timeout(fg->regmap, fg->memif + FG_MEMIF_INT_RT_STS,
					       status, status & FG_MEMIF_DMA_GRANT,
					       10000, 500000);
		if (ret == -ETIMEDOUT)
			dev_warn_ratelimited(fg->dev,
					     "SRAM grant timeout, arb=%#x cfg=%#x dma=%#x status=%#x\n",
					     arb, cfg, dma, status);
	}
	if (!ret)
		ret = regmap_read(fg->regmap, fg->memif + FG_MEMIF_DMA_STS,
				  &dma_status);
	if (!ret && (dma_status & FG_MEMIF_DMA_WRITE_ERROR))
		ret = -EIO;
	if (!ret && (dma_status & FG_MEMIF_DMA_READ_ERROR)) {
		/* Clear a stale read fault while holding the DMA grant. */
		ret = regmap_write_bits(fg->regmap, fg->memif + FG_MEMIF_DMA_CTL,
					FG_MEMIF_DMA_CLEAR_LOG, FG_MEMIF_DMA_CLEAR_LOG);
		if (!ret)
			ret = regmap_clear_bits(fg->regmap, fg->memif + FG_MEMIF_DMA_CTL,
						FG_MEMIF_DMA_CLEAR_LOG);
	}
	if (!ret)
		ret = pm8150b_fg_xfer_partitions(fg, word, sample, len, write);
	if (!ret)
		ret = regmap_read(fg->regmap, fg->memif + FG_MEMIF_DMA_STS,
				  &dma_status);
	if (!ret && (dma_status & (FG_MEMIF_DMA_READ_ERROR | FG_MEMIF_DMA_WRITE_ERROR)))
		ret = -EIO;

	cleanup = regmap_update_bits(fg->regmap, fg->memif + FG_MEMIF_CFG,
				     FG_MEMIF_ACCESS_REQ | FG_MEMIF_IACS_SELECT, cfg);
	if (cleanup)
		dev_err_ratelimited(fg->dev, "could not release SRAM access: %d\n", cleanup);
	ret = ret ?: cleanup;

	cleanup = regmap_update_bits(fg->regmap, fg->memif + FG_MEMIF_ARB_CFG,
				     FG_MEMIF_ARB_REQ | FG_MEMIF_ARB_LOW_LATENCY,
				     arb);
	if (cleanup)
		dev_err_ratelimited(fg->dev, "could not release SRAM arbitration: %d\n", cleanup);
	ret = ret ?: cleanup;

restore_dma:
	cleanup = regmap_update_bits(fg->regmap, fg->memif + FG_MEMIF_DMA_CTL,
				     FG_MEMIF_PARTITION_ADDR, dma);
	if (cleanup)
		dev_err_ratelimited(fg->dev, "could not restore SRAM address mode: %d\n", cleanup);
	return ret ?: cleanup;
}

static int pm8150b_fg_read_sram(struct pm8150b_fg *fg, unsigned int word,
			       void *sample, size_t len)
{
	guard(mutex)(&fg->memif_lock);

	return pm8150b_fg_sram_xfer(fg, word, sample, len, false);
}

static int pm8150b_fg_temp(struct pm8150b_fg *fg, int *temp)
{
	__le16 sample;
	int ret;

	ret = pm8150b_fg_read_sram(fg, FG_SRAM_BATT_TEMP, &sample,
				  sizeof(sample));
	if (ret)
		return -ENODATA;

	*temp = sign_extend32(le16_to_cpu(sample), 9) * 5 / 2;
	return 0;
}

static int pm8150b_fg_full_charge(struct pm8150b_fg *fg, bool design)
{
	struct nvmem_cell *cell;
	__le16 sample;
	unsigned int mah;
	size_t len;
	u8 *state;
	int ret;

	if (!design && of_property_present(fg->dev->of_node, "nvmem-cells")) {
		cell = nvmem_cell_get(fg->dev, "fuel-gauge-state");
		if (IS_ERR(cell))
			return PTR_ERR(cell);

		state = nvmem_cell_read(cell, &len);
		nvmem_cell_put(cell);
		if (IS_ERR(state))
			return PTR_ERR(state);
		mah = len >= FG_SDAM_CAP_OFFSET + sizeof(sample) &&
		      state[0] == FG_SDAM_COOKIE ?
		      get_unaligned_le16(state + FG_SDAM_CAP_OFFSET) : 0;
		kfree(state);
	} else {
		ret = pm8150b_fg_read_sram(fg, design ? FG_SRAM_NOM_CAP :
					  FG_SRAM_ACT_CAP, &sample, sizeof(sample));
		if (ret)
			return ret;
		mah = le16_to_cpu(sample);
	}

	if (!mah || mah > S16_MAX)
		return -ENODATA;

	return mah * 1000;
}

static int pm8150b_fg_voltage(struct pm8150b_fg *fg, int *uv)
{
	int raw = pm8150b_fg_read_shadow(fg, fg->info + FG_VOLTAGE,
				       fg->info + FG_VOLTAGE_COPY);

	if (raw <= 0)
		return raw ?: -ENODATA;

	*uv = div_u64((u64)raw * 122070, 1000);
	return 0;
}

static int pm8150b_fg_current(struct pm8150b_fg *fg, int *ua)
{
	int raw = pm8150b_fg_read_shadow(fg, fg->info + FG_CURRENT,
				       fg->info + FG_CURRENT_COPY);

	if (raw < 0)
		return raw;

	/* The gauge uses positive values for discharge. */
	*ua = div_s64(-(s64)sign_extend32(raw, 15) * 488281, 1000);
	return 0;
}

static int pm8150b_fg_status(struct pm8150b_fg *fg, int *status)
{
	unsigned int path, state;
	int ret;

	ret = regmap_read(fg->regmap, SMB5_POWER_PATH, &path);
	if (ret)
		return ret;
	if (!(path & SMB5_VALID_INPUT) || !(path & SMB5_EXTERNAL_INPUT)) {
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;
	}

	ret = regmap_read(fg->regmap, SMB5_CHARGER_STATE, &state);
	if (ret)
		return ret;
	switch (FIELD_GET(SMB5_CHARGER_STATE_MASK, state)) {
	case PM8150B_CHG_TRICKLE:
	case PM8150B_CHG_PRE:
	case PM8150B_CHG_FAST:
	case PM8150B_CHG_TAPER:
		*status = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case PM8150B_CHG_TERMINATE:
		*status = POWER_SUPPLY_STATUS_FULL;
		break;
	default:
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	}

	return 0;
}

static int pm8150b_fg_get_property(struct power_supply *supply,
				   enum power_supply_property prop,
				   union power_supply_propval *val)
{
	struct pm8150b_fg *fg = power_supply_get_drvdata(supply);
	unsigned int presence;
	int ret, uv, ua, full;
	__le32 soc;

	ret = regmap_read(fg->regmap, SMB5_BATTERY_RT_STS, &presence);
	if (ret)
		return ret;
	if (prop == POWER_SUPPLY_PROP_PRESENT) {
		val->intval = !(presence & SMB5_BATTERY_MISSING);
		return 0;
	}
	if (presence & SMB5_BATTERY_MISSING)
		return -ENODATA;

	switch (prop) {
	case POWER_SUPPLY_PROP_STATUS:
		return pm8150b_fg_status(fg, &val->intval);
	case POWER_SUPPLY_PROP_CAPACITY:
		return pm8150b_fg_capacity(fg, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		return pm8150b_fg_temp(fg, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return pm8150b_fg_voltage(fg, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return pm8150b_fg_current(fg, &val->intval);
	case POWER_SUPPLY_PROP_POWER_NOW:
		ret = pm8150b_fg_voltage(fg, &uv);
		if (ret)
			return ret;
		ret = pm8150b_fg_current(fg, &ua);
		if (ret)
			return ret;
		val->intval = div_s64((s64)uv * ua, 1000000);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		full = pm8150b_fg_full_charge(fg, prop == POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN);
		if (full < 0)
			return -ENODATA;
		val->intval = full;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		full = pm8150b_fg_full_charge(fg, false);
		if (full < 0 || pm8150b_fg_read_sram(fg, FG_SRAM_BATT_SOC,
						    &soc, sizeof(soc)))
			return -ENODATA;
		val->intval = div_u64((u64)le32_to_cpu(soc) * full, U32_MAX);
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property pm8150b_fg_properties[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc pm8150b_fg_desc = {
	.name = "pm8150b-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pm8150b_fg_properties,
	.num_properties = ARRAY_SIZE(pm8150b_fg_properties),
	.get_property = pm8150b_fg_get_property,
};

#define FG_PROFILE_WORD		65
#define FG_PROFILE_PREFIX	24
#define FG_PROFILE_NOMINAL_OFFSET ((FG_SRAM_NOM_CAP - FG_PROFILE_WORD) * 2)
#define FG_SONY_AGE_WORD	291
#define FG_INTEGRITY_WORD	299
#define FG_PROFILE_LOADED	BIT(0)
#define FG_PROFILE_HLOS_RESTART	BIT(3)
#define FG_SOC_RESTART		0x48
#define FG_RESTART_GO		BIT(0)
#define FG_SOC_INT_LATCH_CLR	0x14
#define FG_RRADC_SUBTYPE	0x4205
#define FG_BIAS_CODE_MAX	0x70e4

static irqreturn_t pm8150b_fg_soc_ready_irq(int irq, void *data)
{
	struct pm8150b_fg *fg = data;

	complete(&fg->profile_soc_ready);
	return IRQ_HANDLED;
}

static int pm8150b_fg_restart(struct pm8150b_fg *fg)
{
	unsigned long ready;
	int ret, cleanup, capacity;

	ret = regmap_clear_bits(fg->regmap, fg->soc + FG_SOC_RESTART, FG_RESTART_GO);
	if (ret)
		return ret;
	ret = regmap_write(fg->regmap, fg->soc + FG_SOC_INT_LATCH_CLR, FG_SOC_READY);
	if (ret)
		return ret;

	reinit_completion(&fg->profile_soc_ready);
	enable_irq(fg->profile_ready_irq);
	ret = regmap_set_bits(fg->regmap, fg->soc + FG_SOC_RESTART, FG_RESTART_GO);
	if (!ret) {
		ready = wait_for_completion_timeout(&fg->profile_soc_ready,
						    msecs_to_jiffies(1500));
		if (!ready)
			ret = -ETIMEDOUT;
	}
	disable_irq(fg->profile_ready_irq);
	cleanup = regmap_clear_bits(fg->regmap, fg->soc + FG_SOC_RESTART, FG_RESTART_GO);
	if (!ret && !cleanup)
		ret = pm8150b_fg_capacity(fg, &capacity);

	return ret ?: cleanup;
}

static int pm8150b_fg_verify_bahamut_id(struct pm8150b_fg *fg)
{
	static const unsigned int biases[] = { 400, 100, 30 };
	unsigned int status;
	unsigned int code, resistance;
	u8 sample[2];
	int ret;

	ret = regmap_read(fg->regmap, FG_RRADC_SUBTYPE, &status);
	if (ret)
		return ret;
	if (status != 0x13)
		return -ENODEV;

	for (int i = 0; i < ARRAY_SIZE(biases); i++) {
		unsigned int addr = 0x4265 + i * 8;

		ret = regmap_read(fg->regmap, addr, &status);
		if (ret)
			return ret;
		if (!(status & BIT(0)))
			return -EAGAIN;
		ret = regmap_bulk_read(fg->regmap, addr + 1, sample, sizeof(sample));
		if (ret)
			return ret;
		code = get_unaligned_le16(sample);
		if (!code || code >= FG_BIAS_CODE_MAX)
			return -ERANGE;
		resistance = div_u64((u64)biases[i] * code * 1000, FG_BIAS_CODE_MAX - code);
		/* Reject unstable or incompatible resistance readings. */
		if (resistance < 313500 || resistance > 346500)
			return -ENODEV;
	}

	return 0;
}

static int pm8150b_fg_bahamut_age(struct pm8150b_fg *fg, unsigned int *level)
{
	u8 metadata[(FG_INTEGRITY_WORD - FG_SONY_AGE_WORD) * 2 + 1];
	u8 prefix[FG_PROFILE_PREFIX], age;
	__le16 nominal;
	int ret;

	guard(mutex)(&fg->memif_lock);
	ret = pm8150b_fg_sram_xfer(fg, FG_SONY_AGE_WORD, metadata,
					 sizeof(metadata), false);
	if (ret)
		return ret;
	age = metadata[0];
	switch (metadata[sizeof(metadata) - 1]) {
	case 3: case 7: case 9: case 13: case 19: case 23: case 29:
		break;
	default:
		return -ENODATA;
	}
	if (age >= ARRAY_SIZE(bahamut_profiles))
		return -ERANGE;

	ret = pm8150b_fg_sram_xfer(fg, FG_PROFILE_WORD, prefix, sizeof(prefix), false);
	if (ret)
		return ret;
	ret = pm8150b_fg_sram_xfer(fg, FG_SRAM_NOM_CAP, &nominal, sizeof(nominal), false);
	if (ret)
		return ret;
	if (memcmp(prefix, bahamut_profiles[age], sizeof(prefix)) ||
	    le16_to_cpu(nominal) != get_unaligned_le16(bahamut_profiles[age] + FG_PROFILE_NOMINAL_OFFSET))
		return -ENODATA;

	*level = age;
	return 0;
}

int pm8150b_fg_bahamut_snapshot(struct power_supply *psy, unsigned int *age,
				 struct bahamut_charge_sample *sample, int *status)
{
	struct pm8150b_fg *fg = power_supply_get_drvdata(psy);
	unsigned int val;
	int ret;

	if (psy->desc != &pm8150b_fg_desc)
		return -ENODEV;

	ret = regmap_read(fg->regmap, SMB5_BATTERY_RT_STS, &val);
	if (ret || (val & SMB5_BATTERY_MISSING))
		return ret ?: -ENODEV;
	ret = pm8150b_fg_bahamut_age(fg, age);
	if (ret)
		return ret;
	ret = pm8150b_fg_temp(fg, &sample->temp_decic);
	if (ret)
		return ret;
	ret = pm8150b_fg_voltage(fg, &sample->voltage_uv);
	if (ret)
		return ret;
	ret = pm8150b_fg_current(fg, &sample->current_ua);
	if (ret)
		return ret;
	return pm8150b_fg_status(fg, status);
}

EXPORT_SYMBOL_GPL(pm8150b_fg_bahamut_snapshot);

static bool pm8150b_fg_known_fallback(const u8 *profile)
{
	static const u8 griffin_prefix[] = {
		0xa9, 0x1f, 0x91, 0xea, 0x56, 0xe5, 0x4d, 0x00,
		0x5f, 0xe5, 0x00, 0x00, 0x94, 0xc5, 0x0d, 0x9a,
		0xd9, 0x87, 0xa1, 0xa3, 0x9e, 0xa4, 0xbd, 0x87,
	};
	static const u8 otp_prefix[] = {
		0x09, 0x00, 0x3e, 0xea, 0x1c, 0xcc, 0x9d, 0xca,
		0x1e, 0x9a, 0x00, 0x00, 0xa6, 0xbd, 0xf8, 0x8a,
		0xf5, 0x87, 0x72, 0xa4, 0x8f, 0x8a, 0xf3, 0x80,
	};
	u16 nominal = get_unaligned_le16(profile + FG_PROFILE_NOMINAL_OFFSET);

	return (nominal == 3510 && !memcmp(profile, otp_prefix, sizeof(otp_prefix))) ||
		(nominal == 3310 && !memcmp(profile, griffin_prefix, sizeof(griffin_prefix)));
}

int pm8150b_fg_bahamut_recovery_sample(struct power_supply *psy,
				      struct bahamut_charge_sample *sample)
{
	struct pm8150b_fg *fg = power_supply_get_drvdata(psy);
	unsigned int presence;
	int ret;

	if (psy->desc != &pm8150b_fg_desc)
		return -ENODEV;

	ret = regmap_read(fg->regmap, SMB5_BATTERY_RT_STS, &presence);
	if (ret || (presence & SMB5_BATTERY_MISSING))
		return ret ?: -ENODEV;
	ret = pm8150b_fg_verify_bahamut_id(fg);
	if (ret)
		return ret;
	ret = pm8150b_fg_temp(fg, &sample->temp_decic);
	if (ret)
		return ret;
	return pm8150b_fg_voltage(fg, &sample->voltage_uv);
}
EXPORT_SYMBOL_GPL(pm8150b_fg_bahamut_recovery_sample);

/* Called by the charger only after its inputs are suspended and charge is off. */
int pm8150b_fg_load_bahamut_profile(struct power_supply *psy, struct regmap *map)
{
	struct pm8150b_fg *fg = power_supply_get_drvdata(psy);
	u8 saved[sizeof(bahamut_profiles[0])], readback[sizeof(bahamut_profiles[0])];
	u8 integrity, verify_integrity, age, invalid = 0;
	u8 loaded = FG_PROFILE_LOADED | FG_PROFILE_HLOS_RESTART;
	unsigned int presence;
	unsigned int active_age;
	const u8 *profile;
	int temp, voltage, current_ua, ret, rollback, poll;

	if (psy->desc != &pm8150b_fg_desc || fg->regmap != map ||
	    !of_machine_is_compatible("sony,bahamut-generic") ||
	    fg->profile_ready_irq <= 0)
		return -ENODEV;

	ret = regmap_read(fg->regmap, SMB5_BATTERY_RT_STS, &presence);
	if (ret || (presence & SMB5_BATTERY_MISSING))
		return ret ?: -ENODEV;
	ret = pm8150b_fg_verify_bahamut_id(fg);
	if (ret)
		return ret;

	ret = pm8150b_fg_bahamut_age(fg, &active_age);
	if (!ret)
		return 0;

	ret = pm8150b_fg_temp(fg, &temp);
	if (ret)
		return ret;
	ret = pm8150b_fg_voltage(fg, &voltage);
	if (ret)
		return ret;
	if (temp < 150 || temp >= 400 ||
	    voltage < BAHAMUT_RECOVERY_MIN_UV || voltage > 4350000)
		return -ERANGE;

	guard(mutex)(&fg->memif_lock);
	ret = pm8150b_fg_sram_xfer(fg, FG_SONY_AGE_WORD, &age, sizeof(age), false);
	if (ret || age >= ARRAY_SIZE(bahamut_profiles))
		return ret ?: -ERANGE;
	profile = bahamut_profiles[age];
	ret = pm8150b_fg_sram_xfer(fg, FG_INTEGRITY_WORD, &integrity,
				   sizeof(integrity), false);
	if (ret)
		return ret;
	ret = pm8150b_fg_sram_xfer(fg, FG_PROFILE_WORD, saved, sizeof(saved), false);
	if (ret)
		return ret;

	if (!pm8150b_fg_known_fallback(saved)) {
		dev_warn(fg->dev, "unrecognized existing battery profile\n");
		return -EINVAL;
	}
	/*
	 * The current shadow can lag the SMB5 charge/suspend command.
	 * A timeout here is still safe to defer: the old profile is intact.
	 */
	poll = read_poll_timeout(pm8150b_fg_current, ret, ret || current_ua <= 50000,
				 20000, 3000000, false, fg, &current_ua);
	if (ret)
		return ret;
	if (poll)
		return PM8150B_FG_NEEDS_RECOVERY;

	ret = pm8150b_fg_voltage(fg, &voltage);
	if (ret || voltage < BAHAMUT_RECOVERY_MIN_UV || voltage > 4350000)
		return ret ?: -ERANGE;
	if (voltage < BAHAMUT_FG_LOAD_MIN_UV)
		return PM8150B_FG_NEEDS_RECOVERY;

	ret = pm8150b_fg_sram_xfer(fg, FG_INTEGRITY_WORD, &invalid, sizeof(invalid), true);
	memcpy(readback, profile, sizeof(readback));
	if (!ret)
		ret = pm8150b_fg_sram_xfer(fg, FG_PROFILE_WORD, readback, sizeof(readback), true);
	if (!ret)
		ret = pm8150b_fg_sram_xfer(fg, FG_PROFILE_WORD, readback,
					   sizeof(readback), false);
	if (!ret && memcmp(readback, profile, sizeof(readback)))
		ret = -EIO;
	if (!ret)
		ret = pm8150b_fg_sram_xfer(fg, FG_INTEGRITY_WORD, &loaded, sizeof(loaded), true);
	if (!ret)
		ret = pm8150b_fg_restart(fg);
	if (!ret)
		ret = pm8150b_fg_sram_xfer(fg, FG_INTEGRITY_WORD, &verify_integrity,
					   sizeof(verify_integrity), false);
	if (!ret && verify_integrity != loaded)
		ret = -EIO;
	if (!ret)
		ret = pm8150b_fg_sram_xfer(fg, FG_PROFILE_WORD, readback, sizeof(readback), false);
	if (!ret && (memcmp(readback, profile, FG_PROFILE_PREFIX) ||
		     get_unaligned_le16(readback + FG_PROFILE_NOMINAL_OFFSET) !=
		     get_unaligned_le16(profile + FG_PROFILE_NOMINAL_OFFSET)))
		ret = -EIO;
	if (!ret)
		return 0;

	dev_err(fg->dev, "battery profile load failed (%d), restoring previous configuration\n", ret);
	rollback = pm8150b_fg_sram_xfer(fg, FG_INTEGRITY_WORD, &invalid, sizeof(invalid), true);
	if (!rollback)
		rollback = pm8150b_fg_sram_xfer(fg, FG_PROFILE_WORD, saved, sizeof(saved), true);
	if (!rollback)
		rollback = pm8150b_fg_sram_xfer(fg, FG_PROFILE_WORD, readback,
						sizeof(readback), false);
	if (!rollback && memcmp(readback, saved, sizeof(readback)))
		rollback = -EIO;
	if (!rollback)
		rollback = pm8150b_fg_sram_xfer(fg, FG_INTEGRITY_WORD, &integrity,
						sizeof(integrity), true);
	if (!rollback)
		rollback = pm8150b_fg_restart(fg);
	return rollback ?: ret;
}

EXPORT_SYMBOL_GPL(pm8150b_fg_load_bahamut_profile);

static int pm8150b_fg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config config = { .fwnode = dev_fwnode(dev) };
	struct power_supply *supply;
	const struct qcom_spmi_pmic *pmic;
	struct pm8150b_fg *fg;
	unsigned int subtype;
	int ret;

	fg = devm_kzalloc(dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;
	fg->dev = dev;
	mutex_init(&fg->memif_lock);
	fg->regmap = dev_get_regmap(dev->parent, NULL);
	if (!fg->regmap)
		return -ENODEV;
	ret = of_property_read_u32_index(dev->of_node, "reg", 0, &fg->soc);
	if (ret)
		return ret;
	ret = of_property_read_u32_index(dev->of_node, "reg", 1, &fg->info);
	if (ret)
		return ret;

	ret = regmap_read(fg->regmap, fg->soc + FG_PERPH_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != FG_SOC_SUBTYPE)
		return -ENODEV;
	ret = regmap_read(fg->regmap, fg->info + FG_PERPH_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != FG_INFO_SUBTYPE)
		return -ENODEV;

	pmic = qcom_pmic_get(dev);
	if (IS_ERR(pmic))
		return PTR_ERR(pmic);

	/* Version 1 needs a separate gauge-algorithm arbitration workaround. */
	if (pmic->major >= 2 &&
	    !of_property_read_u32_index(dev->of_node, "reg", 2, &fg->memif)) {
		ret = regmap_read(fg->regmap, fg->memif + FG_PERPH_SUBTYPE, &subtype);
		if (ret)
			return ret;
		if (subtype != FG_MEMIF_SUBTYPE)
			return -ENODEV;
	}
	dev_info(dev, "PM8150B revision %u.%u, temperature %s\n",
		 pmic->major, pmic->minor, fg->memif ? "via FG SRAM" : "unavailable");

	fg->profile_ready_irq = platform_get_irq_byname_optional(pdev, "soc-ready");
	if (fg->profile_ready_irq == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (fg->profile_ready_irq > 0) {
		init_completion(&fg->profile_soc_ready);
		ret = devm_request_irq(dev, fg->profile_ready_irq, pm8150b_fg_soc_ready_irq,
				       IRQF_NO_AUTOEN, "fg-soc-ready", fg);
		if (ret)
			return dev_err_probe(dev, ret, "cannot request SOC ready IRQ\n");
	}

	config.drv_data = fg;
	supply = devm_power_supply_register(dev, &pm8150b_fg_desc, &config);
	return PTR_ERR_OR_ZERO(supply);
}

static const struct of_device_id pm8150b_fg_of_match[] = {
	{ .compatible = "qcom,pm8150b-fg-gen4" },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8150b_fg_of_match);

static struct platform_driver pm8150b_fg_driver = {
	.probe = pm8150b_fg_probe,
	.driver = {
		.name = "qcom-pm8150b-fg",
		.of_match_table = pm8150b_fg_of_match,
	},
};
module_platform_driver(pm8150b_fg_driver);

MODULE_DESCRIPTION("Qualcomm PM8150B fuel gauge");
MODULE_LICENSE("GPL");
