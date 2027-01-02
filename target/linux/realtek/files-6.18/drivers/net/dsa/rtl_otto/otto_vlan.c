// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/bitfield.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/regmap.h>
#include <linux/rtnetlink.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_fdb.h"
#include "otto_vlan.h"
#include "otto_stp.h"

/* VLAN register definitions private to this translation unit. */
#define RTL838X_VLAN_PORT_AFT			(0x3A00)
#define RTL838X_VLAN_PROFILE(idx)		(0x3A88 + ((idx) << 2))
#define RTL838X_VLAN_PORT_PB_VLAN		(0x3C00)
#define RTL838X_VLAN_L2_LEARN_EN(i)		(i)
#define RTL838X_VLAN_L2_UNKN_MC_FLD(pmsk)	(pmsk << 1)
#define RTL838X_VLAN_IP4_UNKN_MC_FLD(pmsk)	(pmsk << 10)
#define RTL838X_VLAN_IP6_UNKN_MC_FLD(pmsk)	(pmsk << 19)
#define RTL839X_VLAN_PORT_AFT			(0x2600)
#define RTL839X_VLAN_PROFILE(idx)		(0x25C0 + (((idx) << 3)))
#define RTL839X_VLAN_PORT_PB_VLAN		(0x26D8)
#define RTL839X_VLAN_L2_LEARN_EN(i)		(i)
#define RTL839X_VLAN_L2_UNKN_MC_FLD(pmsk)	(pmsk << 1)
#define RTL839X_VLAN_IP4_UNKN_MC_FLD(pmsk)	(pmsk << 13)
#define RTL839X_VLAN_IP6_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL930X_VLAN_PORT_AFT			(0x8260)
#define RTL930X_VLAN_PROFILE_SET(idx)		(0x9c60 + (((idx) * 20)))
#define RTL930X_VLAN_PORT_PB_VLAN		(0x82D8)
#define RTL930X_VLAN_L2_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL930X_VLAN_IP4_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL930X_VLAN_IP6_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL931X_VLAN_PORT_AFT			(0x9400)
#define RTL931X_VLAN_PROFILE_SET(idx)		(0x9800 + (((idx) * 28)))
#define RTL931X_VLAN_PORT_IGR_CTRL		(0x94E8)
#define RTL931X_VLAN_L2_UNKN_MC_FLD_H(pmsk)	(((u64)pmsk) >> 32)
#define RTL931X_VLAN_L2_UNKN_MC_FLD_L(pmsk)	(pmsk & GENMASK_ULL(31, 0))
#define RTL931X_VLAN_IP4_UNKN_MC_FLD_H(pmsk)	(((u64)pmsk) >> 32)
#define RTL931X_VLAN_IP4_UNKN_MC_FLD_L(pmsk)	(pmsk & GENMASK_ULL(31, 0))
#define RTL931X_VLAN_IP6_UNKN_MC_FLD_H(pmsk)	(((u64)pmsk) >> 32)
#define RTL931X_VLAN_IP6_UNKN_MC_FLD_L(pmsk)	(pmsk & GENMASK_ULL(31, 0))
#define RTL838X_VLAN_PORT_FWD			(0x3A78)
#define RTL839X_VLAN_PORT_FWD			(0x27AC)
#define RTL930X_VLAN_PORT_FWD			(0x834C)
#define RTL931X_VLAN_PORT_FWD			(0x95CC)

#define RTL838X_VLAN_PORT_TAG_STS_UNTAG				0x0
#define RTL838X_VLAN_PORT_TAG_STS_TAGGED			0x1
#define RTL838X_VLAN_PORT_TAG_KEEP_FORMAT			0x1

/* port 0-28 */
#define RTL838X_VLAN_PORT_TAG_STS_CTRL(port) \
	(RTL838X_VLAN_PORT_TAG_STS_CTRL_BASE + (port << 2))

#define RTL838X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK	GENMASK(9, 8)
#define RTL838X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK	GENMASK(5, 4)
#define RTL838X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK		GENMASK(3, 2)
#define RTL838X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK		GENMASK(1, 0)

#define RTL838X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0xD574 + ((port) << 7))

#define RTL839X_VLAN_PORT_TAG_STS_UNTAG				0x0
#define RTL839X_VLAN_PORT_TAG_STS_TAGGED			0x1

/* port 0-52 */
#define RTL839X_VLAN_PORT_TAG_STS_CTRL(port) \
	(RTL839X_VLAN_PORT_TAG_STS_CTRL_BASE + (port << 2))
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK		GENMASK(7, 6)
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK		GENMASK(5, 4)
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK	GENMASK(2, 2)
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK	GENMASK(0, 0)

#define RTL839X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0x8048 + ((port) << 7))

#define RTL930X_VLAN_PORT_TAG_STS_INTERNAL			0x0
#define RTL930X_VLAN_PORT_TAG_STS_UNTAG				0x1
#define RTL930X_VLAN_PORT_TAG_STS_TAGGED			0x2

/* port 0-28 */
#define RTL930X_VLAN_PORT_TAG_STS_CTRL(port) \
	(RTL930X_VLAN_PORT_TAG_STS_CTRL_BASE + (port << 2))
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_OTAG_STS_MASK	GENMASK(7, 6)
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_ITAG_STS_MASK	GENMASK(5, 4)
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK	GENMASK(2, 2)
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK	GENMASK(0, 0)

#define RTL930X_VLAN_TAG_TPID_CTRL(idx)				(0xC7AC + ((idx) << 2))
#define RTL930X_VLAN_PORT_ITAG_TPID_CMP_MSK(port)		(0x327C + ((port) << 6))
#define RTL930X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0x3280 + ((port) << 6))
#define RTL930X_VLAN_PORT_EGR_TPID_CTRL(port)			(0xCE98 + ((port) << 2))
#define RTL930X_VLAN_PORT_EGR_TPID_OTPID_IDX			GENMASK(5, 4)
#define RTL930X_VLAN_PORT_EGR_TPID_OTPID_KEEP			BIT(3)

#define RTL931X_VLAN_TAG_TPID_CTRL(idx)				(0x13FC + ((idx) << 2))
#define RTL931X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0x600C + ((port) << 7))
#define RTL931X_VLAN_PORT_ITAG_TPID_CMP_MSK(port)		(0x6010 + ((port) << 7))
#define RTL931X_PKT_ENCAP_MISC_CTRL				(0x4FCC)
#define RTL931X_PKT_ENCAP_MISC_CTRL_EVC_TCAM_EN			BIT(0)

#define RTL931X_VLAN_PORT_TAG_STS_INTERNAL			0x0
#define RTL931X_VLAN_PORT_TAG_STS_UNTAG				0x1
#define RTL931X_VLAN_PORT_TAG_STS_TAGGED			0x2

/* port 0-56 */
#define RTL931X_VLAN_PORT_TAG_CTRL(port) \
	(RTL931X_VLAN_PORT_TAG_CTRL_BASE + (port << 2))
#define RTL931X_VLAN_PORT_TAG_EGR_OTAG_STS_MASK			GENMASK(13, 12)
#define RTL931X_VLAN_PORT_TAG_EGR_ITAG_STS_MASK			GENMASK(11, 10)
#define RTL931X_VLAN_PORT_TAG_EGR_ITAG_KEEP_MASK		GENMASK(8, 8)
#define RTL931X_VLAN_PORT_TAG_IGR_ITAG_KEEP_MASK		GENMASK(6, 6)

#define RTLDSA_VLAN_PORT_AFT_ITAG_UNTAG		BIT(1)
#define RTLDSA_VLAN_PORT_AFT_OTAG_UNTAG		BIT(3)
#define RTLDSA_VLAN_PORT_AFT_ALL		GENMASK(3, 0)

/*
 * Every port is a member of VID 0 for the frames the CPU sends, see
 * otto_vlan_setup(). A port without PVID in a VLAN-filtering bridge must not
 * flood its untagged frames there, so it accepts only tagged ones, outer tagged
 * ones as an 802.1ad port.
 */
static void otto_vlan_port_untagged_set(struct otto_dsa_priv *priv, int port)
{
	struct otto_dsa_port *p = &priv->ports[port];
	u32 aft = RTLDSA_VLAN_PORT_AFT_ALL;

	if (!priv->vlan->port_aft || port == priv->r->cpu_port)
		return;

	if (p->bridged && p->vlan_filtering && !p->pvid)
		aft &= ~(p->qinq ? RTLDSA_VLAN_PORT_AFT_OTAG_UNTAG :
				   RTLDSA_VLAN_PORT_AFT_ITAG_UNTAG);

	regmap_write(priv->map, priv->vlan->port_aft + (port << 2), aft);
}

/* The VID the switch keeps VLAN @vid of the bridge with number @num in, or what
 * the bridge has without a VID
 */
u16 otto_vlan_bridge_vid(struct otto_dsa_priv *priv, unsigned int num, u16 vid)
{
	/* It changes under both */
	lockdep_assert(lockdep_is_held(&priv->reg_mutex) || lockdep_rtnl_is_held());

	if (!vid)
		return num < OTTO_DSA_MAX_BRIDGES ? priv->bridge_vid[num] : 0;

	for (int i = 0; i < OTTO_VLAN_BRIDGE_VIDS; i++)
		if (priv->split_vlan[i] == OTTO_VLAN_SPLIT(num, vid))
			return OTTO_VLAN_RSV_START + i;

	return vid;
}

/* The other way round: the VID by which the user knows what is in @hw_vid */
u16 otto_vlan_user_vid(struct otto_dsa_priv *priv, u16 hw_vid)
{
	lockdep_assert_held(&priv->reg_mutex);

	if (hw_vid < OTTO_VLAN_RSV_START)
		return hw_vid;

	return OTTO_VLAN_SPLIT_VID(priv->split_vlan[hw_vid - OTTO_VLAN_RSV_START]) ?:
	       otto_vlandev_user_vid(priv, hw_vid);
}

/* The bridges that look up addresses in VLAN @vid, by their numbers: those that have a
 * port in it and filter VLANs. Without that, all frames of a bridge are in its own VID.
 */
u32 otto_vlan_users(struct otto_dsa_priv *priv, u16 vid)
{
	struct otto_vlan_info info;
	u32 users = 0;

	lockdep_assert_held(&priv->reg_mutex);

	priv->vlan->tables_read(vid, &info);
	for (int port = 0; port < priv->r->cpu_port; port++) {
		struct otto_dsa_port *p = &priv->ports[port];

		if (p->bridge_dev && (info.member_ports & BIT_ULL(port)) &&
		    br_vlan_enabled(p->bridge_dev))
			users |= BIT(p->bridge_num);
	}

	return users;
}

