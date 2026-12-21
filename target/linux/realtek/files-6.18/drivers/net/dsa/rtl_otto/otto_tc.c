// SPDX-License-Identifier: GPL-2.0-only

#include <net/dsa.h>
#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/regmap.h>
#include <linux/tc_act/tc_csum.h>
#include <net/flow_offload.h>
#include <net/netfilter/nf_tables_offload.h>
#include <net/psample.h>
#include <linux/rhashtable.h>
#include <linux/seq_file.h>
#include <linux/sort.h>
#include <linux/vmalloc.h>
#include <asm/mach-rtl-otto/mach-rtl-otto.h>

#include "otto_mac.h"
#include "otto_mirror.h"
#include "otto_pie.h"
#include "otto_qos.h"
#include "otto_dsa.h"
#include "otto_stats.h"
#include "otto_tc.h"

/* Ports that share a tc block or an nft chain get the same rule with one cookie */
struct rtl83xx_flow_key {
	unsigned long cookie;
	unsigned long port;
};

struct rtl83xx_flow {
	struct rtl83xx_flow_key key;
	struct rhash_head node;
	struct rcu_head rcu_head;
	struct list_head redirect;	/* in tc_redirects, empty if it is none */
	struct list_head vlan;		/* in tc_vlans, empty without "vlan modify" */
	bool stale;			/* the last write failed, the switch may have the old rule */
	struct list_head list;
	struct list_head move;
	struct otto_dsa_priv *priv;
	struct pie_rule rule;
	u32 flags;
	bool may_match_bcast;
	u32 chain_index;
	u32 priority;
	const void *mask;	/* flower's mask, shared by its filters of one pref, NULL for nft */
	u64 mask_seq;		/* flower tries the lowest first */
	int move_to;
	bool unmatched;		/* indev names another port: can never match here */
};

#define OTTO_TC_POLICER_RATE_UNIT		2000	/* bytes per second */

#define RTL838X_IGR_BWCTRL_LB_CTRL(port)	(0xABE0 + ((port) * 4))
#define RTL838X_IGR_BWCTRL_LB_CTRL_P_LB_EN	  BIT(0)
#define RTL838X_IGR_BWCTRL_PORT_RATE_CTRL(port)	(0xAC58 + ((port) * 4))
#define RTL838X_IGR_BWCTRL_PORT_RATE_CTRL_MAX	  GENMASK(15, 0)
#define RTL838X_SCHED_Q_EGR_RATE_CTRL(p, q)	(0xC00C + ((p) << 7) + ((q) << 2))
#define RTL838X_METER_BYTE_LB_THR_CTRL		0x4B00
#define RTL838X_METER_PKT_LB_THR_CTRL		0x4B04
#define RTL838X_METER_CTRL_LO(meter)		(0x4B10 + (meter) * 8)
#define RTL838X_METER_CTRL_HI(meter)		(0x4D04 + ((meter) - 32) * 8)
#define RTL838X_METER_CTRL_RATE			GENMASK(17, 0)
#define RTL838X_METER_CTRL_THRGRP		BIT(18)
#define RTL838X_METER_CTRL_PKT_MODE		BIT(19)
#define RTL838X_METER_CTRL_ENABLE		BIT(21)
#define RTL838X_METER_CTRL_DROP			BIT(22)
#define RTL838X_METER_BYTE_RATE_MAX		GENMASK(15, 0)
#define RTL838X_METER_BYTE_BURST_UNIT		128
#define RTL838X_METER_BURST_MAX			GENMASK(15, 0)

#define RTL930X_SFLOW_CTRL			(0xBEA0)
#define RTL930X_BANDWIDTH_CTRL_EGRESS(port)	(0x7660 + (port * 16))
#define RTL930X_BANDWIDTH_CTRL_INGRESS(port)	(0x8068 + (port * 4))
#define RTL930X_BANDWIDTH_CTRL_QUEUE_SET0(port, queue) \
						(0x3C60 + ((port) * 384) + ((queue) * 8))
#define RTL930X_BANDWIDTH_CTRL_QUEUE_SET1(port, queue) \
						(0xE300 + (((port) - 24) * 96) + ((queue) * 8))
#define RTL930X_EGBW_LB_CTRL			0x78EC
#define RTL930X_EGBW_LB_CTRL_TOKEN		GENMASK(31, 16)
#define RTL930X_BANDWIDTH_CTRL_INGRESS_BURST_HIGH_ON(port) \
						(0x80DC + (port * 8))
#define RTL930X_BANDWIDTH_CTRL_INGRESS_BURST_HIGH_OFF(port) \
						(0x80E0 + (port * 8))
#define RTL930X_BANDWIDTH_CTRL_INGRESS_BURST_MAX \
						GENMASK(30, 0)

#define RTL931X_SFLOW_CTRL			(0x8400)
#define RTL931X_BANDWIDTH_CTRL_EGRESS(port)	(0x2164 + (port * 8))
#define RTL931X_EGBW_LB_CTRL			0x2160
#define RTL931X_EGBW_LB_CTRL_TOKEN		GENMASK(15, 0)
#define RTL931X_EGR_Q_BW_WORDS			29
#define RTL931X_EGR_Q_BW_ENABLE(queue)		(28 + (queue))
#define RTL931X_EGR_Q_BW_RATE(queue)		(40 + (queue) * 20)
#define RTL931X_EGR_Q_BW_RATE_BITS		20
#define RTL931X_EGR_Q_BW_BURST(queue)		(280 + (queue) * 16)
#define RTL931X_EGR_Q_BW_BURST_BITS		16
#define RTL931X_BANDWIDTH_CTRL_INGRESS(port)	(0xe008 + (port * 8))

#define RTL93XX_BANDWIDTH_CTRL_RATE_MAX		GENMASK(19, 0)
#define RTL93XX_BANDWIDTH_CTRL_ENABLE		BIT(20)
#define RTL931X_BANDWIDTH_CTRL_MAX_BURST	GENMASK(15, 0)

#define RTL930X_INGRESS_FC_CTRL(port)		(0x81CC + ((port / 29) * 4))
#define RTL930X_INGRESS_FC_CTRL_EN(port)	BIT(port % 29)

#define RTL839X_SFLOW_CTRL			(0x2400)

#define RTL93XX_SFLOW_CTRL_SMPL_SEL		BIT(0)
#define RTL93XX_SFLOW_CTRL_CPU_SEL		BIT(1)
#define RTL93XX_SFLOW_PORT_CTRL(ctrl, port)	((ctrl) + 4 + ((port) * 4))
#define RTL93XX_SFLOW_PORT_RATE_INGRESS		GENMASK(15, 0)

static int otto_tc_range_add(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow, u32 type,
			     __be16 lower, __be16 upper, struct netlink_ext_ack *extack)
{
	int range;

	if (!priv->pie->range_ctrl) {
		NL_SET_ERR_MSG_MOD(extack, "port ranges cannot be matched");
		return -EOPNOTSUPP;
	}

	if (flow->unmatched)
		return 0;

	range = otto_pie_range_get(priv, type, be16_to_cpu(lower), be16_to_cpu(upper));
	if (range == -ENOSPC)
		NL_SET_ERR_MSG_MOD(extack, "all range checks are in use");
	if (range < 0)
		return range;

	flow->rule.field_range_check |= BIT(range);
	flow->rule.field_range_check_m |= BIT(range);
	flow->rule.mask.not_first_frag = true;

	return 0;
}

/* Parse the flow rule for the matching conditions */
/* Whether a rule comes from nft and not from tc flower. nft keeps the key and the
 * mask of a rule in one struct, where flower shares its masks between filters.
 */
static bool otto_tc_rule_is_nft(const struct flow_rule *rule)
{
	const struct nft_flow_match *match = container_of(rule->match.dissector,
							  struct nft_flow_match, dissector);

	return rule->match.key == &match->key && rule->match.mask == &match->mask;
}

static int otto_tc_parse_flow_rule(struct otto_dsa_priv *priv,
				   struct flow_rule *rule, struct rtl83xx_flow *flow,
				   int ingress_port, struct netlink_ext_ack *extack)
{
	struct flow_dissector *dissector = rule->match.dissector;
	struct flow_match_control control;
	bool l4_not_zero = false;
	u64 supported_keys;
	u8 ip_proto = 0;

	dev_dbg(priv->dev, "parsing flower match keys\n");
	/* KEY_CONTROL and KEY_BASIC are needed for forming a meaningful key */
	if ((dissector->used_keys & BIT(FLOW_DISSECTOR_KEY_CONTROL)) == 0 ||
	    (dissector->used_keys & BIT(FLOW_DISSECTOR_KEY_BASIC)) == 0) {
		dev_err(priv->dev, "cannot form a TC key: used_keys = 0x%llx\n", dissector->used_keys);
		return -EOPNOTSUPP;
	}

	supported_keys = BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_META) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_TCP) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_PORTS_RANGE) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_VLAN) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_IPV6_ADDRS) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_IP) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_PORTS) |
			 BIT_ULL(FLOW_DISSECTOR_KEY_ICMP);
	if (dissector->used_keys & ~supported_keys) {
		dev_err(priv->dev, "unsupported TC keys: used_keys = 0x%llx\n",
			dissector->used_keys & ~supported_keys);
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META)) {
		struct flow_match_meta match;

		dev_dbg(priv->dev, "match META\n");
		flow_rule_match_meta(rule, &match);
		if (match.mask->l2_miss || match.mask->ingress_iftype)
			return -EOPNOTSUPP;
		if (match.mask->ingress_ifindex) {
			struct net_device *indev;
			int in_port = -EINVAL;

			if (match.mask->ingress_ifindex != ~0)
				return -EOPNOTSUPP;

			rcu_read_lock();
			indev = dev_get_by_index_rcu(dev_net(priv->ports[ingress_port].dp->user),
						     match.key->ingress_ifindex);
			if (indev)
				in_port = otto_dsa_port_from_netdev(indev, priv);
			rcu_read_unlock();

			if (!indev)
				return -EINVAL;
			if (in_port < 0)
				return -EOPNOTSUPP;
			if (in_port != ingress_port)
				flow->unmatched = true;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		struct flow_match_basic match;

		dev_dbg(priv->dev, "match BASIC\n");
		flow_rule_match_basic(rule, &match);
		if (match.mask->n_proto) {
			if (match.mask->n_proto != htons(0xffff))
				return -EOPNOTSUPP;

			if (match.key->n_proto == htons(ETH_P_ARP)) {
				flow->rule.key.frame_type = 0;
			} else if (match.key->n_proto == htons(ETH_P_IP)) {
				flow->rule.key.frame_type = 2;
			} else if (match.key->n_proto == htons(ETH_P_IPV6)) {
				flow->rule.key.frame_type = 3;
			} else {
				flow->rule.key.frame_type = 1;
				flow->rule.ethertype = ntohs(match.key->n_proto);
				flow->rule.ethertype_m = ntohs(match.mask->n_proto);
			}
			flow->rule.mask.frame_type = 3;
		}
		if (match.mask->ip_proto) {
			if (flow->rule.key.frame_type < 2 || match.mask->ip_proto != 0xff)
				return -EOPNOTSUPP;

			switch (match.key->ip_proto) {
			case IPPROTO_UDP:
				flow->rule.key.frame_type_l4 = 0;
				break;
			case IPPROTO_TCP:
				flow->rule.key.frame_type_l4 = 1;
				break;
			case IPPROTO_ICMP:
			case IPPROTO_ICMPV6:
				flow->rule.key.frame_type_l4 = 2;
				break;
			case IPPROTO_IGMP:
				flow->rule.key.frame_type_l4 = 3;
				break;
			default:
				return -EOPNOTSUPP;
			}
			flow->rule.mask.frame_type_l4 = 7;
			ip_proto = match.key->ip_proto;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		struct flow_match_eth_addrs match;

		dev_dbg(priv->dev, "match ETH_ADDR\n");
		flow_rule_match_eth_addrs(rule, &match);
		ether_addr_copy(flow->rule.dmac, match.key->dst);
		ether_addr_copy(flow->rule.dmac_m, match.mask->dst);
		ether_addr_copy(flow->rule.smac, match.key->src);
		ether_addr_copy(flow->rule.smac_m, match.mask->src);
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan match;

		dev_dbg(priv->dev, "match VLAN\n");
		flow_rule_match_vlan(rule, &match);
		/* cls_flower has the type behind the tag in KEY_BASIC as well,
		 * which the frame type was taken from
		 */
		if (match.mask->vlan_eth_type) {
			struct flow_match_basic basic;

			flow_rule_match_basic(rule, &basic);
			if (basic.mask->n_proto != match.mask->vlan_eth_type ||
			    basic.key->n_proto != match.key->vlan_eth_type)
				return -EOPNOTSUPP;
		}
		/* cls_flower sets a full vlan_tpid mask for every VLAN-ethertype
		 * rule; only reject a TPID the PIE cannot match on.
		 */
		if (match.mask->vlan_tpid &&
		    (match.mask->vlan_tpid != htons(0xffff) ||
		     match.key->vlan_tpid != htons(ETH_P_8021Q)))
			return -EOPNOTSUPP;
		if (match.mask->vlan_id && match.mask->vlan_id != VLAN_VID_MASK)
			return -EOPNOTSUPP;

		/* An inner tag, and no S-tag before it */
		flow->rule.key.itag_exist = true;
		flow->rule.mask.itag_exist = true;
		flow->rule.mask.otag_exist = true;

		flow->rule.itag = ((u16)match.key->vlan_priority << 13) |
				  ((u16)match.key->vlan_dei << 12);
		flow->rule.itag_m = ((u16)match.mask->vlan_priority << 13) |
				    ((u16)match.mask->vlan_dei << 12);

		/* The VID field holds the PVID for a priority tag (VID 0) */
		if (match.mask->vlan_id) {
			flow->rule.key.itag_fmt = !match.key->vlan_id;
			flow->rule.mask.itag_fmt = true;
		}
		if (match.key->vlan_id) {
			flow->rule.itag |= match.key->vlan_id;
			flow->rule.itag_m |= match.mask->vlan_id;
		}
	} else if (flow->rule.mask.frame_type && !otto_tc_rule_is_nft(rule)) {
		/* For tc the protocol of a tagged frame is that of its tag, but
		 * the PIE takes the frame type from behind it: match no tagged
		 * one. nft looks behind the tag as well.
		 */
		flow->rule.mask.itag_exist = true;
		flow->rule.mask.otag_exist = true;
	}

	flow_rule_match_control(rule, &control);
	/* Of the fragments the PIE only knows those after the first */
	if (control.mask->flags == (FLOW_DIS_IS_FRAGMENT | FLOW_DIS_FIRST_FRAG) &&
	    control.key->flags == FLOW_DIS_IS_FRAGMENT) {
		flow->rule.key.not_first_frag = true;
		flow->rule.mask.not_first_frag = true;
	} else if (control.mask->flags) {
		NL_SET_ERR_MSG_MOD(extack, "of ip_flags only frag/nofirstfrag can be matched");
		return -EOPNOTSUPP;
	}

	/* cls_flower keeps IPv4 and IPv6 addresses in one union, so an IPv4
	 * rule shows the IPv6 key in use too: the address type tells which
	 * one the rule holds, the key whether it matches on it at all.
	 */
	if (control.key->addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS &&
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		struct flow_match_ipv4_addrs match;

		dev_dbg(priv->dev, "match IPV4\n");
		flow_rule_match_ipv4_addrs(rule, &match);
		flow->rule.is_ipv6 = false;
		flow->rule.dip = match.key->dst;
		flow->rule.dip_m = match.mask->dst;
		flow->rule.sip = match.key->src;
		flow->rule.sip_m = match.mask->src;
	} else if (control.key->addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS &&
		   flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV6_ADDRS)) {
		struct flow_match_ipv6_addrs match;

		dev_dbg(priv->dev, "match IPV6\n");
		flow->rule.is_ipv6 = true;
		flow_rule_match_ipv6_addrs(rule, &match);
		flow->rule.dip6 = match.key->dst;
		flow->rule.dip6_m = match.mask->dst;
		flow->rule.sip6 = match.key->src;
		flow->rule.sip6_m = match.mask->src;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		struct flow_match_ip match;

		dev_dbg(priv->dev, "match IP\n");
		flow_rule_match_ip(rule, &match);
		if (match.mask->ttl)
			return -EOPNOTSUPP;
		if (match.mask->tos) {
			if (flow->rule.key.frame_type < 2)
				return -EOPNOTSUPP;
			flow->rule.tos_proto |= (u16)match.key->tos << 8;
			flow->rule.tos_proto_m |= (u16)match.mask->tos << 8;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS_RANGE)) {
		struct flow_match_ports_range match;
		int err = 0;

		dev_dbg(priv->dev, "match PORTS_RANGE\n");
		flow_rule_match_ports_range(rule, &match);
		if (match.mask->tp_min.src)
			err = otto_tc_range_add(priv, flow, PIE_RANGE_L4_SPORT,
						match.key->tp_min.src, match.key->tp_max.src,
						extack);
		if (!err && match.mask->tp_min.dst)
			err = otto_tc_range_add(priv, flow, PIE_RANGE_L4_DPORT,
						match.key->tp_min.dst, match.key->tp_max.dst,
						extack);
		if (err)
			return err;
		l4_not_zero |= match.key->tp_min.src || match.key->tp_min.dst;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_TCP)) {
		struct flow_match_tcp match;

		dev_dbg(priv->dev, "match TCP\n");
		flow_rule_match_tcp(rule, &match);
		if (match.mask->flags & ~htons(0xff)) {
			NL_SET_ERR_MSG_MOD(extack, "only the lower eight TCP flags can be matched");
			return -EOPNOTSUPP;
		}
		flow->rule.tcp_info = be16_to_cpu(match.key->flags);
		flow->rule.tcp_info_m = be16_to_cpu(match.mask->flags);
		flow->rule.mask.not_first_frag = true;
		l4_not_zero |= !!match.key->flags;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		struct flow_match_ports match;

		dev_dbg(priv->dev, "match PORTS\n");
		flow_rule_match_ports(rule, &match);
		flow->rule.dport = match.key->dst;
		flow->rule.dport_m = match.mask->dst;
		flow->rule.sport = match.key->src;
		flow->rule.sport_m = match.mask->src;
		/* tc finds no ports in a fragment. The PIE only knows those after the first. */
		flow->rule.mask.not_first_frag = true;
		l4_not_zero |= match.key->src || match.key->dst;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ICMP)) {
		struct flow_match_icmp match;

		dev_dbg(priv->dev, "match ICMP\n");
		flow_rule_match_icmp(rule, &match);
		if (match.mask->id)
			return -EOPNOTSUPP;
		flow->rule.icmp_igmp = match.key->type << 8 | match.key->code;
		flow->rule.icmp_igmp_m = match.mask->type << 8 | match.mask->code;
		/* No type in a fragment either */
		flow->rule.mask.not_first_frag = true;
		l4_not_zero |= flow->rule.icmp_igmp;
	}

	/* What tc does not find is 0 for it, so a rule that takes 0 matches all fragments */
	if (flow->rule.mask.not_first_frag && !flow->rule.key.not_first_frag && !l4_not_zero &&
	    !otto_tc_rule_is_nft(rule)) {
		NL_SET_ERR_MSG_MOD(extack, "for tc a match on 0 includes all IP fragments");
		return -EOPNOTSUPP;
	}

	if (flow->rule.key.not_first_frag &&
	    (flow->rule.sport_m || flow->rule.dport_m || flow->rule.field_range_check_m ||
	     flow->rule.tcp_info_m || flow->rule.icmp_igmp_m)) {
		NL_SET_ERR_MSG_MOD(extack, "later fragments have no ports, TCP flags or ICMP type");
		return -EOPNOTSUPP;
	}

	/* Linux takes the protocol from the IP header, which all fragments have. Without a
	 * match on what only the first one has, do the same.
	 */
	if (priv->pie->l4_type_from_l4 && flow->rule.mask.frame_type_l4 &&
	    !flow->rule.sport_m && !flow->rule.dport_m && !flow->rule.icmp_igmp_m &&
	    !flow->rule.tcp_info_m) {
		flow->rule.mask.frame_type_l4 = 0;
		flow->rule.tos_proto |= ip_proto;
		flow->rule.tos_proto_m |= 0xff;
	}

	return 0;
}

