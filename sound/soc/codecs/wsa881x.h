/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SND_SOC_WSA881X_H
#define _SND_SOC_WSA881X_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct snd_soc_dai;

#if IS_REACHABLE(CONFIG_SND_SOC_WSA881X)
int wsa881x_limit_pa_gain(struct snd_soc_dai *dai, bool enable);
int wsa881x_set_output_mute(struct snd_soc_dai *dai, bool mute);
#else
static inline int wsa881x_limit_pa_gain(struct snd_soc_dai *dai, bool enable)
{
	return -EOPNOTSUPP;
}

static inline int wsa881x_set_output_mute(struct snd_soc_dai *dai, bool mute)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* _SND_SOC_WSA881X_H */