/* The VID the switch looks up the addresses of a database with */
u16 otto_vlan_db_vid(struct otto_dsa_priv *priv, const struct dsa_db *db, u16 vid)
{
	lockdep_assert_held(&priv->reg_mutex);

	return db->type == DSA_DB_BRIDGE ? otto_vlan_bridge_vid(priv, db->bridge.num, vid) : vid;
}

/* A routed frame would leave with the tag of a VID of the pool, or without one */
static int otto_vlan_bridge_l3_vid(struct otto_dsa_priv *priv, unsigned int num, u16 vid)
{
	vid = otto_vlan_bridge_vid(priv, num, vid);
	if (vid >= OTTO_VLAN_RSV_START &&
	    test_bit(vid - OTTO_VLAN_RSV_START, &priv->split_tagged))
		return -EOPNOTSUPP;

	return vid;
}

/*
 * The VID the switch learns and forwards the frames routed through @dev in,
 * for the gateway's next hop entry: that of a VLAN upper, the reserved VID of
 * a bridge without VLAN filtering, or 0 for a standalone port. A VLAN upper
 * of such a bridge has none, as the bridge forwards its tagged frames in the
 * reserved VID, and nor has a VID from the reserved range, which belongs to a
 * bridge. Nor has a bridge with VLAN filtering itself: its frames go in its
 * PVID, and the driver is not told when that changes.
 */
int otto_vlan_l3_vid(struct otto_dsa_priv *priv, const struct net_device *dev)
{
	const struct net_device *lower = dev;
	struct dsa_port *dp;
	u16 vid = 0;

	if (is_vlan_dev(dev)) {
		vid = vlan_dev_vlan_id(dev);
		lower = vlan_dev_real_dev(dev);
	}

	if (vid >= OTTO_VLAN_RSV_START)
		return -EOPNOTSUPP;

	if (!netif_is_bridge_master(lower))
		return vid;

	/* A bridge the switch does not offload forwards in software, and its
	 * VIDs may be another bridge's here
	 */
	dsa_switch_for_each_user_port(dp, priv->ds) {
		unsigned int num = dsa_port_bridge_num_get(dp);

		if (dsa_port_bridge_dev_get(dp) != lower || num >= OTTO_DSA_MAX_BRIDGES ||
		    !priv->bridge_vid[num])
			continue;

		/* With VLAN filtering its VLANs have a VID, without it itself */
		if (br_vlan_enabled(lower) != !!vid)
			return -EOPNOTSUPP;

		return otto_vlan_bridge_l3_vid(priv, num, vid);
	}

	return -EOPNOTSUPP;
}

/*
 * The same for frames that leave by @port with a tag of VLAN @vid, or without one for 0. A VLAN
 * device of a port shares the tag with the bridge of the port, but not the stations. Under RTNL.
 */
int otto_vlan_port_l3_vid(struct otto_dsa_priv *priv, int port, u16 vid)
{
	struct otto_dsa_port *p = &priv->ports[port];
	struct net_device *upper;
	struct list_head *iter;

	if (vid >= OTTO_VLAN_RSV_START)
		return -EOPNOTSUPP;

	if (!p->bridge_dev)
		return vid;

	netdev_for_each_upper_dev_rcu(dsa_to_port(priv->ds, port)->user, upper, iter)
		if (vid && is_vlan_dev(upper) && vlan_dev_vlan_id(upper) == vid)
			return -EOPNOTSUPP;

	if (!vid && p->vlan_filtering)
		vid = p->pvid;

	if (p->vlan_filtering != !!vid)
		return -EOPNOTSUPP;

	return otto_vlan_bridge_l3_vid(priv, p->bridge_num, vid);
}

static bool otto_vlan_port_unaware(struct otto_dsa_priv *priv, int port)
{
	return port != priv->r->cpu_port && !priv->ports[port].vlan_filtering;
}

/* Whether the switch looks up the frames of @port in the outer VID, see otto_vlan_outer_sync() */
static bool otto_vlan_port_outer(struct otto_dsa_priv *priv, int port)
{
	return !otto_vlan_port_unaware(priv, port) && (priv->outer_ports & BIT_ULL(port));
}

/* Whether @port takes the tag off each frame. For those that come in with an outer VID, the
 * untagged ports of a VLAN in the VLAN table count for the outer tag only.
 */
static bool otto_vlan_port_untags(struct otto_dsa_priv *priv, int port)
{
	return otto_vlan_port_outer(priv, port) && !priv->ports[port].tagged_vlans;
}

/* A VLAN-unaware bridge forwards the tags of a frame as they are */
void otto_vlan_port_commit_tags(struct otto_dsa_priv *priv, int port)
{
	if (priv->ports[port].qinq && !otto_vlan_port_unaware(priv, port)) {
		priv->vlan->port_qinq_set(priv, port, true);
		return;
	}

	priv->vlan->port_keep_tag_set(priv, port, 0, !otto_vlan_port_untags(priv, port));
	if (priv->ports[port].bridged && otto_vlan_port_unaware(priv, port))
		regmap_set_bits(priv->map, priv->vlan->port_tag_ctrl + (port << 2),
				priv->vlan->port_tag_keep);
}

static void otto_vlan_port_member_set(struct otto_dsa_priv *priv, int port, u16 vid, bool member)
{
	struct otto_vlan_info info;

	priv->vlan->tables_read(vid, &info);
	if (member) {
		info.member_ports |= BIT_ULL(port);
		info.untagged_ports |= BIT_ULL(port);
	} else {
		info.member_ports &= ~BIT_ULL(port);
		info.untagged_ports &= ~BIT_ULL(port);
	}
	priv->vlan->set_untagged(vid, info.untagged_ports);
	priv->vlan->set_tagged(vid, &info);
}

/*
 * A port is a member of the reserved VID of its bridge only while that is
 * VLAN-unaware. Otherwise frames tagged with that VID would pass its ingress
 * filter.
 */
static void otto_vlan_port_set_unaware_vid(struct otto_dsa_priv *priv, int port, u16 vid)
{
	struct otto_dsa_port *p = &priv->ports[port];

	if (p->unaware_vid == vid)
		return;

	if (p->unaware_vid)
		otto_vlan_port_member_set(priv, port, p->unaware_vid, false);
	if (vid)
		otto_vlan_port_member_set(priv, port, vid, true);
	p->unaware_vid = vid;
}

/*
 * The inner VID of a frame that comes in at @port without a tag, or of any frame if the port does
 * not filter VLANs. With a rule for its outer VID it keeps the VID of the user as the inner one.
 */
u16 otto_vlan_port_inner_pvid(struct otto_dsa_priv *priv, int port)
{
	bool unaware = otto_vlan_port_unaware(priv, port);
	u16 pvid = unaware ? 0 : priv->ports[port].pvid;

	if (otto_vlan_port_outer(priv, port) || (!pvid && !(unaware && priv->ports[port].bridged)))
		return pvid;

	return otto_vlan_bridge_vid(priv, dsa_port_bridge_num_get(dsa_to_port(priv->ds, port)),
				    pvid);
}

/*
 * Bring the hardware in line with the PVID and the bridge state of the port.
 * The PVID only counts with VLAN filtering. Without it, a port puts all frames,
 * tagged or not, into the reserved VID of its bridge, or into VID 0 if it has
 * no bridge.
 */
void otto_vlan_port_commit_pvid(struct otto_dsa_priv *priv, int port)
{
	bool unaware = otto_vlan_port_unaware(priv, port);
	u16 pvid = otto_vlan_port_inner_pvid(priv, port);
	bool outer = otto_vlan_port_outer(priv, port);

	otto_vlan_port_set_unaware_vid(priv, port, unaware ? pvid : 0);

	/* The PVID in the register is the outer VID as well, except with @outer */
	if (outer)
		priv->vlan->fwd_on_inner(priv, port, false);
	priv->vlan->port_pvid_set(priv, port, pvid, unaware);
	otto_vlan_port_commit_tags(priv, port);
	if (priv->vlan->outer_vid && !outer && !priv->ports[port].qinq)
		priv->vlan->fwd_on_inner(priv, port, true);
	otto_vlan_port_untagged_set(priv, port);
}

static void otto_vlan_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid)
{
	priv->ports[port].pvid = pvid;
	/* Where frames need a rule for it, otto_vlan_outer_sync() writes that first */
	if (pvid && (priv->outer_ports & BIT_ULL(port)))
		priv->outer_late |= BIT_ULL(port);
	else
		otto_vlan_port_commit_pvid(priv, port);
}

static u64 otto_vlan_bridge_ports(struct otto_dsa_priv *priv, unsigned int num)
{
	struct dsa_port *dp;
	u64 ports = 0;

	dsa_switch_for_each_user_port(dp, priv->ds)
		if (dsa_port_bridge_num_get(dp) == num)
			ports |= BIT_ULL(dp->index);

	return ports;
}

/*
 * Only @ports, and the CPU port, are in @hw_vid of the pool, all untagged: no frame
 * shows it, those from @tagged ports have it as the outer VID. Frames that come in
 * with a tag of @hw_vid pass their ingress filter, which Linux does not take. They
 * get no further than those with a tag of the VLAN it stands for, which these ports
 * are in as well.
 */
static void otto_vlan_split_ports_set(struct otto_dsa_priv *priv, u16 hw_vid, u64 ports,
				      u64 tagged)
{
	struct otto_vlan_info info;

	__assign_bit(hw_vid - OTTO_VLAN_RSV_START, &priv->split_tagged, ports & tagged);
	priv->vlan->tables_read(hw_vid, &info);
	info.member_ports = ports | BIT_ULL(priv->r->cpu_port);
	info.untagged_ports = ports;
	priv->vlan->set_untagged(hw_vid, info.untagged_ports);
	priv->vlan->set_tagged(hw_vid, &info);
}

/* Those of @ports that send some of their VLANs with a tag */
static u64 otto_vlan_tagged_ports(struct otto_dsa_priv *priv, u64 ports)
{
	u64 tagged = 0;

	for (int port = 0; port < priv->r->cpu_port; port++)
		if ((ports & BIT_ULL(port)) && priv->ports[port].tagged_vlans)
			tagged |= BIT_ULL(port);

	return tagged;
}

/*
 * Whether the frames of bridge @num leave with the right tags while its ports look up
 * addresses in the outer VID. The untagged ports of a VLAN then count for the outer tag
 * alone. A port sends the inner one or does not, whatever the VLAN, unless a rule takes it
 * off the frames of the VLAN on all ports. So a port that sends some VLANs with a tag must
 * not send one without that another port sends with it.
 */