static void otto_tc_flow_bypass_all(struct rtl83xx_flow *flow)
{
	flow->rule.bypass_sel = true;
	flow->rule.bypass_all = true;
	flow->rule.bypass_igr_stp = true;
	flow->rule.bypass_ibc_sc = true;
}

/* The DSCP in the first word of an IP header */
#define OTTO_TC_IP4_DSCP	GENMASK(23, 18)
#define OTTO_TC_IP6_DSCP	GENMASK(27, 22)

/* The DSCP that a pedit action writes. All else is refused: other fields, the ECN bits
 * next to it, and rules that match more than the IP version whose header it edits.
 */
static int otto_tc_dscp_parse(const struct flow_action_entry *act, const struct rtl83xx_flow *flow,
			      struct netlink_ext_ack *extack)
{
	u32 field = ~ntohl((__force __be32)act->mangle.mask);
	u32 val = ntohl((__force __be32)act->mangle.val);

	if (act->mangle.offset || (val & ~field) || flow->rule.mask.frame_type != 3)
		goto unsupported;

	if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP4 && field == OTTO_TC_IP4_DSCP &&
	    flow->rule.key.frame_type == 2)
		return FIELD_GET(OTTO_TC_IP4_DSCP, val);

	if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP6 && field == OTTO_TC_IP6_DSCP &&
	    flow->rule.key.frame_type == 3)
		return FIELD_GET(OTTO_TC_IP6_DSCP, val);

unsupported:
	NL_SET_ERR_MSG_MOD(extack,
			   "pedit: only the DSCP (retain 0xfc), in a rule for that IP version");

	return -EOPNOTSUPP;
}

/* A mirror group can put a VLAN tag in front of its copies. In tc that is vlan push before
 * the redirect or the mirror. Behind a mirror the frame goes on, and needs a vlan pop to be
 * as it was.
 */
static bool otto_tc_tags_copy(const struct flow_action *action)
{
	const struct flow_action_entry *act = action->entries;

	if (action->num_entries < 2 || act[0].id != FLOW_ACTION_VLAN_PUSH)
		return false;
	if (act[1].id == FLOW_ACTION_REDIRECT)
		return action->num_entries == 2;

	return act[1].id == FLOW_ACTION_MIRRED && action->num_entries > 2 &&
	       act[2].id == FLOW_ACTION_VLAN_POP;
}

/* Linux runs the actions of a rule one after another, the PIE all at once. Take only
 * lists where that makes no difference: a copy holds the frame as it came in, and
 * nothing runs after an action that ends the list.
 */
static int otto_tc_validate_flow_actions(struct otto_dsa_priv *priv, struct flow_rule *rule,
					 struct netlink_ext_ack *extack)
{
	bool end = false, police = false, pedit = false, csum = false, push = false;
	const struct flow_action_entry *act;
	int i;

	if (!flow_action_has_entries(&rule->action))
		return -EOPNOTSUPP;

	flow_action_for_each(i, act, &rule->action) {
		if (end) {
			NL_SET_ERR_MSG_MOD(extack, "actions behind the one that ends the list");
			return -EOPNOTSUPP;
		}

		switch (act->id) {
		case FLOW_ACTION_ACCEPT:
			end = true;
			break;
		case FLOW_ACTION_VLAN_PUSH:
		case FLOW_ACTION_VLAN_POP:
			if (!priv->mirror->tag_reg) {
				NL_SET_ERR_MSG_MOD(extack, "vlan push not supported on this switch");
				return -EOPNOTSUPP;
			}
			if (!otto_tc_tags_copy(&rule->action) || i != 2 * push) {
				NL_SET_ERR_MSG_MOD(extack,
						   "vlan: only push, redirect or push, mirror, pop");
				return -EOPNOTSUPP;
			}
			push = true;
			break;
		case FLOW_ACTION_DROP:
		case FLOW_ACTION_TRAP:
		case FLOW_ACTION_REDIRECT:
			if (i != push) {
				NL_SET_ERR_MSG_MOD(extack,
						   "drop, trap and redirect must be the only action");
				return -EOPNOTSUPP;
			}
			end = true;
			break;
		case FLOW_ACTION_MIRRED:
			if (i != push) {
				NL_SET_ERR_MSG_MOD(extack, "mirror must be the first action");
				return -EOPNOTSUPP;
			}
			break;
		case FLOW_ACTION_POLICE:
			if (!priv->tc->meter_set) {
				NL_SET_ERR_MSG_MOD(extack, "police not supported on this switch");
				return -EOPNOTSUPP;
			}
			if (police) {
				NL_SET_ERR_MSG_MOD(extack, "only one police action in a rule");
				return -EOPNOTSUPP;
			}
			if (act->police.exceed.act_id != FLOW_ACTION_DROP ||
			    (act->police.notexceed.act_id != FLOW_ACTION_ACCEPT &&
			     act->police.notexceed.act_id != FLOW_ACTION_PIPE)) {
				NL_SET_ERR_MSG_MOD(extack,
						   "police: only exceed drop, conform ok or pipe");
				return -EOPNOTSUPP;
			}
			if (act->police.peakrate_bytes_ps || act->police.avrate ||
			    act->police.overhead) {
				NL_SET_ERR_MSG_MOD(extack, "police: no peakrate, avrate, overhead");
				return -EOPNOTSUPP;
			}
			police = true;
			end = act->police.notexceed.act_id == FLOW_ACTION_ACCEPT;
			break;
		case FLOW_ACTION_PRIORITY:
			if (!priv->tc->act_priority) {
				NL_SET_ERR_MSG_MOD(extack,
						   "skbedit priority not supported on this switch");
				return -EOPNOTSUPP;
			}
			if (act->priority >= MAX_PRIOS) {
				NL_SET_ERR_MSG_MOD(extack, "only priorities 0 to 7");
				return -EOPNOTSUPP;
			}
			break;
		case FLOW_ACTION_VLAN_MANGLE:
			if (!priv->tc->act_vlan) {
				NL_SET_ERR_MSG_MOD(extack,
						   "vlan modify not supported on this switch");
				return -EOPNOTSUPP;
			}
			if (act->vlan.proto != htons(ETH_P_8021Q) || act->vlan.prio) {
				NL_SET_ERR_MSG_MOD(extack, "vlan modify: only the id of 802.1Q");
				return -EOPNOTSUPP;
			}
			break;
		case FLOW_ACTION_MANGLE:
			if (!priv->tc->act_dscp) {
				NL_SET_ERR_MSG_MOD(extack, "pedit not supported on this switch");
				return -EOPNOTSUPP;
			}
			pedit = true;
			csum = act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP4;
			break;
		case FLOW_ACTION_CSUM:
			if (!pedit || act->csum_flags != TCA_CSUM_UPDATE_FLAG_IPV4HDR) {
				NL_SET_ERR_MSG_MOD(extack, "csum: only ip4h, after pedit");
				return -EOPNOTSUPP;
			}
			csum = false;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	/* The switch corrects the checksum anyway, Linux only if told to */
	if (csum) {
		NL_SET_ERR_MSG_MOD(extack, "pedit of an IPv4 header needs csum ip4h behind it");
		return -EOPNOTSUPP;
	}

	return 0;
}

static int otto_tc_meter_get(struct otto_dsa_priv *priv, const struct flow_action_entry *act,
			     struct rtl83xx_flow *flow, struct netlink_ext_ack *extack)
{
	int meter, slot, free = -1, err;
	u32 burst[OTTO_METER_BURSTS] = {};
	struct otto_meter_cfg cfg;

	err = priv->tc->meter_parse(act, &cfg, extack);
	if (err)
		return err;

	if (flow->unmatched)
		return 0;

	/* filters that share a police action share its meter */
	for (meter = 0; meter < OTTO_METERS; meter++) {
		struct otto_meter *m = &priv->meters[meter];

		if (!m->refcount) {
			free = meter;
			continue;
		}

		if (m->cfg.pkt == cfg.pkt)
			burst[m->slot] = m->cfg.burst;
		if (m->cookie != act->cookie)
			continue;

		/* the action was changed after its meter was set up */
		if (m->cfg.pkt != cfg.pkt || m->cfg.rate != cfg.rate ||
		    m->cfg.burst != cfg.burst) {
			NL_SET_ERR_MSG_MOD(extack, "police action in use with other parameters");
			return -EBUSY;
		}

		m->refcount++;
		goto out;
	}

	if (free < 0) {
		NL_SET_ERR_MSG_MOD(extack, "all meters are in use");
		return -ENOSPC;
	}

	/* The meters of a unit share two bursts, 0 is one that none of them uses */
	slot = burst[1] == cfg.burst || (burst[0] && burst[0] != cfg.burst);
	if (burst[slot] && burst[slot] != cfg.burst) {
		NL_SET_ERR_MSG_MOD(extack, "only two different bursts per unit");
		return -EOPNOTSUPP;
	}

	meter = free;
	err = priv->tc->meter_set(priv, meter, &cfg, slot);
	if (err)
		return err;

	priv->meters[meter] = (struct otto_meter) {
		.cookie = act->cookie,
		.refcount = 1,
		.cfg = cfg,
		.slot = slot,
	};
out:
	flow->rule.meter_sel = true;
	flow->rule.meter_data = meter;

	return 0;
}

static void otto_tc_meter_put(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow)
{
	if (!--priv->meters[flow->rule.meter_data].refcount)
		priv->tc->meter_clear(priv, flow->rule.meter_data);
}

/* Linux drops frames longer than the mtu of a police action, with their Ethernet header. The
 * switch does not know one.
 */
static int otto_tc_police_mtu_check(struct otto_dsa_priv *priv, int port, u32 mtu,
				    struct netlink_ext_ack *extack)
{
	if (mtu >= priv->ports[port].dp->user->mtu + VLAN_ETH_HLEN)
		return 0;

	NL_SET_ERR_MSG_MOD(extack, "police: the mtu has to hold the longest frame of the port");

	return -EOPNOTSUPP;
}

static int otto_tc_vlan_parse(struct otto_dsa_priv *priv, struct flow_cls_offload *f,
			      const struct flow_action_entry *act, struct rtl83xx_flow *flow)
{
	/* Linux leaves frames without a tag alone */
	if (!flow->rule.key.itag_exist) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "vlan modify: only in a rule for 802.1Q");
		return -EOPNOTSUPP;
	}

	/* Linux would mirror a trapped frame a second time */
	if (flow->rule.mir_sel) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "vlan modify: not with mirror");
		return -EOPNOTSUPP;
	}

	/* The CPU gets each frame with the tag it came with, and Linux applies the rule to it */
	if (f->common.skip_sw) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "vlan modify: not with skip_sw");
		return -EOPNOTSUPP;
	}

	if (flow->unmatched)
		return 0;

	flow->rule.ivid_act = PIE_ACT_VID_ASSIGN;
	flow->rule.ivid_data = act->vlan.vid;
	if (list_empty(&flow->vlan))
		list_add(&flow->vlan, &priv->tc_vlans);

	return 0;
}

static int otto_tc_add_flow(struct otto_dsa_priv *priv, struct flow_cls_offload *f,
			    struct rtl83xx_flow *flow, int ingress_port)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	const struct flow_action_entry *act;
	int i, err, port;
	u32 tag = 0;

	dev_dbg(priv->dev, "adding flower rule\n");

	if (!flow_action_hw_stats_check(&rule->action, f->common.extack,
					FLOW_ACTION_HW_STATS_IMMEDIATE_BIT))
		return -EOPNOTSUPP;

	err = otto_tc_validate_flow_actions(priv, rule, f->common.extack);
	if (err)
		return err;

	err = otto_tc_parse_flow_rule(priv, rule, flow, ingress_port, f->common.extack);
	if (err)
		return err;

	/* Linux compares the protocol of a filter as well. tc repeats it in the match, other
	 * users of netlink need not. nftables leaves it at 0.
	 */
	if (f->common.protocol && f->common.protocol != htons(ETH_P_ALL) &&
	    !flow->rule.mask.frame_type && !flow->rule.mask.itag_exist) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "the match lacks the protocol of the filter");
		return -EOPNOTSUPP;
	}

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_VLAN_PUSH:
			tag = (u32)ntohs(act->vlan.proto) << 16 |
			      act->vlan.prio << VLAN_PRIO_SHIFT | act->vlan.vid;
			break;

		case FLOW_ACTION_VLAN_POP:
			break;

		case FLOW_ACTION_VLAN_MANGLE:
			err = otto_tc_vlan_parse(priv, f, act, flow);
			if (err)
				return err;
			break;

		case FLOW_ACTION_ACCEPT:
			/* A hit without actions: it only counts, and as the first
			 * hit of its logical block it hides the later rules there.
			 */
			dev_dbg(priv->dev, "action ACCEPT\n");
			return 0;

		case FLOW_ACTION_DROP:
			dev_dbg(priv->dev, "action DROP\n");
			flow->rule.drop = true;
			otto_tc_flow_bypass_all(flow);
			return 0;

		case FLOW_ACTION_POLICE:
			dev_dbg(priv->dev, "action POLICE\n");
			err = otto_tc_police_mtu_check(priv, ingress_port, act->police.mtu,
						       f->common.extack);
			if (err)
				return err;
			err = otto_tc_meter_get(priv, act, flow, f->common.extack);
			if (err)
				return err;
			break;

		case FLOW_ACTION_PRIORITY:
			dev_dbg(priv->dev, "action PRIORITY\n");
			flow->rule.nopri_sel = true;
			flow->rule.nopri_data = act->priority;
			break;

		case FLOW_ACTION_TRAP:
			dev_dbg(priv->dev, "action TRAP\n");
			flow->rule.fwd_sel = true;
			flow->rule.fwd_data = priv->r->cpu_port;
			flow->rule.fwd_act = PIE_ACT_REDIRECT_TO_PORT;
			otto_tc_flow_bypass_all(flow);
			break;

		case FLOW_ACTION_MANGLE:
			dev_dbg(priv->dev, "action MANGLE\n");
			err = otto_tc_dscp_parse(act, flow, f->common.extack);
			if (err < 0)
				return err;
			flow->rule.rmk_sel = true;
			flow->rule.rmk_data = RTL838X_PIE_RMK_DSCP(err);
			break;

		case FLOW_ACTION_CSUM:
			break;

		case FLOW_ACTION_REDIRECT:
		case FLOW_ACTION_MIRRED:
			port = otto_dsa_port_from_netdev(act->dev, priv);
			if (port < 0) {
				NL_SET_ERR_MSG_MOD(f->common.extack,
						   "target must be a user port on this switch");
				return port;
			}

			if (!priv->mirror->pie_group) {
				flow->rule.fwd_sel = true;
				flow->rule.fwd_data = port;
				if (act->id == FLOW_ACTION_REDIRECT)
					flow->rule.fwd_act = PIE_ACT_REDIRECT_TO_PORT;
				else
					flow->rule.fwd_act = PIE_ACT_COPY_TO_PORT;
				otto_tc_flow_bypass_all(flow);
				break;
			}

			if (flow->unmatched)
				break;
			/* A copy through the forwarding action would take over the
			 * forwarding decision of the L3 rules in later blocks. A
			 * redirect needs the group where that action does not reach
			 * the target, see otto_tc_redirect_forwards(). Only a group
			 * can add a tag.
			 */
			err = otto_mirror_group_get(priv, port, tag);
			if (err < 0) {
				if (err == -ENOSPC)
					NL_SET_ERR_MSG_MOD(f->common.extack,
							   "all four mirror groups are in use");
				return err;
			}
			flow->rule.mir_sel = true;
			flow->rule.mir_data = err;
			if (act->id == FLOW_ACTION_REDIRECT) {
				flow->rule.drop = true;
				flow->rule.fwd_data = port;
				flow->rule.fwd_act = PIE_ACT_REDIRECT_TO_PORT;
				flow->rule.tagst_data = RTL838X_PIE_TAGST_KEEP;
				otto_tc_flow_bypass_all(flow);
				if (!tag)
					list_add(&flow->redirect, &priv->tc_redirects);
			}
			break;

		default:
			dev_err(priv->dev, "unsupported action: %d\n", act->id);
			return -EOPNOTSUPP;
		}
	}

	/* An entry holds the data of four actions, and one of them is the counter */
	if (flow->rule.mir_sel + flow->rule.meter_sel + flow->rule.nopri_sel +
	    flow->rule.rmk_sel + !list_empty(&flow->vlan) > 3) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "too many actions in one rule");
		return -EOPNOTSUPP;
	}

	return 0;
}

