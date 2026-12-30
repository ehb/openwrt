// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

/* PIE-based IPv4 and IPv6 routing on RTL838x and RTL839x. */

#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/regmap.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <net/addrconf.h>
#include <net/ipv6.h>
#include <net/switchdev.h>

#include "otto_dsa.h"
#include "otto_fdb.h"
#include "otto_iso.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_l3flow.h"
#include "otto_l3pie.h"
#include "otto_pie.h"
#include "otto_stats.h"
#include "otto_tc.h"

/* FIB acknowledgements may precede the ordered worker by an entire batch.
 * Trap the affected family before returning from the notifier. Updating a
 * PIE table would sleep here, so probe installs the two rules in advance.
 */
static void otto_l3pie_lookup_sync(struct otto_l3_ctrl *ctrl)
{
	u8 want = ctrl->lookup_blocked | ctrl->lookup_lost;
	int err;

	lockdep_assert_held(&ctrl->lookup_lock);
	if (ctrl->fib_pending[0])
		want |= FIB_GUARD_V4;
	if (ctrl->fib_pending[1])
		want |= FIB_GUARD_V6;
	if (want == ctrl->lookup_active && !ctrl->lookup_dirty)
		return;

	err = ctrl->cfg->fib_lookup(ctrl->priv, want);
	if (err)
		err = ctrl->cfg->fib_lookup(ctrl->priv, want);
	ctrl->lookup_dirty = !!err;
	if (!err) {
		ctrl->lookup_active = want;
		return;
	}

	dev_err_ratelimited(ctrl->dev, "FIB hold mask %u failed: %d\n", want, err);
	queue_delayed_work(ctrl->priv->wq, &ctrl->guard_work, HZ);
}

void otto_l3pie_lookup_hold(struct otto_l3_ctrl *ctrl, bool ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	ctrl->fib_pending[ipv6]++;
	otto_l3pie_lookup_sync(ctrl);
}

void otto_l3pie_lookup_lost(struct otto_l3_ctrl *ctrl, bool ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	ctrl->lookup_lost |= ipv6 ? FIB_GUARD_V6 : FIB_GUARD_V4;
	otto_l3pie_lookup_sync(ctrl);
}

/* A failed permanent guard must stay covered even after the last queued
 * event. Only the worker holding resource_lock can mirror guard_dirty.
 */
void otto_l3pie_lookup_finish(struct otto_l3_ctrl *ctrl, const bool *done_ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	lockdep_assert_held(&ctrl->resource_lock);
	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	if (done_ipv6)
		ctrl->fib_pending[*done_ipv6]--;
	ctrl->lookup_blocked = ctrl->guard_dirty;
	otto_l3pie_lookup_sync(ctrl);
}

/* A failed write may have reached the switch. Retry even if the desired
 * state changes back before the next attempt. Do not claim a trap until
 * the read-back has confirmed it. While offload is suspended both
 * families trap, whatever the routes want.
 */
int otto_l3pie_guard_set(struct otto_l3_ctrl *ctrl, u8 want)
{
	struct otto_l3_route *r;
	u8 changed, bit;
	bool trap;
	int err;

	if (!ctrl->cfg->fib_guard)
		return 0;

	lockdep_assert_held(&ctrl->resource_lock);
	changed = (ctrl->guard_want ^ want) | ctrl->guard_dirty;
	if (!changed)
		return 0;

	ctrl->guard_want = want;
	ctrl->guard_dirty = changed;
	for (bit = FIB_GUARD_V4; bit <= FIB_GUARD_V6; bit <<= 1) {
		if (!(changed & bit))
			continue;

		trap = ctrl->offload_suspended || (want & bit);
		err = ctrl->cfg->fib_guard(ctrl, bit == FIB_GUARD_V6, trap);
		if (err)
			err = ctrl->cfg->fib_guard(ctrl, bit == FIB_GUARD_V6, trap);
		if (!err)
			ctrl->guard_dirty &= ~bit;
		else
			dev_err_ratelimited(ctrl->dev, "IPv%d guard %s failed: %d\n",
					    bit == FIB_GUARD_V6 ? 6 : 4,
					    trap ? "enable" : "disable", err);
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->fi && r->hw_forward && (changed & FIB_GUARD_V4))
			otto_l3_fib4_flags_set(ctrl, r, true, false, false);
		if (r->f6i && (changed & FIB_GUARD_V6))
			otto_l3_fib6_flags_report(ctrl, r);
	}

	otto_l3pie_lookup_finish(ctrl, NULL);
	if (!ctrl->guard_dirty)
		return 0;

	queue_delayed_work(ctrl->priv->wq, &ctrl->guard_work, HZ);
	return -EIO;
}

static int otto_l3pie_offload_suspended_set(struct otto_l3_ctrl *ctrl, bool suspended)
{
	WRITE_ONCE(ctrl->offload_suspended, suspended);
	ctrl->guard_dirty = FIB_GUARD_BOTH;

	return otto_l3pie_guard_set(ctrl, ctrl->guard_want);
}

int otto_l3pie_offload_suspend(struct otto_l3_ctrl *ctrl)
{
	return otto_l3pie_offload_suspended_set(ctrl, true);
}

int otto_l3pie_offload_resume(struct otto_l3_ctrl *ctrl)
{
	int err = otto_l3pie_offload_suspended_set(ctrl, false);

	if (err)
		WRITE_ONCE(ctrl->offload_suspended, true);

	return err;
}

/* A hole can send packets down a shorter prefix. Hold the affected
 * family on the CPU until a complete replay proves the hole is gone.
 */
void otto_l3pie_fib_failed(struct otto_l3_ctrl *ctrl, u8 type)
{
	u8 bit = otto_l3_guard_bit(type);

	if (!ctrl->cfg->fib_guard || ctrl->prefix_rows_stale)
		return;

	if (ctrl->replaying) {
		ctrl->replay_failed |= bit;
		return;
	}

	if (!(ctrl->guard_want & bit))
		otto_l3pie_guard_set(ctrl, ctrl->guard_want | bit);
	if (!(ctrl->prefix_full & bit))
		otto_l3_resync_request(ctrl, HZ);
}

static void otto_l3pie_guard_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 guard_work);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	otto_l3pie_guard_set(ctrl, ctrl->guard_want);
	otto_l3pie_lookup_finish(ctrl, NULL);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

void otto_l3pie_lookup_reset(struct otto_l3_ctrl *ctrl)
{
	/* The notifier is detached. Only verified guards can take over
	 * events lost before this dump, including a missed deletion.
	 */
	if (ctrl->cfg->fib_lookup && ctrl->replaying &&
	    ctrl->guard_want == FIB_GUARD_BOTH && !ctrl->guard_dirty) {
		guard(spinlock_irqsave)(&ctrl->lookup_lock);
		ctrl->lookup_lost = 0;
		otto_l3pie_lookup_sync(ctrl);
	}
}

/* The notifier may flush a partial dump and start over inside registration.
 * Arm both guards before even the first dump, and before unregistering a
 * live notifier. The ordered workqueue must be able to take both locks.
 */
int otto_l3pie_replay_begin(struct otto_l3_ctrl *ctrl)
{
	int err;

	if (!ctrl->cfg->fib_guard)
		return 0;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	err = otto_l3pie_guard_set(ctrl, FIB_GUARD_BOTH);
	ctrl->replaying = !err;
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	return err;
}

