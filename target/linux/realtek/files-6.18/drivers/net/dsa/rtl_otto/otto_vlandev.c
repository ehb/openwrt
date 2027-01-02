// SPDX-License-Identifier: GPL-2.0-only
/*
 * VLAN devices on the ports of a bridge
 *
 * Such a device, for example lan1.10, takes its frames before the bridge sees them, also
 * while it is down. The switch would forward them in the VID of the bridge, or to all ports with
 * such a device if the bridge filters VLANs: rules trap them.
 *
 * If lan1.10 and lan2.10 are in a bridge of their own, and the one of lan1 and lan2 does not
 * filter VLANs, the switch can forward between them. The rules then put the frames into a VID of
 * the pool, where the switch learns the addresses behind them, and keep the tag. It floods a frame
 * in any VID to all ports of the lower bridge, so whatever goes to more than one port still is for
 * the CPU alone: rules trap broadcast and multicast, and the port traps unknown unicast, that of
 * the lower bridge as well.
 *
 * The upper bridge has to know the same stations as the switch. So the port also traps the first
 * frame of a station that is new to it, and the switch forgets the ones the bridge forgets or
 * finds elsewhere.
 *
 * lan1.10 and lan2.10 can be isolated from each other: the switch knows that for each VID.
 */

#include <linux/bitfield.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <net/dsa.h>
#include <net/switchdev.h>

#include "otto_dsa.h"
#include "otto_fdb.h"
#include "otto_l2.h"
#include "otto_vlan.h"
#include "otto_vlandev.h"

/* The key of a rule is the VID of the devices and the one their frames go to, its value that one
 * or 0. The switch forwards in the VID of a group, in all others the frames are trapped.
 */
#define OTTO_VLANDEV_VID	GENMASK(11, 0)
#define OTTO_VLANDEV_HW_VID	GENMASK(27, 16)

static void otto_vlandev_fill(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
			      struct pie_rule *pr)
{
	otto_pie_match_tagged(pr);
	pr->itag = FIELD_GET(OTTO_VLANDEV_VID, r->key);
	pr->itag_m = VLAN_VID_MASK;
	if (r->val < OTTO_VLAN_RSV_START)
		otto_pie_trap(priv, pr);

	/* The switch learns the source address of a trapped frame as well. Do not let the
	 * lower bridge have it: nothing is learnt in VLAN 0. If it filters VLANs, it does not
	 * have this one, and routes to the station need the address there.
	 */
	pr->ivid_sel = true;
	pr->ivid_act = PIE_ACT_VID_ASSIGN;
	pr->ivid_data = r->val;

	/* RTL839x has no such action, and goes by the ports, which keep the tag */
	if (priv->pie->tagst_keep) {
		pr->tagst_sel = true;
		pr->tagst_data = RTL838X_PIE_TAGST_KEEP_INNER;
	}
}

static void otto_vlandev_mc_fill(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
				 struct pie_rule *pr)
{
	otto_vlandev_fill(priv, r, pr);
	pr->dmac[0] = 1;
	pr->dmac_m[0] = 1;
	otto_pie_trap(priv, pr);
}

int otto_vlandev_init(struct otto_dsa_priv *priv)
{
	struct otto_vlandev *vd = &priv->vlandev;
	int err;

	err = otto_pie_set_init(priv, &vd->rules, OTTO_PIE_VLANDEV, otto_vlandev_fill) ?:
	      otto_pie_set_init(priv, &vd->mc_rules, OTTO_PIE_VLANDEV_MC, otto_vlandev_mc_fill);
	if (err || !vd->mc_rules.max)
		return err;

	for (int i = 0; i < OTTO_VLANDEV_GROUPS; i++)
		otto_iso_vlan_set(priv, i, 0, 0);

	return 0;
}

static bool otto_vlandev_plain(const struct net_device *brport)
{
	return br_port_flag_is_set(brport, BR_LEARNING) &&
	       !br_port_flag_is_set(brport, BR_HAIRPIN_MODE | BR_PORT_LOCKED);
}

/* The bridge that @upper, a VLAN device, is in does with its unicast frames what the switch does.
 * The switch has the flags of the port below for all its frames.
 */