/* A redirect has two ways to its target. The forwarding action sends the frame on as the
 * bridge would, but only to ports that port isolation lets the ingress port reach, and with
 * the tag the target has for the VLAN unless the rule can keep it. A frame that is dropped
 * and mirrored arrives at any port and unchanged, but the switch stops mirroring while the
 * target is congested: part of a burst to a slower port gets lost.
 */
static bool otto_tc_redirect_forwards(struct otto_dsa_priv *priv,
				      const struct rtl83xx_flow *flow, u64 leaving)
{
	const struct otto_dsa_port *p = &priv->ports[flow->rule.key.spn];
	u64 target = BIT_ULL(flow->rule.fwd_data);

	guard(mutex)(&priv->reg_mutex);

	return flow->rule.key.spn != flow->rule.fwd_data && (p->pm & target) &&
	       !((BIT_ULL(flow->rule.key.spn) | target) & (leaving | priv->lagmembers)) &&
	       (priv->pie->tagst_keep || !p->vlan_filtering);
}

static void otto_tc_redirect_set(struct otto_dsa_priv *priv, struct pie_rule *pr, bool forward)
{
	pr->fwd_sel = forward;
	pr->tagst_sel = forward && priv->pie->tagst_keep;
	pr->drop = !forward;
	pr->mir_sel = !forward;
}

/* With "vlan modify" the switch looks up, learns, filters and sends the frame in the new
 * VLAN. That is what Linux does only if the bridge of the port filters VLANs, looks up the
 * frames of the port by their tag, and has the new VLAN in its own VID. Those from
 * OTTO_VLAN_RSV_START on stand for other VLANs. Else the rule traps the frame, and Linux does it.
 */
static bool otto_tc_vlan_assigns(struct otto_dsa_priv *priv, const struct rtl83xx_flow *flow,
				 u64 leaving)
{
	const struct otto_dsa_port *p = &priv->ports[flow->rule.key.spn];
	struct dsa_port *dp = dsa_to_port(priv->ds, flow->rule.key.spn);
	u16 vid = flow->rule.ivid_data;

	guard(mutex)(&priv->reg_mutex);

	return vid < OTTO_VLAN_RSV_START && p->bridge_dev && p->vlan_filtering && !p->qinq &&
	       !(BIT_ULL(flow->rule.key.spn) & (leaving | priv->outer_ports)) &&
	       otto_vlan_bridge_vid(priv, dsa_port_bridge_num_get(dp), vid) == vid;
}

static void otto_tc_vlan_set(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow, bool assign)
{
	flow->rule.ivid_sel = assign;
	flow->rule.fwd_sel = !assign;
	flow->rule.fwd_data = priv->r->cpu_port;
	flow->rule.fwd_act = PIE_ACT_REDIRECT_TO_PORT;
	otto_tc_flow_bypass_all(flow);
	flow->rule.bypass_sel = !assign;
}

static void otto_tc_flow_rewrite(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow)
{
	int err = otto_pie_rule_update(priv, &flow->rule);

	flow->stale = err;
	if (!err)
		return;

	dev_err(priv->dev, "rule of port %d not updated: %d\n", flow->rule.key.spn, err);
	queue_delayed_work(priv->wq, &priv->tc_ports_work, 5 * HZ);
}

/* The VIDs the switch keeps the VLANs of a bridge in have changed. The caller may hold reg_mutex,
 * but has RTNL, as those have that add or delete such a rule.
 */
void otto_tc_vlans_changed(struct otto_dsa_priv *priv)
{
	if (priv->tc_vlan_ports)
		mod_delayed_work(priv->wq, &priv->tc_ports_work, 0);
}

/* The ports with such a rule. The rules of the L3 routes see the old VLAN of a frame, so they
 * have to leave it to the CPU.
 */
u64 otto_tc_vlan_ports(struct otto_dsa_priv *priv)
{
	guard(mutex)(&priv->reg_mutex);

	return priv->tc_vlan_ports;
}

static void otto_tc_vlan_port_set(struct otto_dsa_priv *priv, int port, bool on)
{
	scoped_guard(mutex, &priv->reg_mutex) {
		if (on)
			priv->tc_vlan_ports |= BIT_ULL(port);
		else
			priv->tc_vlan_ports &= ~BIT_ULL(port);
	}
	otto_dsa_isolation_changed(priv);
}

/* The ports a port may send to, or its VLAN filtering, have changed: write the rules again
 * that have to do their work in another way now. Before a port in @leaving loses its bridge
 * or is isolated, so that no frame gets lost in between.
 */
void otto_tc_ports_changed(struct otto_dsa_priv *priv, u64 leaving)
{
	struct rtl83xx_flow *flow;

	if (!priv->tc_initialized)
		return;

	guard(mutex)(&priv->tc_flow_lock);

	list_for_each_entry(flow, &priv->tc_vlans, vlan) {
		bool assign = otto_tc_vlan_assigns(priv, flow, leaving);

		if (assign == flow->rule.ivid_sel && !flow->stale)
			continue;

		otto_tc_vlan_set(priv, flow, assign);
		otto_tc_flow_rewrite(priv, flow);
	}

	list_for_each_entry(flow, &priv->tc_redirects, redirect) {
		bool forward = otto_tc_redirect_forwards(priv, flow, leaving);

		if (forward == flow->rule.fwd_sel && !flow->stale)
			continue;

		otto_tc_redirect_set(priv, &flow->rule, forward);
		otto_tc_flow_rewrite(priv, flow);
	}
}

static void otto_tc_ports_work(struct work_struct *work)
{
	struct otto_dsa_priv *priv = container_of(to_delayed_work(work), struct otto_dsa_priv,
						  tc_ports_work);

	/* The bridge of a port changes under RTNL */
	rtnl_lock();
	otto_tc_ports_changed(priv, 0);
	rtnl_unlock();
}

/* A redirect holds its mirror group also while it does not use it */
static void otto_tc_flow_mirror_put(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow)
{
	if (flow->rule.mir_sel || !list_empty(&flow->redirect))
		otto_mirror_group_put(priv, flow->rule.mir_data);
	list_del_init(&flow->redirect);
}

static const struct rhashtable_params tc_ht_params = {
	.head_offset = offsetof(struct rtl83xx_flow, node),
	.key_offset = offsetof(struct rtl83xx_flow, key),
	.key_len = sizeof(struct rtl83xx_flow_key),
	.automatic_shrinking = true,
};

#define OTTO_TC_DROPS_POLL_INTERVAL	msecs_to_jiffies(50)

static void otto_tc_drops_poll(struct work_struct *work)
{
	struct otto_dsa_priv *priv = container_of(to_delayed_work(work),
						  struct otto_dsa_priv, drops_work);

	guard(mutex)(&priv->reg_mutex);

	for (int port = 0; port < priv->r->cpu_port; port++)
		if (priv->drops_ports & BIT_ULL(port))
			priv->qos->queue_drops_update(priv, port);

	if (priv->drops_ports)
		queue_delayed_work(priv->wq, &priv->drops_work, OTTO_TC_DROPS_POLL_INTERVAL);
}

struct otto_tc_debug_entry {
	struct pie_rule rule;
	unsigned long cookie;
	u32 chain_index, priority, packets;
};

struct otto_tc_debug_snapshot {
	struct otto_pie_tc_status pie;
	struct otto_tc_debug_entry *entries;
	unsigned int count;
	u8 cpu_port;
};

static int otto_tc_debug_entry_cmp(const void *a, const void *b)
{
	const struct otto_tc_debug_entry *left = a, *right = b;

	return left->rule.id - right->rule.id;
}

/* Only open accesses the switch. The debugfs proxy pins the device data
 * during open; subsequent reads and release use this independent snapshot.
 * Never sleep inside the hash walker, which holds RCU. Deduplicate by PIE ID
 * because a concurrent hash resize can restart the walk with -EAGAIN.
 */
static int otto_tc_debug_snapshot(struct otto_dsa_priv *priv,
				  struct otto_tc_debug_snapshot *snapshot)
{
	DECLARE_BITMAP(seen, MAX_PIE_ENTRIES);
	struct rhashtable_iter iter;
	struct rtl83xx_flow *flow;
	unsigned int capacity;
	int err = 0;

	guard(mutex)(&priv->tc_flow_lock);
	if (!priv->tc_initialized)
		return -ENODEV;
	capacity = atomic_read(&priv->tc_ht.nelems);
	if (capacity > MAX_PIE_ENTRIES)
		return -EIO;
	if (capacity) {
		snapshot->entries = kvcalloc(capacity, sizeof(*snapshot->entries), GFP_KERNEL);
		if (!snapshot->entries)
			return -ENOMEM;
		bitmap_zero(seen, MAX_PIE_ENTRIES);
		rhashtable_walk_enter(&priv->tc_ht, &iter);
		rhashtable_walk_start(&iter);
		while ((flow = rhashtable_walk_next(&iter))) {
			struct otto_tc_debug_entry *entry;

			if (IS_ERR(flow)) {
				err = PTR_ERR(flow);
				if (err == -EAGAIN) {
					err = 0;
					continue;
				}
				break;
			}
			if (flow->rule.id < 0 ||
			    flow->rule.id >= priv->pie->n_blocks * PIE_BLOCK_SIZE ||
			    flow->rule.key.tid > 1 || flow->rule.n_rows > 2 ||
			    (flow->rule.n_rows == 2 && (flow->rule.id & 1))) {
				err = -EIO;
				break;
			}
			if (test_and_set_bit(flow->rule.id, seen))
				continue;
			if (snapshot->count == capacity) {
				err = -EOVERFLOW;
				break;
			}
			entry = &snapshot->entries[snapshot->count++];
			entry->rule = flow->rule;
			entry->cookie = flow->key.cookie;
			entry->chain_index = flow->chain_index;
			entry->priority = flow->priority;
		}
		rhashtable_walk_stop(&iter);
		rhashtable_walk_exit(&iter);
		if (err)
			return err;
		sort(snapshot->entries, snapshot->count, sizeof(*snapshot->entries),
		     otto_tc_debug_entry_cmp, NULL);
	}
	otto_pie_tc_status(priv, &snapshot->pie);
	snapshot->cpu_port = priv->r->cpu_port;
	/* Read absolute counts without consuming the deltas reported to TC. */
	guard(mutex)(&priv->reg_mutex);
	for (unsigned int i = 0; i < snapshot->count; i++) {
		struct otto_tc_debug_entry *entry = &snapshot->entries[i];

		if (entry->rule.packet_cntr >= 0)
			entry->packets = priv->stats->packet_cntr_read(priv,
								       entry->rule.packet_cntr);
	}
	return 0;
}

/* The rows of a block that TC can still take. A failed block takes no rule. */
static unsigned int otto_tc_rows_available(const struct otto_pie_tc_status *pie,
					   const struct otto_pie_tc_block *b)
{
	if (!b->ingress || b->failed || (b->flow && pie->flow_reserved))
		return 0;

	return PIE_BLOCK_SIZE - b->used;
}

static int otto_tc_status_show(struct seq_file *s, void *unused)
{
	struct otto_tc_debug_snapshot *snapshot = s->private;
	struct otto_pie_tc_status *pie = &snapshot->pie;
	unsigned int total = 0, used = 0, available = 0, conflicts = 0;

	for (int block = 0; block < pie->n_blocks; block++) {
		struct otto_pie_tc_block *b = &pie->blocks[block];

		if (b->ingress && !(b->flow && pie->flow_reserved)) {
			total += PIE_BLOCK_SIZE;
			used += b->used;
			available += otto_tc_rows_available(pie, b);
		}
		if (b->flow && !pie->flow_reserved)
			conflicts += b->used;
	}
	seq_printf(s, "enabled 1\nactive %u\nrules_total %u\nrules_used %u\nrules_available %u\n",
		   snapshot->count, total, used, available);
	seq_printf(s, "flow_reserved %u\nflow_hw_error %u\nflow_conflicting_rows %u\n",
		   pie->flow_reserved, pie->flow_failed, conflicts);
	seq_puts(s, "block first last phase lookup failed template0 template1 owner used available tc_rules\n");
	for (int block = 0; block < pie->n_blocks; block++) {
		struct otto_pie_tc_block *b = &pie->blocks[block];
		bool reserved = b->flow && pie->flow_reserved;
		unsigned int active = 0;

		for (unsigned int i = 0; i < snapshot->count; i++)
			active += snapshot->entries[i].rule.id / PIE_BLOCK_SIZE == block;
		seq_printf(s, "%d %d %d %s %u %u %u %u %s %u %u %u\n",
			   block, block * PIE_BLOCK_SIZE, (block + 1) * PIE_BLOCK_SIZE - 1,
			   b->iacl ? "iacl" : "vacl", b->lookup, b->failed,
			   b->templates[0], b->templates[1],
			   reserved ? "flow" : b->ingress ? "tc" : "egress",
			   b->used, otto_tc_rows_available(pie, b), active);
	}
	return 0;
}

static int otto_tc_mask_len(const u8 *mask, unsigned int bytes)
{
	unsigned int prefix = 0;
	bool zero = false;

	for (unsigned int bit = 0; bit < bytes * 8; bit++) {
		if (mask[bit / 8] & BIT(7 - bit % 8)) {
			if (zero)
				return -1;
			prefix++;
		} else {
			zero = true;
		}
	}
	return prefix;
}

static void otto_tc_debug_address(struct seq_file *s, const char *name,
				  const void *address, const void *mask, bool ipv6)
{
	int prefix = otto_tc_mask_len(mask, ipv6 ? 16 : 4);

	if (!prefix)
		return;
	seq_printf(s, ipv6 ? " %s=%pI6c" : " %s=%pI4", name, address);
	if (prefix >= 0)
		seq_printf(s, "/%d", prefix);
	else
		seq_printf(s, ipv6 ? "/%pI6c" : "/%pI4", mask);
}

static const char *otto_tc_debug_action(const struct pie_rule *rule, u8 cpu_port)
{
	if (rule->drop)
		return "drop";
	if (rule->fwd_sel) {
		if (rule->fwd_act == PIE_ACT_REDIRECT_TO_PORT)
			return rule->fwd_data == cpu_port ? "trap" : "redirect";
		if (rule->fwd_act == PIE_ACT_COPY_TO_PORT)
			return "mirror";
	}
	return rule->mir_sel ? "mirror" : "none";
}