static bool otto_vlan_outer_possible(struct otto_dsa_priv *priv, unsigned int num)
{
	u64 ports = otto_vlan_bridge_ports(priv, num), tagged;
	struct otto_vlan_info info;
	int vid;

	/* This looks at each untagged VLAN with each change: no more of them than rules */
	if (!priv->vlan->outer_vid ||
	    bitmap_weight(priv->vlan_untagged, OTTO_VLAN_RSV_START) > priv->outer.max)
		return false;

	tagged = otto_vlan_tagged_ports(priv, ports);
	for_each_set_bit(vid, priv->vlan_untagged, OTTO_VLAN_RSV_START) {
		priv->vlan->tables_read(vid, &info);
		if ((info.untagged_ports & tagged) &&
		    (info.member_ports & ~info.untagged_ports & ports))
			return false;
	}

	return true;
}

/* The key of a rule: the VLAN, its bridge, and which of its frames */
#define OTTO_VLAN_OUTER_VID	GENMASK(11, 0)
#define OTTO_VLAN_OUTER_KIND	GENMASK(13, 12)
#define   OTTO_VLAN_OUTER_ALL	0
#define   OTTO_VLAN_OUTER_UNTAG	1	/* came without a tag, leaves without */
#define   OTTO_VLAN_OUTER_ROUTER	2	/* came without a tag, for a MAC address of the switch */
#define   OTTO_VLAN_OUTER_TRAP	3	/* came with a tag, for the CPU */
#define OTTO_VLAN_OUTER_NUM	GENMASK(23, 16)

/* The value of @r is the outer VID. Without a VLAN the rule keeps the inner one. */
static void otto_vlan_outer_fill(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
				 struct pie_rule *pr)
{
	int kind = FIELD_GET(OTTO_VLAN_OUTER_KIND, r->key);
	u16 vid = FIELD_GET(OTTO_VLAN_OUTER_VID, r->key);

	pr->itag = vid;
	pr->itag_m = vid ? VLAN_VID_MASK : 0;
	pr->ovid_sel = true;
	pr->ovid_act = vid ? PIE_ACT_VID_ASSIGN : PIE_ACT_OVID_SHIFT_IVID;
	pr->ovid_data = r->val;

	if (kind == OTTO_VLAN_OUTER_ALL)
		return;

	pr->mask.itag_fmt = true;
	if (kind == OTTO_VLAN_OUTER_TRAP) {
		otto_pie_trap(priv, pr);
		return;
	}

	pr->key.itag_fmt = true;	/* no tag, or one without a VID */
	pr->key.dmac_hit_sw = kind == OTTO_VLAN_OUTER_ROUTER;
	pr->mask.dmac_hit_sw = true;
	if (kind == OTTO_VLAN_OUTER_UNTAG) {
		pr->tagst_sel = true;
		pr->tagst_data = priv->pie->tagst_untag_inner;
	}
}

/*
 * Have the rules for VLAN @vid of bridge @num, with @if_untagged only if a port sends it
 * without a tag. Where such a port sends others with one, a rule has to take the tag off. It
 * would do so for the CPU and for routed frames as well: those that came in with a tag go to
 * the CPU alone, those for the router have a rule of their own.
 */
static int otto_vlan_outer_want(struct otto_dsa_priv *priv, unsigned int num, u16 vid,
				bool if_untagged)
{
	int kind = OTTO_VLAN_OUTER_ALL, end = OTTO_VLAN_OUTER_ALL, err = 0;
	u32 key = FIELD_PREP(OTTO_VLAN_OUTER_NUM, num) | vid;
	u64 ports = otto_vlan_bridge_ports(priv, num);
	struct otto_vlan_info info;

	priv->vlan->tables_read(vid, &info);
	if (if_untagged && !(info.untagged_ports & ports))
		return 0;

	if (info.untagged_ports & otto_vlan_tagged_ports(priv, ports)) {
		kind = OTTO_VLAN_OUTER_UNTAG;
		end = OTTO_VLAN_OUTER_TRAP;
	}

	for (; kind <= end && !err; kind++)
		err = otto_pie_set_want(&priv->outer, key | FIELD_PREP(OTTO_VLAN_OUTER_KIND, kind),
					otto_vlan_bridge_vid(priv, num, vid), ports);

	return err;
}

/* The rules for the bridges that keep a VLAN with tagged ports in the pool, and their ports */
static int otto_vlan_outer_collect(struct otto_dsa_priv *priv, u64 *outer)
{
	u32 bridges = 0;
	int i, err = 0;

	for_each_set_bit(i, &priv->split_tagged, OTTO_VLAN_BRIDGE_VIDS)
		bridges |= BIT(OTTO_VLAN_SPLIT_NUM(priv->split_vlan[i]));

	priv->outer.n = 0;
	*outer = 0;
	for (unsigned int num = 1; num < OTTO_DSA_MAX_BRIDGES; num++) {
		u64 ports;
		int vid;

		if (!(bridges & BIT(num)))
			continue;

		ports = otto_vlan_bridge_ports(priv, num);
		*outer |= ports;
		for_each_set_bit(vid, priv->vlan_untagged, OTTO_VLAN_RSV_START)
			err = err ?: otto_vlan_outer_want(priv, num, vid, true);
		for (int port = 0; port < priv->r->cpu_port; port++)
			if ((ports & BIT_ULL(port)) && priv->ports[port].pvid)
				err = err ?: otto_vlan_outer_want(priv, num,
								  priv->ports[port].pvid, false);
		for (i = 0; i < OTTO_VLAN_BRIDGE_VIDS; i++) {
			vid = OTTO_VLAN_SPLIT_VID(priv->split_vlan[i]);
			if (OTTO_VLAN_SPLIT_NUM(priv->split_vlan[i]) == num)
				err = err ?: otto_vlan_outer_want(priv, num, vid, false);
		}
	}
	priv->outer_rest.n = 0;
	otto_pie_set_want(&priv->outer_rest, 0, 0, *outer);

	return err;
}

/*
 * RTL838x can look up the addresses of a frame in the VID of an outer tag, which no frame
 * shows, while the inner tag stays what it is. Have the ports of all bridges do that which
 * keep a VLAN with tagged ports in a VID of the pool. A frame needs a rule for it then: one
 * without a tag that hits none gets VLAN 0, which all ports are in. After an error no VLAN may
 * stay there. What is left of the rules can still act on tags, until the work has written them.
 */
static int otto_vlan_outer_sync(struct otto_dsa_priv *priv)
{
	u64 had = priv->outer_ports, outer;
	int err;

	if (!had && !priv->split_tagged && !priv->outer_stale)
		return 0;

	err = otto_vlan_outer_collect(priv, &outer);
	if (err)
		return err;

	/* The rules are there before the first frame needs them, and until the last one did.
	 * To go back to the inner VID takes none, so no error can keep a port from it.
	 */
	err = otto_pie_set_grow(priv, &priv->outer_rest) ?: otto_pie_set_grow(priv, &priv->outer);
	if (!err) {
		priv->outer_ports = outer;
		for (int port = 0; port < priv->r->cpu_port; port++)
			if (((had ^ outer) | priv->outer_late) & BIT_ULL(port))
				otto_vlan_port_commit_pvid(priv, port);
		priv->outer_late = 0;
		if (had != outer)
			otto_dsa_vlans_changed(priv);

		err = otto_pie_set_shrink(priv, &priv->outer) ?:
		      otto_pie_set_shrink(priv, &priv->outer_rest);
	}
	priv->outer_stale = err;
	if (err && err != -ENOSPC) {
		dev_err_ratelimited(priv->dev, "rules for the VLANs of a bridge not written: %d\n",
				    err);
		queue_delayed_work(priv->wq, &priv->outer_work, 5 * HZ);
	}

	return outer ? err : 0;
}

/*
 * The ports whose frames the switch must not route to a gateway behind @port in VLAN @vid:
 * those that come in with an outer VID would keep the tag on a port that sends the VLAN without
 * one, unless it takes off each. The gateway can move to the other ports of its bridge. Without
 * one, or from other bridges, no frame gets there, see otto_iso_83xx_ingress_blocked().
 */
u64 otto_vlan_route_blocked(struct otto_dsa_priv *priv, int port, u16 vid)
{
	const struct net_device *br = NULL;
	struct otto_vlan_info info;

	guard(mutex)(&priv->reg_mutex);

	if (!priv->outer_ports)
		return 0;

	if (port < priv->ds->num_ports)
		br = priv->ports[port].bridge_dev;

	priv->vlan->tables_read(vid, &info);
	for (int i = 0; i < priv->r->cpu_port; i++)
		if (br && priv->ports[i].bridge_dev == br &&
		    (info.untagged_ports & BIT_ULL(i)) && !otto_vlan_port_untags(priv, i))
			return priv->outer_ports;

	return 0;
}

/*
 * otto_vlan_bridge_vid() of VLAN @vid of bridge @num is no longer @from, and its
 * entries are in the new VID already. Have the frames of its ports follow.
 */
static void otto_vlan_split_switch(struct otto_dsa_priv *priv, unsigned int num, u16 vid,
				   u16 from)
{
	u64 ports = otto_vlan_bridge_ports(priv, num);

	for (int port = 0; port < priv->r->cpu_port; port++)
		if ((ports & BIT_ULL(port)) && priv->ports[port].pvid == vid)
			otto_vlan_port_commit_pvid(priv, port);

	otto_fdb_vlan_drop(priv, num, ports, from);
	for (int port = 0; port < priv->r->cpu_port; port++)
		if (ports & BIT_ULL(port))
			otto_dsa_fast_age_locked(priv, port, from);

	otto_dsa_vlans_changed(priv);
}

/* Take the VLANs in @slots of the pool back into the VIDs of the user. All at once, as the
 * ports of a bridge can stop using the outer VID with the first one: no VLAN with a tagged port
 * may still be in the pool then.
 */
static void otto_vlan_unsplit(struct otto_dsa_priv *priv, unsigned long slots)
{
	u32 split[OTTO_VLAN_BRIDGE_VIDS];
	int i;

	for_each_set_bit(i, &slots, OTTO_VLAN_BRIDGE_VIDS) {
		split[i] = priv->split_vlan[i];
		otto_fdb_vlan_copy(priv, OTTO_VLAN_SPLIT_NUM(split[i]), 0, OTTO_VLAN_RSV_START + i,
				   OTTO_VLAN_SPLIT_VID(split[i]), true);
		priv->split_vlan[i] = 0;
	}
	priv->split_tagged &= ~slots;
	otto_vlan_outer_sync(priv);	/* otto_vlan_outer_finish() sees to an error */

	for_each_set_bit(i, &slots, OTTO_VLAN_BRIDGE_VIDS) {
		otto_vlan_split_switch(priv, OTTO_VLAN_SPLIT_NUM(split[i]),
				       OTTO_VLAN_SPLIT_VID(split[i]), OTTO_VLAN_RSV_START + i);
		otto_vlan_split_ports_set(priv, OTTO_VLAN_RSV_START + i, 0, 0);
		clear_bit(i, &priv->bridge_vids_used);
	}
}

