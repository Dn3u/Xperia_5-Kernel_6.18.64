/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _Q6_PCM_ROUTING_H
#define _Q6_PCM_ROUTING_H

struct snd_soc_pcm_runtime;
struct snd_soc_dapm_route;

int q6routing_set_fixed_route(struct snd_soc_pcm_runtime *rtd,
				 unsigned int fe_id, unsigned int be_id,
				 const struct snd_soc_dapm_route *route);

int q6routing_stream_open(int fedai_id, int perf_mode,
			   int stream_id, int stream_type);
int q6routing_mono_to_left(unsigned int stream_id);
void q6routing_stream_close(int fedai_id, int stream_type);

#endif /*_Q6_PCM_ROUTING_H */