/* Registration only queued the dump. Wait outside RTNL for all its writes,
 * including any that failed after the notifier returned success.
 */
int otto_l3pie_replay_end(struct otto_l3_ctrl *ctrl)
{
	int err = 0;

	if (!ctrl->cfg->fib_guard)
		return 0;

	flush_workqueue(ctrl->priv->wq);
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	ctrl->replaying = false;
	if (!ctrl->prefix_rows_stale) {
		if (READ_ONCE(ctrl->resync_wanted))
			ctrl->replay_failed = FIB_GUARD_BOTH;
		otto_l3pie_guard_set(ctrl, ctrl->replay_failed);
		/* A new dump cannot make room in a full table. Keep its
		 * guards, but wait for a deletion before trying again.
		 */
		if (ctrl->replay_failed & ~ctrl->prefix_full)
			err = -EAGAIN;
		else if (ctrl->prefix_changed)
			otto_l3_resync_request(ctrl, HZ);
	}
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	return err;
}

void otto_l3pie_guard_work_init(struct otto_l3_ctrl *ctrl)
{
	spin_lock_init(&ctrl->lookup_lock);
	INIT_DELAYED_WORK(&ctrl->guard_work, otto_l3pie_guard_work_do);
}

#define RTL839X_ROUTING_SA_CTRL			0x6afc

/* What an unused switch MAC entry holds (Realtek GPL SDK, dal_cypress_l3_init()) */
#define SWITCH_MAC_FREE 0xfffffffffffeULL

/* An RTL838x ROUTING row holds only the gateway's MAC: all routes go out with the one
 * switch MAC
 */
int otto_l3pie_838x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     struct otto_l3_dmac *dmac)
{
	u32 data[2];
	int err;

	err = otto_table_read(RTL8380_TBL_ROUTING, idx, &data);
	dmac->mac = (u64)(data[0] & 0xffff) << 32 | data[1];
	dmac->smac_id = 0;

	return err;
}

int otto_l3pie_838x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     const struct otto_l3_dmac *dmac)
{
	u32 data[2] = { dmac->mac >> 32, dmac->mac };

	return otto_table_write(RTL8380_TBL_ROUTING, idx, &data);
}

/* A ROUTING row holds a gateway's MAC and the switch MAC entry to route with
 * (SW_MAC_IDX). The routes through one gateway out of one device share a row,
 * the way RTL930x routes share a DMAC entry: the L2 entry of the gateway names
 * one row, whichever route claimed it.
 */
int otto_l3pie_839x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     struct otto_l3_dmac *dmac)
{
	u32 data[2];
	u64 v;
	int err;

	err = otto_table_read(RTL8390_TBL_ROUTING, idx, &data);
	v = (u64)data[0] << 32 | data[1];
	dmac->mac = v >> 16;
	dmac->smac_id = (v >> 12) & 0xf;

	return err;
}

int otto_l3pie_839x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     const struct otto_l3_dmac *dmac)
{
	u32 data[2] = { dmac->mac >> 16, dmac->mac << 16 | (dmac->smac_id & 0xf) << 12 };

	return otto_table_write(RTL8390_TBL_ROUTING, idx, &data);
}

/* An entry of the switch's own MACs: SA_47_32 in the low half of the first
 * word, SA_31_0 in the second (Realtek GPL SDK, rtk_cypress_regField_list.c)
 */
int otto_l3pie_839x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 hi = 0, lo = 0;
	int err;

	err = regmap_read(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8, &hi);
	if (err)
		return err;
	err = regmap_read(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8 + 4, &lo);
	if (err)
		return err;

	*mac = (u64)(hi & 0xffff) << 32 | lo;

	return 0;
}

int otto_l3pie_839x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int err;

	err = regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8, mac >> 32);
	if (err)
		return err;

	return regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8 + 4, mac);
}

/* Take only routed frames of this family. Traffic bridged to another
 * station must pass both guards, including while rebuilding both tables.
 */
static int otto_l3pie_fib_guard_write(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable,
				      bool temporary)
{
	enum otto_pie_region region = temporary ? OTTO_PIE_HOLD : OTTO_PIE_ROUTE;
	/* The FIB notifier turns the block of each temporary one on and off */
	int idx = ipv6 ? (temporary ? PIE_BLOCK_SIZE : 1) : 0;
	struct otto_dsa_priv *priv = ctrl->priv;
	u8 frame_type = ipv6 ? 3 : 2;
	struct pie_rule pr = {};
	int err;

	if (enable) {
		pr.valid = true;
		pr.is_ipv6 = ipv6;
		pr.key.frame_type = frame_type;
		pr.mask.frame_type = 3;
		pr.key.dmac_hit_sw = true;
		pr.mask.dmac_hit_sw = true;
		otto_pie_trap(priv, &pr);
	}

	err = otto_pie_region_write(priv, region, idx, &pr) ?:
	      otto_pie_region_read(priv, region, idx, &pr);
	if (err)
		return err;
	if (!enable)
		return pr.valid ? -EIO : 0;

	/* Only the IP family and the switch MAC hit may restrict a guard. */
	if (pr.mask.spmmask_fix || pr.mask.spn || pr.mask.mgnt_vlan || pr.mask.not_first_frag ||
	    pr.mask.frame_type_l4 || pr.mask.frame_type_l2 || pr.mask.otag_fmt ||
	    pr.mask.itag_fmt || pr.mask.otag_exist || pr.mask.itag_exist || pr.spm_m || pr.dip_m ||
	    !ipv6_addr_any(&pr.dip6_m) || pr.icmp_igmp_m || pr.tos_proto_m)
		return -EIO;

	if (!pr.valid || pr.key.frame_type != frame_type || pr.mask.frame_type != 3 ||
	    !pr.key.dmac_hit_sw || !pr.mask.dmac_hit_sw || pr.cond_not || pr.cond_and1 ||
	    pr.cond_and2 || !pr.fwd_sel || pr.fwd_act != PIE_ACT_REDIRECT_TO_PORT ||
	    pr.fwd_data != priv->r->cpu_port)
		return -EIO;

	return 0;
}

int otto_l3pie_fib_guard(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable)
{
	return otto_l3pie_fib_guard_write(ctrl, ipv6, enable, false);
}

/* Whether the destination of @inner lies inside the prefix of @outer */
static bool otto_l3pie_prefix_contains(const struct pie_rule *outer, const struct pie_rule *inner)
{
	if (outer->key.frame_type != inner->key.frame_type)
		return false;

	if (outer->key.frame_type == 3) {
		for (int i = 0; i < 4; i++)
			if ((inner->dip6_m.s6_addr32[i] & outer->dip6_m.s6_addr32[i]) !=
			    outer->dip6_m.s6_addr32[i])
				return false;

		return !ipv6_masked_addr_cmp(&inner->dip6, &outer->dip6_m, &outer->dip6);
	}

	return (inner->dip_m & outer->dip_m) == outer->dip_m &&
	       !((inner->dip ^ outer->dip) & outer->dip_m);
}

/* Whether the first rule of a row takes every frame the second one matches,
 * so that the second one is never reached: a destination inside the first
 * rule's prefix, no port the first rule leaves out, and no destination MAC
 * the first rule does not take.
 */
static bool otto_l3pie_rule_shadows(const struct pie_rule *first, const struct pie_rule *second)
{
	return first->valid && !first->spm_m && otto_l3pie_prefix_contains(first, second) &&
	       !(first->mask.dmac_hit_sw && first->key.dmac_hit_sw &&
		 !(second->mask.dmac_hit_sw && second->key.dmac_hit_sw));
}

