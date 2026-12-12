/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_BAHAMUT_CHARGE_H
#define __QCOM_BAHAMUT_CHARGE_H

#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/types.h>

enum bahamut_charge_zone {
	BAHAMUT_CHARGE_COLD = 1,
	BAHAMUT_CHARGE_COOL,
	BAHAMUT_CHARGE_NORMAL,
	BAHAMUT_CHARGE_WARM,
	BAHAMUT_CHARGE_HOT,
};

struct bahamut_charge_sample {
	int temp_decic;
	int voltage_uv;
	/* Positive current charges the battery, as reported by PM8150B FG. */
	int current_ua;
};

struct bahamut_charge_history {
	struct bahamut_charge_sample samples[3];
	unsigned int nr_samples;
	unsigned int next_sample;
	bool was_charging;
	int max_cell_mv;
};

struct bahamut_charge_limits {
	enum bahamut_charge_zone zone;
	unsigned int fcc_ua;
	unsigned int fv_uv;
};

/*
 * Stay above the stock 3.2 V cutoff while USB input is paused. Retrying
 * under charge needs added headroom for the drop when input is suspended.
 */
#define BAHAMUT_RECOVERY_MIN_UV	3200000
#define BAHAMUT_FG_LOAD_MIN_UV	3600000
#define BAHAMUT_FG_RETRY_UV	3800000
#define BAHAMUT_RECOVERY_FV_UV	3900000
#define BAHAMUT_RECOVERY_FCC_UA	500000

enum bahamut_recovery_action {
	BAHAMUT_RECOVERY_STOP,
	BAHAMUT_RECOVERY_CHARGE,
	BAHAMUT_RECOVERY_RETRY,
};

static inline enum bahamut_recovery_action
bahamut_charge_recovery_action(const struct bahamut_charge_sample *sample)
{
	if (sample->temp_decic < 150 || sample->temp_decic >= 400 ||
	    sample->voltage_uv < BAHAMUT_RECOVERY_MIN_UV ||
	    sample->voltage_uv > 4350000)
		return BAHAMUT_RECOVERY_STOP;

	if (sample->voltage_uv >= BAHAMUT_FG_RETRY_UV)
		return BAHAMUT_RECOVERY_RETRY;

	return BAHAMUT_RECOVERY_CHARGE;
}

/* Sony 1318-3746 aging profiles al0 through al4. */
static const unsigned int bahamut_profile_fv_uv[] = {
	4380000, 4340000, 4300000, 4250000, 4150000,
};

static inline int bahamut_charge_get_limits(unsigned int age, int temp_decic,
					    int cell_mv,
					    struct bahamut_charge_limits *limits)
{
	if (age >= ARRAY_SIZE(bahamut_profile_fv_uv) ||
	    temp_decic < -2550 || temp_decic >= 2550 || cell_mv < 0 || cell_mv > 4500)
		return -ERANGE;

	limits->fv_uv = bahamut_profile_fv_uv[age];
	if (temp_decic < 50) {
		limits->zone = BAHAMUT_CHARGE_COLD;
		limits->fcc_ua = 0;
	} else if (temp_decic < 100) {
		limits->zone = BAHAMUT_CHARGE_COOL;
		limits->fcc_ua = 900000;
	} else if (temp_decic < 450) {
		limits->zone = BAHAMUT_CHARGE_NORMAL;
		if (cell_mv <= 4250)
			limits->fcc_ua = 3000000;
		else if (cell_mv <= 4300)
			limits->fcc_ua = 1500000;
		else
			limits->fcc_ua = 900000;
	} else {
		limits->fv_uv = min(limits->fv_uv, 4200000U);
		limits->zone = temp_decic < 550 ? BAHAMUT_CHARGE_WARM : BAHAMUT_CHARGE_HOT;
		limits->fcc_ua = temp_decic < 550 ? 900000 : 0;
	}

	return 0;
}

/* Reset this history on loss of the supply, gauge profile or valid samples. */
static inline int bahamut_charge_sample(struct bahamut_charge_history *history,
					unsigned int age, bool charging,
					const struct bahamut_charge_sample *sample,
					struct bahamut_charge_limits *limits)
{
	int cell_mv, temp_decic = 0;
	s64 current_ua = 0, voltage_uv = 0;

	if (sample->temp_decic < -1280 || sample->temp_decic > 1277 ||
	    sample->voltage_uv <= 0 || sample->voltage_uv > 5000000)
		return -ERANGE;

	history->samples[history->next_sample] = *sample;
	history->next_sample = (history->next_sample + 1) % ARRAY_SIZE(history->samples);
	if (history->nr_samples < ARRAY_SIZE(history->samples))
		history->nr_samples++;

	for (unsigned int i = 0; i < history->nr_samples; i++) {
		temp_decic += history->samples[i].temp_decic;
		current_ua += history->samples[i].current_ua;
		voltage_uv += history->samples[i].voltage_uv;
	}
	temp_decic /= (int)history->nr_samples;
	current_ua = div_s64(current_ua, history->nr_samples);
	voltage_uv = div_s64(voltage_uv, history->nr_samples);
	/* The original profile uses 25 mΩ for terminal voltage compensation. */
	if (current_ua > 0)
		voltage_uv -= div_s64(current_ua * 25, 1000);
	cell_mv = div_s64(voltage_uv, 1000);
	if (cell_mv <= 0 || cell_mv > 4500)
		return -ERANGE;

	if (!charging)
		history->max_cell_mv = 0;
	else if (!history->was_charging || current_ua < 0)
		history->max_cell_mv = cell_mv;
	else
		history->max_cell_mv = max(history->max_cell_mv, cell_mv);
	history->was_charging = charging;

	return bahamut_charge_get_limits(age, temp_decic, history->max_cell_mv, limits);
}

/* Retain the warm reverse-boost guard if the battery gets hotter. */
static inline bool bahamut_charge_hold_input(const struct bahamut_charge_limits *limits,
					     unsigned int previous_fv_uv, int voltage_uv)
{
	if (previous_fv_uv)
		return limits->fv_uv <= previous_fv_uv &&
			voltage_uv >= (int)limits->fv_uv - 200000;

	return limits->zone == BAHAMUT_CHARGE_WARM && voltage_uv > (int)limits->fv_uv;
}

static inline bool bahamut_charge_preserve_termination(int temp_decic, bool full,
						      bool command_enabled)
{
	return full && command_enabled && temp_decic >= 100 && temp_decic < 450;
}

#endif