/* Those of otto_vlan_users() that have VLAN @vid in @vid itself */
static u32 otto_vlan_direct(struct otto_dsa_priv *priv, u16 vid)
{
	u32 direct = otto_vlan_users(priv, vid);

	for (unsigned int num = 1; num < OTTO_DSA_MAX_BRIDGES; num++)
		if ((direct & BIT(num)) && otto_vlan_bridge_vid(priv, num, vid) != vid)
			direct &= ~BIT(num);

	return direct;
}

/* Say once that the bridges in @direct share VLAN @vid. @full: one could do without */
static void otto_vlan_shared_report(struct otto_dsa_priv *priv, u16 vid, u32 direct, bool full)
{
	if (hweight32(direct) < 2)
		clear_bit(vid, priv->vlan_shared);
	else if (!test_and_set_bit(vid, priv->vlan_shared))
		dev_info(priv->dev, "VLAN %u: %u bridges share its addresses: %s\n", vid,
			 hweight32(direct), full ? "no reserved VID, L2 entry or rule is left" :
			 "their tags, MST or 802.1ad do not allow to keep them apart");
}

/*
 * Take the VLANs with tagged ports of @bridges, by their numbers, out of the VIDs of the pool,
 * until the next change of each. Their ports stop using the outer VID.
 */
static void otto_vlan_outer_leave(struct otto_dsa_priv *priv, u32 bridges, bool full)
{
	u16 vids[OTTO_VLAN_BRIDGE_VIDS];
	unsigned long slots = 0;
	int i;

	for_each_set_bit(i, &priv->split_tagged, OTTO_VLAN_BRIDGE_VIDS)
		if (bridges & BIT(OTTO_VLAN_SPLIT_NUM(priv->split_vlan[i]))) {
			vids[i] = OTTO_VLAN_SPLIT_VID(priv->split_vlan[i]);
			slots |= BIT(i);
		}

	priv->outer_can &= ~bridges;
	if (!slots)
		return;

	otto_vlan_unsplit(priv, slots);
	for_each_set_bit(i, &slots, OTTO_VLAN_BRIDGE_VIDS)
		otto_vlan_shared_report(priv, vids[i], otto_vlan_direct(priv, vids[i]), full);
}

/*
 * At the end of each change, one of bridge @num or none: no bridge may stay with the outer VID
 * when a rule is missing. If there are too many of them, this one has to go.
 */
static void otto_vlan_outer_finish(struct otto_dsa_priv *priv, unsigned int num)
{
	int err = otto_vlan_outer_sync(priv);

	if (err == -ENOSPC && num) {
		otto_vlan_outer_leave(priv, BIT(num), true);
		err = otto_vlan_outer_sync(priv);
	}
	if (err)
		otto_vlan_outer_leave(priv, U32_MAX, true);
}

/*
 * Take a VID from the pool. If none is free, take back that of a VLAN which no
 * other bridge has in the VID of the user any more. This does not happen before
 * it has to, as the switch then learns the addresses in the VLAN again. A bridge
 * needs a VID more than a VLAN does: with @force any will do.
 */
unsigned int otto_vlan_pool_get(struct otto_dsa_priv *priv, bool force)
{
	unsigned int slot = find_first_zero_bit(&priv->bridge_vids_used, OTTO_VLAN_SPLIT_VIDS);

	for (int i = 0; slot >= OTTO_VLAN_SPLIT_VIDS && i < OTTO_VLAN_SPLIT_VIDS; i++) {
		if (!priv->split_vlan[i] ||
		    otto_vlan_direct(priv, OTTO_VLAN_SPLIT_VID(priv->split_vlan[i])))
			continue;
		otto_vlan_unsplit(priv, BIT(i));
		slot = i;
	}

	if (force && slot >= OTTO_VLAN_SPLIT_VIDS && otto_vlandev_yield(priv))
		slot = find_first_zero_bit(&priv->bridge_vids_used, OTTO_VLAN_SPLIT_VIDS);

	for (int i = 0; force && slot >= OTTO_VLAN_SPLIT_VIDS && i < OTTO_VLAN_SPLIT_VIDS; i++) {
		u16 vid = OTTO_VLAN_SPLIT_VID(priv->split_vlan[i]);

		if (!vid)
			continue;
		otto_vlan_unsplit(priv, BIT(i));
		otto_vlan_shared_report(priv, vid, otto_vlan_direct(priv, vid), true);
		slot = i;
	}

	if (slot >= OTTO_VLAN_SPLIT_VIDS && (!force || test_bit(slot, &priv->bridge_vids_used)))
		return OTTO_VLAN_BRIDGE_VIDS;
	set_bit(slot, &priv->bridge_vids_used);

	return slot;
}

static bool otto_vlan_split(struct otto_dsa_priv *priv, unsigned int num, u16 vid,
			    const struct otto_vlan_info *info)
{
	unsigned int slot = otto_vlan_pool_get(priv, false);
	u64 ports = otto_vlan_bridge_ports(priv, num);
	u16 hw_vid = OTTO_VLAN_RSV_START + slot;

	if (slot >= OTTO_VLAN_BRIDGE_VIDS)
		return false;

	if (otto_fdb_vlan_copy(priv, num, ports, vid, hw_vid, false)) {
		/* Better share the addresses than lose one */
		otto_fdb_vlan_drop(priv, num, ports, hw_vid);
		clear_bit(slot, &priv->bridge_vids_used);
		return false;
	}

	otto_vlan_split_ports_set(priv, hw_vid, info->member_ports & ports,
				  ~info->untagged_ports);
	priv->split_vlan[slot] = OTTO_VLAN_SPLIT(num, vid);
	otto_vlan_outer_finish(priv, num);
	if (!priv->split_vlan[slot])
		return false;	/* a rule is missing, the bridge had to leave the pool */

	otto_vlan_split_switch(priv, num, vid, vid);
	return true;
}

/*
 * Linux has a table of addresses for each VLAN of each bridge, the switch only
 * one for each VID. Bridges with the same VLAN would share it, and a host that
 * has the address of another one in the other bridge takes the frames away from
 * it. A bridge whose ports are all untagged in the VLAN can keep it in a VID of
 * the pool instead, by their PVID: the frames that leave do not show it. Only
 * those that come in with a tag are still looked up in the VLAN of the tag.
 * With tagged ports it takes the outer VID, see otto_vlan_outer_sync().
 *
 * The ports in VLAN @vid have changed: one of the bridges at most may keep it
 * in @vid itself. Bridge @num moves first where there is a choice, the others
 * keep what they have learnt. A bridge with MST or 802.1ad stays as well. One
 * without VLAN filtering does not count, although its ports are in the VLANs:
 * its frames are all in the VID of the bridge.
 */
static void otto_vlan_settle(struct otto_dsa_priv *priv, u16 vid, unsigned int num)
{
	u32 can = 0, fixed = 0, tagged = 0, direct;
	struct otto_vlan_info info;
	struct dsa_port *dp;
	bool full = false;

	lockdep_assert_held(&priv->reg_mutex);
	priv->vlan->tables_read(vid, &info);

	dsa_switch_for_each_user_port(dp, priv->ds) {
		const struct net_device *br = dsa_port_bridge_dev_get(dp);
		u64 port = BIT_ULL(dp->index);

		if (!br || !br_vlan_enabled(br) || !(info.member_ports & port))
			continue;

		can |= BIT(dsa_port_bridge_num_get(dp));
		if (!(info.untagged_ports & port))
			tagged |= BIT(dsa_port_bridge_num_get(dp));
		if (priv->ports[dp->index].qinq || br_mst_enabled(br))
			fixed |= BIT(dsa_port_bridge_num_get(dp));
	}
	fixed |= tagged & ~priv->outer_can;
	can &= ~fixed;

	for (int i = 0; i < OTTO_VLAN_BRIDGE_VIDS; i++) {
		unsigned int owner = OTTO_VLAN_SPLIT_NUM(priv->split_vlan[i]);

		if (!owner || OTTO_VLAN_SPLIT_VID(priv->split_vlan[i]) != vid)
			continue;

		if (can & BIT(owner))
			otto_vlan_split_ports_set(priv, OTTO_VLAN_RSV_START + i,
						  info.member_ports &
						  otto_vlan_bridge_ports(priv, owner),
						  ~info.untagged_ports);
		else
			otto_vlan_unsplit(priv, BIT(i));
	}

	direct = otto_vlan_direct(priv, vid);
	can &= direct;
	while (hweight32(direct) > 1 && can) {
		if (!(can & BIT(num)))
			num = __ffs(can);
		full |= !otto_vlan_split(priv, num, vid, &info);
		/* Without a rule for it, this and other bridges can have moved back */
		can &= ~(BIT(num) | (tagged & ~priv->outer_can));
		direct = otto_vlan_direct(priv, vid);
	}

	otto_vlan_shared_report(priv, vid, direct, full);
}

/*
 * @port is in VLAN @vid of bridge @num or no longer, with or without a tag. That can also
 * decide whether the bridge can keep its other VLANs with tagged ports in VIDs of the pool.
 */
static void otto_vlan_ports_changed(struct otto_dsa_priv *priv, int port, u16 vid,
				    unsigned int num)
{
	bool can = otto_vlan_outer_possible(priv, num);
	bool could = test_bit(num, &priv->outer_can);
	int other;

	__assign_bit(num, &priv->outer_can, can);
	/* First this one, as it may have a tagged port now, then those that do already */
	otto_vlan_settle(priv, vid, num);
	if (!can)
		otto_vlan_outer_leave(priv, BIT(num), false);

	/* This bridge may be able to move now, or another one has to instead */
	if (can != could)
		for_each_set_bit(other, priv->vlan_shared, OTTO_VLAN_RSV_START)
			otto_vlan_settle(priv, other, num);

	otto_vlan_outer_finish(priv, num);
	otto_vlan_port_commit_pvid(priv, port);
	/* The rules of routes into its VLANs may depend on it, see otto_vlan_route_blocked() */
	if (priv->outer_ports)
		otto_dsa_vlans_changed(priv);
}

/* After an error: write the rules again, and if that works, see which bridges can use them */
static void otto_vlan_outer_work(struct work_struct *work)
{
	struct otto_dsa_priv *priv = container_of(to_delayed_work(work), struct otto_dsa_priv,
						  outer_work);
	int vid;

	rtnl_lock();
	mutex_lock(&priv->reg_mutex);
	otto_vlan_outer_finish(priv, 0);
	if (!priv->outer_stale) {
		for (unsigned int num = 1; num < OTTO_DSA_MAX_BRIDGES; num++)
			if (otto_vlan_bridge_ports(priv, num))
				__assign_bit(num, &priv->outer_can,
					     otto_vlan_outer_possible(priv, num));
		for_each_set_bit(vid, priv->vlan_shared, OTTO_VLAN_RSV_START)
			otto_vlan_settle(priv, vid, 0);
		otto_vlan_outer_finish(priv, 0);
	}
	mutex_unlock(&priv->reg_mutex);
	rtnl_unlock();
}