/* Whether a row a write failed on can stay as it is, with @first the rule its
 * first entry holds now (NULL: none) and @want the rule it was to hold. The
 * second rule, read into @second so that the caller's stack frame holds no
 * further rule, may stay behind a first rule that takes all its frames.
 * Without a first rule, a row that was to hold a route needs a second rule
 * that traps all of the prefix, or its frames go on to a shorter
 * prefix further down.
 */
static bool otto_l3pie_row_is_safe(struct otto_dsa_priv *priv, int idx,
				   const struct pie_rule *first, const struct pie_rule *want,
				   struct pie_rule *second)
{
	if (otto_pie_region_read(priv, OTTO_PIE_ROUTE, 2 * idx + 1, second))
		return false;

	if (first)
		return !second->valid || otto_l3pie_rule_shadows(first, second);

	if (!want->valid)
		return !second->valid;

	return second->valid && second->fwd_sel && second->fwd_act == PIE_ACT_REDIRECT_TO_PORT &&
	       second->fwd_data == priv->r->cpu_port && !second->spm_m &&
	       otto_l3pie_prefix_contains(second, want);
}

/* With l3_route_offload off, the rows of all routes trap */
static bool otto_l3pie_route_forwards(struct otto_l3_ctrl *ctrl, const struct otto_l3_route *rt)
{
	return rt->attr.action == ROUTE_ACT_FORWARD && ctrl->route_offload;
}

/* The largest packet Linux forwards out of @dev. IPv6 has an MTU of its own for
 * each device, set by sysctl or a router advertisement.
 */
static unsigned int otto_l3_dev_mtu(const struct net_device *dev, bool ipv6)
{
	const struct inet6_dev *idev = ipv6 ? __in6_dev_get(dev) : NULL;
	unsigned int mtu = READ_ONCE(dev->mtu);

	return idev ? min_t(unsigned int, mtu, READ_ONCE(idev->cnf.mtu6)) : mtu;
}

/* The ingress ports whose packets the switch must not route to a station behind
 * @port in VLAN @vid: those isolation would drop the routed frame from, those whose
 * frames would keep their tag, and those with a tc rule that changes the VLAN.
 */
static u64 otto_l3pie_egress_blocked(struct otto_dsa_priv *priv, int port, u16 vid)
{
	return otto_iso_83xx_ingress_blocked(priv, port) |
	       otto_vlan_route_blocked(priv, port, vid) | otto_tc_vlan_ports(priv);
}

/* The ingress ports whose packets a route leaves to the CPU: those the switch must
 * not route to its gateway from, and those with a larger MTU than the device the
 * route goes out of. The switch forwards a packet whatever its size, where Linux
 * fragments it or answers that it is too big. A host that sends more than the MTU
 * of its port is not caught: the switch has one length limit for all ports, which
 * fits the largest MTU of them.
 */
static u64 otto_l3pie_ingress_blocked(struct otto_l3_ctrl *ctrl, const struct otto_l3_route *r)
{
	u64 blocked = otto_l3pie_egress_blocked(ctrl->priv, r->nh.fdb.port, r->nh.fdb.rvid);
	const struct net_device *dev;
	struct dsa_port *dp;
	unsigned int mtu;

	guard(rcu)();
	dev = dev_get_by_index_rcu(&init_net, r->gw_ifindex);
	if (!dev)
		return blocked;

	mtu = otto_l3_dev_mtu(dev, r->attr.type == ROUTE_TYPE_IP6UC);
	dsa_switch_for_each_user_port(dp, ctrl->priv->ds)
		if (dp->user && READ_ONCE(dp->user->mtu) > mtu)
			blocked |= BIT_ULL(dp->index);

	return blocked;
}

/* The prefix rows of an RTL838x or RTL839x are pairs of the PIE rules L3
 * keeps for itself. The first rule matches the destination prefix. One that
 * forwards points at the gateway's L2 entry, which names the ROUTING row
 * holding the gateway's MAC, and leaves out the ingress ports that
 * otto_l3pie_ingress_blocked() names. One that traps redirects to the CPU port, and
 * only frames addressed to one of the switch's MACs (SWITCHMAC): a frame for
 * another station with the same destination goes its way. The second rule
 * traps what the first left out, so that it reaches the CPU instead of a
 * shorter prefix in a later row. Without a route, both are cleared.
 */
int otto_l3pie_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct pie_rule pr = {}, trap = {}, all = {};
	const struct pie_rule *first;
	int err, ret = 0;
	bool failed;

	/* The rows otto_l3_route_place() hands out stay below prefix_rows */
	BUILD_BUG_ON(2 * PIE_ROUTE_ROWS > PIE_L3_RULES);

	if (rt && rt->attr.valid) {
		pr.valid = true;
		if (rt->attr.type == ROUTE_TYPE_IP6UC) {
			struct in6_addr ones;

			memset(&ones, 0xff, sizeof(ones));
			pr.is_ipv6 = true;
			pr.dip6 = rt->dst_ip6;
			ipv6_addr_prefix(&pr.dip6_m, &ones, rt->prefix_len);
			pr.key.frame_type = 3;	/* IPv6 */
		} else {
			pr.dip = rt->dst_ip;
			pr.dip_m = inet_make_mask(rt->prefix_len);
			/* The DIP fields hold part of an IPv6 destination as well */
			pr.key.frame_type = 2;	/* IPv4 */
		}
		pr.mask.frame_type = 0x3;
		pr.fwd_sel = true;

		if (rt->packet_cntr >= 0) {
			pr.log_sel = true;
			pr.log_data = rt->packet_cntr;
		}

		/* The same match, counted on the same counter */
		trap = pr;
		otto_pie_trap(priv, &trap);
		trap.key.dmac_hit_sw = true;
		trap.mask.dmac_hit_sw = true;
		all = trap;

		if (otto_l3pie_route_forwards(ctrl, rt)) {
			pr.fwd_act = PIE_ACT_ROUTE_UC;
			pr.fwd_data = rt->nh.fdb.l2_id;
			/* An SPM of 0 under the mask: the ingress port is not one of them */
			pr.spm_m = otto_l3pie_ingress_blocked(ctrl, rt);
			if (!pr.spm_m)
				trap = (struct pie_rule){};
		} else {
			pr = trap;
			trap = (struct pie_rule){};
		}
	}

	/* The two rules cannot change at once, so each step leaves a pair that
	 * sends every frame of the prefix its way: a trap rule goes in before
	 * the forward rule leaves its ports to it, and out after the forward rule
	 * takes them back. What a failed write leaves in the second rule is
	 * checked below.
	 */
	if (trap.valid) {
		err = otto_pie_region_write(priv, OTTO_PIE_ROUTE, 2 * idx + 1, &trap) ?:
		      otto_pie_region_write(priv, OTTO_PIE_ROUTE, 2 * idx, &pr);
	} else {
		err = otto_pie_region_write(priv, OTTO_PIE_ROUTE, 2 * idx, &pr);
		if (!err)
			ret = otto_pie_region_write(priv, OTTO_PIE_ROUTE, 2 * idx + 1, &trap);
	}

	/* After a failed write the first rule traps the prefix on all ports,
	 * which needs no second rule
	 */
	failed = err || ret;
	first = &pr;
	if (err && all.valid && !otto_pie_region_write(priv, OTTO_PIE_ROUTE, 2 * idx, &all)) {
		first = &all;
		/* A route that traps asked for just this rule */
		if (otto_l3pie_route_forwards(ctrl, rt))
			dev_err(ctrl->dev, "L3 rules of row %d not written, trapping: %d\n",
				idx, err);
		else
			err = 0;
	} else if (err) {
		first = NULL;
		dev_err(ctrl->dev, "L3 rules of row %d not written: %d\n", idx, err);
	}

	/* A second rule that did not go, left from the route the row held
	 * before, can match frames of another prefix ahead of the row that
	 * prefix moved to, and a row with neither rule sends the prefix on
	 * to a shorter one. Otherwise the rows no longer route as the
	 * list says. trap is written and done with, and takes the second rule.
	 */
	if (failed && !otto_l3pie_row_is_safe(priv, idx, first, &pr, &trap)) {
		otto_l3_mark_stale(ctrl);
		dev_err(ctrl->dev,
			"L3 row %d not left in a state it can route with, no prefix route will be placed again\n",
			idx);
		err = err ?: ret ?: -EIO;
	}

	if (err && rt && rt->attr.valid)
		otto_l3pie_fib_failed(ctrl, rt->attr.type);

	/* After a failed write, a mask no ports give: the next change of
	 * isolation writes the row again
	 */
	if (rt && rt->attr.valid)
		rt->ingress_blocked = err ? U64_MAX : pr.spm_m;

	return err;
}

