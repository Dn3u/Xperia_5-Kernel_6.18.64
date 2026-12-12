/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __IRIS_NONPIXEL_H__
#define __IRIS_NONPIXEL_H__

#include <linux/types.h>

struct device;

int x5_iris_arp_alloc(struct device *iris, const void *session, size_t size, dma_addr_t *iova);
void x5_iris_arp_free(dma_addr_t iova);
void x5_iris_arp_session_end(const void *session, bool confirmed);
void x5_iris_arp_firmware_stopped(struct device *iris);

#endif
