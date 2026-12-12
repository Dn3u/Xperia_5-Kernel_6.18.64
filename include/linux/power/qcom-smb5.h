/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_POWER_QCOM_SMB5_H
#define _LINUX_POWER_QCOM_SMB5_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct power_supply;

#if IS_REACHABLE(CONFIG_CHARGER_QCOM_SMB2)
int qcom_smb5_pd_input(struct power_supply *psy, u32 mv, u32 ma, bool prepare);
void qcom_smb5_update_pd_contract(struct power_supply *psy, bool active);
#else
static inline void qcom_smb5_update_pd_contract(struct power_supply *psy, bool active)
{
}

static inline int qcom_smb5_pd_input(struct power_supply *psy, u32 mv, u32 ma,
				    bool prepare)
{
	return -EOPNOTSUPP;
}
#endif

#endif