/* A PIE rule matches a whole IPv6 destination, in any row */
int otto_l3pie_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return PIE_ROUTE_ROWS - 1 - slot;
}

int otto_l3pie_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return PIE_ROUTE_ROWS - 1 - row;
}

/* Whether a rule read back matches the destination and mask of the route */
static bool otto_l3pie_rule_matches_dst(const struct pie_rule *pr, const struct otto_l3_route *rt)
{
	if (rt->attr.type == ROUTE_TYPE_IP6UC) {
		struct in6_addr ones, mask;

		memset(&ones, 0xff, sizeof(ones));
		ipv6_addr_prefix(&mask, &ones, rt->prefix_len);
		return pr->key.frame_type == 3 && ipv6_addr_equal(&pr->dip6, &rt->dst_ip6) &&
		       ipv6_addr_equal(&pr->dip6_m, &mask);
	}

	return pr->key.frame_type == 2 && pr->dip == rt->dst_ip &&
	       pr->dip_m == inet_make_mask(rt->prefix_len);
}

/* The rules otto_l3pie_route_write() wrote for the route, read back: the
 * destination and mask of the first, where it sends the frame, and the trap
 * rule behind it when it leaves out ports, or when a failed write emptied it
 */
int otto_l3pie_route_matches(struct otto_l3_ctrl *ctrl, int row,
			     struct otto_l3_route *rt)
{
	bool fwd = otto_l3pie_route_forwards(ctrl, rt);
	struct otto_dsa_priv *priv = ctrl->priv;
	struct pie_rule pr, trap;
	int err;

	err = otto_pie_region_read(priv, OTTO_PIE_ROUTE, 2 * row, &pr);
	if (err)
		return err;

	if (pr.valid) {
		if (!pr.fwd_sel || !otto_l3pie_rule_matches_dst(&pr, rt))
			return 0;

		/* A forwarding route whose write failed traps the prefix on all ports */
		if (pr.fwd_act == PIE_ACT_REDIRECT_TO_PORT &&
		    pr.fwd_data == priv->r->cpu_port && !pr.spm_m)
			return 1;

		if (!fwd || pr.fwd_act != PIE_ACT_ROUTE_UC || pr.fwd_data != rt->nh.fdb.l2_id)
			return 0;

		if (!pr.spm_m)
			return 1;
	}

	err = otto_pie_region_read(priv, OTTO_PIE_ROUTE, 2 * row + 1, &trap);
	if (err)
		return err;

	return trap.valid && trap.fwd_sel && trap.fwd_act == PIE_ACT_REDIRECT_TO_PORT &&
	       trap.fwd_data == priv->r->cpu_port && !trap.spm_m &&
	       otto_l3pie_rule_matches_dst(&trap, rt);
}

static int otto_l3pie_switch_macs_init(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct net_device *dev;
	int err;
	u64 mac;

	/* Configure the switch's own MAC addresses used when routing packets */
	dev_dbg(ctrl->dev, "got port %08x\n", (u32)priv->ports[priv->r->cpu_port].dp);
	dev = priv->ports[priv->r->cpu_port].dp->user;
	mac = ether_addr_to_u64(dev->dev_addr);

	/* Entry 0 is the switch's own MAC, the others wait for a device with a
	 * MAC of its own (otto_l3pie_switch_mac_get()). On RTL838x it is the only
	 * one, and the ethernet driver writes it.
	 */
	ctrl->switch_macs[0] = mac;
	if (!ctrl->cfg->set_smac)
		return 0;

	err = ctrl->cfg->set_smac(ctrl, 0, mac);
	for (int i = 1; i < ctrl->cfg->n_switch_macs && !err; i++)
		err = ctrl->cfg->set_smac(ctrl, i, SWITCH_MAC_FREE);

	return err;
}

/* ROUTING_EXCPT_CTRL has the same fields on RTL838x and RTL839x */
int otto_l3pie_setup(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 reg = ctrl->cfg->excpt_ctrl;
	int err;

	if (ctrl->cfg->smac_per_route) {
		err = otto_l3pie_switch_macs_init(ctrl);
		if (err)
			return err;
	}

	/* A routed packet whose TTL runs out goes to the CPU, which answers
	 * it with Time Exceeded, instead of being dropped. IP4_TTL_EXECEED,
	 * bits 3:2: 0 drop, 1 forward, 2 trap (Realtek GPL SDK,
	 * dal_cypress_trap.c).
	 */
	err = regmap_write_bits(priv->map, reg, 0x3 << 2, 2 << 2);
	if (err)
		return err;

	/* The same for an IPv6 packet whose hop limit runs out, answered with
	 * Time Exceeded: IP6_HL_EXCEED, bits 9:8.
	 */
	err = regmap_write_bits(priv->map, reg, 0x3 << 8, 2 << 8);
	if (err)
		return err;

	/* Only the CPU looks at IPv4 options and hop-by-hop headers: IP4_OPT,
	 * bits 5:4, and IP6_HOPBYHOP, bits 11:10, same encoding.
	 */
	err = regmap_write_bits(priv->map, reg, 0x3 << 4 | 0x3 << 10, 2 << 4 | 2 << 10);
	if (err)
		return err;

	/* A packet routed through a gateway whose L2 entry has aged out goes
	 * to the CPU alone. Forwarded, the default, it is routed and reaches
	 * the CPU as well, which routes it a second time. ROUTING_AGE, bits
	 * 15:14, same encoding.
	 */
	err = regmap_write_bits(priv->map, reg, 0x3 << 14, 2 << 14);
	if (err)
		return err;

	/* A packet a route matches that was not sent to a switch MAC is no
	 * routed packet: bridge it. GW_MAC_ERR, bits 13:12: 0 drop, 1 forward
	 * on L2, 2 trap. That is the reset value, but a driver loaded again
	 * finds the switch as the last one left it.
	 */
	return regmap_write_bits(priv->map, reg, 0x3 << 12, 1 << 12);
}