static int otto_tc_flows_show(struct seq_file *s, void *unused)
{
	struct otto_tc_debug_snapshot *snapshot = s->private;

	seq_puts(s, "rule block template tid ingress family action target counter packets cookie chain pref match\n");
	for (unsigned int i = 0; i < snapshot->count; i++) {
		struct otto_tc_debug_entry *entry = &snapshot->entries[i];
		struct pie_rule *r = &entry->rule;
		unsigned int block = r->id / PIE_BLOCK_SIZE;
		u8 template = snapshot->pie.blocks[block].templates[r->key.tid];
		const char *family = "any";

		if (r->mask.frame_type == 3)
			family = r->key.frame_type == 3 ? "ipv6" : r->key.frame_type == 2 ? "ipv4" :
				 r->key.frame_type == 0 ? "arp" : "l2";
		seq_printf(s, "%d %u %u %u %u %s %s ", r->id, block, template,
			   r->key.tid, r->key.spn, family,
			   otto_tc_debug_action(r, snapshot->cpu_port));
		if (r->fwd_sel)
			seq_printf(s, "%u ", r->fwd_data);
		else if (r->mir_sel)
			seq_printf(s, "mirror:%u ", r->mir_data);
		else
			seq_puts(s, "- ");
		seq_printf(s, "%d %u %p %u %u", r->packet_cntr, entry->packets,
			   (void *)entry->cookie, entry->chain_index, entry->priority);
		otto_tc_debug_address(s, "src", r->is_ipv6 ? (void *)&r->sip6 : &r->sip,
				      r->is_ipv6 ? (void *)&r->sip6_m : &r->sip_m, r->is_ipv6);
		otto_tc_debug_address(s, "dst", r->is_ipv6 ? (void *)&r->dip6 : &r->dip,
				      r->is_ipv6 ? (void *)&r->dip6_m : &r->dip_m, r->is_ipv6);
		if (r->tos_proto_m & 0xff)
			seq_printf(s, " proto=%u", r->tos_proto & 0xff);
		if (r->mask.frame_type_l4)
			seq_printf(s, " l4=%s", r->key.frame_type_l4 == 0 ? "udp" :
				   r->key.frame_type_l4 == 1 ? "tcp" : r->key.frame_type_l4 == 2 ?
				   (r->key.frame_type == 3 ? "icmpv6" : "icmp") : "igmp");
		if (r->sport_m)
			seq_printf(s, " sport=%u/%04x", ntohs(r->sport), ntohs(r->sport_m));
		if (r->dport_m)
			seq_printf(s, " dport=%u/%04x", ntohs(r->dport), ntohs(r->dport_m));
		if (r->icmp_igmp_m)
			seq_printf(s, " icmp=%u:%u/%04x", r->icmp_igmp >> 8,
				   r->icmp_igmp & 0xff, r->icmp_igmp_m);
		if (r->itag_m)
			seq_printf(s, " vlan=%u/%03x", r->itag, r->itag_m);
		if (r->mask.itag_exist)
			seq_printf(s, " itag_exist=%u", r->key.itag_exist);
		if (r->mask.otag_exist)
			seq_printf(s, " otag_exist=%u", r->key.otag_exist);
		if (r->mask.itag_fmt)
			seq_printf(s, " itag_fmt=%u", r->key.itag_fmt);
		if (r->ethertype_m)
			seq_printf(s, " ethertype=%04x/%04x", r->ethertype, r->ethertype_m);
		if (!is_zero_ether_addr(r->smac_m))
			seq_printf(s, " smac=%pM/%pM", r->smac, r->smac_m);
		if (!is_zero_ether_addr(r->dmac_m))
			seq_printf(s, " dmac=%pM/%pM", r->dmac, r->dmac_m);
		if (r->n_rows == 2)
			seq_printf(s, " rows=2 companion=%d companion_template=%u", r->id + 1,
				   snapshot->pie.blocks[block].templates[r->key.tid ^ 1]);
		seq_putc(s, '\n');
	}
	return 0;
}

static int otto_tc_debug_open(struct inode *inode, struct file *file,
			      int (*show)(struct seq_file *, void *))
{
	struct otto_tc_debug_snapshot *snapshot;
	int err;

	snapshot = kzalloc(sizeof(*snapshot), GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;
	err = otto_tc_debug_snapshot(inode->i_private, snapshot);
	if (!err)
		err = single_open(file, show, snapshot);
	if (err) {
		kvfree(snapshot->entries);
		kfree(snapshot);
	}
	return err;
}

static int otto_tc_status_open(struct inode *inode, struct file *file)
{
	return otto_tc_debug_open(inode, file, otto_tc_status_show);
}

static int otto_tc_flows_open(struct inode *inode, struct file *file)
{
	return otto_tc_debug_open(inode, file, otto_tc_flows_show);
}

static int otto_tc_debug_release(struct inode *inode, struct file *file)
{
	struct seq_file *seq = file->private_data;
	struct otto_tc_debug_snapshot *snapshot = seq->private;
	int err = single_release(inode, file);

	kvfree(snapshot->entries);
	kfree(snapshot);
	return err;
}

static const struct file_operations otto_tc_status_fops = {
	.owner = THIS_MODULE,
	.open = otto_tc_status_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = otto_tc_debug_release,
};

static const struct file_operations otto_tc_flows_fops = {
	.owner = THIS_MODULE,
	.open = otto_tc_flows_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = otto_tc_debug_release,
};

int otto_tc_init(struct otto_dsa_priv *priv)
{
	int err;

	if (priv->tc_initialized)
		return 0;

	if (priv->tc->sflow_ctrl) {
		err = regmap_clear_bits(priv->map, priv->tc->sflow_ctrl,
					RTL93XX_SFLOW_CTRL_SMPL_SEL | RTL93XX_SFLOW_CTRL_CPU_SEL);
		if (err)
			return err;
	}

	priv->tc_rows = devm_kcalloc(priv->dev, priv->pie->tc_blocks * PIE_BLOCK_SIZE,
				     sizeof(*priv->tc_rows), GFP_KERNEL);
	if (!priv->tc_rows)
		return -ENOMEM;

	err = rhashtable_init(&priv->tc_ht, &tc_ht_params);
	if (err)
		return err;

	mutex_init(&priv->tc_flow_lock);
	INIT_LIST_HEAD(&priv->tc_redirects);
	INIT_LIST_HEAD(&priv->tc_vlans);
	INIT_DELAYED_WORK(&priv->tc_ports_work, otto_tc_ports_work);
	INIT_LIST_HEAD(&priv->tc_flows);
	INIT_DELAYED_WORK(&priv->drops_work, otto_tc_drops_poll);
	priv->tc_initialized = true;
	if (priv->pie->tc_block_status) {
		priv->tc_debugfs = debugfs_create_dir("realtek_otto_tc", NULL);
		if (!IS_ERR_OR_NULL(priv->tc_debugfs)) {
			debugfs_create_file("status", 0400, priv->tc_debugfs, priv,
					    &otto_tc_status_fops);
			debugfs_create_file("flows", 0400, priv->tc_debugfs, priv,
					    &otto_tc_flows_fops);
		}
	}

	return 0;
}

/* Zero a PIE rule's LOG-table packet counter */
static void otto_tc_packet_cntr_clear(struct otto_dsa_priv *priv, int counter)
{
	if (counter < 0 || !priv->stats->packet_cntr_clear)
		return;

	mutex_lock(&priv->reg_mutex);
	priv->stats->packet_cntr_clear(priv, counter);
	mutex_unlock(&priv->reg_mutex);
}

/* A flow's counter on its way out: zeroed, and handed back to the allocator
 * where it came from there. On RTL930x the counter id is the PIE rule id
 * itself: the rule owns it and otto_pie_rule_clear() releases it.
 */
static void otto_tc_packet_cntr_put(struct otto_dsa_priv *priv, int counter)
{
	otto_tc_packet_cntr_clear(priv, counter);
	if (!priv->pie->rule_id_is_log_counter)
		otto_stats_packet_cntr_free(priv, counter);
}

/* Note that the rule of @flow is in @rows PIE entries from @idx on, or none for NULL */
static void otto_tc_rows_set(struct otto_dsa_priv *priv, int idx, int rows,
			     struct rtl83xx_flow *flow)
{
	for (int i = idx; i < idx + rows; i++)
		priv->tc_rows[i] = flow;
}

static void otto_tc_flow_free(void *ptr, void *arg)
{
	struct rtl83xx_flow *flow = ptr;
	struct otto_dsa_priv *priv = arg;

	if (!flow->unmatched) {
		list_del(&flow->list);
		otto_tc_rows_set(priv, flow->rule.id, otto_pie_rule_rows(&flow->rule), NULL);
		otto_pie_rule_clear(priv, flow->rule.id, otto_pie_rule_rows(&flow->rule));
		otto_tc_packet_cntr_put(priv, flow->rule.packet_cntr);
		otto_pie_range_put(priv, flow->rule.field_range_check_m);
		otto_tc_flow_mirror_put(priv, flow);
		if (flow->rule.meter_sel)
			otto_tc_meter_put(priv, flow);
	}

	/* Readers may still hold an RCU-protected reference after the
	 * object has been removed from the hash table.
	 */
	kfree_rcu(flow, rcu_head);
}

void otto_tc_cleanup(struct otto_dsa_priv *priv)
{
	if (!priv->tc_initialized)
		return;
	debugfs_remove_recursive(priv->tc_debugfs);
	priv->tc_debugfs = NULL;

	cancel_delayed_work_sync(&priv->drops_work);
	disable_delayed_work_sync(&priv->tc_ports_work);

	/* Hold tc_flow_lock like the add/del/stats callbacks do: any
	 * callback that slipped in before teardown must finish before the
	 * table and rules are torn down, otherwise it can walk a half-freed
	 * flow or clear the rows of a rule this path already removed.
	 */
	mutex_lock(&priv->tc_flow_lock);
	rhashtable_free_and_destroy(&priv->tc_ht, otto_tc_flow_free, priv);
	priv->tc_initialized = false;
	mutex_unlock(&priv->tc_flow_lock);

	rcu_barrier();
	mutex_destroy(&priv->tc_flow_lock);
}

static bool otto_tc_flower_may_match_bcast(struct flow_cls_offload *cls)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_match_eth_addrs eth;
	int i;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS))
		return true;

	flow_rule_match_eth_addrs(rule, &eth);

	for (i = 0; i < ETH_ALEN; i++)
		if (~eth.key->dst[i] & eth.mask->dst[i])
			return false;

	return true;
}

/* Write the rule of a flow to a free entry, -EBUSY if it is in use or its block has no template
 * for the rule. The entry is held in pie_use_bm while it is written, as flow offload reserves
 * none in use, and given back if that fails. Where the entry is the counter as well, the
 * counter starts at zero.
 */
static int otto_tc_flow_install(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow, int idx)
{
	int rows = otto_pie_rule_rows(&flow->rule);
	int err;

	scoped_guard(mutex, &priv->pie_mutex) {
		if (!otto_pie_rule_fits(priv, &flow->rule, idx) ||
		    test_bit(idx, priv->pie_use_bm) || test_bit(idx + rows - 1, priv->pie_use_bm))
			return -EBUSY;

		bitmap_set(priv->pie_use_bm, idx, rows);
	}

	if (priv->pie->rule_id_is_log_counter)
		otto_tc_packet_cntr_clear(priv, idx);

	err = otto_pie_rule_install(priv, &flow->rule, idx);
	if (err) {
		otto_pie_rule_clear(priv, idx, rows);
		return err;
	}

	otto_tc_rows_set(priv, idx, rows, flow);
	if (priv->pie->rule_id_is_log_counter)
		flow->rule.packet_cntr = idx;

	return 0;
}

/* Move the rule of a flow to a free entry of its logical block. The new entry is written
 * before the old one is cleared: the rule is never missing, and while both are there only
 * the lower one is hit. The lookup of the block stays on, so no other rule is missing
 * either. If the new entry cannot be written, the rule stays where it is.
 */
static int otto_tc_flow_move(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow, int idx)
{
	struct pie_rule *pr = &flow->rule;
	int old = pr->id;
	int err;

	err = otto_tc_flow_install(priv, flow, idx);
	if (err == -EBUSY)	/* not written, and the counter is not ours */
		return err;
	if (err) {
		old = idx;
	} else {
		otto_tc_rows_set(priv, old, otto_pie_rule_rows(pr), NULL);
		err = otto_pie_rule_clear(priv, old, otto_pie_rule_rows(pr));
	}

	/* The counter of the entry the rule is gone from stays behind: add what it holds
	 * to the next report.
	 */
	if (priv->pie->rule_id_is_log_counter) {
		guard(mutex)(&priv->reg_mutex);
		pr->last_packet_cnt -= priv->stats->packet_cntr_read(priv, old);
	}

	return err;
}

/* tc lets only the first rule that matches a frame act and count. The PIE does the same by
 * entry number, but only among the entries of one logical block: hits of several logical
 * blocks act together. So all rules of a port share a logical block. Returns its first entry,
 * for a port without rules that of the one with the most free entries that the rule fits, or
 * -EOPNOTSUPP if no block has a template for the rule.
 */
static int otto_tc_lblock_pick(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow)
{
	int size = priv->pie->group_blocks * PIE_BLOCK_SIZE;
	int rows = otto_pie_rule_rows(&flow->rule);
	int best = -EOPNOTSUPP, most = -1;
	struct rtl83xx_flow *f;

	guard(mutex)(&priv->pie_mutex);

	for (int first = 0; first < priv->pie->tc_blocks * PIE_BLOCK_SIZE; first += size) {
		int count = -1;	/* no template */

		for (int block = first; block < first + size; block += PIE_BLOCK_SIZE) {
			if (!otto_pie_rule_fits(priv, &flow->rule, block))
				continue;

			count = max(count, 0);
			for (int idx = block; idx < block + PIE_BLOCK_SIZE; idx += rows)
				count += !test_bit(idx, priv->pie_use_bm);
		}
		if (count > most) {
			most = count;
			best = first;
		}
	}

	list_for_each_entry(f, &priv->tc_flows, list)
		if (f->rule.key.spn == flow->rule.key.spn && best >= 0)
			best = f->rule.id / size * size;

	return best;
}

/* tc tries the rules of a port by pref, and within one pref flower tries its masks in the
 * order it numbers them. The rules of an nft chain have one priority and match in the order
 * they were added, so each counts as a mask of its own.
 */
static void otto_tc_flow_mask_seq(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow)
{
	struct rtl83xx_flow *f;

	if (flow->mask_seq)
		return;

	list_for_each_entry(f, &priv->tc_flows, list)
		flow->mask_seq = max(flow->mask_seq, f->mask_seq);
	flow->mask_seq++;
}

/* Whether tc tries rule a before rule b. Filters with the same mask never match the same frame,
 * apart from those with port ranges, see otto_tc_flow_range_clash().
 */
static bool otto_tc_flow_before(const struct rtl83xx_flow *a, const struct rtl83xx_flow *b)
{
	return a->priority < b->priority ||
	       (a->priority == b->priority && a->mask_seq <= b->mask_seq);
}

/* The frame types a rule matches, a bit for each. Rules of a port that share none never
 * match the same frame, so their order does not matter.
 */
static u8 otto_tc_flow_types(struct rtl83xx_flow *flow)
{
	return flow->rule.mask.frame_type ? BIT(flow->rule.key.frame_type) : 0xf;
}

/* Plan an entry for the rule of a flow after entry lo and before entry hi, or past one of them,
 * up (step 1) or down (step -1) the entries first to end - 1 of its logical block. The rule
 * waits for the first entry it fits that is free or held by a rule of its port that has to
 * stay beyond it and matches one of the frame types in types. Such a rule, reached while one
 * waits, waits behind it for an entry of its own, with its frame types added. Rules that can
 * match the same frames keep their order that way, and no other rule moves. A pair waits for
 * two such entries, an even one and the next. Returns the number of rules to move or -ENOSPC.
 * move_to of the flow and of those in moving, the farthest first, is the entry to go to.
 */
static int otto_tc_flow_shift(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow, int lo,
			      int hi, int step, u8 types, int first, int end,
			      struct list_head *moving)
{
	struct list_head *waits = moving;	/* the head stands for the flow */
	int mid = max((lo + hi) / 2, lo + 1);
	int idx = step > 0 ? min(mid, hi) - 1 : mid;
	struct rtl83xx_flow *f = flow;
	int cost = 0;
	bool used;

	guard(mutex)(&priv->pie_mutex);

	INIT_LIST_HEAD(moving);
	used = idx < first || idx >= end || test_bit(idx, priv->pie_use_bm);
	for (idx += step; idx >= first && idx < end; idx += step) {
		struct rtl83xx_flow *held = priv->tc_rows[idx];
		bool second = (idx & 1) == (step > 0);	/* of two that a pair can take */
		bool mate_used = used;

		used = test_bit(idx, priv->pie_use_bm);
		if (held && held->rule.key.spn == flow->rule.key.spn &&
		    otto_tc_flow_before(held, flow) == (step < 0) &&
		    (otto_tc_flow_types(held) & types)) {
			used = false;
			if (!second || otto_pie_rule_rows(&held->rule) == 1) {
				types |= otto_tc_flow_types(held);
				list_add(&held->move, moving);
				cost++;
			}
		}

		used |= f == flow && (step > 0 ? idx <= lo : idx >= hi);
		if (used || (otto_pie_rule_rows(&f->rule) == 2 && (!second || mate_used)))
			continue;

		f->move_to = step > 0 ? idx + 1 - otto_pie_rule_rows(&f->rule) : idx;
		if (!otto_pie_rule_fits(priv, &f->rule, f->move_to))
			continue;

		used = true;
		waits = waits->prev;
		if (waits == moving)
			return cost;
		f = list_entry(waits, struct rtl83xx_flow, move);
	}

	return -ENOSPC;
}

/* Install the rule of a flow among the entries first to end - 1 of its logical block: above
 * the rules of its port that tc tries before it and below the others, as far as they match
 * one of the frame types in types. That is a free entry next to the middle or, if rules have
 * to make way, up or down, whichever moves fewer. -ENOSPC if there is none; nothing has moved
 * then.
 */