static bool otto_vlandev_forwards(const struct net_device *upper)
{
	const struct net_device *brport = vlan_dev_priv(upper)->real_dev;

	return (upper->flags & IFF_UP) && br_port_get_stp_state(upper) == BR_STATE_FORWARDING &&
	       otto_vlandev_plain(upper) && otto_vlandev_plain(brport) &&
	       !br_port_flag_is_set(brport, BR_ISOLATED);
}

/* Whether @dev is a VLAN device with VLAN @vid on a port of @lower that the switch offloads */
static bool otto_vlandev_on(struct otto_dsa_priv *priv, const struct net_device *dev,
			    const struct net_device *lower, u16 vid)
{
	struct net_device *brport;

	if (!is_vlan_dev(dev) || vlan_dev_vlan_id(dev) != vid ||
	    vlan_dev_vlan_proto(dev) != htons(ETH_P_8021Q))
		return false;

	brport = vlan_dev_priv(dev)->real_dev;

	return netdev_master_upper_dev_get_rcu(brport) == lower &&
	       dsa_tree_offloads_bridge_port(priv->ds->dst, brport);
}

/* The group of @upper, a VLAN device on @brport, or NULL if the CPU has to forward its frames */
static struct otto_vlandev_group *otto_vlandev_group_get(struct otto_dsa_priv *priv,
							 struct net_device *upper,
							 struct net_device *brport)
{
	const struct net_device *lower = netdev_master_upper_dev_get(brport);
	struct net_device *br = netdev_master_upper_dev_get(upper), *dev;
	struct otto_vlandev_group *g, *new = NULL;
	u16 vid = vlan_dev_vlan_id(upper);
	struct list_head *iter;
	unsigned int slot;

	if (!priv->vlandev.mc_rules.max || !br || !netif_is_bridge_master(br) ||
	    br_vlan_enabled(br) || !br_get_ageing_time(br) || !otto_vlandev_forwards(upper))
		return NULL;

	netdev_for_each_lower_dev(br, dev, iter)
		if (dev != upper && otto_vlandev_on(priv, dev, lower, vid) &&
		    otto_vlandev_forwards(dev))
			break;
	if (!dev)
		return NULL;

	for (g = priv->vlandev.groups; g < priv->vlandev.groups + OTTO_VLANDEV_GROUPS; g++) {
		if (!g->br)
			new = new ?: g;
		else if (g->br == br && g->lower == lower && g->vid == vid)
			return g;
	}
	slot = new ? otto_vlan_pool_get(priv, false) : OTTO_VLAN_BRIDGE_VIDS;
	if (slot >= OTTO_VLAN_BRIDGE_VIDS) {
		priv->vlandev.full = true;
		return NULL;
	}

	new->lower = lower;
	new->vid = vid;
	new->hw_vid = OTTO_VLAN_RSV_START + slot;
	/* Pairs with otto_vlandev_fdb_changed() */
	smp_store_release(&new->br, br);

	return new;
}

/* Whether @ports trap frames from or to an unknown address */
static void otto_vlandev_uc_trap(struct otto_dsa_priv *priv, u64 ports, bool trap)
{
	for (int port = 0; port < priv->r->cpu_port; port++) {
		if (!(ports & BIT_ULL(port)) || priv->ports[port].uc_trap == trap)
			continue;

		scoped_guard(spinlock_bh, &priv->uc_lm_lock)
			priv->ports[port].uc_trap = trap;
		otto_l2_port_sync_uc_lm(priv, port);
		otto_dsa_bridge_sync_sa_action(priv, priv->ports[port].bridge_dev);
	}
}

/* Trap what the switch would forward in the VIDs of the groups */
static void otto_vlandev_trap_groups(struct otto_vlandev *vd)
{
	for (int i = 0; i < vd->rules.n; i++)
		if (vd->rules.want[i].val >= OTTO_VLAN_RSV_START)
			vd->rules.want[i].val = 0;
}

/* Before the switch forwards for a port, all it must not flood is trapped, and until it no
 * longer does. It knows which ports are isolated before that as well, and a group that ends
 * keeps that until otto_vlandev_groups_settle(). After an error a rule can be missing until
 * the next try.
 */