/* A route whose device has a MAC no switch MAC entry holds stays in software.
 * With entries to spare that means they ran out; on RTL838x, which routes
 * with its one switch MAC only, it is how routing out of such a device works.
 */
static __printf(3, 4) void otto_l3pie_report_missing_mac(struct otto_l3_ctrl *ctrl, const u8 *mac,
						  const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	if (ctrl->cfg->n_switch_macs > 1)
		dev_err(ctrl->dev, "no switch MAC entry free for %pM, %pV", mac, &vaf);
	else
		dev_dbg(ctrl->dev, "%pM is not the switch MAC, %pV", mac, &vaf);
	va_end(args);
}

/* On RTL839x the source MACs a routed frame leaves with are also the MACs
 * whose frames are routed. Entry 0 is the switch's own; each other MAC a route
 * goes out of a device with, its on-link prefix and its addresses included,
 * takes an entry while a route holds it, so a device with a MAC of its own
 * routes what arrives on it while it has an address. Devices with one MAC
 * share its entry. An entry no route holds any more goes back to the unused
 * value, after the ROUTING rows that named it, which the routes held too.
 */
int otto_l3pie_switch_mac_get(struct otto_l3_ctrl *ctrl, u64 mac)
{
	int i, unused = -1, err;

	if (mac == ctrl->switch_macs[0])
		return 0;

	mutex_lock(ctrl->lock);

	for (i = 1; i < ctrl->cfg->n_switch_macs; i++) {
		if (ctrl->switch_mac_refs[i] && ctrl->switch_macs[i] == mac)
			break;
		if (unused < 0 && !ctrl->switch_mac_refs[i])
			unused = i;
	}

	if (i == ctrl->cfg->n_switch_macs) {
		i = unused;
		if (i < 0) {
			mutex_unlock(ctrl->lock);
			return -ENOSPC;
		}

		/* An entry whose write failed stays free */
		err = ctrl->cfg->set_smac(ctrl, i, mac);
		if (err) {
			mutex_unlock(ctrl->lock);
			return err;
		}
		ctrl->switch_macs[i] = mac;
	}

	ctrl->switch_mac_refs[i]++;
	mutex_unlock(ctrl->lock);

	return i;
}

void otto_l3pie_route_mac_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			      const struct net_device *dev)
{
	r->switch_mac = ether_addr_to_u64(dev->dev_addr);
	r->switch_mac_id = otto_l3pie_switch_mac_get(ctrl, r->switch_mac);
	if (r->switch_mac_id >= 0)
		return;

	if (r->attr.type == ROUTE_TYPE_IP4UC)
		otto_l3pie_report_missing_mac(ctrl, dev->dev_addr,
					      "%pI4/%d stays in software\n",
					      &r->dst_ip, r->prefix_len);
	else
		otto_l3pie_report_missing_mac(ctrl, dev->dev_addr,
					      "%pI6c/%d stays in software\n",
					      &r->dst_ip6, r->prefix_len);
}

void otto_l3pie_switch_mac_put(struct otto_l3_ctrl *ctrl, int idx)
{
	if (idx <= 0)
		return;

	mutex_lock(ctrl->lock);
	if (!--ctrl->switch_mac_refs[idx] &&
	    ctrl->cfg->set_smac(ctrl, idx, SWITCH_MAC_FREE))
		dev_err(ctrl->dev, "switch MAC entry %d not freed\n", idx);
	mutex_unlock(ctrl->lock);
}

/* A gateway's L2 entry names one ROUTING row, which on RTL839x also names the
 * switch MAC entry. Two devices with different MACs on one VLAN reach a
 * gateway through the same L2 entry, but each with a row of its own: the
 * routes forwarding through the entry keep it.
 */
bool otto_l3pie_l2_entry_conflicts(struct otto_l3_ctrl *ctrl, const struct otto_l3_nexthop *nh,
				   const struct otto_l3_dmac *key)
{
	struct otto_l3_route *q;

	list_for_each_entry(q, &ctrl->routes_list, list)
		if (&q->nh != nh && q->attr.action == ROUTE_ACT_FORWARD &&
		    q->nh.fdb.mac == key->mac && q->nh.fdb.rvid == nh->fdb.rvid &&
		    q->nh.dmac_id >= 0 && !otto_l3_dmac_equal(&ctrl->dmacs[q->nh.dmac_id], key))
			return true;

	return false;
}

/* Whether an entry other than @skip holds @mac */
static bool otto_l3pie_switch_mac_held(struct otto_l3_ctrl *ctrl, u64 mac, int skip)
{
	if (mac == ctrl->switch_macs[0])
		return true;

	for (int i = 1; i < ctrl->cfg->n_switch_macs; i++)
		if (i != skip && ctrl->switch_mac_refs[i] && ctrl->switch_macs[i] == mac)
			return true;

	return false;
}

/* Whether a route follows a new MAC of @dev: one out of @dev, and where the
 * switch MAC itself went from @was to @mac, one out of a device with either
 */
static bool otto_l3pie_switch_mac_follows(const struct otto_l3_route *r,
					  const struct net_device *dev, u64 was, u64 mac)
{
	if (r->gw_ifindex == dev->ifindex)
		return true;

	return was && (r->switch_mac == was || r->switch_mac == mac);
}

/* A device that took a new MAC routes with it. On RTL839x a switch MAC entry
 * that only routes out of the device hold takes the new MAC where it is, and
 * the ROUTING rows naming it follow. Routes on any other entry move: one
 * without a gateway names no row and moves now; one through a gateway traps
 * and moves in otto_l3_route_update_hw(), with its row, once the resolve
 * asked for here brings its gateway back. On RTL838x the ethernet driver
 * writes the conduit's MAC as the one switch MAC: entry 0 follows it, and
 * routes out of any device with the old or the new MAC move as well.
 */
void otto_l3pie_switch_mac_sync(struct otto_l3_ctrl *ctrl, struct net_device *dev, u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_route *r;
	bool none = false;
	u64 was = 0;
	int old;

	if (!ctrl->cfg->set_smac && dev == priv->ports[priv->r->cpu_port].dp->conduit &&
	    mac != ctrl->switch_macs[0]) {
		was = ctrl->switch_macs[0];
		mutex_lock(ctrl->lock);
		ctrl->switch_macs[0] = mac;
		mutex_unlock(ctrl->lock);
	}

	/* An entry keeps to one MAC, so it is only rewritten where no other
	 * entry has the new one
	 */
	for (int k = 1; k < ctrl->cfg->n_switch_macs; k++) {
		unsigned int n = 0;

		list_for_each_entry(r, &ctrl->routes_list, list)
			if (r->gw_ifindex == dev->ifindex && r->switch_mac_id == k)
				n++;

		if (n && n == ctrl->switch_mac_refs[k] &&
		    !otto_l3pie_switch_mac_held(ctrl, mac, k)) {
			/* One not rewritten keeps the old MAC, and the
			 * routes below move off it
			 */
			mutex_lock(ctrl->lock);
			if (!ctrl->cfg->set_smac(ctrl, k, mac))
				ctrl->switch_macs[k] = mac;
			mutex_unlock(ctrl->lock);
		}
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!otto_l3pie_switch_mac_follows(r, dev, was, mac))
			continue;

		if (r->gw_ifindex == dev->ifindex)
			r->switch_mac = mac;
		old = r->switch_mac_id;
		if (old >= 0 && ctrl->switch_macs[old] == r->switch_mac)
			continue;

		if (otto_l3_route_has_gateway(r)) {
			otto_l3_route_trap_sw(ctrl, r);
			continue;
		}

		otto_l3pie_switch_mac_put(ctrl, old);
		r->switch_mac_id = otto_l3pie_switch_mac_get(ctrl, r->switch_mac);
		none |= r->switch_mac_id < 0 && r->gw_ifindex == dev->ifindex;
	}

	if (none)
		otto_l3pie_report_missing_mac(ctrl, dev->dev_addr,
					      "routes out of %s stay in software\n", dev->name);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (otto_l3pie_switch_mac_follows(r, dev, was, mac) &&
		    r->attr.action == ROUTE_ACT_TRAP2CPU)
			otto_l3_route_refresh_gateway(ctrl, r);
	}
}

