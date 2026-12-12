/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_SMB5_BAHAMUT_CONTROL_H
#define __QCOM_SMB5_BAHAMUT_CONTROL_H

#define SMB5_ITERM_ADC_MSB		0x67
#define SMB5_ITERM_ADC_LSB		0x68
#define SMB5_TERM_RCHG_SAMPLES		0x6b
#define SMB5_RCHG_SAMPLE_MASK		GENMASK(3, 2)
#define SMB5_ADC_TERM_CFG		0x6c
#define SMB5_TERM_SAMPLE_MODE		BIT(0)
#define SMB5_RCHG_SOC_CFG		0x7d
#define SMB5_RCHG_SOC_SELECT		BIT(1)
#define SMB5_ENG_CHG_CFG		0xc0
#define SMB5_ITERM_USE_ANALOG		BIT(3)
#define SMB5_ITERM_ADC_FULL_SCALE_UA	10000000U
#define SMB5_ITERM_ADC_MAX_CODE		32767U
#define BAHAMUT_RECHARGE_SOC		95U

static bool smb5_bahamut_input_held(const struct smb_chip *chip)
{
	return chip->bahamut_block_fv_uv || chip->bahamut_io_fault ||
	       chip->bahamut_profile_hold;
}

static int smb5_bahamut_write_checked(struct smb_chip *chip, unsigned int reg,
				      unsigned int mask, unsigned int value)
{
	unsigned int actual;
	int ret;

	ret = regmap_update_bits(chip->regmap, chip->base + reg, mask, value);
	if (ret)
		return ret;
	ret = regmap_read(chip->regmap, chip->base + reg, &actual);
	if (ret)
		return ret;

	return (actual & mask) == value ? 0 : -EIO;
}

static int smb5_bahamut_stop(struct smb_chip *chip)
{
	int ret;

	lockdep_assert_held(&chip->input_lock);
	ret = smb5_bahamut_write_checked(chip, CHARGING_ENABLE_CMD,
					 CHARGING_ENABLE_CMD_BIT, 0);
	if (!ret)
		return 0;

	/* A failed charger command must also veto USB input restoration by TCPM. */
	chip->bahamut_io_fault = true;
	return smb5_bahamut_write_checked(chip, USBIN_CMD_IL, USBIN_SUSPEND_BIT,
					  USBIN_SUSPEND_BIT);
}

static int smb5_bahamut_configure_termination(struct smb_chip *chip, int current_ua)
{
	unsigned int cmd;
	u16 threshold;
	int ret;

	if (current_ua <= 0 || current_ua > (int)SMB5_ITERM_ADC_FULL_SCALE_UA)
		return -ERANGE;

	ret = regmap_read(chip->regmap, chip->base + CHARGING_ENABLE_CMD, &cmd);
	if (ret || (cmd & CHARGING_ENABLE_CMD_BIT))
		return ret ?: -EBUSY;

	/* Battery info uses positive magnitudes; the charger ADC uses sink-negative. */
	threshold = div_u64((u64)current_ua * SMB5_ITERM_ADC_MAX_CODE,
			    SMB5_ITERM_ADC_FULL_SCALE_UA);
	if (!threshold)
		return -ERANGE;
	threshold = -threshold;
	ret = smb5_bahamut_write_checked(chip, SMB5_ITERM_ADC_MSB, 0xff, threshold >> 8);
	if (ret)
		return ret;
	ret = smb5_bahamut_write_checked(chip, SMB5_ITERM_ADC_LSB, 0xff, threshold & 0xff);
	if (ret)
		return ret;
	ret = smb5_bahamut_write_checked(chip, SMB5_ADC_TERM_CFG, SMB5_TERM_SAMPLE_MODE,
					 SMB5_TERM_SAMPLE_MODE);
	if (ret)
		return ret;
	ret = smb5_bahamut_write_checked(chip, SMB5_ENG_CHG_CFG, SMB5_ITERM_USE_ANALOG, 0);
	if (ret)
		return ret;
	ret = smb5_bahamut_write_checked(chip, SMB5_RCHG_SOC_CFG, 0xff,
					 DIV_ROUND_CLOSEST(BAHAMUT_RECHARGE_SOC * 255, 100));
	if (ret)
		return ret;
	ret = smb5_bahamut_write_checked(chip, SMB5_TERM_RCHG_SAMPLES, SMB5_RCHG_SAMPLE_MASK, 0);
	if (ret)
		return ret;

	/* The temperature policy sets AUTO_RECHG_BIT to arm SOC-based recharge. */
	return smb5_bahamut_write_checked(chip, CHGR_CFG2, AUTO_RECHG_BIT | SMB5_RCHG_SOC_SELECT,
					  SMB5_RCHG_SOC_SELECT);
}

