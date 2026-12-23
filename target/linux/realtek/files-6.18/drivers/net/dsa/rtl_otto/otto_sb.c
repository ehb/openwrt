// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/minmax.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <net/devlink.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_qos.h"
#include "otto_sb.h"

#define RTL838X_FC_P_PAGE_CNT(p)		(0xd160 + ((p) << 2))
#define RTL838X_FC_P_PAGE_PEAKCNT(p)		(0xd24c + ((p) << 2))
#define RTL838X_FC_P_EGR_PAGE_CNT(p)		(0xb848 + ((p) << 2))
#define RTL838X_FC_PQ_EGR_PAGE_CNT(p, q)	(0xbbe0 + ((p) << 5) + ((q) << 2))
#define   RTL838X_FC_EGR_PAGE_CNT_PEAK		GENMASK(26, 16)
#define   RTL838X_FC_PAGE_CNT			GENMASK(10, 0)

/* All ports share one packet buffer. The switch counts the pages in use twice,
 * for the port a frame came in on and for the queue it waits in. These are two
 * pools for devlink, each of the size of the buffer.
 */
static u32 otto_sb_size(struct otto_dsa_priv *priv)
{
	return priv->sb->pages * priv->sb->page_size;
}

/* The switch clears a peak when it is read. Keep the highest one until the user
 * clears it, under the lock of the devlink instance.
 */
static int otto_sb_occ_get(struct otto_dsa_priv *priv, int port, int count, u32 *p_cur, u32 *p_max)
{
	u16 *max = &priv->ports[port].sb_max[count];
	u32 cur, peak;
	int err;

	err = priv->sb->occ_get(priv, port, count, &cur, &peak);
	if (err)
		return err;

	*max = max3(*max, cur, peak);
	*p_cur = cur * priv->sb->page_size;
	*p_max = *max * priv->sb->page_size;

	return 0;
}

int otto_sb_pool_get(struct dsa_switch *ds, unsigned int sb_index, u16 pool_index,
		     struct devlink_sb_pool_info *pool_info)
{
	struct otto_dsa_priv *priv = ds->priv;

	pool_info->pool_type = pool_index == OTTO_SB_INGRESS ? DEVLINK_SB_POOL_TYPE_INGRESS :
							       DEVLINK_SB_POOL_TYPE_EGRESS;
	pool_info->size = otto_sb_size(priv);
	pool_info->threshold_type = DEVLINK_SB_THRESHOLD_TYPE_STATIC;
	pool_info->cell_size = priv->sb->page_size;

	return 0;
}

/* The driver sets no limit for a port, only for its queues */
int otto_sb_port_pool_get(struct dsa_switch *ds, int port, unsigned int sb_index,
			  u16 pool_index, u32 *p_threshold)
{
	*p_threshold = otto_sb_size(ds->priv);

	return 0;
}

/* A queue loses what exceeds its threshold while the switch is congested. One of the
 * CPU port or with RED does so at any time, and mirrored frames are lost in any queue.
 */
int otto_sb_tc_pool_bind_get(struct dsa_switch *ds, int port, unsigned int sb_index,
			     u16 tc_index, enum devlink_sb_pool_type pool_type,
			     u16 *p_pool_index, u32 *p_threshold)
{
	struct otto_dsa_priv *priv = ds->priv;
	u32 pages;
	int err;

	err = priv->sb->queue_threshold_get(priv, port, tc_index, &pages);
	if (err)
		return err;

	*p_pool_index = OTTO_SB_EGRESS;
	*p_threshold = pages * priv->sb->page_size;

	return 0;
}

int otto_sb_occ_port_pool_get(struct dsa_switch *ds, int port, unsigned int sb_index,
			      u16 pool_index, u32 *p_cur, u32 *p_max)
{
	return otto_sb_occ_get(ds->priv, port, pool_index, p_cur, p_max);
}

int otto_sb_occ_tc_port_bind_get(struct dsa_switch *ds, int port, unsigned int sb_index,
				 u16 tc_index, enum devlink_sb_pool_type pool_type,
				 u32 *p_cur, u32 *p_max)
{
	return otto_sb_occ_get(ds->priv, port, OTTO_SB_QUEUE(tc_index), p_cur, p_max);
}

int otto_sb_occ_max_clear(struct dsa_switch *ds, unsigned int sb_index)
{
	struct otto_dsa_priv *priv = ds->priv;
	u32 cur, max;
	int err;

	for (int port = 0; port < ds->num_ports; port++) {
		for (int count = 0; count < OTTO_SB_COUNTS; count++) {
			err = otto_sb_occ_get(priv, port, count, &cur, &max);
			if (err)
				return err;

			priv->ports[port].sb_max[count] = 0;
		}
	}

	return 0;
}

int otto_sb_setup(struct otto_dsa_priv *priv)
{
	if (!priv->sb)
		return 0;

	return devlink_sb_register(priv->ds->devlink, 0, otto_sb_size(priv), 1, 1, 0, MAX_PRIOS);
}

void otto_sb_teardown(struct dsa_switch *ds)
{
	struct otto_dsa_priv *priv = ds->priv;

	if (priv->sb)
		devlink_sb_unregister(ds->devlink, 0);
}

static int otto_sb_838x_occ_get(struct otto_dsa_priv *priv, int port, int count,
				u32 *cur, u32 *peak)
{
	u32 reg, val;
	int err;

	if (count == OTTO_SB_INGRESS) {
		err = regmap_read(priv->map, RTL838X_FC_P_PAGE_CNT(port), &val);
		if (err)
			return err;
		*cur = FIELD_GET(RTL838X_FC_PAGE_CNT, val);

		err = regmap_read(priv->map, RTL838X_FC_P_PAGE_PEAKCNT(port), &val);
		if (err)
			return err;
		*peak = FIELD_GET(RTL838X_FC_PAGE_CNT, val);

		return 0;
	}

	if (count == OTTO_SB_EGRESS)
		reg = RTL838X_FC_P_EGR_PAGE_CNT(port);
	else
		reg = RTL838X_FC_PQ_EGR_PAGE_CNT(port, count - OTTO_SB_QUEUE(0));

	err = regmap_read(priv->map, reg, &val);
	if (err)
		return err;

	*cur = FIELD_GET(RTL838X_FC_PAGE_CNT, val);
	*peak = FIELD_GET(RTL838X_FC_EGR_PAGE_CNT_PEAK, val);

	return 0;
}

const struct otto_sb_cfg otto_sb_838x_cfg = {
	.page_size = 256,
	.pages = 2048,

	.occ_get = otto_sb_838x_occ_get,
	.queue_threshold_get = otto_qos_838x_queue_threshold_get,
};