void otto_l3pie_counter_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	/* A PIE rule counts the packets of its route while a counter is free */
	if (r->packet_cntr < 0) {
		r->packet_cntr = otto_stats_packet_cntr_alloc(ctrl->priv);
		if (r->packet_cntr >= 0)
			dev_dbg(ctrl->dev, "Using packet counter %d\n", r->packet_cntr);
	}
}

void otto_l3pie_counter_put(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	dev_dbg(ctrl->dev, "releasing packet counter %d\n", r->packet_cntr);
	otto_stats_packet_cntr_free(ctrl->priv, r->packet_cntr);
}

/* The tag gate looks at IPv4 and IPv6 frames to one of the switch's MACs, for a key with
 * OTTO_L3PIE_GATE_TAGGED only at tagged ones
 */
#define OTTO_L3PIE_GATE_TAGGED	BIT(12)

static void otto_l3pie_gate_match(const struct otto_pie_set_rule *r, struct pie_rule *pr)
{
	pr->key.frame_type = 2;
	pr->mask.frame_type = 2;
	pr->key.dmac_hit_sw = true;
	pr->mask.dmac_hit_sw = true;
	if (r->key & OTTO_L3PIE_GATE_TAGGED)
		otto_pie_match_tagged(pr);
}

/* A VID to let through: the rule does nothing, but the trap no longer sees the frame */
static void otto_l3pie_gate_fill(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
				 struct pie_rule *pr)
{
	otto_l3pie_gate_match(r, pr);
	pr->itag = r->key & VLAN_VID_MASK;
	pr->itag_m = VLAN_VID_MASK;
	/* A VID of the pool stands for the PVID, so let only untagged frames through. The
	 * ingress filter takes its tag as well, and those with a priority tag are in it, too:
	 * they trap.
	 */
	if (pr->itag >= OTTO_VLAN_RSV_START && !(r->key & OTTO_L3PIE_GATE_TAGGED))
		pr->mask.itag_exist = true;
}

static void otto_l3pie_gate_trap_fill(struct otto_dsa_priv *priv,
				      const struct otto_pie_set_rule *r, struct pie_rule *pr)
{
	otto_l3pie_gate_match(r, pr);
	otto_pie_trap(priv, pr);
}

static void otto_l3pie_gate_allow(struct otto_l3_ctrl *ctrl, int port, u32 key)
{
	if (otto_pie_set_want(&ctrl->gate, key, 0, BIT_ULL(port)))
		dev_warn_once(ctrl->dev,
			      "tag gate full, more VLANs on the switch's ports go through the CPU\n");
}

/* Let VLAN @vid of a bridge with VLAN filtering through. Where the switch keeps
 * it in another VID, the PVID of its ports, untagged frames have that one.
 */
static void otto_l3pie_gate_allow_vlan(struct otto_l3_ctrl *ctrl, struct dsa_port *dp, u16 vid)
{
	u16 hw_vid = otto_vlan_bridge_vid(ctrl->priv, dsa_port_bridge_num_get(dp), vid);

	otto_l3pie_gate_allow(ctrl, dp->index, vid);
	if (hw_vid != vid)
		otto_l3pie_gate_allow(ctrl, dp->index, hw_vid);
}

/* Whether frames in @vid reach Linux on a bridge with VLAN filtering: the
 * bridge itself is a member, and they come out on its upper for @vid where
 * they leave tagged to it, or on the bridge itself, where untagged
 */
static bool otto_l3pie_bridge_accepts_vid(const struct net_device *br, u16 vid, bool upper)
{
	struct bridge_vlan_info info;

	if (br_vlan_get_info_rcu(br, vid, &info) || !(info.flags & BRIDGE_VLAN_INFO_BRENTRY))
		return false;

	if (info.flags & BRIDGE_VLAN_INFO_UNTAGGED)
		return br->flags & IFF_UP;

	return upper;
}

/* What Linux routes from each port, and the ports whose other frames the gate
 * traps, which it returns. A standalone port, or its LAG, routes the tagged
 * frames of its 802.1Q uppers, and its untagged ones itself. A port of a
 * bridge without VLAN filtering takes tagged frames of any VID into the
 * bridge's own: they are Linux's only through a VLAN upper of the bridge or
 * of the port, which the switch does not route. A port of a bridge with VLAN
 * filtering routes the VLANs whose frames the bridge passes to itself or to
 * its upper for them; its other VLANs are only bridged. Of those that reach
 * the bridge itself only its PVID is looked up here, the CPU routes any other
 * one that is untagged on it. Their ingress VID is the tag's, or the port's
 * PVID for an untagged frame, which the rule's ITAG field holds.
 */
static u64 otto_l3pie_gate_collect(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u64 tag_ports = 0, any_ports = 0;
	struct dsa_port *dp;

	ctrl->gate.n = 0;
	rcu_read_lock();
	dsa_switch_for_each_user_port(dp, priv->ds) {
		struct net_device *dev = dp->user, *upper;
		struct list_head *iter;
		bool tagged = true;
		u16 pvid;

		if (priv->ports[dp->index].bridged) {
			dev = dsa_port_bridge_dev_get(dp);
			if (!dev)
				continue;
			if (!priv->ports[dp->index].vlan_filtering) {
				tag_ports |= BIT_ULL(dp->index);
				continue;
			}
			any_ports |= BIT_ULL(dp->index);
			tagged = false;
			if (!br_vlan_get_pvid_rcu(dev, &pvid) && pvid &&
			    otto_l3pie_bridge_accepts_vid(dev, pvid, false))
				otto_l3pie_gate_allow_vlan(ctrl, dp, pvid);
		} else {
			tag_ports |= BIT_ULL(dp->index);
			upper = netdev_master_upper_dev_get_rcu(dev);
			if (upper && netif_is_lag_master(upper))
				dev = upper;
		}

		netdev_for_each_upper_dev_rcu(dev, upper, iter) {
			u16 vid;

			if (!is_vlan_dev(upper) || !(upper->flags & IFF_UP) ||
			    vlan_dev_vlan_proto(upper) != htons(ETH_P_8021Q))
				continue;

			vid = vlan_dev_vlan_id(upper);
			if (tagged)
				otto_l3pie_gate_allow(ctrl, dp->index,
						      vid | OTTO_L3PIE_GATE_TAGGED);
			else if (otto_l3pie_bridge_accepts_vid(dev, vid, true))
				otto_l3pie_gate_allow_vlan(ctrl, dp, vid);
		}
	}
	rcu_read_unlock();

	ctrl->gate_traps.n = 0;
	otto_pie_set_want(&ctrl->gate_traps, OTTO_L3PIE_GATE_TAGGED, 0, tag_ports);
	otto_pie_set_want(&ctrl->gate_traps, 0, 0, any_ports);

	return tag_ports | any_ports;
}