/*
 * @port has a new setting of VLAN filtering, like its bridge, whose VLANs count
 * only with it. DSA changes one port after the other, and the bridge before
 * them: work out all its VLANs anew with the first one.
 */
static void otto_vlan_bridge_settle(struct otto_dsa_priv *priv, int port)
{
	unsigned int num = dsa_port_bridge_num_get(dsa_to_port(priv->ds, port));
	struct otto_vlan_info info;
	u64 ports;

	if (!num)
		return;

	ports = otto_vlan_bridge_ports(priv, num);
	for (int i = 0; i < priv->r->cpu_port; i++)
		if (i != port && (ports & BIT_ULL(i)) &&
		    priv->ports[i].vlan_filtering == priv->ports[port].vlan_filtering)
			return;

	for (int vid = 1; vid < OTTO_VLAN_RSV_START; vid++) {
		cond_resched();
		priv->vlan->tables_read(vid, &info);
		if (info.member_ports & ports)
			otto_vlan_settle(priv, vid, num);
	}
	otto_vlan_outer_finish(priv, num);
	otto_fdb_vlan_users_changed(priv, 0);
}

/*
 * A bridge takes a VID from the pool with its first port here and gives it
 * back with its last one, whether it filters VLANs or not: its entries without
 * a VID stay in that VID when VLAN filtering changes. The number of bridges
 * DSA numbers does not depend on the pool; with none left, a bridge stays in
 * software (-EOPNOTSUPP).
 */
int otto_vlan_bridge_vid_get(struct otto_dsa_priv *priv, unsigned int num,
			     struct netlink_ext_ack *extack)
{
	unsigned int slot;

	lockdep_assert_held(&priv->reg_mutex);
	if (WARN_ON(!num || num >= OTTO_DSA_MAX_BRIDGES))
		return -EINVAL;

	if (!priv->bridge_vid_ports[num]) {
		slot = otto_vlan_pool_get(priv, true);
		if (slot >= OTTO_VLAN_BRIDGE_VIDS) {
			NL_SET_ERR_MSG_MOD(extack, "No reserved VID left for another bridge");
			return -EOPNOTSUPP;
		}
		priv->bridge_vid[num] = OTTO_VLAN_RSV_START + slot;
		otto_vlan_outer_finish(priv, 0);
	}
	priv->bridge_vid_ports[num]++;

	return 0;
}

void otto_vlan_bridge_vid_put(struct otto_dsa_priv *priv, unsigned int num)
{
	lockdep_assert_held(&priv->reg_mutex);
	if (WARN_ON(!num || num >= OTTO_DSA_MAX_BRIDGES || !priv->bridge_vid_ports[num]))
		return;

	otto_vlan_outer_finish(priv, 0);
	if (--priv->bridge_vid_ports[num])
		return;

	/* DSA has taken the VLANs off the last port. The next bridge gets this
	 * number, and must not find one of them.
	 */
	for (int i = 0; i < OTTO_VLAN_BRIDGE_VIDS; i++)
		if (OTTO_VLAN_SPLIT_NUM(priv->split_vlan[i]) == num)
			otto_vlan_unsplit(priv, BIT(i));

	/* Another bridge may reuse this VID before the next scan. */
	otto_fdb_vlan_macs_drop(priv, priv->bridge_vid[num]);
	clear_bit(priv->bridge_vid[num] - OTTO_VLAN_RSV_START, &priv->bridge_vids_used);
	priv->bridge_vid[num] = 0;
}

/* Count the VLANs that @port sends with a tag, and mark those that a port sends without */
static void otto_vlan_tags_note(struct otto_dsa_priv *priv, int port, u16 vid, bool was_tagged,
				const struct otto_vlan_info *info)
{
	bool tagged = info->member_ports & ~info->untagged_ports & BIT_ULL(port);
	bool had = priv->ports[port].tagged_vlans;

	priv->ports[port].tagged_vlans += tagged - was_tagged;
	if (had != !!priv->ports[port].tagged_vlans)
		priv->outer_late |= priv->outer_ports & BIT_ULL(port);
	__assign_bit(vid, priv->vlan_untagged, info->member_ports & info->untagged_ports);
}

static void otto_vlan_set_igr_filter(struct otto_dsa_priv *priv, int port,
				     enum igr_filter state)
{
	u32 reg = priv->vlan->port_igr_fltr + (port / 16) * 4;
	u32 shift = (port % 16) * 2;

	regmap_write_bits(priv->map, reg, GENMASK(1, 0) << shift,
			  (u32)(state & 0x3) << shift);
}

void otto_vlan_init(struct otto_dsa_priv *priv)
{
	INIT_DELAYED_WORK(&priv->outer_work, otto_vlan_outer_work);
	disable_delayed_work(&priv->outer_work);
}

/* Initialize all VLANS */
int otto_vlan_setup(struct otto_dsa_priv *priv)
{
	struct otto_vlan_info info = {
		.l2_tunnel_list_id = -1,
	};

	pr_info("In %s\n", __func__);

	priv->vlan->profile_setup(priv, 0);
	if (priv->vlan->no_learn_profile)
		priv->vlan->profile_setup(priv, priv->vlan->no_learn_profile);

	if (priv->vlan->qinq_setup)
		priv->vlan->qinq_setup(priv);

	/* Initialize normal VLANs 1-4095. Their untagged ports keep what they
	 * held at boot until a bridge writes the VLAN, and frames routed into the
	 * VLAN of an upper of a standalone port, which never joins one, would
	 * leave untagged.
	 */
	for (int i = 1; i < MAX_VLANS; i++) {
		priv->vlan->set_tagged(i, &info);
		priv->vlan->set_untagged(i, 0);
	}

	/*
	 * Initialize the special VLAN 0 and reset PVIDs. The CPU port PVID
	 * is applied to packets from the CPU for untagged destinations,
	 * regardless if the actual ingress VID. Any port with untagged
	 * egress VLAN(s) must therefore be a member of VLAN 0 to support
	 * CPU port as ingress when VLAN filtering is enabled.
	 *
	 * Nothing in it is to be learnt from: it holds the frames of ports in no
	 * bridge, and those a rule keeps from one.
	 */
	for (int i = 0; i <= priv->r->cpu_port; i++) {
		otto_vlan_port_pvid_set(priv, i, 0);
		info.member_ports |= BIT_ULL(i);
	}
	info.profile_id = priv->vlan->no_learn_profile;
	priv->vlan->set_tagged(0, &info);
	info.profile_id = 0;

	/* The ports join these with otto_vlan_port_set_unaware_vid() */
	info.member_ports = BIT_ULL(priv->r->cpu_port);
	for (int i = OTTO_VLAN_RSV_START; i < MAX_VLANS; i++)
		priv->vlan->set_tagged(i, &info);

	/* Set forwarding action based on inner VLAN tag. Ports start without
	 * VLAN filtering, and DSA reports only a change of it.
	 */
	for (int i = 0; i < priv->r->cpu_port; i++) {
		priv->vlan->fwd_on_inner(priv, i, true);
		otto_vlan_set_igr_filter(priv, i, IGR_FORWARD);
		priv->vlan->set_egr_filter(priv, i, EGR_DISABLE);
	}

	return otto_pie_set_init(priv, &priv->outer, OTTO_PIE_OUTER, otto_vlan_outer_fill) ?:
	       otto_pie_set_init(priv, &priv->outer_rest, OTTO_PIE_OUTER_REST,
				 otto_vlan_outer_fill);
}

/* RTL838x VLAN operations */
static void otto_vlan_838x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL838X_VLAN_PORT_EGR_FLTR + (((port / 29) << 2)),
			  BIT(port % 0x1d), (u32)(state & 0x1) << (port % 0x1d));
}

static void otto_vlan_838x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[2];
	u32 untag;
	u32 v;

	otto_table_read(RTL8380_TBL_VLAN, vlan, &buf);
	info->member_ports = buf[0];
	v = buf[1];
	pr_debug("VLAN_READ %d: %016llx %08x\n", vlan, info->member_ports, v);

	info->profile_id = v & 0x7;
	info->hash_mc_fid = !!(v & 0x8);
	info->hash_uc_fid = !!(v & 0x10);
	info->fid = (v >> 5) & 0x3f;

	otto_table_read(RTL8380_TBL_UNTAG, vlan, &untag);
	info->untagged_ports = untag;
}

static void otto_vlan_838x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[2];
	u32 v;

	buf[0] = info->member_ports;

	v = info->profile_id;
	v |= info->hash_mc_fid ? 0x8 : 0;
	v |= info->hash_uc_fid ? 0x10 : 0;
	v |= ((u32)info->fid) << 5;
	buf[1] = v;

	otto_table_write(RTL8380_TBL_VLAN, vlan, &buf);
}

static void otto_vlan_838x_set_untagged(u32 vlan, u64 portmask)
{
	u32 buf[1];

	buf[0] = portmask & RTL838X_MC_PMASK_ALL_PORTS;

	otto_table_write(RTL8380_TBL_UNTAG, vlan, &buf);
}

/* Sets the L2 forwarding to be based on either the inner VLAN tag or the outer
 */
static void otto_vlan_838x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	regmap_assign_bits(priv->map, RTL838X_VLAN_PORT_FWD,
			   BIT(port), !is_set);
}

static void otto_vlan_838x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	u32 p = RTL838X_VLAN_L2_LEARN_EN(profile != priv->vlan->no_learn_profile) |
		RTL838X_VLAN_L2_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX) |
		RTL838X_VLAN_IP4_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX) |
		RTL838X_VLAN_IP6_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX);

	regmap_write(priv->map, RTL838X_VLAN_PROFILE(profile), p);
}

static void otto_vlan_838x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL838X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				keep_outer ? RTL838X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL838X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				keep_inner ? RTL838X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL838X_VLAN_PORT_TAG_STS_UNTAG));
}

/* RTL838x, RTL839x and RTL930x place each PVID above its two mode bits.
 * The PVID applies to untagged and priority-tagged frames, or to all of them.
 */
static void otto_vlan_pb_vlan_set(struct otto_dsa_priv *priv, u32 reg, u16 pvid, u16 outer_pvid,
				  bool all_frames)
{
	u32 mode = all_frames ? PBVLAN_MODE_ALL_PKT : PBVLAN_MODE_UNTAG_AND_PRITAG;
	u32 val = FIELD_PREP(GENMASK(1, 0), mode) | FIELD_PREP(GENMASK(13, 2), pvid) |
		  FIELD_PREP(GENMASK(15, 14), mode) | FIELD_PREP(GENMASK(27, 16), outer_pvid);

	regmap_write_bits(priv->map, reg, GENMASK(27, 0), val);
}

