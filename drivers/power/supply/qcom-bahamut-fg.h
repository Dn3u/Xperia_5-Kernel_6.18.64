/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_BAHAMUT_FG_H
#define __QCOM_BAHAMUT_FG_H
#include <linux/errno.h>
#include <linux/kconfig.h>

struct power_supply;
struct regmap;
struct bahamut_charge_sample;

/* A recognized fallback profile, deferred before any SRAM write. */
#define PM8150B_FG_NEEDS_RECOVERY 1

#if IS_REACHABLE(CONFIG_BATTERY_QCOM_PM8150B_FG)
int pm8150b_fg_bahamut_recovery_sample(struct power_supply *psy,
				      struct bahamut_charge_sample *sample);
int pm8150b_fg_bahamut_snapshot(struct power_supply *psy, unsigned int *age,
				 struct bahamut_charge_sample *sample, int *status);
int pm8150b_fg_load_bahamut_profile(struct power_supply *psy, struct regmap *map);
#else
static inline int
pm8150b_fg_bahamut_recovery_sample(struct power_supply *psy,
				  struct bahamut_charge_sample *sample)
{
	return -EOPNOTSUPP;
}

static inline int pm8150b_fg_bahamut_snapshot(struct power_supply *psy, unsigned int *age,
					     struct bahamut_charge_sample *sample, int *status)
{
	return -EOPNOTSUPP;
}

static inline int pm8150b_fg_load_bahamut_profile(struct power_supply *psy, struct regmap *map)
{
	return -EOPNOTSUPP;
}
#endif
#endif