/* Ports without a VLAN filter take tagged frames of any VID, and a port of a
 * bridge with VLAN filtering takes the frames of VLANs that are only bridged,
 * while Linux routes only frames that reach a device of its own. The route
 * rows do not match the VID, and would route those frames to the switch MAC
 * all the same. The tag gate, a lookup block before the route rows, lets the
 * VLANs Linux routes through with rules without action, so that the route
 * rows decide, and after them traps the other frames from those ports to the
 * CPU, which routes or drops them as Linux does.
 */
static int otto_l3pie_gate_sync(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int err, shut;
	u64 ports;

	if (!ctrl->gate.max)
		return 0;

	ports = otto_l3pie_gate_collect(ctrl);
	err = otto_pie_set_grow(priv, &ctrl->gate_traps) ?:
	      otto_pie_set_sync(priv, &ctrl->gate) ?:
	      otto_pie_set_shrink(priv, &ctrl->gate_traps);

	/* After a failed write a trap may be missing, or a VLAN still be let through. Trap all
	 * frames from those ports until the work has written the rest.
	 */
	ctrl->gate_shut.n = 0;
	if (err)
		otto_pie_set_want(&ctrl->gate_shut, 0, 0, ports);
	shut = otto_pie_set_sync(priv, &ctrl->gate_shut);
	if (err && !shut)
		dev_err(ctrl->dev, "tag gate not written, its ports route through the CPU: %d\n",
			err);
	else if (err || shut)
		dev_err(ctrl->dev, "tag gate not written: %d\n", err ?: shut);

	return err ?: shut;
}

/* A forwarding PIE rule leaves out some ports, see otto_l3pie_ingress_blocked().
 * Write those whose set has changed again, and the tag gate.
 */
static void otto_l3pie_isolation_work(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 isolation_work);
	struct otto_l3_route *r;
	int err;

	/* The next hop of a flow is not looked up again, and its lock comes before those here */
	otto_l3flow_flush_all(ctrl->priv);

	/* What queued the work may still hold RTNL: the gate reads bridges and
	 * uppers only once their change is complete
	 */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	err = otto_l3pie_gate_sync(ctrl);
	/* While the CPU routes no row forwards, and all are written again when that changes */
	if (!otto_l3_route_offloaded(ctrl))
		goto unlock;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->is_host_route || r->row < FIRST_PREFIX_ROW || !r->attr.valid ||
		    r->attr.action != ROUTE_ACT_FORWARD || otto_l3_row_frozen(ctrl, r))
			continue;

		/* A trap that was not written: the next hop may be an old one */
		if (!r->hw_forward) {
			if (!otto_l3_route_trap(ctrl, r)) {
				otto_l3_fib4_trap_report(ctrl, r);
				otto_l3_fib6_flags_report(ctrl, r);
				if (r->vid_lost)
					queue_work(ctrl->priv->wq, &ctrl->bridge_work);
			}
			continue;
		}

		if (r->ingress_blocked != otto_l3pie_ingress_blocked(ctrl, r))
			err = otto_l3_route_rewrite(ctrl, r) ?: err;
	}
unlock:
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	/* No further change may come that would write what failed */
	if (err)
		queue_delayed_work(ctrl->priv->wq, &ctrl->isolation_work, 5 * HZ);
}

int otto_l3pie_isolation_init(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;

	INIT_DELAYED_WORK(&ctrl->isolation_work, otto_l3pie_isolation_work);
	disable_delayed_work(&ctrl->isolation_work);

	return otto_pie_set_init(priv, &ctrl->gate, OTTO_PIE_GATE, otto_l3pie_gate_fill) ?:
	       otto_pie_set_init(priv, &ctrl->gate_traps, OTTO_PIE_GATE_TRAP,
				 otto_l3pie_gate_trap_fill) ?:
	       otto_pie_set_init(priv, &ctrl->gate_shut, OTTO_PIE_GATE_SHUT,
				 otto_l3pie_gate_trap_fill);
}

/* The VLANs of a bridge itself decide, with its uppers, which VLANs the tag
 * gate lets through. DSA passes on none of their flag changes, such as a new
 * PVID. The notifier comes before the change is complete, the work after.
 */
static int otto_l3pie_switchdev_notifier(struct notifier_block *nb, unsigned long event,
					 void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, sw_nb);
	struct switchdev_notifier_port_obj_info *info = ptr;

	if ((event == SWITCHDEV_PORT_OBJ_ADD || event == SWITCHDEV_PORT_OBJ_DEL) &&
	    info->obj->id == SWITCHDEV_OBJ_ID_PORT_VLAN &&
	    netif_is_bridge_master(switchdev_notifier_info_to_dev(&info->info)))
		otto_l3_isolation_changed(ctrl->priv);

	return NOTIFY_DONE;
}

int otto_l3pie_register_notifier(struct otto_l3_ctrl *ctrl)
{
	int err;

	if (!ctrl->priv->pie->regions[OTTO_PIE_GATE].n)
		return 0;

	ctrl->sw_nb.notifier_call = otto_l3pie_switchdev_notifier;
	err = register_switchdev_blocking_notifier(&ctrl->sw_nb);
	if (err)
		ctrl->sw_nb.notifier_call = NULL;

	return err;
}

void otto_l3pie_unregister_notifier(struct otto_l3_ctrl *ctrl)
{
	if (ctrl->sw_nb.notifier_call) {
		unregister_switchdev_blocking_notifier(&ctrl->sw_nb);
		ctrl->sw_nb.notifier_call = NULL;
	}
}

int otto_l3pie_guards_init(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct device *dev = ctrl->dev;
	int err;

	if (regmap_might_sleep(priv->map))
		return dev_err_probe(dev, -EOPNOTSUPP, "FIB lookup needs atomic MMIO\n");
	err = ctrl->cfg->fib_lookup(priv, 0);
	if (err)
		return dev_err_probe(dev, err, "failed to reset FIB holds\n");
	for (int i = 0; i < 2; i++) {
		err = otto_l3pie_fib_guard_write(ctrl, i, true, true);
		if (err)
			return dev_err_probe(dev, err, "failed to stage FIB hold %d\n", i);
	}
	err = ctrl->cfg->fib_lookup(priv, 0);
	if (err)
		return dev_err_probe(dev, err, "failed to enable routing blocks\n");

	return 0;
}

/* An RTL839x routes through PIE rules: each one matches a destination prefix
 * and forwards to the L2 entry of its gateway, and that entry names the
 * ROUTING table row holding the gateway MAC. A rule that traps redirects to the
 * CPU port instead.
 */