/* The switch learns the source also in the outer VID a frame has before a rule gives it
 * another one: let that be VLAN 0, where it learns nothing
 */
static void otto_vlan_838x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	otto_vlan_pb_vlan_set(priv, RTL838X_VLAN_PORT_PB_VLAN + (port << 2), pvid,
			      otto_vlan_port_outer(priv, port) ? 0 : pvid, all_frames);
}

static void otto_vlan_838x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_838x_port_forward_on_inner(priv, port, !enable);
	regmap_write(priv->map, RTL838X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);

	if (!enable) {
		otto_vlan_838x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL838X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				RTL838X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				RTL838X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK,
				RTL838X_VLAN_PORT_TAG_KEEP_FORMAT) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK,
				RTL838X_VLAN_PORT_TAG_KEEP_FORMAT));
}

/* RTL839x VLAN operations */
static void otto_vlan_839x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL839X_VLAN_PORT_EGR_FLTR + (((port >> 5) << 2)),
			  BIT(port % 0x20), (u32)(state & 0x1) << (port % 0x20));
}

static void otto_vlan_839x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[3], untag[2];
	u32 u, v, w;

	otto_table_read(RTL8390_TBL_VLAN, vlan, &buf);
	u = buf[0];
	v = buf[1];
	w = buf[2];

	info->member_ports = u;
	info->member_ports = (info->member_ports << 21) | ((v >> 11) & 0x1fffff);
	info->profile_id = w >> 30 | ((v & 1) << 2);
	info->hash_mc_fid = !!(v & BIT(1));
	info->hash_uc_fid = !!(v & BIT(2));
	info->fid = (v >> 3) & 0xff;

	otto_table_read(RTL8390_TBL_UNTAG, vlan, &untag);
	u = untag[0];
	v = untag[1];

	info->untagged_ports = u;
	info->untagged_ports = (info->untagged_ports << 21) | ((v >> 11) & 0x1fffff);
}

static void otto_vlan_839x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[3];
	u32 u, v, w;

	u = info->member_ports >> 21;
	v = info->member_ports << 11;
	v |= ((u32)info->fid) << 3;
	v |= info->hash_uc_fid ? BIT(2) : 0;
	v |= info->hash_mc_fid ? BIT(1) : 0;
	v |= (info->profile_id & 0x4) ? 1 : 0;
	w = ((u32)(info->profile_id & 3)) << 30;

	buf[0] = u;
	buf[1] = v;
	buf[2] = w;

	otto_table_write(RTL8390_TBL_VLAN, vlan, &buf);
}

static void otto_vlan_839x_set_untagged(u32 vlan, u64 portmask)
{
	u32 buf[2];
	u32 u, v;

	u = portmask >> 21;
	v = portmask << 11;

	buf[0] = u;
	buf[1] = v;

	otto_table_write(RTL8390_TBL_UNTAG, vlan, &buf);
}

/* Sets the L2 forwarding to be based on either the inner VLAN tag or the outer */
static void otto_vlan_839x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	regmap_assign_bits(priv->map, RTL839X_VLAN_PORT_FWD + (port / 32) * 4,
			   BIT(port % 32), !is_set);
}

static void otto_vlan_839x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	u32 p[2] = { 0, 0 };

	p[1] = RTL839X_VLAN_L2_LEARN_EN(profile != priv->vlan->no_learn_profile);
	p[1] |= RTL839X_VLAN_L2_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX) |
		RTL839X_VLAN_IP4_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX);
	p[0] |= RTL839X_VLAN_IP6_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX);

	regmap_write(priv->map, RTL839X_VLAN_PROFILE(profile), p[0]);
	regmap_write(priv->map, RTL839X_VLAN_PROFILE(profile) + 4, p[1]);
}

static void otto_vlan_839x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL839X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				keep_outer ? RTL839X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL839X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				keep_inner ? RTL839X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL839X_VLAN_PORT_TAG_STS_UNTAG));
}

static void otto_vlan_839x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	otto_vlan_pb_vlan_set(priv, RTL839X_VLAN_PORT_PB_VLAN + (port << 2), pvid, pvid,
			      all_frames);
}

static void otto_vlan_839x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_839x_port_forward_on_inner(priv, port, !enable);
	regmap_write(priv->map, RTL839X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);

	if (!enable) {
		otto_vlan_839x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL839X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				RTL839X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				RTL839X_VLAN_PORT_TAG_STS_UNTAG) |
		     RTL839X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK |
		     RTL839X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK);
}

/* RTL930x VLAN operations */
static void otto_vlan_930x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL930X_VLAN_PORT_EGR_FLTR + (((port / 29) << 2)),
			  BIT(port % 0x1D), (u32)(state & 0x1) << (port % 0x1D));
}

static void otto_vlan_930x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[2];
	u32 v, w;

	otto_table_read(RTL9300_TBL_VLAN, vlan, &buf);
	v = buf[0];
	w = buf[1];
	pr_debug("VLAN_READ %d: %08x %08x\n", vlan, v, w);

	info->member_ports = v >> 3;
	info->profile_id = (w >> 24) & 7;
	info->hash_mc_fid = !!(w & BIT(27));
	info->hash_uc_fid = !!(w & BIT(28));
	info->fid = ((v & 0x7) << 3) | ((w >> 29) & 0x7);

	otto_table_read(RTL9300_TBL_UNTAG, vlan, &v);

	info->untagged_ports = v >> 3;
}

/* Group mask bits for the IGMP and MLD actions of VLAN_APP_PKT_CTRL */
#define RTLDSA_93XX_VLAN_GROUP_IGMP_MLD	(BIT(2) | BIT(3))

static void otto_vlan_930x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 v, w;
	u32 buf[2];

	v = info->member_ports << 3;
	v |= ((u32)info->fid) >> 3;

	w = ((u32)info->fid) << 29;
	w |= info->hash_mc_fid ? BIT(27) : 0;
	w |= info->hash_uc_fid ? BIT(28) : 0;
	w |= info->profile_id << 24;
	w |= RTLDSA_93XX_VLAN_GROUP_IGMP_MLD << 16;

	buf[0] = v;
	buf[1] = w;
	otto_table_write(RTL9300_TBL_VLAN, vlan, &buf);
}

static void otto_vlan_930x_set_untagged(u32 vlan, u64 portmask)
{
	u32 v = portmask << 3;

	otto_table_write(RTL9300_TBL_UNTAG, vlan, &v);
}

/* Sets the L2 forwarding to be based on either the inner VLAN tag or the outer */
static void otto_vlan_930x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	/* Always set all tag modes to fwd based on either inner or outer tag */
	regmap_assign_bits(priv->map, RTL930X_VLAN_PORT_FWD + (port << 2),
			   0xf, !is_set);
}

static void otto_vlan_930x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	const u32 masks[] = {
		RTL930X_VLAN_L2_UNKN_MC_FLD(RTL930X_MC_PMASK_ALL_PORTS),
		RTL930X_VLAN_IP4_UNKN_MC_FLD(RTL930X_MC_PMASK_ALL_PORTS),
		RTL930X_VLAN_IP6_UNKN_MC_FLD(RTL930X_MC_PMASK_ALL_PORTS),
	};
	u32 base = RTL930X_VLAN_PROFILE_SET(profile);
	int err;

	pr_debug("In %s\n", __func__);

	/* Enable IPv4 and IPv6 unicast and multicast routing. */
	err = regmap_set_bits(priv->map, base, BIT(17) | BIT(16) | BIT(13) | BIT(12));
	if (err)
		goto out_err;

	/* The three multicast flood masks occupy profile words 2 to 4. */
	for (unsigned int i = 0; i < ARRAY_SIZE(masks); i++) {
		err = regmap_write(priv->map, base + 8 + i * 4, masks[i]);
		if (err)
			goto out_err;
	}
	return;

out_err:
	dev_err(priv->dev, "Failed to configure VLAN profile %d: %d\n", profile, err);
}

static void otto_vlan_930x_qinq_setup(struct otto_dsa_priv *priv)
{
	for (int i = 0; i < 4; i++)
		regmap_write(priv->map, RTL930X_VLAN_TAG_TPID_CTRL(i),
			     (ETH_P_8021AD << 16) | ETH_P_8021Q);

	for (int port = 0; port <= priv->r->cpu_port; port++) {
		regmap_write(priv->map, RTL930X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
		regmap_write(priv->map, RTL930X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), 0);
		regmap_write(priv->map, priv->vlan->port_aft + (port << 2),
			     RTLDSA_VLAN_PORT_AFT_ALL);
	}
}

static void otto_vlan_930x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL930X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_OTAG_STS_MASK,
				keep_outer ? RTL930X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL930X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_ITAG_STS_MASK,
				keep_inner ? RTL930X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL930X_VLAN_PORT_TAG_STS_UNTAG));
}

static void otto_vlan_930x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_930x_port_forward_on_inner(priv, port, !enable);

	regmap_write(priv->map, RTL930X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
	regmap_write(priv->map, RTL930X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);
	regmap_write_bits(priv->map, RTL930X_VLAN_PORT_EGR_TPID_CTRL(port),
			  RTL930X_VLAN_PORT_EGR_TPID_OTPID_IDX |
			  RTL930X_VLAN_PORT_EGR_TPID_OTPID_KEEP,
			  enable ? 0 : RTL930X_VLAN_PORT_EGR_TPID_OTPID_KEEP);

	if (!enable) {
		otto_vlan_930x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL930X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_OTAG_STS_MASK,
				RTL930X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_ITAG_STS_MASK,
				RTL930X_VLAN_PORT_TAG_STS_INTERNAL) |
		     RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK |
		     RTL930X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK);
}

static void otto_vlan_930x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	otto_vlan_pb_vlan_set(priv, RTL930X_VLAN_PORT_PB_VLAN + (port << 2), pvid, pvid,
			      all_frames);
}

/* RTL931x VLAN operations */
static void otto_vlan_931x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL931X_VLAN_PORT_EGR_FLTR + (((port >> 5) << 2)),
			  BIT(port % 0x20), (u32)(state & 0x1) << (port % 0x20));
}

