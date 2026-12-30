/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_TC_H
#define _OTTO_TC_H

#include <linux/types.h>
#include <net/pkt_cls.h>

struct dsa_switch;
struct otto_dsa_priv;
struct otto_meter_cfg;

/* In rate_police_ingress of a port: matchall, DSA keeps the cookie of that rule to
 * itself. The cookie of a flower rule is a pointer.
 */
#define OTTO_TC_POLICER_MATCHALL		1UL

struct otto_tc_cfg {
	u32 max_burst;
	u32 queue_max_burst;	/* of a queue shaper, 0 where it is max_burst */
	bool fixed_burst;	/* the shapers always have the bursts above */
	u32 max_policer_burst;		/* of a port at ingress, 0: a rule cannot set it */
	u32 max_policer_rate;		/* of a port at ingress, in units of 16 kbit/s */
	int sflow_ctrl;
	bool act_priority;	/* skbedit priority in flower rules */
	bool act_dscp;		/* pedit of the DSCP in flower rules */
	bool act_vlan;		/* vlan modify in flower rules */

	int (*egress_shaper_set)(struct otto_dsa_priv *priv, int port, int queue,
				 u64 rate_bytes_ps, u32 burst);
	/* A rate of 0 switches the limiter off */
	int (*port_policer_set)(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst);
	int (*meter_parse)(const struct flow_action_entry *act, struct otto_meter_cfg *cfg,
			   struct netlink_ext_ack *extack);
	int (*meter_set)(struct otto_dsa_priv *priv, int meter, const struct otto_meter_cfg *cfg,
			 int slot);
	void (*meter_clear)(struct otto_dsa_priv *priv, int meter);
	int (*port_rate_police_add)(struct dsa_switch *ds, int port,
				    const struct flow_action_entry *act, bool ingress);
	int (*port_rate_police_del)(struct dsa_switch *ds, int port, struct flow_cls_offload *cls,
				    bool ingress);
	/* One frame in @rate that @port receives, none for 0 */
	int (*port_sample_set)(struct otto_dsa_priv *priv, int port, u32 rate);
};

extern const struct otto_tc_cfg otto_tc_838x_cfg;
extern const struct otto_tc_cfg otto_tc_839x_cfg;
extern const struct otto_tc_cfg otto_tc_930x_cfg;
extern const struct otto_tc_cfg otto_tc_931x_cfg;

int otto_tc_init(struct otto_dsa_priv *priv);
void otto_tc_cleanup(struct otto_dsa_priv *priv);
void otto_tc_ports_changed(struct otto_dsa_priv *priv, u64 leaving);
void otto_tc_vlans_changed(struct otto_dsa_priv *priv);
u64 otto_tc_vlan_ports(struct otto_dsa_priv *priv);

int otto_tc_port_policer_add(struct dsa_switch *ds, int port,
			     const struct flow_action_police *police,
			     struct netlink_ext_ack *extack);
void otto_tc_port_policer_del(struct dsa_switch *ds, int port);

int otto_tc_cls_flower_add(struct dsa_switch *ds, int port,
			   struct flow_cls_offload *cls, bool ingress);
int otto_tc_cls_flower_del(struct dsa_switch *ds, int port,
			   struct flow_cls_offload *cls, bool ingress);
int otto_tc_cls_flower_stats(struct dsa_switch *ds, int port,
			     struct flow_cls_offload *cls, bool ingress);

int otto_tc_port_setup_tc(struct dsa_switch *ds, int port, enum tc_setup_type type,
			  void *type_data);

#endif /* _OTTO_TC_H */