static int otto_l3pie_route_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_dsa_priv *priv = ctrl->priv;
	int first = priv->pie->regions[OTTO_PIE_ROUTE].first;
	int rows = PIE_L3_RULES;

	seq_puts(m,
		 " PIE DESTINATION                                      L2_IDX V NH PORT MAC               RVID ROUTE GATEWAY           MAC_ID  PACKETS NOT_FROM\n");

	/* NOT_FROM: the ingress ports a forwarding rule leaves to the trap rule after it */
	for (int idx = 0; idx < rows; idx++) {
		char dst[INET6_ADDRSTRLEN + sizeof("/128")];
		struct otto_l2_entry e = {};
		struct otto_l3_dmac dmac;
		struct pie_rule pr;
		u8 gw[ETH_ALEN];

		if (!(idx % 64))
			cond_resched();

		otto_pie_region_read(priv, OTTO_PIE_ROUTE, idx, &pr);
		if (!pr.valid || !pr.fwd_sel || (pr.fwd_act != PIE_ACT_ROUTE_UC &&
						 pr.fwd_act != PIE_ACT_REDIRECT_TO_PORT))
			continue;

		if (pr.is_ipv6)
			snprintf(dst, sizeof(dst), "%pI6c/%d", &pr.dip6,
				 otto_l3_mask6_len(&pr.dip6_m));
		else
			snprintf(dst, sizeof(dst), "%pI4/%d", &pr.dip, inet_mask_len(pr.dip_m));

		if (pr.fwd_act == PIE_ACT_REDIRECT_TO_PORT) {
			seq_printf(m, "%4d %-48s   trap", first + idx, dst);
			seq_puts(m, " -  -    -                 -    -     -                 -      -");
			goto packets;
		}

		seq_printf(m, "%4d %-48s %6d", first + idx, dst, pr.fwd_data);

		otto_l2_read(priv, pr.fwd_data, &e);
		if (!e.valid) {
			seq_puts(m, " 0  -    -                 -    -     -                 -      -");
		} else {
			seq_printf(m, " %d %2d %4d %pM %4d", e.valid, e.next_hop, e.port, e.mac, e.rvid);

			if (e.next_hop && ctrl->cfg->get_dmac(ctrl, e.nh_route_id, &dmac)) {
				seq_printf(m, " %5d %17s %6s", e.nh_route_id, "-", "-");
			} else if (e.next_hop) {
				u64_to_ether_addr(dmac.mac, gw);
				seq_printf(m, " %5d %pM %6d", e.nh_route_id, gw, dmac.smac_id);
			} else {
				seq_puts(m, "     -                 -      -");
			}
		}

packets:
		if (pr.log_sel)
			seq_printf(m, " %8u", priv->stats->packet_cntr_read(priv, pr.log_data));
		else
			seq_puts(m, "        -");
		seq_printf(m, " %llx\n", pr.spm_m);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(otto_l3pie_route);

void otto_l3pie_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (root)
		debugfs_create_file("routes", 0400, root, ctrl, &otto_l3pie_route_fops);
}

/* RTL83xx has neither next hop entries nor egress interfaces. The rule of a flow names the L2
 * entry of the station, that one names the row with its MAC address, and the frame leaves with
 * a MAC address of the switch.
 */
static void otto_l3pie_flow_nexthop_release(struct otto_l3_ctrl *ctrl, struct otto_l3_nexthop *nh)
{
	otto_fdb_nexthop_del(ctrl->priv, &nh->fdb);
	otto_l3_dmac_put(ctrl, nh->dmac_id);
	otto_l3pie_switch_mac_put(ctrl, nh->if_id);
}

static int otto_l3pie_flow_nexthop_get(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh,
				       u64 smac, u64 dmac, u16 vid, int port, int in_port)
{
	struct otto_l3_dmac key = { .mac = dmac };
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	int err;

	err = otto_l3_flow_nexthop_init(priv, nh, smac, dmac, vid, port);
	if (err)
		return err;

	if (otto_l3pie_egress_blocked(priv, port, vid) & BIT_ULL(in_port))
		return -EOPNOTSUPP;

	guard(mutex)(&ctrl->resource_lock);

	nh->if_id = otto_l3pie_switch_mac_get(ctrl, smac);
	if (nh->if_id < 0)
		return nh->if_id;

	/* On RTL839x the row with the MAC address of the station names that of the switch as well,
	 * and a route may already have one with another
	 */
	if (nh->if_id > 0)
		key.smac_id = nh->if_id;
	err = otto_l3pie_l2_entry_conflicts(ctrl, nh, &key) ? -EBUSY :
	      otto_l3_flow_station_get(ctrl, nh, &key, port);
	if (err)
		otto_l3pie_flow_nexthop_release(ctrl, nh);
	else
		nh->id = nh->fdb.l2_id;

	return err;
}

static void otto_l3pie_flow_nexthop_put(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh)
{
	guard(mutex)(&priv->l3_ctrl->resource_lock);

	otto_l3pie_flow_nexthop_release(priv->l3_ctrl, nh);
}

/* Take the first free row for an IPv4 flow, and the last free pair for an IPv6 one. They have
 * the same rows on RTL838x and a block each on RTL839x.
 */
static int otto_l3pie_flow_rows_get(struct otto_dsa_priv *priv, int rows)
{
	const struct otto_pie_cfg *cfg = priv->pie;
	int end4 = otto_pie_flow4_end(cfg);
	int idx;

	guard(mutex)(&priv->pie_mutex);

	if (rows == 1) {
		idx = find_next_zero_bit(priv->pie_use_bm, end4, cfg->flow_first);
		if (idx == end4)
			return -ENOSPC;
	} else {
		for (idx = cfg->flow_end - 2; idx >= cfg->flow6_first; idx -= 2)
			if (find_next_bit(priv->pie_use_bm, idx + 2, idx) == idx + 2)
				break;
		if (idx < cfg->flow6_first)
			return -ENOSPC;
	}
	bitmap_set(priv->pie_use_bm, idx, rows);

	return idx;
}

/* Bits of PIE_FIELD_L34_HEADER */
#define RTL83XX_L34_IP6_EXT	GENMASK(13, 8)	/* extension headers */
#define RTL83XX_L34_IP4_MF	BIT(14)

/* The rule leaves to the CPU what it has to see: fragments, extension headers, and the TCP flags
 * that the match of the flow names. The routing engine traps a packet whose TTL runs out.
 */
static int otto_l3pie_flow_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	int idx, err;

	/* It tells netfilter that the flow is in use, so there is no flow without */
	pr->packet_cntr = otto_stats_packet_cntr_alloc(priv);
	if (pr->packet_cntr < 0)
		return -ENOSPC;
	pr->log_data = pr->packet_cntr;
	pr->last_packet_cnt = 0;

	pr->key.dmac_hit_sw = true;
	pr->mask.dmac_hit_sw = true;
	pr->l34_header_m = pr->is_ipv6 ? RTL83XX_L34_IP6_EXT : RTL83XX_L34_IP4_MF;
	pr->n_rows = otto_pie_rule_needs_pair(pr) ? 2 : 1;

	idx = otto_l3pie_flow_rows_get(priv, pr->n_rows);
	err = idx < 0 ? idx : otto_pie_rule_install(priv, pr, idx);
	if (!err)
		return 0;

	if (idx >= 0)
		otto_pie_rule_clear(priv, idx, pr->n_rows);
	otto_stats_packet_cntr_free(priv, pr->packet_cntr);
	pr->packet_cntr = -1;

	return err;
}

static void otto_l3pie_flow_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	otto_pie_rule_clear(priv, pr->id, pr->n_rows);
	otto_stats_packet_cntr_free(priv, pr->packet_cntr);
	pr->packet_cntr = -1;
}

const struct otto_l3flow_cfg otto_l3flow_83xx_cfg = {
	.setup = otto_pie_83xx_flow_reserve,
	.cleanup = otto_pie_83xx_flow_release,
	.rule_add = otto_l3pie_flow_rule_add,
	.rule_rm = otto_l3pie_flow_rule_rm,
	.nexthop_get = otto_l3pie_flow_nexthop_get,
	.nexthop_put = otto_l3pie_flow_nexthop_put,
};