static int otto_vlandev_write(struct otto_dsa_priv *priv)
{
	struct otto_vlandev *vd = &priv->vlandev;
	u64 want = 0;
	int err;

	for (int i = 0; i < vd->mc_rules.n; i++)
		want |= vd->mc_rules.want[i].ports;
	for (int i = 0; i < OTTO_VLANDEV_GROUPS; i++)
		if (vd->groups[i].want)
			otto_iso_vlan_set(priv, i, vd->groups[i].hw_vid,
					  vd->groups[i].open | BIT_ULL(priv->r->cpu_port));

	otto_vlandev_uc_trap(priv, want, true);
	err = otto_pie_set_grow(priv, &vd->mc_rules);
	if (err)
		otto_vlandev_trap_groups(vd);

	err = otto_pie_set_sync(priv, &vd->rules) ?: err;
	if (err)
		return err;

	otto_vlandev_uc_trap(priv, ~want, false);

	return otto_pie_set_shrink(priv, &vd->mc_rules);
}

/* The switch no longer forwards between VLAN devices but those in @want of each group. Returns
 * whether that leaves room for a new one.
 */
static bool otto_vlandev_groups_settle(struct otto_dsa_priv *priv)
{
	struct otto_vlandev_group *g = priv->vlandev.groups;
	bool room = false;

	for (; g < priv->vlandev.groups + OTTO_VLANDEV_GROUPS; g++) {
		if (!g->br)
			continue;

		for (int port = 0; port < priv->r->cpu_port; port++)
			if (g->ports & ~g->want & BIT_ULL(port))
				otto_dsa_fast_age_locked(priv, port, g->hw_vid);

		g->ports = g->want;
		if (!g->ports) {
			otto_iso_vlan_set(priv, g - priv->vlandev.groups, 0, 0);
			WRITE_ONCE(g->br, NULL);
			clear_bit(g->hw_vid - OTTO_VLAN_RSV_START, &priv->bridge_vids_used);
			room = true;
		}
	}

	return room;
}

/* Bring the rules in line with the VLAN devices on the ports. After an error, call it again. */
int otto_vlandev_sync(struct otto_dsa_priv *priv)
{
	struct otto_vlandev *vd = &priv->vlandev;
	struct otto_vlandev_group *g;
	struct net_device *upper;
	struct list_head *iter;
	struct dsa_port *dp;
	int err;

	ASSERT_RTNL();
	lockdep_assert_held(&priv->reg_mutex);

	if (!vd->rules.max)
		return 0;

	vd->full = false;
	vd->rules.n = 0;
	vd->mc_rules.n = 0;
	for (g = vd->groups; g < vd->groups + OTTO_VLANDEV_GROUPS; g++) {
		g->want = 0;
		g->open = 0;
	}

	dsa_switch_for_each_user_port(dp, priv->ds) {
		struct net_device *brport = dsa_port_to_bridge_port(dp);
		struct otto_dsa_port *p = &priv->ports[dp->index];
		u64 port = BIT_ULL(dp->index);

		if (!dsa_port_bridge_dev_get(dp))
			continue;

		netdev_for_each_upper_dev_rcu(brport, upper, iter) {
			u16 vid, hw_vid;
			u32 key;

			if (!is_vlan_dev(upper) || vlan_dev_vlan_proto(upper) != htons(ETH_P_8021Q))
				continue;

			/* With 802.1ad the switch goes by the outer VID, and no rule sets that. A
			 * port that filters VLANs is in no VID of a group.
			 */
			vid = vlan_dev_vlan_id(upper);
			g = p->qinq || p->vlan_filtering ? NULL :
			    otto_vlandev_group_get(priv, upper, brport);
			hw_vid = g ? g->hw_vid : p->vlan_filtering ? vid : 0;

			key = FIELD_PREP(OTTO_VLANDEV_VID, vid) |
			      FIELD_PREP(OTTO_VLANDEV_HW_VID, hw_vid);
			if (otto_pie_set_want(&vd->rules, key, hw_vid, port)) {
				dev_warn_once(priv->dev,
					      "no rule left for %s, the switch forwards its frames as well\n",
					      upper->name);
				continue;
			}

			if (g) {
				g->want |= port;
				if (!br_port_flag_is_set(upper, BR_ISOLATED))
					g->open |= port;
				otto_pie_set_want(&vd->mc_rules, key, g->hw_vid, port);
			}
		}
	}

	err = otto_vlandev_write(priv);
	if (err)
		dev_err_ratelimited(priv->dev, "rules for VLAN devices on bridge ports not written: %d\n",
				    err);
	else if (otto_vlandev_groups_settle(priv) && vd->full)
		err = -EAGAIN;

	return err;
}

