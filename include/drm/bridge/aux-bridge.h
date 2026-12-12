/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright (C) 2023 Linaro Ltd.
 *
 * Author: Dmitry Baryshkov <dmitry.baryshkov@linaro.org>
 */
#ifndef DRM_AUX_BRIDGE_H
#define DRM_AUX_BRIDGE_H

#include <linux/of_graph.h>

#include <drm/drm_connector.h>

struct auxiliary_device;

/* PM8150B DP Alt Mode reports HPD through the DRM connector fwnode. */
static inline bool drm_aux_bridge_owns_typec_hpd(struct device_node *phy,
						struct device_node *connector)
{
	struct device_node *parent __free(device_node) = NULL;
	struct device_node *remote __free(device_node) = NULL;

	if (!IS_BUILTIN(CONFIG_DRM_AUX_BRIDGE) ||
	    !IS_BUILTIN(CONFIG_DRM_AUX_HPD_BRIDGE) ||
	    !IS_BUILTIN(CONFIG_PHY_QCOM_QMP_COMBO) ||
	    !IS_BUILTIN(CONFIG_TYPEC_DP_ALTMODE) ||
	    !IS_BUILTIN(CONFIG_TYPEC_QCOM_PMIC) ||
	    !phy || !connector ||
	    !of_device_is_compatible(phy, "qcom,sm8150-qmp-usb3-dp-phy") ||
	    !of_device_is_compatible(connector, "usb-c-connector"))
		return false;

	parent = of_get_parent(connector);
	if (!parent || !of_device_is_compatible(parent, "qcom,pm8150b-typec"))
		return false;

	remote = of_graph_get_remote_node(phy, 0, 0);
	return remote == connector;
}

#if IS_ENABLED(CONFIG_DRM_AUX_BRIDGE)
int drm_aux_bridge_register(struct device *parent);
#else
static inline int drm_aux_bridge_register(struct device *parent)
{
	return 0;
}
#endif

#if IS_ENABLED(CONFIG_DRM_AUX_HPD_BRIDGE)
struct auxiliary_device *devm_drm_dp_hpd_bridge_alloc(struct device *parent, struct device_node *np);
int devm_drm_dp_hpd_bridge_add(struct device *dev, struct auxiliary_device *adev);
struct device *drm_dp_hpd_bridge_register(struct device *parent,
					  struct device_node *np);
void drm_aux_hpd_bridge_notify(struct device *dev, enum drm_connector_status status);
#else
static inline struct auxiliary_device *devm_drm_dp_hpd_bridge_alloc(struct device *parent,
								    struct device_node *np)
{
	return NULL;
}

static inline int devm_drm_dp_hpd_bridge_add(struct device *dev, struct auxiliary_device *adev)
{
	return 0;
}

static inline struct device *drm_dp_hpd_bridge_register(struct device *parent,
							struct device_node *np)
{
	return NULL;
}

static inline void drm_aux_hpd_bridge_notify(struct device *dev, enum drm_connector_status status)
{
}
#endif

#endif
