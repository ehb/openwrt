/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_PIE_H
#define _OTTO_PIE_H

#include <linux/soc/realtek/otto_common.h>
#include <linux/types.h>

/* PIE actions */
#define PIE_ACT_COPY_TO_PORT	2
#define PIE_ACT_REDIRECT_TO_PORT 4
#define PIE_ACT_ROUTE_UC	6
#define PIE_ACT_VID_ASSIGN	0

/* Egress tag status action of RTL838x: both tags leave as they came in */
#define RTL838X_PIE_TAGST_KEEP	(2 << 2 | 2)

/* Remarking action of RTL838x */
#define RTL838X_PIE_RMK_DSCP(dscp)	(2 << 6 | (dscp))

/* Tag status action of RTL838x: keep the inner tag as it came in, no change to the outer one */
#define RTL838X_PIE_TAGST_KEEP_INNER	(3 << 2 | 2)

#define PIE_BLOCK_SIZE 128
#define MAX_PIE_ENTRIES (18 * PIE_BLOCK_SIZE)
#define MAX_COUNTERS 2048

/* What a range check compares */
#define PIE_RANGE_L4_SPORT	2
#define PIE_RANGE_L4_DPORT	3
#define OTTO_PIE_RANGES		16

/* The entries a family that routes through the PIE keeps for L3, from l3_first on */
#define PIE_L3_RULES		512

/* Fasttrack can reserve blocks 3..15; blocks 0..2 always remain with tc */
#define RTL930X_PIE_FLOW_FIRST	(3 * PIE_BLOCK_SIZE)
#define RTL930X_PIE_FLOW_END	(16 * PIE_BLOCK_SIZE)

struct pie_rule;
struct otto_dsa_priv;

struct otto_pie_cfg {
	int n_blocks;
	int tc_blocks;	/* blocks searched for tc rules, from block 0 */
	int group_blocks;	/* blocks that form a logical block */
	int flow_first;		/* first entry flow offload can reserve, 0 for none */
	u32 range_ctrl;		/* registers of the range checks, 0 if no template has them */
	bool rule_id_is_log_counter;	/* PIE rule ID doubles as the LOG counter ID */
	bool cls_flower;		/* Supports ingress tc flower offload */
	bool spm_tells_lag_members;	/* SPM holds the physical port, SPN the LAG */
	bool tagst_keep;		/* A rule can keep the tags of a frame it forwards */
	int (*init)(struct otto_dsa_priv *priv);
	/* The template of a block that covers a rule, and writing a rule to an entry */
	int (*rule_template)(struct otto_dsa_priv *priv, struct pie_rule *pr, int block);
	int (*rule_install)(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx);

	/* RTL83xx L3 and tag gate */
	int l3_first;	/* first of the entries kept for L3 routes */
	int hold_rules;	/* temporary per-family traps before the routes */
	int gate_rules;	/* tag gate before the traps and routes */
	int port_vlan_first;	/* first of the entries for VLANs kept from a bridge */
	int port_vlan_rules;
	int copy_first;	/* first of the entries for copies to the CPU */
	int copy_rules;	/* how many, 0 without */
	int (*rule_read)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_write)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
};

extern const struct otto_pie_cfg otto_pie_838x_cfg;
extern const struct otto_pie_cfg otto_pie_839x_cfg;
extern const struct otto_pie_cfg otto_pie_930x_cfg;
extern const struct otto_pie_cfg otto_pie_931x_cfg;

int otto_pie_838x_l3_lookup(struct otto_dsa_priv *priv, u8 families);
int otto_pie_839x_l3_lookup(struct otto_dsa_priv *priv, u8 families);
int otto_pie_83xx_l3_rule_read(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_l3_rule_write(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_gate_rule_write(struct otto_dsa_priv *priv, int i, struct pie_rule *pr);
int otto_pie_83xx_port_vlan_rule_write(struct otto_dsa_priv *priv, int i, struct pie_rule *pr);
int otto_pie_rule_clear(struct otto_dsa_priv *priv, int idx);
int otto_pie_range_get(struct otto_dsa_priv *priv, u32 type, u16 lower, u16 upper);
bool otto_pie_ranges_overlap(struct otto_dsa_priv *priv, unsigned long a, unsigned long b);
void otto_pie_range_put(struct otto_dsa_priv *priv, unsigned long ranges);
int otto_pie_copy_rule_write(struct otto_dsa_priv *priv, int i, struct pie_rule *pr);

void otto_pie_839x_rule_dump(struct pie_rule *pr);
void otto_pie_930x_rule_dump_raw(u32 r[]);
int otto_pie_930x_flow_reserve(struct otto_dsa_priv *priv);
void otto_pie_930x_flow_release(struct otto_dsa_priv *priv);

#endif /* _OTTO_PIE_H */
