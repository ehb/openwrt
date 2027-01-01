/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_VLANDEV_H
#define _OTTO_VLANDEV_H

#include <linux/types.h>

#include "otto_pie.h"

struct net_device;
struct otto_dsa_priv;
struct switchdev_notifier_fdb_info;

/* As many VIDs of the pool can go to VLAN devices, see otto_vlan_pool_get() */
#define OTTO_VLANDEV_GROUPS	8

/* The VLAN devices with the same VID on ports of @lower that are in bridge @br */
struct otto_vlandev_group {
	const struct net_device *br;	/* only compared, NULL if free */
	const struct net_device *lower;	/* the same */
	u16 vid;
	u16 hw_vid;	/* in which the switch forwards between them */
	u64 ports;
	u64 want;	/* the same while otto_vlandev_sync() looks for them */
	u64 open;	/* those of them that are not isolated in @br */
};

struct otto_vlandev {
	struct otto_pie_set rules;
	struct otto_pie_set mc_rules;	/* come first */
	struct otto_vlandev_group groups[OTTO_VLANDEV_GROUPS];
	bool full;			/* otto_vlandev_sync() found no room for a group */
};

int otto_vlandev_init(struct otto_dsa_priv *priv);
int otto_vlandev_sync(struct otto_dsa_priv *priv);
bool otto_vlandev_yield(struct otto_dsa_priv *priv);
u16 otto_vlandev_user_vid(struct otto_dsa_priv *priv, u16 hw_vid);
void otto_vlandev_fdb_changed(struct otto_dsa_priv *priv, const struct net_device *br,
			      const struct net_device *dev,
			      const struct switchdev_notifier_fdb_info *info, bool add);

#endif /* _OTTO_VLANDEV_H */
