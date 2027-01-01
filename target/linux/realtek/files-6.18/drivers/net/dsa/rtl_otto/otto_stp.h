/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_STP_H
#define _OTTO_STP_H

#include <linux/kref.h>
#include <linux/soc/realtek/otto_table.h>
#include <linux/types.h>

struct dsa_switch;
struct otto_dsa_priv;
struct switchdev_mst_state;

struct otto_stp_cfg {
	u8 msti_port_offset;
	enum otto_table_id msti_tbl;
	u8 msti_words;
	u16 n_mst;

	void (*init)(struct otto_dsa_priv *priv);
};

extern const struct otto_stp_cfg otto_stp_838x_cfg;
extern const struct otto_stp_cfg otto_stp_839x_cfg;
extern const struct otto_stp_cfg otto_stp_930x_cfg;
extern const struct otto_stp_cfg otto_stp_931x_cfg;

/* The OTTO_DSA_MAX_ limits come from otto_dsa.h, which defines them before including this file */
struct otto_stp_mst {
	/**
	 * @msti: MSTI of the VLANs in this slot, per bridge number. 0 == CIST, also for the
	 * standalone ports with their bridge number 0
	 */
	u16 msti[OTTO_DSA_MAX_BRIDGES];

	/** @refcount: number of vlans currently using this slot, 0 when unused */
	struct kref refcount;

	/**
	 * @port_req: per port, the state last requested for this slot, before any LAG
	 * override. Lets a LAG member get its MST states back without asking the bridge.
	 */
	u8 port_req[OTTO_DSA_MAX_PORTS];
};

bool otto_stp_slot_put(struct otto_dsa_priv *priv, u16 mst_slot);
int otto_stp_slot_replace(struct otto_dsa_priv *priv, unsigned int bridge_num, u16 msti,
			  u16 old_mst_slot);
int otto_stp_slot_check(struct otto_dsa_priv *priv, struct dsa_port *dp, u16 vid, u64 members,
			u16 mst_slot);
int otto_stp_port_state_get(struct otto_dsa_priv *priv, int port);
void otto_stp_port_state_set(struct dsa_switch *ds, int port, u8 state);
int otto_stp_port_mst_state_set(struct dsa_switch *ds, int port,
				const struct switchdev_mst_state *st);

/* Caller must hold priv->reg_mutex. */
void otto_stp_port_bridge_join(struct otto_dsa_priv *priv, int port, unsigned int bridge_num);
void otto_stp_port_bridge_leave(struct otto_dsa_priv *priv, int port, unsigned int bridge_num);

#endif /* _OTTO_STP_H */