static void otto_vlan_931x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 v, w, x, y;
	u32 buf[4], buf2[2];

	otto_table_read(RTL9310_TBL_VLAN, vlan, &buf);
	v = buf[0];
	w = buf[1];
	x = buf[2];
	y = buf[3];

	pr_debug("VLAN_READ %d: %08x %08x %08x %08x\n", vlan, v, w, x, y);
	info->member_ports = ((u64)v) << 25 | (w >> 7);
	info->profile_id = (x >> 16) & 0xf;
	info->fid = w & 0x7f;				/* AKA MSTI depending on context */
	info->hash_uc_fid = !!(x & BIT(31));
	info->hash_mc_fid = !!(x & BIT(30));
	info->if_id = (x >> 20) & 0x3ff;
	info->multicast_grp_mask = x & 0xffff;
	if (y & BIT(31))
		info->l2_tunnel_list_id = (y >> 18) & 0x1fff;
	else
		info->l2_tunnel_list_id = -1;
	pr_debug("%s read member %016llx, profile-id %d, uc %d, mc %d, intf-id %d\n", __func__,
		 info->member_ports, info->profile_id, info->hash_uc_fid, info->hash_mc_fid,
		 info->if_id);

	otto_table_read(RTL9310_TBL_VLAN_UNTAG, vlan, &buf2);
	info->untagged_ports = ((u64)buf2[0]) << 25;
	info->untagged_ports |= buf2[1] >> 7;
}

static void otto_vlan_931x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 v, w, x, y;
	u32 buf[4];

	v = info->member_ports >> 25;
	w = (info->member_ports & GENMASK(24, 0)) << 7;
	w |= info->fid & 0x7f;
	x = info->hash_uc_fid ? BIT(31) : 0;
	x |= info->hash_mc_fid ? BIT(30) : 0;
	x |= ((u32)info->if_id & 0x3ff) << 20;
	x |= (info->profile_id & 0xf) << 16;
	x |= (info->multicast_grp_mask | RTLDSA_93XX_VLAN_GROUP_IGMP_MLD) & 0xffff;
	if (info->l2_tunnel_list_id >= 0) {
		y = info->l2_tunnel_list_id << 18;
		y |= BIT(31);
	} else {
		y = 0;
	}

	buf[0] = v;
	buf[1] = w;
	buf[2] = x;
	buf[3] = y;

	otto_table_write(RTL9310_TBL_VLAN, vlan, &buf);
}

static void otto_vlan_931x_set_untagged(u32 vlan, u64 portmask)
{
	u32 buf[2] = { portmask >> (32 - 7), portmask << 7 };

	otto_table_write(RTL9310_TBL_VLAN_UNTAG, vlan, &buf);
}

static void otto_vlan_931x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	/* Always set all tag modes to fwd based on either inner or outer tag */
	regmap_assign_bits(priv->map, RTL931X_VLAN_PORT_FWD + (port << 2),
			   0xf, !is_set);
}

static void otto_vlan_931x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	u32 p[7];

	pr_debug("In %s\n", __func__);

	if (profile > 15)
		return;

	regmap_read(priv->map, RTL931X_VLAN_PROFILE_SET(profile), &p[0]);

	p[1] = RTL931X_VLAN_L2_UNKN_MC_FLD_H(RTL931X_MC_PMASK_ALL_PORTS);
	p[2] = RTL931X_VLAN_L2_UNKN_MC_FLD_L(RTL931X_MC_PMASK_ALL_PORTS);
	p[3] = RTL931X_VLAN_IP4_UNKN_MC_FLD_H(RTL931X_MC_PMASK_ALL_PORTS);
	p[4] = RTL931X_VLAN_IP4_UNKN_MC_FLD_L(RTL931X_MC_PMASK_ALL_PORTS);
	p[5] = RTL931X_VLAN_IP6_UNKN_MC_FLD_H(RTL931X_MC_PMASK_ALL_PORTS);
	p[6] = RTL931X_VLAN_IP6_UNKN_MC_FLD_L(RTL931X_MC_PMASK_ALL_PORTS);

	for (int i = 0; i < 7; i++)
		regmap_write(priv->map, RTL931X_VLAN_PROFILE_SET(profile) + i * 4, p[i]);
	pr_debug("Leaving %s\n", __func__);
}

static void otto_vlan_931x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL931X_VLAN_PORT_TAG_CTRL(port),
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_OTAG_STS_MASK,
				keep_outer ? RTL931X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL931X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_ITAG_STS_MASK,
				keep_inner ? RTL931X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL931X_VLAN_PORT_TAG_STS_UNTAG));
}

static void otto_vlan_931x_qinq_setup(struct otto_dsa_priv *priv)
{
	for (int i = 0; i < 4; i++)
		regmap_write(priv->map, RTL931X_VLAN_TAG_TPID_CTRL(i),
			     (ETH_P_8021AD << 16) | ETH_P_8021Q);

	/* without egress VLAN conversion the outer tag status of a port has no effect */
	regmap_write_bits(priv->map, RTL931X_PKT_ENCAP_MISC_CTRL,
			  RTL931X_PKT_ENCAP_MISC_CTRL_EVC_TCAM_EN,
			  RTL931X_PKT_ENCAP_MISC_CTRL_EVC_TCAM_EN);

	for (int port = 0; port <= priv->r->cpu_port; port++) {
		regmap_write(priv->map, RTL931X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
		regmap_write(priv->map, RTL931X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), 0);
	}
}

static void otto_vlan_931x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_931x_port_forward_on_inner(priv, port, !enable);

	regmap_write(priv->map, RTL931X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
	regmap_write(priv->map, RTL931X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);

	if (!enable) {
		otto_vlan_931x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL931X_VLAN_PORT_TAG_CTRL(port),
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_OTAG_STS_MASK,
				RTL931X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_ITAG_STS_MASK,
				RTL931X_VLAN_PORT_TAG_STS_INTERNAL) |
		     RTL931X_VLAN_PORT_TAG_EGR_ITAG_KEEP_MASK |
		     RTL931X_VLAN_PORT_TAG_IGR_ITAG_KEEP_MASK);
}

static void otto_vlan_931x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	/* RTL931x places the two mode bits above each PVID. */
	u32 mode = all_frames ? PBVLAN_MODE_ALL_PKT : PBVLAN_MODE_UNTAG_AND_PRITAG;
	u32 val = FIELD_PREP(GENMASK(11, 0), pvid) | FIELD_PREP(GENMASK(13, 12), mode) |
		  FIELD_PREP(GENMASK(25, 14), pvid) | FIELD_PREP(GENMASK(27, 26), mode);

	regmap_write_bits(priv->map, RTL931X_VLAN_PORT_IGR_CTRL + (port << 2),
			  GENMASK(27, 0), val);
}

int otto_vlan_port_filtering(struct dsa_switch *ds, int port,
			     bool vlan_filtering,
			     struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;

	pr_debug("%s: port %d\n", __func__, port);
	mutex_lock(&priv->reg_mutex);

	if (vlan_filtering) {
		/* Enable ingress and egress filtering
		 * The VLAN_PORT_IGR_FILTER register uses 2 bits for each port to define
		 * the filter action:
		 * 0: Always Forward
		 * 1: Drop packet
		 * 2: Trap packet to CPU port
		 * The Egress filter used 1 bit per state (0: DISABLED, 1: ENABLED)
		 */
		if (port != priv->r->cpu_port) {
			otto_vlan_set_igr_filter(priv, port, IGR_DROP);
			priv->vlan->set_egr_filter(priv, port, EGR_ENABLE);
		} else {
			otto_vlan_set_igr_filter(priv, port, IGR_TRAP);
			priv->vlan->set_egr_filter(priv, port, EGR_DISABLE);
		}

	} else {
		/* Disable ingress and egress filtering */
		if (port != priv->r->cpu_port)
			otto_vlan_set_igr_filter(priv, port, IGR_FORWARD);

		priv->vlan->set_egr_filter(priv, port, EGR_DISABLE);
	}

	priv->ports[port].vlan_filtering = vlan_filtering;
	otto_vlan_port_commit_pvid(priv, port);
	otto_vlan_bridge_settle(priv, port);

	/* Do we need to do something to the CPU-Port, too? */
	mutex_unlock(&priv->reg_mutex);

	return 0;
}

/* Unicast lookups use MAC and VID across the whole switch. */
bool otto_vlan_has_other_bridge(struct dsa_switch *ds, u16 vid, u64 members,
				const struct net_device *bridge)
{
	struct net_device *other;
	struct dsa_port *dp;

	dsa_switch_for_each_user_port(dp, ds) {
		other = dsa_port_bridge_dev_get(dp);
		if (!other || other == bridge)
			continue;

		/* A VLAN-unaware bridge looks up its reserved VID only */
		if (!br_vlan_enabled(other))
			continue;

		/* Nor does one that keeps the VLAN in a VID of its own */
		if (otto_vlan_bridge_vid(ds->priv, dsa_port_bridge_num_get(dp), vid) != vid)
			continue;

		if (members & BIT_ULL(dp->index))
			return true;
	}

	return false;
}

int otto_vlan_bridge_proto(struct otto_dsa_priv *priv, const struct net_device *bridge,
			   struct netlink_ext_ack *extack)
{
	u16 proto = ETH_P_8021Q;

	if (bridge)
		br_vlan_get_proto(bridge, &proto);

	if (proto == ETH_P_8021Q || (proto == ETH_P_8021AD && priv->vlan->port_qinq_set))
		return proto;

	NL_SET_ERR_MSG_MOD(extack, "802.1ad bridges are not supported");
	return -EINVAL;
}

/*
 * Whether another port in the bridge of @dp is one of the @members of VLAN @vid for a VLAN device
 * only. The bridge sends no frame of its VLAN there, but the switch would. DSA refuses the VLAN
 * device if the bridge has the VLAN already, but not the other way round.
 */
static bool otto_vlan_is_upper_elsewhere(struct otto_dsa_priv *priv, struct dsa_port *dp, u16 vid,
					 u64 members)
{
	struct bridge_vlan_info info;
	struct dsa_port *other;

	dsa_switch_for_each_user_port(other, priv->ds) {
		struct net_device *brport = dsa_port_to_bridge_port(other);

		if ((members & BIT_ULL(other->index)) && dsa_port_bridge_same(dp, other) &&
		    brport != dsa_port_to_bridge_port(dp) && br_vlan_get_info(brport, vid, &info))
			return true;
	}

	return false;
}

int otto_vlan_port_add(struct dsa_switch *ds, int port,
		       const struct switchdev_obj_port_vlan *vlan,
		       struct netlink_ext_ack *extack)
{
	unsigned int num = dsa_port_bridge_num_get(dsa_to_port(ds, port));
	struct otto_dsa_priv *priv = ds->priv;
	struct net_device *bridge_dev;
	struct otto_vlan_info info;
	int proto, mst_slot;
	bool was_tagged;

	pr_debug("%s port %d, vid %d, flags %x\n",
		 __func__, port, vlan->vid, vlan->flags);

	/* Let no one mess with our special VLAN 0 */
	if (!vlan->vid)
		return 0;

	if (vlan->vid >= MAX_VLANS) {
		dev_err(priv->dev, "VLAN out of range: %d", vlan->vid);
		return -ENOTSUPP;
	}

	if (vlan->vid >= OTTO_VLAN_RSV_START) {
		NL_SET_ERR_MSG_MOD(extack, "VLAN is reserved for the bridges of the switch");
		return -EBUSY;
	}