static int otto_tc_flow_room(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow, int first,
			     int end, u8 types)
{
	int lo = first - 1, hi = end;
	struct list_head moving;
	struct rtl83xx_flow *f;
	int up, down, err;

	list_for_each_entry(f, &priv->tc_flows, list) {
		if (f->rule.key.spn != flow->rule.key.spn || !(otto_tc_flow_types(f) & types))
			continue;

		if (otto_tc_flow_before(f, flow))
			lo = max(lo, f->rule.id + otto_pie_rule_rows(&f->rule) - 1);
		else
			hi = min(hi, f->rule.id);
	}

	down = otto_tc_flow_shift(priv, flow, lo, hi, -1, types, first, end, &moving);
	up = otto_tc_flow_shift(priv, flow, lo, hi, 1, types, first, end, &moving);
	/* The plan is the one to go up: make it again to go down if that moves fewer rules */
	if (up < 0 || (down >= 0 && down < up))
		up = otto_tc_flow_shift(priv, flow, lo, hi, -1, types, first, end, &moving);
	if (up < 0)
		return -ENOSPC;

	list_for_each_entry(f, &moving, move) {
		err = otto_tc_flow_move(priv, f, f->move_to);
		if (err)
			return err;
	}

	return otto_tc_flow_install(priv, flow, flow->move_to);
}

/* Install the rule of a flow where the PIE treats it as tc does: in the logical block of its
 * port and in tc's order among all rules of the port. Where no entry allows that, the order
 * is kept among the rules that can match the same frames. Entries flow offload may want to
 * reserve are only taken when there is no other way.
 */
static int otto_tc_flow_place(struct otto_dsa_priv *priv, struct rtl83xx_flow *flow,
			      struct netlink_ext_ack *extack)
{
	int first = otto_tc_lblock_pick(priv, flow);
	int end = first + priv->pie->group_blocks * PIE_BLOCK_SIZE;
	u8 types = otto_tc_flow_types(flow);
	int err = -ENOSPC;

	/* The templates for the rule have no room for SPM: match that in a second entry */
	if (first == -EOPNOTSUPP && flow->rule.spm_m && flow->rule.n_rows == 1) {
		flow->rule.n_rows = 2;
		return otto_tc_flow_place(priv, flow, extack);
	}
	if (first < 0) {
		NL_SET_ERR_MSG_MOD(extack, "no PIE block has a template for this rule");
		return first;
	}

	otto_tc_flow_mask_seq(priv, flow);
	if (priv->pie->flow_first)
		err = otto_tc_flow_room(priv, flow, first, priv->pie->flow_first, 0xf);
	if (priv->pie->flow_first && err == -ENOSPC)
		err = otto_tc_flow_room(priv, flow, first, priv->pie->flow_first, types);
	if (err == -ENOSPC)
		err = otto_tc_flow_room(priv, flow, first, end, 0xf);
	if (err == -ENOSPC)
		err = otto_tc_flow_room(priv, flow, first, end, types);

	if (err == -ENOSPC)
		NL_SET_ERR_MSG_MOD(extack,
				   "no PIE entry keeps this rule in order with the port's others");
	else if (err)
		NL_SET_ERR_MSG_MOD(extack, "writing PIE rules failed");
	else
		list_add(&flow->list, &priv->tc_flows);

	return err;
}

/* Filters with one mask can still match the same frame if they have port ranges. flower takes
 * the first of them in its list, where a changed filter keeps its place. The driver cannot
 * tell a changed filter from a new one, unless it matches exactly what another one does.
 */
static bool otto_tc_flow_range_clash(struct otto_dsa_priv *priv, const struct rtl83xx_flow *a,
				     const struct rtl83xx_flow *b)
{
	const struct pie_rule *x = &a->rule, *y = &b->rule;

	if (a->mask != b->mask || x->key.spn != y->key.spn ||
	    x->field_range_check == y->field_range_check)
		return false;

	/* All other keys, which have the same masks */
	if (x->key.frame_type != y->key.frame_type || x->key.frame_type_l4 != y->key.frame_type_l4 ||
	    x->key.itag_fmt != y->key.itag_fmt || x->itag != y->itag || x->sip != y->sip ||
	    x->dip != y->dip || x->tos_proto != y->tos_proto || x->sport != y->sport ||
	    x->dport != y->dport || x->tcp_info != y->tcp_info ||
	    !ether_addr_equal(x->smac, y->smac) || !ether_addr_equal(x->dmac, y->dmac) ||
	    !ipv6_addr_equal(&x->sip6, &y->sip6) || !ipv6_addr_equal(&x->dip6, &y->dip6))
		return false;

	return otto_pie_ranges_overlap(priv, x->field_range_check, y->field_range_check);
}

static int otto_tc_flow_ranges_check(struct otto_dsa_priv *priv, const struct rtl83xx_flow *flow,
				     struct netlink_ext_ack *extack)
{
	struct rtl83xx_flow *f;

	list_for_each_entry(f, &priv->tc_flows, list) {
		if (otto_tc_flow_range_clash(priv, f, flow)) {
			NL_SET_ERR_MSG_MOD(extack, "port ranges of one pref must not overlap");
			return -EOPNOTSUPP;
		}
	}

	return 0;
}

static int otto_tc_configure_flower(struct otto_dsa_priv *priv,
				    struct flow_cls_offload *f, int ingress_port)
{
	struct rtl83xx_flow_key key = { .cookie = f->cookie, .port = ingress_port };
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct otto_dsa_port *p = &priv->ports[ingress_port];
	struct rtl83xx_flow *flow;
	bool may_match_bcast;
	int err = 0;

	dev_dbg(priv->dev, "configuring flower rule\n");

	if (!priv->stats->packet_cntr_read || !priv->stats->packet_cntr_clear)
		return -EOPNOTSUPP;

	dev_dbg(priv->dev, "cookie %08lx\n", f->cookie);

	mutex_lock(&priv->tc_flow_lock);

	/* otto_tc_cleanup() clears this under the lock before it destroys
	 * tc_ht; a callback that was parked on the lock must bail rather than
	 * walk the freed table.
	 */
	if (!priv->tc_initialized) {
		err = -ENODEV;
		goto out_unlock;
	}

	if (priv->ports[ingress_port].sample_cookie) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "the port samples its frames");
		err = -EBUSY;
		goto out_unlock;
	}

	if (p->rate_police_ingress == OTTO_TC_POLICER_MATCHALL) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "the port polices all frames");
		err = -EBUSY;
		goto out_unlock;
	}

	if (p->ingress_mirrors && !otto_tc_rule_is_nft(flow_cls_offload_flow_rule(f))) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "the port mirrors all frames");
		err = -EBUSY;
		goto out_unlock;
	}

	may_match_bcast = otto_tc_flower_may_match_bcast(f);
	if (may_match_bcast && p->storm_bcast) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "the port polices broadcast frames");
		err = -EBUSY;
		goto out_unlock;
	}

	flow = rhashtable_lookup_fast(&priv->tc_ht, &key, tc_ht_params);
	if (flow) {
		dev_dbg(priv->dev, "cookie already offloaded\n");
		err = -EEXIST;
		goto out_unlock;
	}
	dev_dbg(priv->dev, "new flow\n");

	flow = kzalloc(sizeof(*flow), GFP_KERNEL);
	if (!flow) {
		err = -ENOMEM;
		goto out_unlock;
	}

	flow->key = key;
	flow->priv = priv;
	flow->may_match_bcast = may_match_bcast;
	flow->chain_index = f->common.chain_index;
	flow->priority = f->common.prio;
	flow->mask_seq = f->mask_order;	/* 0 for nft */
	/* flower shares a mask between its filters. nft has one for each rule and frees it
	 * once the rule is offloaded.
	 */
	if (!otto_tc_rule_is_nft(rule))
		flow->mask = rule->match.mask;
	/* kzalloc() leaves this at 0, a valid counter id; -1 means "none". */
	flow->rule.packet_cntr = -1;
	INIT_LIST_HEAD(&flow->redirect);
	INIT_LIST_HEAD(&flow->vlan);

	err = rhashtable_insert_fast(&priv->tc_ht, &flow->node, tc_ht_params);
	if (err) {
		dev_err(priv->dev, "could not insert new rule\n");
		goto out_free;
	}

	err = otto_tc_add_flow(priv, f, flow, ingress_port);
	if (err)
		goto out_remove;

	if (flow->unmatched) {
		mutex_unlock(&priv->tc_flow_lock);
		return 0;
	}

	/* The driver finds the rules of a port by spn. In a LAG it is the same for all members */
	flow->rule.key.spn = ingress_port;
	if (priv->pie->spm_tells_lag_members) {
		flow->rule.spm = BIT_ULL(ingress_port);
		flow->rule.spm_m = BIT_ULL(ingress_port);
	} else if (priv->lagmembers & BIT_ULL(ingress_port)) {
		NL_SET_ERR_MSG_MOD(f->common.extack, "a rule cannot tell LAG members apart");
		err = -EOPNOTSUPP;
		goto out_remove;
	} else {
		flow->rule.mask.spn = priv->pie->spn_mask;
	}

	err = otto_tc_flow_ranges_check(priv, flow, f->common.extack);
	if (err)
		goto out_remove;

	if (!list_empty(&flow->redirect))
		otto_tc_redirect_set(priv, &flow->rule, otto_tc_redirect_forwards(priv, flow, 0));
	if (!list_empty(&flow->vlan))
		otto_tc_vlan_set(priv, flow, otto_tc_vlan_assigns(priv, flow, 0));

	/* Where the PIE rule ID is also the LOG table counter ID (RTL930x), the
	 * counter is implied by the rule: otto_tc_flow_install() sets it. That range
	 * is kept out of otto_stats_packet_cntr_alloc(), so the implied LOG entry
	 * cannot alias an L3 route PIE rule's counter.
	 * Elsewhere the rule logs into a counter of its own from the allocator.
	 */
	flow->rule.log_sel = true;
	if (!priv->pie->rule_id_is_log_counter) {
		flow->rule.packet_cntr = otto_stats_packet_cntr_alloc(priv);
		if (flow->rule.packet_cntr < 0) {
			NL_SET_ERR_MSG_MOD(f->common.extack, "all counters are in use");
			err = -ENOSPC;
			goto out_remove;
		}
		otto_tc_packet_cntr_clear(priv, flow->rule.packet_cntr);
		flow->rule.log_data = flow->rule.packet_cntr;
	}

	flow->rule.n_rows = otto_pie_rule_needs_pair(&flow->rule) ? 2 : 1;
	err = otto_tc_flow_place(priv, flow, f->common.extack);
	if (err)
		goto out_remove;

	if (flow->may_match_bcast)
		p->pie_bcast++;
	if (!list_empty(&flow->vlan) && !p->vlan_rules++)
		otto_tc_vlan_port_set(priv, ingress_port, true);
	dev_dbg(priv->dev, "using PIE rule counter %d\n", flow->rule.packet_cntr);
	p->pie_rules++;
	if (flow->mask)
		p->tc_rules++;

	mutex_unlock(&priv->tc_flow_lock);
	return 0;

out_remove:
	rhashtable_remove_fast(&priv->tc_ht, &flow->node, tc_ht_params);
	list_del(&flow->vlan);
	otto_tc_packet_cntr_put(priv, flow->rule.packet_cntr);
	otto_pie_range_put(priv, flow->rule.field_range_check_m);
	otto_tc_flow_mirror_put(priv, flow);
	if (flow->rule.meter_sel)
		otto_tc_meter_put(priv, flow);
	/* published in tc_ht above; a concurrent reader may still hold a ref */
	kfree_rcu(flow, rcu_head);
	goto out_err;
out_free:
	kfree(flow);
out_err:
	dev_err(priv->dev, "flower rule setup failed: %d\n", err);
out_unlock:
	mutex_unlock(&priv->tc_flow_lock);

	return err;
}

static int otto_tc_delete_flower(struct otto_dsa_priv *priv, int port,
				 struct flow_cls_offload *cls_flower)
{
	struct rtl83xx_flow_key key = { .cookie = cls_flower->cookie, .port = port };
	struct rtl83xx_flow *flow;
	int err;

	dev_dbg(priv->dev, "deleting flower rule\n");

	mutex_lock(&priv->tc_flow_lock);

	/* see otto_tc_configure_flower(): bail if teardown already ran */
	if (!priv->tc_initialized) {
		err = -ENODEV;
		goto out_unlock;
	}

	flow = rhashtable_lookup_fast(&priv->tc_ht, &key, tc_ht_params);
	if (!flow) {
		err = -ENOENT;
		goto out_unlock;
	}

	err = rhashtable_remove_fast(&priv->tc_ht, &flow->node, tc_ht_params);
	if (err)
		goto out_unlock;

	if (!flow->unmatched) {
		list_del(&flow->list);
		otto_tc_rows_set(priv, flow->rule.id, otto_pie_rule_rows(&flow->rule), NULL);
		otto_pie_rule_clear(priv, flow->rule.id, otto_pie_rule_rows(&flow->rule));
		priv->ports[flow->rule.key.spn].pie_rules--;
		if (flow->mask)
			priv->ports[flow->rule.key.spn].tc_rules--;
		if (flow->may_match_bcast)
			priv->ports[flow->rule.key.spn].pie_bcast--;
		if (!list_empty(&flow->vlan) && !--priv->ports[flow->rule.key.spn].vlan_rules)
			otto_tc_vlan_port_set(priv, flow->rule.key.spn, false);
		list_del(&flow->vlan);
		otto_tc_packet_cntr_put(priv, flow->rule.packet_cntr);
		otto_pie_range_put(priv, flow->rule.field_range_check_m);
		otto_tc_flow_mirror_put(priv, flow);
		if (flow->rule.meter_sel)
			otto_tc_meter_put(priv, flow);
	}

	kfree_rcu(flow, rcu_head);

out_unlock:
	mutex_unlock(&priv->tc_flow_lock);

	return err;
}

static int otto_tc_stats_flower(struct otto_dsa_priv *priv, int port,
				struct flow_cls_offload *cls_flower)
{
	struct rtl83xx_flow_key key = { .cookie = cls_flower->cookie, .port = port };
	u32 total_packets, new_packets = 0;
	struct rtl83xx_flow *flow;
	u64 lastused = 0;
	int err = 0;

	dev_dbg(priv->dev, "reading flower rule stats\n");

	mutex_lock(&priv->tc_flow_lock);

	/* see otto_tc_configure_flower(): bail if teardown already ran */
	if (!priv->tc_initialized) {
		err = -ENODEV;
		goto out_unlock;
	}

	flow = rhashtable_lookup_fast(&priv->tc_ht, &key, tc_ht_params);
	if (!flow) {
		err = -ENOENT;
		goto out_unlock;
	}

	/* tc_flow_lock keeps the flow alive for the duration of the sleeping
	 * counter read, so it is safe to dereference it here.
	 */
	if (flow->rule.packet_cntr >= 0) {
		mutex_lock(&priv->reg_mutex);
		total_packets = priv->stats->packet_cntr_read(priv, flow->rule.packet_cntr);
		mutex_unlock(&priv->reg_mutex);
		dev_dbg(priv->dev, "total packets: %u\n", total_packets);

		new_packets = total_packets - flow->rule.last_packet_cnt;
		flow->rule.last_packet_cnt = total_packets;

		/* The TC core keeps the largest time, and on 32 bit jiffies starts
		 * again at 0 five minutes after boot
		 */
		if (new_packets)
			lastused = get_jiffies_64();
	}

	/* We have no byte counter, report packets only */
	flow_stats_update(&cls_flower->stats, 0, new_packets, 0, lastused,
			  FLOW_ACTION_HW_STATS_IMMEDIATE);

out_unlock:
	mutex_unlock(&priv->tc_flow_lock);

	return err;
}

static int otto_tc_pie_cls_flower_add(struct otto_dsa_priv *priv, int port,
				      struct flow_cls_offload *cls, bool ingress)
{
	if (!ingress || !priv->pie->cls_flower)
		return -EOPNOTSUPP;

	/* No goto chain is offloaded, so in hardware a rule of another chain
	 * would see frames that never reach it in software.
	 */
	if (cls->common.chain_index) {
		NL_SET_ERR_MSG_MOD(cls->common.extack, "only chain 0 is offloaded");
		return -EOPNOTSUPP;
	}

	return otto_tc_configure_flower(priv, cls, port);
}

static int otto_tc_pie_cls_flower_del(struct otto_dsa_priv *priv, int port,
				      struct flow_cls_offload *cls, bool ingress)
{
	if (!ingress || !priv->pie->cls_flower)
		return -ENOENT;

	return otto_tc_delete_flower(priv, port, cls);
}

static int otto_tc_pie_cls_flower_stats(struct otto_dsa_priv *priv, int port,
					struct flow_cls_offload *cls, bool ingress)
{
	if (!ingress || !priv->pie->cls_flower)
		return -ENOENT;

	return otto_tc_stats_flower(priv, port, cls);
}