static int smb5_bahamut_apply(struct smb_chip *chip, unsigned int fcc,
			       unsigned int fv, bool normal, unsigned int block_fv_uv)
{
	struct regmap *map = chip->regmap;
	unsigned int base = chip->base;
	unsigned int actual_fcc, actual_fv, cmd, cfg;
	unsigned int enable = fcc && !block_fv_uv ? CHARGING_ENABLE_CMD_BIT : 0;
	int ret;

	lockdep_assert_held(&chip->input_lock);
	if (block_fv_uv) {
		chip->bahamut_block_fv_uv = block_fv_uv;
		ret = smb5_bahamut_write_checked(chip, USBIN_CMD_IL, USBIN_SUSPEND_BIT,
						 USBIN_SUSPEND_BIT);
		if (ret)
			return ret;
	}
	ret = regmap_read(map, base + FAST_CHARGE_CURRENT_CFG, &actual_fcc);
	if (ret)
		return ret;
	ret = regmap_read(map, base + FLOAT_VOLTAGE_CFG, &actual_fv);
	if (ret)
		return ret;
	ret = regmap_read(map, base + CHARGING_ENABLE_CMD, &cmd);
	if (ret)
		return ret;
	ret = regmap_read(map, base + CHGR_CFG2, &cfg);
	if (ret)
		return ret;

	if (actual_fcc != fcc || actual_fv != fv ||
	    !!(cfg & AUTO_RECHG_BIT) != normal ||
	    (cmd & CHARGING_ENABLE_CMD_BIT) != enable) {
		ret = smb5_bahamut_write_checked(chip, CHARGING_ENABLE_CMD,
						 CHARGING_ENABLE_CMD_BIT, 0);
		if (ret)
			return ret;
		ret = smb5_bahamut_write_checked(chip, FAST_CHARGE_CURRENT_CFG,
						 FAST_CHARGE_CURRENT_SETTING_MASK, fcc);
		if (ret)
			return ret;
		ret = smb5_bahamut_write_checked(chip, FLOAT_VOLTAGE_CFG,
						 FLOAT_VOLTAGE_SETTING_MASK, fv);
		if (ret)
			return ret;
		ret = smb5_bahamut_write_checked(chip, CHGR_CFG2, AUTO_RECHG_BIT,
						 normal ? AUTO_RECHG_BIT : 0);
		if (ret)
			return ret;
		ret = smb5_bahamut_write_checked(chip, CHARGING_ENABLE_CMD,
						 CHARGING_ENABLE_CMD_BIT, enable);
		if (ret)
			return ret;
	}

	if (!block_fv_uv && smb5_bahamut_input_held(chip) &&
	    !chip->pd_transition && (!chip->tcpm_managed || chip->pd_input_limit_ua)) {
		ret = smb5_bahamut_write_checked(chip, USBIN_CMD_IL, USBIN_SUSPEND_BIT, 0);
		if (ret)
			return ret;
		chip->bahamut_block_fv_uv = 0;
		chip->bahamut_io_fault = false;
		chip->bahamut_profile_hold = false;
	}
	return 0;
}

#endif
