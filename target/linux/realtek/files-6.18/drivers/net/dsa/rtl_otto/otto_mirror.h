/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_MIRROR_H
#define _OTTO_MIRROR_H

#include <linux/types.h>

/* Port Mirroring */
#define RTL838X_MIR_CTRL			(0x5D00)
#define RTL838X_MIR_DPM_CTRL			(0x5D20)
#define RTL838X_MIR_SPM_CTRL			(0x5D10)

#define RTL839X_MIR_CTRL			(0x2500)
#define RTL839X_MIR_DPM_CTRL			(0x2530)
#define RTL839X_MIR_SPM_CTRL			(0x2510)

struct dsa_switch;
struct otto_dsa_priv;
struct dsa_mall_mirror_tc_entry;
struct netlink_ext_ack;

/**
 * struct otto_mirror_config - Mirror configuration for specific group and port
 */
struct otto_mirror_config {
	/** @ctrl: control register for mirroring group */
	int ctrl;

	/** @spm: register for the destination port members */
	int spm;

	/** @dpm: register for the source port members */
	int dpm;

	/** @val: @ctrl register settings to enable mirroring */
	u32 val;
};

struct otto_mirror_cfg {
	int (*get_config)(struct otto_mirror_config *config, int group, int port);
	/* Optional: a user port becomes the target of a group, or is none any more */
	void (*set_target)(struct otto_dsa_priv *priv, int port, bool target);
	/* PIE mirrors through a group instead of a copy-to-port action. */
	bool pie_group;
	/* Optional: the VLAN tag each group can put in front, and a bit for each that does */
	u32 tag_reg;
	u32 tag_add_reg;
};

extern const struct otto_mirror_cfg otto_mirror_838x_cfg;
extern const struct otto_mirror_cfg otto_mirror_839x_cfg;
extern const struct otto_mirror_cfg otto_mirror_930x_cfg;
extern const struct otto_mirror_cfg otto_mirror_931x_cfg;

int otto_mirror_port_add(struct dsa_switch *ds, int port,
			 struct dsa_mall_mirror_tc_entry *mirror,
			 bool ingress, struct netlink_ext_ack *extack);
void otto_mirror_port_del(struct dsa_switch *ds, int port,
			  struct dsa_mall_mirror_tc_entry *mirror);
int otto_mirror_group_get(struct otto_dsa_priv *priv, int port, u32 tag);
void otto_mirror_group_put(struct otto_dsa_priv *priv, int group);
int otto_mirror_838x_port_sample_set(struct otto_dsa_priv *priv, int port, u32 rate);

#endif /* _OTTO_MIRROR_H */