static const struct flow_action_entry *
otto_tc_rate_policy_extract(struct flow_cls_offload *cls)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);

	/* only simple rules with a single action are supported */
	if (!flow_offload_has_one_action(&rule->action))
		return NULL;

	/* Anything that is not a policer is offloaded to PIE. Bail out before
	 * flow_action_basic_hw_stats_check() so it does not stamp a "HW stats
	 * type unsupported" extack onto a rule the PIE path accepts.
	 */
	if (rule->action.entries[0].id != FLOW_ACTION_POLICE)
		return NULL;

	if (!flow_action_basic_hw_stats_check(&rule->action, cls->common.extack))
		return NULL;

	return &rule->action.entries[0];
}

static bool otto_tc_flower_uses_only(struct flow_cls_offload *cls, u64 keys)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_match_control control;
	struct flow_match_basic basic;

	if (cls->common.chain_index || cls->common.protocol != htons(ETH_P_ALL))
		return false;

	keys |= BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) | BIT_ULL(FLOW_DISSECTOR_KEY_BASIC);
	if (rule->match.dissector->used_keys & ~keys)
		return false;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		flow_rule_match_basic(rule, &basic);
		if (basic.mask->n_proto || basic.mask->ip_proto)
			return false;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		flow_rule_match_control(rule, &control);
		if (control.mask->addr_type || control.mask->flags)
			return false;
	}

	return true;
}

static bool otto_tc_flower_is_bcast_storm(struct flow_cls_offload *cls,
					  const struct flow_action_entry *act)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_match_eth_addrs eth;

	if (!act || !act->police.rate_pkt_ps || act->police.rate_bytes_ps ||
	    act->police.avrate || act->police.mtu != U32_MAX ||
	    act->police.exceed.act_id != FLOW_ACTION_DROP ||
	    act->police.notexceed.act_id != FLOW_ACTION_ACCEPT)
		return false;

	if (!otto_tc_flower_uses_only(cls, BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS)) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS))
		return false;

	flow_rule_match_eth_addrs(rule, &eth);

	return is_zero_ether_addr(eth.mask->src) && is_broadcast_ether_addr(eth.key->dst) &&
	       is_broadcast_ether_addr(eth.mask->dst);
}

static bool otto_tc_port_rate_police_validate(const struct flow_action_entry *act)
{
	if (!act)
		return false;

	/* only allow action which just limit rate with by dropping packets */
	if (act->id != FLOW_ACTION_POLICE)
		return false;

	if (act->police.rate_pkt_ps > 0)
		return false;

	if (act->police.exceed.act_id != FLOW_ACTION_DROP)
		return false;

	if (act->police.notexceed.act_id != FLOW_ACTION_ACCEPT)
		return false;

	return true;
}

static u32 otto_tc_838x_meter_ctrl(int meter)
{
	return meter < 32 ? RTL838X_METER_CTRL_LO(meter) : RTL838X_METER_CTRL_HI(meter);
}

static int otto_tc_838x_meter_parse(const struct flow_action_entry *act,
				    struct otto_meter_cfg *cfg, struct netlink_ext_ack *extack)
{
	u64 rate, rate_max, burst;

	cfg->pkt = !!act->police.rate_pkt_ps;
	if (cfg->pkt) {
		rate = act->police.rate_pkt_ps;
		rate_max = FIELD_MAX(RTL838X_METER_CTRL_RATE);
		burst = act->police.burst_pkt;
	} else {
		rate = div_u64(act->police.rate_bytes_ps, OTTO_TC_POLICER_RATE_UNIT);
		rate_max = RTL838X_METER_BYTE_RATE_MAX;
		burst = act->police.burst / RTL838X_METER_BYTE_BURST_UNIT;
	}

	if (!rate || rate > rate_max || !burst || burst > RTL838X_METER_BURST_MAX) {
		NL_SET_ERR_MSG_MOD(extack, "police: rate or burst out of range");
		return -EINVAL;
	}

	cfg->rate = rate;
	cfg->burst = burst;

	return 0;
}

static int otto_tc_838x_meter_set(struct otto_dsa_priv *priv, int meter,
				  const struct otto_meter_cfg *cfg, int slot)
{
	u32 val = FIELD_PREP(RTL838X_METER_CTRL_RATE, cfg->rate) | RTL838X_METER_CTRL_ENABLE;
	u32 thr = cfg->pkt ? RTL838X_METER_PKT_LB_THR_CTRL : RTL838X_METER_BYTE_LB_THR_CTRL;
	int shift = slot * 16, err;

	/* two threshold groups per unit are shared by all meters */
	err = regmap_update_bits(priv->map, thr, RTL838X_METER_BURST_MAX << shift,
				 cfg->burst << shift);
	if (err)
		return err;

	if (cfg->pkt)
		val |= RTL838X_METER_CTRL_PKT_MODE;
	if (slot)
		val |= RTL838X_METER_CTRL_THRGRP;

	return regmap_write(priv->map, otto_tc_838x_meter_ctrl(meter), val);
}

static void otto_tc_838x_meter_clear(struct otto_dsa_priv *priv, int meter)
{
	/* with DROP set a metered rule drops every frame */
	regmap_write(priv->map, otto_tc_838x_meter_ctrl(meter), RTL838X_METER_CTRL_DROP);
}

static int otto_tc_930x_port_rate_police_add(struct dsa_switch *ds, int port,
					     const struct flow_action_entry *act, bool ingress)
{
	struct otto_dsa_priv *priv = ds->priv;
	u32 burst;
	u64 rate;
	u32 addr;
	int err;

	/* rate has unit 16000 bit */
	rate = div_u64(act->police.rate_bytes_ps, 2000);
	rate = min_t(u64, rate, RTL93XX_BANDWIDTH_CTRL_RATE_MAX);
	rate |= RTL93XX_BANDWIDTH_CTRL_ENABLE;

	if (ingress)
		addr = RTL930X_BANDWIDTH_CTRL_INGRESS(port);
	else
		addr = RTL930X_BANDWIDTH_CTRL_EGRESS(port);

	if (ingress) {
		burst = min_t(u32, act->police.burst, RTL930X_BANDWIDTH_CTRL_INGRESS_BURST_MAX);

		/* the linux kernel only provides a single burst value. But the
		 * realtek HW needs two. And to get flow control correctly
		 * working, the realtek default ratio of 1:2 seems to work
		 * reasonable well
		 */
		err = regmap_write(priv->map, RTL930X_BANDWIDTH_CTRL_INGRESS_BURST_HIGH_ON(port),
				   burst);
		if (err)
			return err;
		err = regmap_write(priv->map, RTL930X_BANDWIDTH_CTRL_INGRESS_BURST_HIGH_OFF(port),
				   burst / 2);
		if (err)
			return err;

		/* Enable ingress bandwidth flow control to improve TCP throughput and avoid
		 * the drops behavior of the RTL930x ingress rate limiter which seem to not
		 * play well with any congestion control algorithm
		 */
		err = regmap_write_bits(priv->map, RTL930X_INGRESS_FC_CTRL(port),
					RTL930X_INGRESS_FC_CTRL_EN(port),
					RTL930X_INGRESS_FC_CTRL_EN(port));
		if (err)
			return err;
	} else {
		/* the bucket is 16 bit wide and has to hold the burst and one frame */
		burst = min_t(u32, act->police.burst, U16_MAX - priv->mac->max_frame);

		err = regmap_write(priv->map, addr + 4, burst);
		if (err)
			return err;
	}

	return regmap_write(priv->map, addr, rate);
}

static int otto_tc_930x_port_rate_police_del(struct dsa_switch *ds, int port,
					     struct flow_cls_offload *cls, bool ingress)
{
	struct otto_dsa_priv *priv = ds->priv;
	u32 addr;
	int err;

	if (ingress)
		addr = RTL930X_BANDWIDTH_CTRL_INGRESS(port);
	else
		addr = RTL930X_BANDWIDTH_CTRL_EGRESS(port);

	err = regmap_write_bits(priv->map, addr, RTL93XX_BANDWIDTH_CTRL_ENABLE, 0);
	if (err)
		return err;

	if (ingress)
		return regmap_write_bits(priv->map, RTL930X_INGRESS_FC_CTRL(port),
					 RTL930X_INGRESS_FC_CTRL_EN(port), 0);

	return 0;
}

/* WFQ needs the leaky bucket of the port, so its shaper is switched off by the highest rate.
 * Bit n of SCHED_LB_CTRL enables the leaky bucket of queue n.
 */
static int otto_tc_838x_egress_shaper_set(struct otto_dsa_priv *priv, int port, int queue,
					  u64 rate_bytes_ps, u32 burst)
{
	u64 rate = div_u64(rate_bytes_ps, 2000);
	int err;

	if (rate_bytes_ps && !rate)
		return -EINVAL;

	rate = min_t(u64, rate, RTL838X_SCHED_P_EGR_RATE_MAX);

	if (queue < 0)
		return regmap_write(priv->map, RTL838X_SCHED_P_EGR_RATE_CTRL(port),
				    rate ?: RTL838X_SCHED_P_EGR_RATE_MAX);

	if (!rate)
		return regmap_clear_bits(priv->map, RTL838X_SCHED_LB_CTRL(port), BIT(queue));

	err = regmap_write(priv->map, RTL838X_SCHED_Q_EGR_RATE_CTRL(port, queue), rate);
	if (err)
		return err;

	return regmap_set_bits(priv->map, RTL838X_SCHED_LB_CTRL(port), BIT(queue));
}

/* A queue below 0 is the shaper of the whole port and a rate of 0 switches the shaper off */
static int otto_tc_930x_egress_shaper_set(struct otto_dsa_priv *priv, int port, int queue,
					  u64 rate_bytes_ps, u32 burst)
{
	u64 rate = div_u64(rate_bytes_ps, 2000);
	u32 addr, lb_ctrl;

	if (queue < 0)
		addr = RTL930X_BANDWIDTH_CTRL_EGRESS(port);
	else if (port < 24)
		addr = RTL930X_BANDWIDTH_CTRL_QUEUE_SET0(port, queue);
	else
		addr = RTL930X_BANDWIDTH_CTRL_QUEUE_SET1(port, queue);

	if (!rate_bytes_ps)
		return regmap_clear_bits(priv->map, addr, RTL93XX_BANDWIDTH_CTRL_ENABLE);

	/* the 16 bit bucket has to hold the burst and one frame, which tc_max_burst leaves room
	 * for, and the burst at least three of the tokens the bucket is refilled with
	 */
	regmap_read(priv->map, RTL930X_EGBW_LB_CTRL, &lb_ctrl);
	if (!rate || burst < 3 * FIELD_GET(RTL930X_EGBW_LB_CTRL_TOKEN, lb_ctrl))
		return -EINVAL;

	rate = min_t(u64, rate, RTL93XX_BANDWIDTH_CTRL_RATE_MAX);

	regmap_write(priv->map, addr + 4, burst);
	regmap_write(priv->map, addr, rate | RTL93XX_BANDWIDTH_CTRL_ENABLE);

	return 0;
}

/* The first word of a table entry holds its highest bits */
static void otto_tc_931x_q_bw_set(u32 *entry, int lsb, int bits, u32 val)
{
	for (int bit = 0; bit < bits; bit++) {
		u32 *word = &entry[RTL931X_EGR_Q_BW_WORDS - 1 - (lsb + bit) / 32];
		u32 mask = BIT((lsb + bit) % 32);

		*word = (*word & ~mask) | (val & BIT(bit) ? mask : 0);
	}
}

static int otto_tc_931x_egress_shaper_set(struct otto_dsa_priv *priv, int port, int queue,
					  u64 rate_bytes_ps, u32 burst)
{
	u32 addr = RTL931X_BANDWIDTH_CTRL_EGRESS(port);
	u64 rate = div_u64(rate_bytes_ps, 2000);
	u32 entry[RTL931X_EGR_Q_BW_WORDS];
	u32 lb_ctrl;
	int ret;

	if (rate_bytes_ps) {
		regmap_read(priv->map, RTL931X_EGBW_LB_CTRL, &lb_ctrl);
		if (!rate || burst < 8 * FIELD_GET(RTL931X_EGBW_LB_CTRL_TOKEN, lb_ctrl))
			return -EINVAL;

		rate = min_t(u64, rate, RTL93XX_BANDWIDTH_CTRL_RATE_MAX);
	}

	if (queue < 0) {
		if (!rate_bytes_ps)
			return regmap_clear_bits(priv->map, addr, RTL93XX_BANDWIDTH_CTRL_ENABLE);

		regmap_write(priv->map, addr + 4, burst);
		return regmap_write(priv->map, addr, rate | RTL93XX_BANDWIDTH_CTRL_ENABLE);
	}

	ret = otto_table_read(RTL9310_TBL_EGR_Q_BW, port, &entry);
	if (ret)
		return ret;

	if (rate_bytes_ps) {
		otto_tc_931x_q_bw_set(entry, RTL931X_EGR_Q_BW_RATE(queue),
				      RTL931X_EGR_Q_BW_RATE_BITS, rate);
		otto_tc_931x_q_bw_set(entry, RTL931X_EGR_Q_BW_BURST(queue),
				      RTL931X_EGR_Q_BW_BURST_BITS, burst);
	}

	otto_tc_931x_q_bw_set(entry, RTL931X_EGR_Q_BW_ENABLE(queue), 1, !!rate_bytes_ps);

	return otto_table_write(RTL9310_TBL_EGR_Q_BW, port, &entry);
}

static int otto_tc_931x_port_rate_police_add(struct dsa_switch *ds, int port,
					     const struct flow_action_entry *act, bool ingress)
{
	struct otto_dsa_priv *priv = ds->priv;
	u32 burst;
	u64 rate;
	u32 addr;
	int err;

	/* rate has unit 16000 bit */
	rate = div_u64(act->police.rate_bytes_ps, 2000);
	rate = min_t(u64, rate, RTL93XX_BANDWIDTH_CTRL_RATE_MAX);
	rate |= RTL93XX_BANDWIDTH_CTRL_ENABLE;

	burst = min_t(u32, act->police.burst, RTL931X_BANDWIDTH_CTRL_MAX_BURST);

	if (ingress)
		addr = RTL931X_BANDWIDTH_CTRL_INGRESS(port);
	else
		addr = RTL931X_BANDWIDTH_CTRL_EGRESS(port);

	err = regmap_write(priv->map, addr + 4, burst);
	if (err)
		return err;

	return regmap_write(priv->map, addr, rate);
}

static int otto_tc_931x_port_rate_police_del(struct dsa_switch *ds, int port,
					     struct flow_cls_offload *cls, bool ingress)
{
	struct otto_dsa_priv *priv = ds->priv;
	u32 addr;

	if (ingress)
		addr = RTL931X_BANDWIDTH_CTRL_INGRESS(port);
	else
		addr = RTL931X_BANDWIDTH_CTRL_EGRESS(port);

	return regmap_write_bits(priv->map, addr, RTL93XX_BANDWIDTH_CTRL_ENABLE, 0);
}

static void otto_tc_qdisc_stats(struct otto_dsa_priv *priv, int port, int queue,
				struct otto_dsa_qdisc_stats *base,
				struct tc_qopt_offload_stats *stats, bool overlimits)
{
	struct net_device *user = dsa_to_port(priv->ds, port)->user;
	u64 drops = 0, bytes = base->tx_bytes, packets = base->tx_packets;
	struct otto_dsa_port *pp = &priv->ports[port];
	struct rtnl_link_stats64 hw, sw;
	struct Qdisc *root;

	if (priv->qos->queue_drops_update)
		priv->qos->queue_drops_update(priv, port);
	for (int q = 0; q < MAX_PRIOS; q++)
		if (queue < 0 || q == queue)
			drops += pp->queues[q].drops;

	if (queue < 0) {
		otto_stats_get64(priv->ds, port, &hw);
		dev_get_tstats64(user, &sw);
		bytes = hw.tx_bytes - sw.tx_bytes;
		packets = hw.tx_packets - sw.tx_packets;
	}

	if (stats) {
		if ((s64)(bytes - base->tx_bytes) < 0 || (s64)(packets - base->tx_packets) < 0) {
			bytes = base->tx_bytes;
			packets = base->tx_packets;
		}

		/* the kernel updates these counters under the lock of the root qdisc */
		root = rtnl_dereference(netdev_get_tx_queue(user, 0)->qdisc_sleeping);
		spin_lock_bh(qdisc_lock(root));
		stats->qstats->drops += drops - base->drops;
		if (overlimits)
			stats->qstats->overlimits += drops - base->drops;
		_bstats_update(stats->bstats, bytes - base->tx_bytes, packets - base->tx_packets);
		spin_unlock_bh(qdisc_lock(root));
	}

	base->drops = drops;
	base->tx_bytes = bytes;
	base->tx_packets = packets;
}

static void otto_tc_drops_track(struct otto_dsa_priv *priv, int port)
{
	struct otto_dsa_port *pp = &priv->ports[port];
	bool track = pp->tbf.offloaded || pp->red.offloaded || pp->ets_offloaded;

	if (!priv->qos->queue_drops_update)
		return;

	for (int queue = 0; queue < MAX_PRIOS; queue++)
		track |= pp->queue_tbf[queue].offloaded || pp->queue_red[queue].offloaded;

	if (track)
		priv->drops_ports |= BIT_ULL(port);
	else
		priv->drops_ports &= ~BIT_ULL(port);

	if (priv->drops_ports)
		queue_delayed_work(priv->wq, &priv->drops_work, OTTO_TC_DROPS_POLL_INTERVAL);
}

