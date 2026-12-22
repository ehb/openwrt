/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_SB_H
#define _OTTO_SB_H

#include <linux/types.h>
#include <net/devlink.h>

struct dsa_switch;
struct otto_dsa_priv;

/* What the switch counts for a port. The first two are also the indices of the
 * devlink pools.
 */
#define OTTO_SB_INGRESS			0
#define OTTO_SB_EGRESS			1
#define OTTO_SB_QUEUE(q)		(2 + (q))
#define OTTO_SB_COUNTS			OTTO_SB_QUEUE(8)

struct otto_sb_cfg {
	u32 page_size;
	u32 pages;

	int (*occ_get)(struct otto_dsa_priv *priv, int port, int count, u32 *cur, u32 *peak);
	int (*queue_threshold_get)(struct otto_dsa_priv *priv, int port, int queue, u32 *pages);
};

extern const struct otto_sb_cfg otto_sb_838x_cfg;

int otto_sb_occ_max_clear(struct dsa_switch *ds, unsigned int sb_index);
int otto_sb_occ_port_pool_get(struct dsa_switch *ds, int port, unsigned int sb_index,
			      u16 pool_index, u32 *p_cur, u32 *p_max);
int otto_sb_occ_tc_port_bind_get(struct dsa_switch *ds, int port, unsigned int sb_index,
				 u16 tc_index, enum devlink_sb_pool_type pool_type,
				 u32 *p_cur, u32 *p_max);
int otto_sb_pool_get(struct dsa_switch *ds, unsigned int sb_index, u16 pool_index,
		     struct devlink_sb_pool_info *pool_info);
int otto_sb_port_pool_get(struct dsa_switch *ds, int port, unsigned int sb_index,
			  u16 pool_index, u32 *p_threshold);
int otto_sb_setup(struct otto_dsa_priv *priv);
int otto_sb_tc_pool_bind_get(struct dsa_switch *ds, int port, unsigned int sb_index,
			     u16 tc_index, enum devlink_sb_pool_type pool_type,
			     u16 *p_pool_index, u32 *p_threshold);
void otto_sb_teardown(struct dsa_switch *ds);

#endif /* _OTTO_SB_H */
