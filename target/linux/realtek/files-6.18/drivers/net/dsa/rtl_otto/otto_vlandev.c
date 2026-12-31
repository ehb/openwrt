// SPDX-License-Identifier: GPL-2.0-only
/*
 * VLAN devices on the ports of a bridge without VLAN filtering
 *
 * Such a device, for example lan1.10, takes its frames before the bridge sees them, also
 * while it is down. The switch would forward them in the VID of the bridge: rules trap them.
 */

#include <linux/if_vlan.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_vlan.h"
#include "otto_vlandev.h"

/* The key of a rule is the VID of the devices */
static void otto_vlandev_fill(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
			      struct pie_rule *pr)
{
	otto_pie_match_tagged(pr);
	pr->itag = r->key;
	pr->itag_m = VLAN_VID_MASK;
	otto_pie_trap(priv, pr);

	/* The switch learns the source address of a trapped frame as well. Do not let the
	 * bridge have it: nothing is learnt in VLAN 0. RTL839x has no action that keeps
	 * the tag.
	 */
	if (priv->pie->tagst_keep) {
		pr->ivid_sel = true;
		pr->ivid_act = PIE_ACT_VID_ASSIGN;
		pr->ivid_data = 0;
		pr->tagst_sel = true;
		pr->tagst_data = RTL838X_PIE_TAGST_KEEP_INNER;
	}
}

int otto_vlandev_init(struct otto_dsa_priv *priv)
{
	return otto_pie_set_init(priv, &priv->vlandev.rules, OTTO_PIE_VLANDEV, otto_vlandev_fill);
}

/* Bring the rules in line with the VLAN devices on the ports. After an error, call it again. */
int otto_vlandev_sync(struct otto_dsa_priv *priv)
{
	struct otto_vlandev *vd = &priv->vlandev;
	struct net_device *upper;
	struct list_head *iter;
	struct dsa_port *dp;
	int err;

	ASSERT_RTNL();
	lockdep_assert_held(&priv->reg_mutex);

	if (!vd->rules.max)
		return 0;

	vd->rules.n = 0;
	dsa_switch_for_each_user_port(dp, priv->ds) {
		if (!dsa_port_bridge_dev_get(dp) || priv->ports[dp->index].vlan_filtering)
			continue;

		netdev_for_each_upper_dev_rcu(dsa_port_to_bridge_port(dp), upper, iter) {
			if (!is_vlan_dev(upper) || vlan_dev_vlan_proto(upper) != htons(ETH_P_8021Q))
				continue;

			if (otto_pie_set_want(&vd->rules, vlan_dev_vlan_id(upper), 0,
					      BIT_ULL(dp->index)))
				dev_warn_once(priv->dev,
					      "no rule left for %s, its bridge port forwards the frames as well\n",
					      upper->name);
		}
	}

	err = otto_pie_set_sync(priv, &vd->rules);
	if (err)
		dev_err_ratelimited(priv->dev, "rules for VLAN devices on bridge ports not written: %d\n",
				    err);

	return err;
}