static void otto_tc_tbf_apply(struct otto_dsa_priv *priv, int port, int queue, bool allowed)
{
	struct otto_dsa_port *pp = &priv->ports[port];
	struct otto_dsa_tbf *tbf = queue < 0 ? &pp->tbf : &pp->queue_tbf[queue];
	bool offload = allowed && tbf->handle && tbf->rate_bytes_ps && !tbf->child;

	if (offload)
		offload = !priv->tc->egress_shaper_set(priv, port, queue, tbf->rate_bytes_ps,
							 tbf->burst);
	if (!offload && tbf->offloaded)
		priv->tc->egress_shaper_set(priv, port, queue, 0, 0);
	if (offload && !tbf->offloaded)
		otto_tc_qdisc_stats(priv, port, queue, &tbf->stats, NULL, false);

	tbf->offloaded = offload;
	otto_tc_drops_track(priv, port);
}

static bool otto_tc_flower_is_sample(struct flow_cls_offload *cls)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);

	return flow_offload_has_one_action(&rule->action) &&
	       rule->action.entries[0].id == FLOW_ACTION_SAMPLE;
}

static int otto_tc_sflow_port_sample_set(struct otto_dsa_priv *priv, int port, u32 rate)
{
	return regmap_update_bits(priv->map, RTL93XX_SFLOW_PORT_CTRL(priv->tc->sflow_ctrl, port),
				  RTL93XX_SFLOW_PORT_RATE_INGRESS, rate);
}

static int otto_tc_sample_add(struct otto_dsa_priv *priv, int port,
			      struct flow_cls_offload *cls, bool ingress)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	const struct flow_action_entry *act = &rule->action.entries[0];
	struct otto_dsa_port *p = &priv->ports[port];
	int err;

	if (!IS_REACHABLE(CONFIG_PSAMPLE) || !priv->tc->port_sample_set) {
		NL_SET_ERR_MSG_MOD(cls->common.extack, "sample not supported on this switch");
		return -EOPNOTSUPP;
	}

	if (!ingress || !cls->common.skip_sw || !otto_tc_flower_uses_only(cls, 0)) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "sample: only at ingress, with skip_sw and without a match");
		return -EOPNOTSUPP;
	}

	if (!flow_action_basic_hw_stats_check(&rule->action, cls->common.extack))
		return -EOPNOTSUPP;

	if (!IS_BUILTIN(CONFIG_NET_DSA_RTL83XX) || !IS_BUILTIN(CONFIG_NET_RTL838X)) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "sampling needs the switch and ethernet drivers built in");
		return -EOPNOTSUPP;
	}

	if (act->sample.rate > FIELD_MAX(RTL93XX_SFLOW_PORT_RATE_INGRESS)) {
		NL_SET_ERR_MSG_MOD(cls->common.extack, "the rate can be at most 65535");
		return -EOPNOTSUPP;
	}

	guard(mutex)(&priv->tc_flow_lock);
	guard(mutex)(&priv->reg_mutex);

	if (p->sample_cookie) {
		NL_SET_ERR_MSG_MOD(cls->common.extack, "the port has a sample rule already");
		return -EBUSY;
	}

	if (p->pie_rules || p->rate_police_ingress || p->ingress_mirrors || p->storm_bcast) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "another rule of the port acts on its frames");
		return -EBUSY;
	}

	err = priv->tc->port_sample_set(priv, port, act->sample.rate);
	if (err == -ENOSPC)
		NL_SET_ERR_MSG_MOD(cls->common.extack, "all four mirror groups are in use");
	if (err)
		return err;

	psample_group_take(act->sample.psample_group);
	p->sample_rate = act->sample.rate;
	p->sample_trunc = act->sample.truncate ? act->sample.trunc_size : U32_MAX;
	p->sample_user_cookie_len = 0;
	if (act->user_cookie) {
		memcpy(p->sample_user_cookie, act->user_cookie->cookie,
		       act->user_cookie->cookie_len);
		p->sample_user_cookie_len = act->user_cookie->cookie_len;
	}
	p->sample_cookie = cls->cookie;
	rcu_assign_pointer(p->sample_group, act->sample.psample_group);

	return 0;
}

static int otto_tc_sample_del(struct otto_dsa_priv *priv, int port,
			      struct flow_cls_offload *cls)
{
	struct otto_dsa_port *p = &priv->ports[port];
	struct psample_group *group;

	if (!IS_REACHABLE(CONFIG_PSAMPLE))
		return -ENOENT;

	scoped_guard(mutex, &priv->tc_flow_lock) {
		guard(mutex)(&priv->reg_mutex);

		if (p->sample_cookie != cls->cookie)
			return -ENOENT;

		priv->tc->port_sample_set(priv, port, 0);
		group = rcu_replace_pointer(p->sample_group, NULL,
					    lockdep_is_held(&priv->reg_mutex));
		p->sample_cookie = 0;
	}

	synchronize_rcu();
	psample_group_put(group);

	return 0;
}

void otto_tc_sample_rx(struct net_device *conduit, int port, struct sk_buff *skb)
{
	struct dsa_port *cpu_dp = conduit->dsa_ptr;
	struct psample_metadata md = {};
	struct psample_group *group;
	struct otto_dsa_priv *priv;
	struct otto_dsa_port *p;
	u16 vlan_tci;

	if (!IS_REACHABLE(CONFIG_PSAMPLE) || !cpu_dp)
		return;

	priv = cpu_dp->ds->priv;
	if (port >= priv->r->cpu_port)
		return;

	p = &priv->ports[port];

	guard(rcu)();

	group = rcu_dereference(p->sample_group);
	if (!group || !p->dp || !p->dp->user)
		return;

	md.trunc_size = p->sample_trunc;
	md.in_ifindex = p->dp->user->ifindex;
	if (p->sample_user_cookie_len) {
		md.user_cookie = p->sample_user_cookie;
		md.user_cookie_len = p->sample_user_cookie_len;
	}
	skb->protocol = eth_type_trans(skb, p->dp->user);
	skb_push(skb, ETH_HLEN);
	if (eth_type_vlan(skb->protocol) && __skb_vlan_pop(skb, &vlan_tci))
		return;
	psample_sample_packet(group, skb, p->sample_rate, &md);
}

static int otto_tc_storm_bcast_add(struct otto_dsa_priv *priv, int port,
				   struct flow_cls_offload *cls,
				   const struct flow_action_entry *act)
{
	struct otto_dsa_port *p = &priv->ports[port];
	u32 burst = act->police.burst_pkt;
	struct dsa_port *dp;
	u64 rate;
	int err;

	rate = div_u64(min_t(u64, act->police.rate_pkt_ps, U32_MAX) * 1000,
		       priv->storm->milli_pkts);
	if (!rate || rate > priv->storm->max_rate) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "the rate is outside the range of the broadcast limiter");
		return -EOPNOTSUPP;
	}

	if (!burst || burst > priv->storm->max_burst) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "the burst is outside the range of the broadcast limiter");
		return -EOPNOTSUPP;
	}

	guard(mutex)(&priv->tc_flow_lock);
	guard(mutex)(&priv->reg_mutex);

	if (p->storm_bcast || p->pie_bcast || p->rate_police_ingress || p->ingress_mirrors ||
	    p->sample_cookie) {
		NL_SET_ERR_MSG_MOD(cls->common.extack,
				   "another rule of the port acts on broadcast frames");
		return -EBUSY;
	}

	dsa_switch_for_each_user_port(dp, priv->ds) {
		struct otto_dsa_port *other = &priv->ports[dp->index];

		if (other->storm_bcast && other->storm_bcast_police == act->hw_index) {
			NL_SET_ERR_MSG_MOD(cls->common.extack,
					   "the police action is shared with another port");
			return -EBUSY;
		}

		if (other->storm_bcast && priv->storm->shared_burst &&
		    other->storm_bcast_burst != burst) {
			NL_SET_ERR_MSG_MOD(cls->common.extack,
					   "all ports share one burst, another port has another");
			return -EBUSY;
		}
	}

	err = priv->storm->bcast_set(priv, port, rate, burst);
	if (!err) {
		p->storm_bcast = cls->cookie;
		p->storm_bcast_police = act->hw_index;
		p->storm_bcast_burst = burst;
	}

	return err;
}

static int otto_tc_storm_bcast_del(struct otto_dsa_priv *priv, int port,
				   struct flow_cls_offload *cls)
{
	struct otto_dsa_port *p = &priv->ports[port];
	int err;

	guard(mutex)(&priv->tc_flow_lock);
	guard(mutex)(&priv->reg_mutex);

	if (p->storm_bcast != cls->cookie)
		return -ENOENT;

	err = priv->storm->bcast_set(priv, port, 0, 0);
	if (!err)
		p->storm_bcast = 0;

	return err;
}

/* The burst is one threshold for all ports. It is left as it is: as measured on RTL8380M the
 * bucket never holds less than about 52 kB, and a threshold below 256 blocks the port.
 */
static int otto_tc_838x_port_policer_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst)
{
	int err;

	if (!rate)
		return regmap_clear_bits(priv->map, RTL838X_IGR_BWCTRL_LB_CTRL(port),
					 RTL838X_IGR_BWCTRL_LB_CTRL_P_LB_EN);

	err = regmap_write(priv->map, RTL838X_IGR_BWCTRL_PORT_RATE_CTRL(port), rate);
	if (err)
		return err;

	return regmap_set_bits(priv->map, RTL838X_IGR_BWCTRL_LB_CTRL(port),
			       RTL838X_IGR_BWCTRL_LB_CTRL_P_LB_EN);
}

/* RTL93xx set the limiter for a flower rule without a key already. Both get the same one */
static int otto_tc_93xx_port_policer_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst)
{
	struct flow_action_entry act = {
		.police.rate_bytes_ps = (u64)rate * OTTO_TC_POLICER_RATE_UNIT,
		.police.burst = burst,
	};

	if (!rate)
		return priv->tc->port_rate_police_del(priv->ds, port, NULL, true);

	return priv->tc->port_rate_police_add(priv->ds, port, &act, true);
}

/* matchall with a police action. The limiter counts all frames of the port, and next to it the
 * switch applies every other rule, where software stops at the first one that matches.
 */
int otto_tc_port_policer_add(struct dsa_switch *ds, int port,
			     const struct flow_action_police *police,
			     struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_dsa_port *p = &priv->ports[port];
	u64 rate;
	int err;

	if (police->exceed.act_id != FLOW_ACTION_DROP ||
	    (police->notexceed.act_id != FLOW_ACTION_ACCEPT &&
	     police->notexceed.act_id != FLOW_ACTION_PIPE)) {
		NL_SET_ERR_MSG_MOD(extack, "the limiter only drops what exceeds the rate");
		return -EOPNOTSUPP;
	}

	if (police->rate_pkt_ps || police->peakrate_bytes_ps || police->avrate ||
	    police->overhead) {
		NL_SET_ERR_MSG_MOD(extack, "the limiter only knows a rate in bytes");
		return -EOPNOTSUPP;
	}

	err = otto_tc_police_mtu_check(priv, port, police->mtu, extack);
	if (err)
		return err;

	rate = div_u64(police->rate_bytes_ps, OTTO_TC_POLICER_RATE_UNIT);
	if (!rate || rate > priv->tc->max_policer_rate) {
		NL_SET_ERR_MSG_MOD(extack, "the port has no limiter for this rate");
		return -EOPNOTSUPP;
	}

	if (priv->tc->max_policer_burst && police->burst > priv->tc->max_policer_burst) {
		NL_SET_ERR_MSG_MOD(extack, "the limiter cannot hold this burst");
		return -EOPNOTSUPP;
	}

	guard(mutex)(&priv->tc_flow_lock);
	guard(mutex)(&priv->reg_mutex);

	if (p->rate_police_ingress || p->storm_bcast || p->pie_rules || p->ingress_mirrors ||
	    p->sample_cookie) {
		NL_SET_ERR_MSG_MOD(extack, "the port has another ingress rule");
		return -EBUSY;
	}

	err = priv->tc->port_policer_set(priv, port, rate, police->burst);
	if (err)
		priv->tc->port_policer_set(priv, port, 0, 0);
	else
		p->rate_police_ingress = OTTO_TC_POLICER_MATCHALL;

	return err;
}

void otto_tc_port_policer_del(struct dsa_switch *ds, int port)
{
	struct otto_dsa_priv *priv = ds->priv;

	guard(mutex)(&priv->tc_flow_lock);
	guard(mutex)(&priv->reg_mutex);

	priv->tc->port_policer_set(priv, port, 0, 0);
	priv->ports[port].rate_police_ingress = 0;
}

int otto_tc_cls_flower_add(struct dsa_switch *ds, int port,
			   struct flow_cls_offload *cls, bool ingress)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_dsa_port *p = &priv->ports[port];
	const struct flow_action_entry *act;
	int ret;

	if (otto_tc_flower_is_sample(cls))
		return otto_tc_sample_add(priv, port, cls, ingress);

	/* a single rate/bandwidth limiter action on all frames is handled as port policing */
	act = otto_tc_rate_policy_extract(cls);

	if (ingress && priv->storm && otto_tc_flower_is_bcast_storm(cls, act))
		return otto_tc_storm_bcast_add(priv, port, cls, act);

	/* everything else is offloaded to the PIE engine */
	if (!otto_tc_port_rate_police_validate(act) || !otto_tc_flower_uses_only(cls, 0))
		return otto_tc_pie_cls_flower_add(priv, port, cls, ingress);

	if (!priv->tc->port_rate_police_add)
		return -EOPNOTSUPP;

	mutex_lock(&priv->reg_mutex);

	/* only allow one offloaded police for ingress/egress */
	if (ingress && p->rate_police_ingress) {
		ret = -EOPNOTSUPP;
		goto unlock;
	}

	if (ingress && p->sample_cookie) {
		NL_SET_ERR_MSG_MOD(cls->common.extack, "the port samples its frames");
		ret = -EBUSY;
		goto unlock;
	}

	if (ingress && p->storm_bcast) {
		NL_SET_ERR_MSG_MOD(cls->common.extack, "the port polices broadcast frames");
		ret = -EBUSY;
		goto unlock;
	}

	if (!ingress && (p->rate_police_egress || p->tbf.handle)) {
		ret = -EOPNOTSUPP;
		goto unlock;
	}

	ret = priv->tc->port_rate_police_add(ds, port, act, ingress);
	if (ret < 0)
		goto unlock;

	if (ingress)
		p->rate_police_ingress = cls->cookie;
	else
		p->rate_police_egress = cls->cookie;

unlock:
	mutex_unlock(&priv->reg_mutex);

	return ret;
}

int otto_tc_cls_flower_del(struct dsa_switch *ds, int port,
			   struct flow_cls_offload *cls, bool ingress)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_dsa_port *p = &priv->ports[port];
	int ret;

	/* PIE flower rules are ingress only. Try to remove a PIE rule first;
	 * if none exists for this cookie, fall back to port rate policing.
	 */
	if (ingress) {
		ret = otto_tc_pie_cls_flower_del(priv, port, cls, ingress);
		if (ret != -ENOENT)
			return ret;

		ret = otto_tc_sample_del(priv, port, cls);
		if (ret != -ENOENT)
			return ret;
	}

	if (ingress && priv->storm) {
		ret = otto_tc_storm_bcast_del(priv, port, cls);
		if (ret != -ENOENT)
			return ret;
	}

	if (!priv->tc->port_rate_police_del)
		return -EOPNOTSUPP;

	mutex_lock(&priv->reg_mutex);

	if ((ingress ? p->rate_police_ingress : p->rate_police_egress) != cls->cookie) {
		ret = -ENOENT;
		goto unlock;
	}

	ret = priv->tc->port_rate_police_del(ds, port, cls, ingress);
	if (ret < 0)
		goto unlock;

	if (ingress) {
		p->rate_police_ingress = 0;
	} else {
		p->rate_police_egress = 0;
		otto_tc_tbf_apply(priv, port, -1, true);
	}

unlock:
	mutex_unlock(&priv->reg_mutex);

	return ret;
}

int otto_tc_cls_flower_stats(struct dsa_switch *ds, int port,
			     struct flow_cls_offload *cls, bool ingress)
{
	struct otto_dsa_priv *priv = ds->priv;
	int ret;

	/* only PIE flower rules provide per-rule statistics, and only ingress */
	if (!ingress)
		return 0;

	ret = otto_tc_pie_cls_flower_stats(priv, port, cls, ingress);
	if (ret == -ENOENT)
		return 0;

	return ret;
}

static bool otto_tc_red_usable(const struct otto_dsa_red *red)
{
	return red->handle && !red->params.is_ecn && !red->child &&
	       red->params.limit >= red->params.max;
}

static void otto_tc_red_apply(struct otto_dsa_priv *priv, int port, bool queues)
{
	const struct tc_red_qopt_offload_params *params[MAX_PRIOS] = {};
	struct otto_dsa_port *pp = &priv->ports[port];
	bool root = otto_tc_red_usable(&pp->red);
	int ret;

	if (!priv->qos->red_set)
		return;

	for (int queue = 0; queue < MAX_PRIOS; queue++) {
		if (root)
			params[queue] = &pp->red.params;
		else if (queues && otto_tc_red_usable(&pp->queue_red[queue]))
			params[queue] = &pp->queue_red[queue].params;
	}

	ret = priv->qos->red_set(priv, port, params);

	if (root && !ret && !pp->red.offloaded)
		otto_tc_qdisc_stats(priv, port, -1, &pp->red.stats, NULL, true);
	pp->red.offloaded = root && !ret;

	for (int queue = 0; queue < MAX_PRIOS; queue++) {
		struct otto_dsa_red *red = &pp->queue_red[queue];
		bool offloaded = !root && params[queue] && !ret;

		if (offloaded && !red->offloaded)
			otto_tc_qdisc_stats(priv, port, queue, &red->stats, NULL, true);
		red->offloaded = offloaded;
	}

	otto_tc_drops_track(priv, port);
}

