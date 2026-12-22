/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_ISO_H
#define _OTTO_ISO_H

#include <linux/soc/realtek/otto_table.h>
#include <linux/types.h>

struct net_device;
struct otto_dsa_priv;

struct otto_iso_cfg {
	/* The mask of the ingress port applies to routed frames as well */
	bool masks_routes;
	void (*set)(struct otto_dsa_priv *priv, int source, u64 dest_matrix);
	u32 src_port_filter;		/* one bit per port */
	u32 port_ctrl;			/* RTL83xx */
	enum otto_table_id table;	/* RTL93xx */
	u8 table_shift;
	u32 vlan_ctrl;			/* which VID of a frame counts for the entries */
	u32 vlan_entries;
};

extern const struct otto_iso_cfg otto_iso_838x_cfg;
extern const struct otto_iso_cfg otto_iso_839x_cfg;
extern const struct otto_iso_cfg otto_iso_930x_cfg;
extern const struct otto_iso_cfg otto_iso_931x_cfg;

u64 otto_iso_83xx_ingress_blocked(struct otto_dsa_priv *priv, int port);

void otto_iso_cpu_port_sync(struct otto_dsa_priv *priv);
void otto_iso_vlan_set(struct otto_dsa_priv *priv, int idx, u16 vid, u64 open);

/* Caller must hold priv->reg_mutex. */
void otto_iso_port_set(struct otto_dsa_priv *priv, int port);
void otto_iso_lag_changed(struct otto_dsa_priv *priv, u64 ports);
void otto_iso_update_port_member(struct otto_dsa_priv *priv, int port,
				 const struct net_device *bridge_dev, bool join);

#endif /* _OTTO_ISO_H */