/* A bridge has more use for a VID: let the CPU forward between the VLAN devices, until the next
 * otto_vlandev_sync() finds that some are left
 */
bool otto_vlandev_yield(struct otto_dsa_priv *priv)
{
	struct otto_vlandev *vd = &priv->vlandev;

	lockdep_assert_held(&priv->reg_mutex);

	vd->mc_rules.n = 0;
	otto_vlandev_trap_groups(vd);
	for (int i = 0; i < OTTO_VLANDEV_GROUPS; i++)
		vd->groups[i].want = 0;
	if (!otto_vlandev_write(priv))
		return otto_vlandev_groups_settle(priv);

	otto_fdb_vlan_macs_changed(priv);

	return false;
}

/* The VID of the VLAN devices the switch forwards between in @hw_vid, or 0 */
u16 otto_vlandev_user_vid(struct otto_dsa_priv *priv, u16 hw_vid)
{
	struct otto_vlandev_group *g = priv->vlandev.groups;

	lockdep_assert_held(&priv->reg_mutex);

	for (; g < priv->vlandev.groups + OTTO_VLANDEV_GROUPS; g++)
		if (g->br && g->hw_vid == hw_vid)
			return g->vid;

	return 0;
}

struct otto_vlandev_moved {
	struct work_struct work;
	struct otto_dsa_priv *priv;
	u64 mac;
	u16 hw_vid;
};

static void otto_vlandev_moved_work(struct work_struct *work)
{
	struct otto_vlandev_moved *m = container_of(work, struct otto_vlandev_moved, work);
	struct otto_dsa_priv *priv = m->priv;
	struct otto_l2_entry e = {};
	int idx = -ENOENT;

	scoped_guard(mutex, &priv->reg_mutex) {
		/* By now the VID can be that of a bridge */
		if (otto_vlandev_user_vid(priv, m->hw_vid))
			idx = otto_l2_find(priv, priv->l2->hash_seed(m->mac, m->hw_vid), &e);
		if (idx >= 0) {
			e.valid = false;
			otto_l2_write(priv, idx, &e);
		}
	}
	kfree(m);
}

static bool otto_vlandev_in_group(struct otto_dsa_priv *priv, const struct otto_vlandev_group *g,
				  const struct net_device *dev)
{
	const struct net_device *brport;
	struct dsa_port *dp;

	if (!is_vlan_dev(dev) || vlan_dev_vlan_id(dev) != g->vid ||
	    vlan_dev_vlan_proto(dev) != htons(ETH_P_8021Q))
		return false;

	brport = vlan_dev_priv(dev)->real_dev;
	dsa_switch_for_each_user_port(dp, priv->ds)
		if (g->ports & BIT_ULL(dp->index) &&
		    (dp->user == brport || netdev_master_upper_dev_get_rcu(dp->user) == brport))
			return true;

	return false;
}

/* Bridge @br has an entry of its FDB on @dev, or no longer. Have the switch forget the address,
 * so that the CPU gets the frames for it, and the next one from it. That is not for a station
 * the bridge has just learnt from a frame the switch has learnt it from as well. No lock keeps
 * the groups as they are: at worst the switch learns an address again.
 */
void otto_vlandev_fdb_changed(struct otto_dsa_priv *priv, const struct net_device *br,
			      const struct net_device *dev,
			      const struct switchdev_notifier_fdb_info *info, bool add)
{
	struct otto_vlandev_group *g = priv->vlandev.groups;
	struct otto_vlandev_moved *m;

	for (; g < priv->vlandev.groups + OTTO_VLANDEV_GROUPS; g++) {
		if (smp_load_acquire(&g->br) != br ||
		    (add && !info->added_by_user && otto_vlandev_in_group(priv, g, dev)))
			continue;

		/* Without memory the entry ages out */
		m = kmalloc(sizeof(*m), GFP_ATOMIC);
		if (!m)
			return;

		INIT_WORK(&m->work, otto_vlandev_moved_work);
		m->priv = priv;
		m->mac = ether_addr_to_u64(info->addr);
		m->hw_vid = g->hw_vid;
		queue_work(priv->wq, &m->work);
	}
}