static bool otto_tc_ets_offloaded(struct otto_dsa_port *pp)
{
	if (!pp->ets_offloadable || pp->ets_children)
		return false;

	for (int queue = 0; queue < MAX_PRIOS; queue++)
		if ((pp->queue_tbf[queue].handle && !pp->queue_tbf[queue].offloaded) ||
		    (pp->queue_red[queue].handle && !pp->queue_red[queue].offloaded))
			return false;

	return true;
}

static void otto_tc_ets_apply(struct otto_dsa_priv *priv, int port)
{
	struct otto_dsa_port *pp = &priv->ports[port];
	bool offload = pp->ets_offloadable && !pp->ets_children;

	for (int queue = 0; queue < MAX_PRIOS; queue++)
		otto_tc_tbf_apply(priv, port, queue, offload);
	otto_tc_red_apply(priv, port, offload);

	offload = otto_tc_ets_offloaded(pp);
	if (!offload)
		otto_tc_red_apply(priv, port, false);

	for (int queue = 0; queue < MAX_PRIOS; queue++) {
		if (!offload)
			otto_tc_tbf_apply(priv, port, queue, false);
		else if (pp->queues[queue].ets_weight)
			priv->qos->queue_sched_set(priv, port, queue,
						   pp->queues[queue].ets_weight, false);
		else
			priv->qos->queue_sched_set(priv, port, queue, 1, true);

		if (offload && (priv->red_ports & BIT_ULL(port)) && !pp->red.offloaded &&
		    !pp->queue_red[queue].offloaded)
			dev_warn_once(priv->dev,
				      "port %d: queues without RED may drop bursts earlier\n",
				      port);
	}

	if (!offload)
		otto_qos_queue_sched_reset(priv, port);

	if (offload && !pp->ets_offloaded)
		otto_tc_qdisc_stats(priv, port, -1, &pp->ets_stats, NULL, false);
	pp->ets_offloaded = offload;
	otto_tc_drops_track(priv, port);
}

/* the qdiscs on the bands of another ETS cannot be matched to a queue */
static void otto_tc_ets_clear_bands(struct otto_dsa_port *pp)
{
	pp->ets_children = 0;
	for (int queue = 0; queue < MAX_PRIOS; queue++) {
		pp->queue_tbf[queue].handle = 0;
		pp->queue_tbf_prev[queue].handle = 0;
		pp->queue_red[queue].handle = 0;
		pp->queue_red_prev[queue].handle = 0;
	}
}

static void otto_tc_ets_save(struct otto_dsa_port *pp)
{
	struct otto_dsa_ets *prev = &pp->ets_prev;

	prev->handle = pp->ets_handle;
	prev->children = pp->ets_children;
	prev->offloadable = pp->ets_offloadable;
	prev->offloaded = pp->ets_offloaded;
	for (int queue = 0; queue < MAX_PRIOS; queue++)
		prev->weights[queue] = pp->queues[queue].ets_weight;
	prev->stats = pp->ets_stats;
	memcpy(prev->queue_tbf, pp->queue_tbf, sizeof(prev->queue_tbf));
	memcpy(prev->queue_red, pp->queue_red, sizeof(prev->queue_red));
}

static void otto_tc_ets_restore(struct otto_dsa_port *pp)
{
	struct otto_dsa_ets *prev = &pp->ets_prev;

	pp->ets_handle = prev->handle;
	pp->ets_children = prev->children;
	pp->ets_offloadable = prev->offloadable;
	pp->ets_offloaded = prev->offloaded;
	for (int queue = 0; queue < MAX_PRIOS; queue++)
		pp->queues[queue].ets_weight = prev->weights[queue];
	pp->ets_stats = prev->stats;
	memcpy(pp->queue_tbf, prev->queue_tbf, sizeof(pp->queue_tbf));
	memcpy(pp->queue_red, prev->queue_red, sizeof(pp->queue_red));
	prev->handle = 0;
}

/* Band 0 is the band ETS serves first and queue 7 the queue the hardware serves first.
 * The hardware maps priority n to queue n for the whole switch, so only the priomap
 * that says the same can be offloaded.
 */
static int otto_tc_setup_qdisc_ets(struct otto_dsa_priv *priv, int port,
				   struct tc_ets_qopt_offload *qopt)
{
	struct tc_ets_qopt_offload_replace_params *p = &qopt->replace_params;
	struct otto_dsa_port *pp = &priv->ports[port];
	unsigned int band;
	u32 child;

	if (!priv->qos->queue_sched_set || qopt->parent != TC_H_ROOT)
		return -EOPNOTSUPP;

	switch (qopt->command) {
	case TC_ETS_REPLACE:
		if (pp->ets_handle != qopt->handle) {
			otto_tc_ets_save(pp);
			otto_tc_ets_clear_bands(pp);
			pp->ets_offloaded = false;
		}
		pp->ets_children &= GENMASK(p->bands - 1, 0);
		pp->ets_handle = qopt->handle;
		pp->ets_offloadable = p->bands == MAX_PRIOS;
		for (int band = 0; pp->ets_offloadable && band < MAX_PRIOS; band++) {
			int queue = MAX_PRIOS - 1 - band;

			pp->ets_offloadable = p->priomap[queue] == band &&
					      (!p->quanta[band] || p->weights[band]);
			pp->queues[queue].ets_weight = p->quanta[band] ? p->weights[band] : 0;
		}
		break;
	case TC_ETS_DESTROY:
		if (pp->ets_prev.handle == qopt->handle) {
			pp->ets_prev.handle = 0;
			return 0;
		}
		if (pp->ets_handle != qopt->handle)
			return 0;
		if (pp->ets_prev.handle) {
			otto_tc_ets_restore(pp);
			break;
		}
		pp->ets_handle = 0;
		pp->ets_offloadable = false;
		otto_tc_ets_clear_bands(pp);
		break;
	case TC_ETS_STATS:
		scoped_guard(mutex, &priv->reg_mutex) {
			if (pp->ets_handle != qopt->handle || !pp->ets_offloaded)
				return -EOPNOTSUPP;
			otto_tc_qdisc_stats(priv, port, -1, &pp->ets_stats, &qopt->stats, false);
		}
		return 0;
	case TC_ETS_GRAFT:
		if (pp->ets_handle != qopt->handle)
			return -EOPNOTSUPP;
		/* the kernel keeps a refused child, so the qdisc stays out of the hardware
		 * while any band has one, other than a TBF or RED on the queue of the band
		 */
		band = qopt->graft_params.band;
		child = qopt->graft_params.child_handle;
		if (child && (band >= MAX_PRIOS ||
			      (child != pp->queue_tbf[MAX_PRIOS - 1 - band].handle &&
			       child != pp->queue_red[MAX_PRIOS - 1 - band].handle)))
			pp->ets_children |= BIT(band);
		else
			pp->ets_children &= ~BIT(band);
		break;
	default:
		return -EOPNOTSUPP;
	}

	scoped_guard(mutex, &priv->reg_mutex)
		otto_tc_ets_apply(priv, port);

	return (otto_tc_ets_offloaded(pp) || qopt->command == TC_ETS_DESTROY) ? 0 : -EOPNOTSUPP;
}

static int otto_tc_setup_qdisc_red(struct otto_dsa_priv *priv, int port,
				   struct tc_red_qopt_offload *qopt)
{
	unsigned int band = TC_H_MIN(qopt->parent);
	struct otto_dsa_port *pp = &priv->ports[port];
	struct otto_dsa_red *red, *prev;
	int queue = -1;

	if (!priv->qos->red_set)
		return -EOPNOTSUPP;

	if (qopt->parent == TC_H_ROOT) {
		red = &pp->red;
		prev = &pp->red_prev;
	} else if (pp->ets_handle && TC_H_MAJ(qopt->parent) == pp->ets_handle &&
		   band && band <= MAX_PRIOS) {
		queue = MAX_PRIOS - band;
		red = &pp->queue_red[queue];
		prev = &pp->queue_red_prev[queue];
	} else {
		return -EOPNOTSUPP;
	}

	switch (qopt->command) {
	case TC_RED_REPLACE:
		if (red->handle != qopt->handle) {
			*prev = *red;
			red->offloaded = false;
		}
		if (red->handle != qopt->handle || qopt->set.limit)
			red->child = false;
		red->handle = qopt->handle;
		red->params = qopt->set;
		break;
	case TC_RED_DESTROY:
		if (prev->handle == qopt->handle) {
			prev->handle = 0;
			return 0;
		}
		if (red->handle != qopt->handle)
			return 0;
		*red = *prev;
		prev->handle = 0;
		break;
	case TC_RED_STATS:
		scoped_guard(mutex, &priv->reg_mutex) {
			if (red->handle != qopt->handle || !red->offloaded)
				return -EOPNOTSUPP;
			otto_tc_qdisc_stats(priv, port, queue, &red->stats, &qopt->stats, true);
		}
		return 0;
	case TC_RED_XSTATS:
		if (red->handle != qopt->handle || !(priv->red_ports & BIT_ULL(port)))
			return -EOPNOTSUPP;
		return red->offloaded ? 0 : -EOPNOTSUPP;
	case TC_RED_GRAFT:
		if (red->handle != qopt->handle)
			return -EOPNOTSUPP;
		/* a refused or deleted child stays in the kernel, deleted as the noop qdisc */
		red->child = true;
		break;
	default:
		return -EOPNOTSUPP;
	}

	scoped_guard(mutex, &priv->reg_mutex) {
		if (queue < 0 && !pp->ets_handle)
			otto_tc_red_apply(priv, port, false);
		else
			otto_tc_ets_apply(priv, port);
	}

	return (red->offloaded || qopt->command == TC_RED_DESTROY) ? 0 : -EOPNOTSUPP;
}

static int otto_tc_setup_qdisc_tbf(struct otto_dsa_priv *priv, int port,
				   struct tc_tbf_qopt_offload *qopt)
{
	const struct psched_ratecfg *rate = &qopt->replace_params.rate;
	unsigned int band = TC_H_MIN(qopt->parent);
	struct otto_dsa_port *pp = &priv->ports[port];
	struct otto_dsa_tbf *tbf, *prev;
	bool replaced = false;
	bool offloaded;
	u32 max_size = 0;
	int queue = -1;

	if (!priv->tc->egress_shaper_set)
		return -EOPNOTSUPP;

	if (qopt->parent == TC_H_ROOT) {
		tbf = &pp->tbf;
		prev = &pp->tbf_prev;
	} else if (pp->ets_handle && TC_H_MAJ(qopt->parent) == pp->ets_handle &&
		   band && band <= MAX_PRIOS) {
		queue = MAX_PRIOS - band;
		tbf = &pp->queue_tbf[queue];
		prev = &pp->queue_tbf_prev[queue];
	} else {
		return -EOPNOTSUPP;
	}

	switch (qopt->command) {
	case TC_TBF_REPLACE:
		replaced = tbf->handle != qopt->handle;
		if (replaced) {
			*prev = *tbf;
			tbf->child = false;
		}
		tbf->handle = qopt->handle;
		/* the limiters know no overhead, minimum size or ATM cells, so a TBF that
		 * uses them gets no rate and stays in software
		 */
		if (rate->overhead || rate->mpu || rate->linklayer == TC_LINKLAYER_ATM)
			tbf->rate_bytes_ps = 0;
		else
			tbf->rate_bytes_ps = rate->rate_bytes_ps;
		max_size = qopt->replace_params.max_size;
		tbf->burst = queue >= 0 && priv->tc->queue_max_burst ?
			     priv->tc->queue_max_burst : priv->tc->max_burst;
		if (!priv->tc->fixed_burst)
			tbf->burst = min(tbf->burst, max_size);
		break;
	case TC_TBF_DESTROY:
		if (prev->handle == qopt->handle) {
			prev->handle = 0;
			return 0;
		}
		if (tbf->handle != qopt->handle)
			return 0;
		/* offloaded tells the apply below what the hardware holds now */
		offloaded = tbf->offloaded;
		*tbf = *prev;
		tbf->offloaded = offloaded;
		prev->handle = 0;
		break;
	case TC_TBF_STATS:
		scoped_guard(mutex, &priv->reg_mutex) {
			if (tbf->handle != qopt->handle || !tbf->offloaded)
				return -EOPNOTSUPP;
			otto_tc_qdisc_stats(priv, port, queue, &tbf->stats, &qopt->stats, false);
		}
		return 0;
	case TC_TBF_GRAFT:
		if (tbf->handle != qopt->handle)
			return -EOPNOTSUPP;
		/* a refused or deleted child stays in the kernel, deleted as the noop qdisc */
		tbf->child = true;
		break;
	default:
		return -EOPNOTSUPP;
	}

	scoped_guard(mutex, &priv->reg_mutex) {
		bool was_offloaded = tbf->offloaded;

		/* the egress police uses the shaper of the port */
		if (queue < 0)
			otto_tc_tbf_apply(priv, port, queue, !pp->rate_police_egress);
		else
			otto_tc_ets_apply(priv, port);

		if (replaced && was_offloaded && tbf->offloaded)
			otto_tc_qdisc_stats(priv, port, queue, &tbf->stats, NULL, false);
		else if (qopt->command == TC_TBF_DESTROY && prev->offloaded && tbf->offloaded)
			tbf->stats = prev->stats;
	}

	if (tbf->offloaded && max_size && max_size != tbf->burst)
		dev_info(priv->dev, "port %d: the TBF burst is %u bytes (requested %u)\n",
			 port, tbf->burst, max_size);

	return (tbf->offloaded || qopt->command == TC_TBF_DESTROY) ? 0 : -EOPNOTSUPP;
}

int otto_tc_port_setup_tc(struct dsa_switch *ds, int port, enum tc_setup_type type,
			  void *type_data)
{
	struct otto_dsa_priv *priv = ds->priv;

	switch (type) {
	case TC_SETUP_QDISC_RED:
		return otto_tc_setup_qdisc_red(priv, port, type_data);
	case TC_SETUP_QDISC_TBF:
		return otto_tc_setup_qdisc_tbf(priv, port, type_data);
	case TC_SETUP_QDISC_ETS:
		return otto_tc_setup_qdisc_ets(priv, port, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

/* The buckets, SCHED_LB_THR.WFQ_LB_SIZE of a port and APR_LB_SIZE of a queue, are the same
 * for all ports. The driver leaves them at their reset values.
 */
const struct otto_tc_cfg otto_tc_838x_cfg = {
	.max_burst = 1080,
	.queue_max_burst = 32768,
	.fixed_burst = true,
	.max_policer_rate = RTL838X_IGR_BWCTRL_PORT_RATE_CTRL_MAX,
	.act_priority = true,
	.act_dscp = true,
	.act_vlan = true,

	.egress_shaper_set = otto_tc_838x_egress_shaper_set,
	.port_policer_set = otto_tc_838x_port_policer_set,
	.meter_parse = otto_tc_838x_meter_parse,
	.meter_set = otto_tc_838x_meter_set,
	.meter_clear = otto_tc_838x_meter_clear,
	.port_sample_set = otto_mirror_838x_port_sample_set,
};

const struct otto_tc_cfg otto_tc_839x_cfg = {
	.sflow_ctrl = RTL839X_SFLOW_CTRL,

	.port_sample_set = otto_tc_sflow_port_sample_set,
};

const struct otto_tc_cfg otto_tc_930x_cfg = {
	.max_burst = U16_MAX - RTL930X_MAX_FRAME,
	.max_policer_burst = RTL930X_BANDWIDTH_CTRL_INGRESS_BURST_MAX,
	.max_policer_rate = RTL93XX_BANDWIDTH_CTRL_RATE_MAX,
	.sflow_ctrl = RTL930X_SFLOW_CTRL,

	.egress_shaper_set = otto_tc_930x_egress_shaper_set,
	.port_policer_set = otto_tc_93xx_port_policer_set,
	.port_rate_police_add = otto_tc_930x_port_rate_police_add,
	.port_rate_police_del = otto_tc_930x_port_rate_police_del,
	.port_sample_set = otto_tc_sflow_port_sample_set,
};

const struct otto_tc_cfg otto_tc_931x_cfg = {
	.max_burst = U16_MAX,
	.max_policer_burst = RTL931X_BANDWIDTH_CTRL_MAX_BURST,
	.max_policer_rate = RTL93XX_BANDWIDTH_CTRL_RATE_MAX,
	.sflow_ctrl = RTL931X_SFLOW_CTRL,

	.egress_shaper_set = otto_tc_931x_egress_shaper_set,
	.port_policer_set = otto_tc_93xx_port_policer_set,
	.port_rate_police_add = otto_tc_931x_port_rate_police_add,
	.port_rate_police_del = otto_tc_931x_port_rate_police_del,
	.port_sample_set = otto_tc_sflow_port_sample_set,
};