	/* A host VLAN arrives on the CPU port, which has no bridge, and names the bridge itself. */
	bridge_dev = vlan->obj.orig_dev;
	if (!bridge_dev || !netif_is_bridge_master(bridge_dev))
		bridge_dev = dsa_port_bridge_dev_get(dsa_to_port(ds, port));

	proto = otto_vlan_bridge_proto(priv, bridge_dev, extack);
	if (proto < 0)
		return proto;

	mutex_lock(&priv->reg_mutex);
	priv->vlan->tables_read(vlan->vid, &info);

	if (dsa_is_user_port(ds, port)) {
		if (!(info.member_ports & ~BIT_ULL(priv->r->cpu_port)))
			priv->vlan_proto[vlan->vid] = 0;

		if (priv->vlan_proto[vlan->vid] && priv->vlan_proto[vlan->vid] != proto) {
			mutex_unlock(&priv->reg_mutex);
			NL_SET_ERR_MSG_MOD(extack, "VLAN is in use by a bridge with another VLAN protocol");
			return -EBUSY;
		}

		/* Only the bridge names a device */
		if (vlan->obj.orig_dev &&
		    otto_vlan_is_upper_elsewhere(priv, dsa_to_port(ds, port), vlan->vid,
						 info.member_ports)) {
			mutex_unlock(&priv->reg_mutex);
			NL_SET_ERR_MSG_MOD(extack, "Another port has a VLAN device with this VID");
			return -EBUSY;
		}

		mst_slot = otto_stp_slot_check(priv, dsa_to_port(ds, port), vlan->vid,
					       info.member_ports, info.fid);
		if (mst_slot < 0) {
			mutex_unlock(&priv->reg_mutex);
			return mst_slot;
		}
		info.fid = mst_slot;

		priv->vlan_proto[vlan->vid] = proto;
	}

	/*
	 * Realtek switches copy frames as-is to/from the CPU. For a proper
	 * VLAN handling the 12 bit RVID field (= VLAN id) for incoming traffic
	 * and the 1 bit RVID_SEL field (0 = use inner tag, 1 = use outer tag)
	 * for outgoing traffic of the CPU tag structure need to be handled. As
	 * of now no such logic is in place. So for the CPU port keep the fixed
	 * PVID=0 from initial setup in place and ignore all subsequent settings.
	 */
	if (port != priv->r->cpu_port) {
		if (vlan->flags & BRIDGE_VLAN_INFO_PVID)
			otto_vlan_port_pvid_set(priv, port, vlan->vid);
		else if (priv->ports[port].pvid == vlan->vid)
			otto_vlan_port_pvid_set(priv, port, 0);
	}

	/* new VLAN? */
	if (!info.member_ports) {
		info.fid = 0;
		info.hash_mc_fid = false;
		info.hash_uc_fid = false;
		info.profile_id = 0;
	}

	/* sanitize untagged_ports - must be a subset */
	info.untagged_ports &= info.member_ports;
	was_tagged = info.member_ports & ~info.untagged_ports & BIT_ULL(port);

	info.member_ports |= BIT_ULL(port);
	if (vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED)
		info.untagged_ports |= BIT_ULL(port);
	else
		info.untagged_ports &= ~BIT_ULL(port);
	otto_vlan_tags_note(priv, port, vlan->vid, was_tagged, &info);

	priv->vlan->set_untagged(vlan->vid, info.untagged_ports);
	pr_debug("Untagged ports, VLAN %d: %llx\n", vlan->vid, info.untagged_ports);

	priv->vlan->set_tagged(vlan->vid, &info);
	pr_debug("Member ports, VLAN %d: %llx\n", vlan->vid, info.member_ports);

	if (dsa_is_user_port(ds, port)) {
		otto_vlan_ports_changed(priv, port, vlan->vid, num);
		otto_fdb_vlan_users_changed(priv, vlan->vid);
		if (bridge_dev && otto_vlan_bridge_vid(priv, num, vlan->vid) == vlan->vid &&
		    otto_vlan_has_other_bridge(ds, vlan->vid, info.member_ports, bridge_dev))
			otto_fdb_vlan_macs_drop(priv, vlan->vid);
	}

	mutex_unlock(&priv->reg_mutex);
	otto_fdb_vlan_macs_changed(priv);

	return 0;
}

int otto_vlan_port_del(struct dsa_switch *ds, int port,
		       const struct switchdev_obj_port_vlan *vlan)
{
	struct otto_vlan_info info;
	struct otto_dsa_priv *priv = ds->priv;
	bool was_tagged;
	u16 pvid;

	pr_debug("%s: port %d, vid %d, flags %x\n",
		 __func__, port, vlan->vid, vlan->flags);

	/* Let no one mess with our special VLAN 0 */
	if (!vlan->vid)
		return 0;

	if (vlan->vid >= MAX_VLANS) {
		dev_err(priv->dev, "VLAN out of range: %d", vlan->vid);
		return -ENOTSUPP;
	}

	/* otto_vlan_port_add() refuses these; a port is in one as a bridge port */
	if (vlan->vid >= OTTO_VLAN_RSV_START)
		return 0;

	mutex_lock(&priv->reg_mutex);
	pvid = priv->ports[port].pvid;

	/* Reset to default if removing the current PVID */
	if (vlan->vid == pvid)
		otto_vlan_port_pvid_set(priv, port, 0);

	/* Get port memberships of this vlan */
	priv->vlan->tables_read(vlan->vid, &info);

	/* remove port from both tables */
	was_tagged = info.member_ports & ~info.untagged_ports & BIT_ULL(port);
	info.untagged_ports &= (~BIT_ULL(port));
	info.member_ports &= (~BIT_ULL(port));
	otto_vlan_tags_note(priv, port, vlan->vid, was_tagged, &info);

	if (!(info.member_ports & ~BIT_ULL(priv->r->cpu_port))) {
		priv->vlan_proto[vlan->vid] = 0;
		/* Another bridge may reuse this VID before the next scan. */
		otto_fdb_vlan_macs_drop(priv, vlan->vid);
	}

	/* VLANs without members are set back (implicitly) to CIST by DSA */
	if (!info.member_ports) {
		u16 mst = info.fid;

		info.fid = 0;

		otto_stp_slot_put(priv, mst);
	}

	priv->vlan->set_untagged(vlan->vid, info.untagged_ports);
	pr_debug("Untagged ports, VLAN %d: %llx\n", vlan->vid, info.untagged_ports);

	priv->vlan->set_tagged(vlan->vid, &info);
	pr_debug("Member ports, VLAN %d: %llx\n", vlan->vid, info.member_ports);

	if (dsa_is_user_port(ds, port)) {
		unsigned int num = dsa_port_bridge_num_get(dsa_to_port(ds, port));

		/* The bridge forgets what it has learnt there as well */
		otto_dsa_fast_age_locked(priv, port, otto_vlan_bridge_vid(priv, num, vlan->vid));
		otto_vlan_ports_changed(priv, port, vlan->vid, num);
		otto_fdb_vlan_users_changed(priv, vlan->vid);
	}

	mutex_unlock(&priv->reg_mutex);
	otto_fdb_vlan_macs_changed(priv);

	return 0;
}

int otto_vlan_port_fast_age(struct dsa_switch *ds, int port, u16 vid)
{
	return otto_dsa_fast_age(ds->priv, port, vid);
}

int otto_vlan_msti_set(struct dsa_switch *ds, struct dsa_bridge bridge,
		       const struct switchdev_vlan_msti *msti)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_vlan_info info;
	u16 mst_slot_old;
	int mst_slot;

	scoped_guard(mutex, &priv->reg_mutex) {
		priv->vlan->tables_read(msti->vid, &info);
		mst_slot_old = info.fid;

		/* find HW slot for MSTI */
		mst_slot = otto_stp_slot_replace(priv, bridge.num, msti->msti, mst_slot_old);
		if (mst_slot < 0)
			return mst_slot;

		info.fid = mst_slot;
		priv->vlan->set_tagged(msti->vid, &info);
	}

	return 0;
}

const struct otto_vlan_cfg otto_vlan_838x_cfg = {
	.outer_vid = true,
	.no_learn_profile = 1,
	.port_aft = RTL838X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL838X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL838X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.port_tag_keep = RTL838X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_838x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_838x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_838x_port_pvid_set,
	.port_qinq_set = otto_vlan_838x_port_qinq_set,
	.profile_setup = otto_vlan_838x_profile_setup,
	.set_egr_filter = otto_vlan_838x_set_egr_filter,
	.set_tagged = otto_vlan_838x_set_tagged,
	.set_untagged = otto_vlan_838x_set_untagged,
	.tables_read = otto_vlan_838x_tables_read,
};

const struct otto_vlan_cfg otto_vlan_839x_cfg = {
	.no_learn_profile = 1,
	.port_aft = RTL839X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL839X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL839X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.port_tag_keep = RTL839X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_839x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_839x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_839x_port_pvid_set,
	.port_qinq_set = otto_vlan_839x_port_qinq_set,
	.profile_setup = otto_vlan_839x_profile_setup,
	.set_egr_filter = otto_vlan_839x_set_egr_filter,
	.set_tagged = otto_vlan_839x_set_tagged,
	.set_untagged = otto_vlan_839x_set_untagged,
	.tables_read = otto_vlan_839x_tables_read,
};

const struct otto_vlan_cfg otto_vlan_930x_cfg = {
	.port_aft = RTL930X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL930X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL930X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.port_tag_keep = RTL930X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_930x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_930x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_930x_port_pvid_set,
	.port_qinq_set = otto_vlan_930x_port_qinq_set,
	.profile_setup = otto_vlan_930x_profile_setup,
	.qinq_setup = otto_vlan_930x_qinq_setup,
	.set_egr_filter = otto_vlan_930x_set_egr_filter,
	.set_tagged = otto_vlan_930x_set_tagged,
	.set_untagged = otto_vlan_930x_set_untagged,
	.tables_read = otto_vlan_930x_tables_read,
};

const struct otto_vlan_cfg otto_vlan_931x_cfg = {
	.port_aft = RTL931X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL931X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL931X_VLAN_PORT_TAG_CTRL_BASE,
	.port_tag_keep = RTL931X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_931x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_931x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_931x_port_pvid_set,
	.port_qinq_set = otto_vlan_931x_port_qinq_set,
	.profile_setup = otto_vlan_931x_profile_setup,
	.qinq_setup = otto_vlan_931x_qinq_setup,
	.set_egr_filter = otto_vlan_931x_set_egr_filter,
	.set_tagged = otto_vlan_931x_set_tagged,
	.set_untagged = otto_vlan_931x_set_untagged,
	.tables_read = otto_vlan_931x_tables_read,
};
