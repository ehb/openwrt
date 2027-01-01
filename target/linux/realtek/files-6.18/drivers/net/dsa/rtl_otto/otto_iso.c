// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 */

#include <linux/bitfield.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_iso.h"
#include "otto_lag.h"

#define RTL838X_L2_IGR_P_FLTR			(0x3354)
#define RTL838X_PORT_ISO_CTRL			(0x4100)
#define RTL838X_PORT_ISO_VB_CTRL		(0x4174)
#define   RTL83XX_PORT_ISO_VB_FWD_VID		2
#define RTL838X_PORT_ISO_VB_ISO_PM_CTRL		(0x4178)
#define RTL839X_L2_IGR_P_FLTR			(0x3b6c)
#define RTL839X_PORT_ISO_CTRL			(0x1400)
#define RTL839X_PORT_ISO_VB_CTRL		(0x2300)
#define RTL839X_PORT_ISO_VB_ISO_PM_CTRL		(0x2304)
#define RTL930X_L2_SRC_P_FLTR			(0x940c)
#define RTL931X_L2_SRC_P_FLTR			(0xcda4)

/* The last word of an entry of PORT_ISO_VB_ISO_PM_CTRL, the same in all families. RTL838x
 * knows only one VID and ignores the upper one.
 */
#define OTTO_ISO_VB_VID_UPPER			GENMASK(24, 13)
#define OTTO_ISO_VB_VID_LOWER			GENMASK(12, 1)
#define OTTO_ISO_VB_VALID			BIT(0)

/* While the filter of @port is on, the switch takes @port out of the ports a
 * bridged frame from it leaves through, whether the frame is flooded or not.
 */
static void otto_iso_src_port_filter_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	u32 bit = BIT(port % 32);

	regmap_write_bits(priv->map, priv->iso->src_port_filter + port / 32 * 4,
			  bit, enable ? bit : 0);
}

/* The ports the switch lets @port send to. A LAG in no bridge can route from
 * one of its VLANs to another, and the frame leaves through any member. The
 * switch sends no bridged frame back to the LAG it came from.
 */
static u64 otto_iso_port_mask(struct otto_dsa_priv *priv, int port)
{
	struct otto_dsa_port *p = &priv->ports[port];
	int group;

	if (!priv->iso->masks_routes || p->bridged)
		return p->pm;

	group = otto_lag_find_group_from_port(priv, port);

	return group < 0 ? p->pm : p->pm | priv->lags_port_members[group];
}

void otto_iso_port_set(struct otto_dsa_priv *priv, int port)
{
	if (priv->ports[port].enable)
		priv->iso->set(priv, port, otto_iso_port_mask(priv, port));
}

/* @ports joined or left a LAG, or are its other members */
void otto_iso_lag_changed(struct otto_dsa_priv *priv, u64 ports)
			  __must_hold(&priv->reg_mutex)
{
	struct dsa_port *dp;

	if (!priv->iso->masks_routes)
		return;

	dsa_switch_for_each_user_port(dp, priv->ds)
		if (ports & BIT_ULL(dp->index))
			otto_iso_port_set(priv, dp->index);

	otto_dsa_isolation_changed(priv);
}

void otto_iso_update_port_member(struct otto_dsa_priv *priv, int port,
				 const struct net_device *bridge_dev, bool join)
				 __must_hold(&priv->reg_mutex)
{
	struct dsa_port *dp = dsa_to_port(priv->ds, port);
	struct otto_dsa_port *p = &priv->ports[port];
	struct dsa_port *cpu_dp = dp->cpu_dp;
	u64 port_mask = BIT_ULL(cpu_dp->index);
	struct otto_dsa_port *other_p;
	struct dsa_port *other_dp;
	bool hairpin, isolated;
	int other_port;

	dsa_switch_for_each_user_port(other_dp, priv->ds) {
		other_port = other_dp->index;
		other_p = &priv->ports[other_port];

		if (dp == other_dp)
			continue;

		if (!dsa_port_offloads_bridge_dev(other_dp, bridge_dev))
			continue;

		isolated = p->isolated && other_p->isolated;

		if (join && !isolated) {
			port_mask |= BIT_ULL(other_port);
			other_p->pm |= BIT_ULL(port);
		} else {
			other_p->pm &= ~BIT_ULL(port);
		}

		otto_iso_port_set(priv, other_port);
	}

	/* An isolated port gets nothing back from itself in Linux either */
	hairpin = join && p->hairpin && !p->isolated;
	if (hairpin)
		port_mask |= BIT_ULL(port);
	otto_iso_src_port_filter_set(priv, port, !hairpin);

	p->pm = port_mask;
	otto_iso_port_set(priv, port);
}

/* The port isolation mask of an RTL838x or RTL839x applies to frames routed in
 * hardware as well, and nothing lets a route bypass it (RTL930x has
 * PORT_ISO_RESTRICT_ROUTE_CTRL for that). A frame routed out of @port from a
 * port whose mask does not hold it is dropped: a port outside its bridge, or
 * an isolated port when @port is isolated too, otto_iso_update_port_member().
 * The switch moves a learnt gateway to another port of its bridge without the
 * driver hearing of it, so for a bridge port this holds for all enabled ports
 * of the bridge, and for a member of a LAG in no bridge for all members. A port
 * that is not enabled receives nothing and is left out.
 */
u64 otto_iso_83xx_ingress_blocked(struct otto_dsa_priv *priv, int port)
{
	const struct net_device *br = NULL;
	struct dsa_port *dp;
	u64 targets = BIT_ULL(port);
	u64 blocked = 0;
	int group;

	/* The masks change under reg_mutex, and a u64 is two loads on these CPUs */
	guard(mutex)(&priv->reg_mutex);

	if (port < priv->ds->num_ports)
		br = priv->ports[port].bridge_dev;
	if (br)
		dsa_switch_for_each_user_port(dp, priv->ds)
			if (priv->ports[dp->index].enable &&
			    priv->ports[dp->index].bridge_dev == br)
				targets |= BIT_ULL(dp->index);

	group = br ? -ENOENT : otto_lag_find_group_from_port(priv, port);
	if (group >= 0)
		targets |= priv->lags_port_members[group];

	dsa_switch_for_each_user_port(dp, priv->ds) {
		u64 others = targets & ~BIT_ULL(dp->index);

		if (priv->ports[dp->index].enable &&
		    (otto_iso_port_mask(priv, dp->index) & others) != others)
			blocked |= BIT_ULL(dp->index);
	}

	return blocked;
}

/* In VLAN @vid the ports in @open, which has to hold that of the CPU, reach all others, the
 * rest only them. A @vid of 0 frees entry @idx.
 */
void otto_iso_vlan_set(struct otto_dsa_priv *priv, int idx, u16 vid, u64 open)
{
	u32 entry[] = {
		upper_32_bits(open),
		lower_32_bits(open),
		FIELD_PREP(OTTO_ISO_VB_VID_UPPER, vid) | FIELD_PREP(OTTO_ISO_VB_VID_LOWER, vid) |
		FIELD_PREP(OTTO_ISO_VB_VALID, !!vid),
	};
	int words = DIV_ROUND_UP(priv->r->cpu_port + 1, 32) + 1;

	regmap_write(priv->map, priv->iso->vlan_ctrl, RTL83XX_PORT_ISO_VB_FWD_VID);
	regmap_bulk_write(priv->map, priv->iso->vlan_entries + idx * words * 4,
			  &entry[3 - words], words);
}

/* The CPU port reaches the ports that are enabled */
void otto_iso_cpu_port_sync(struct otto_dsa_priv *priv)
{
	u64 ports = 0;

	for (int i = 0; i <= priv->r->cpu_port; i++)
		if (priv->ports[i].enable)
			ports |= BIT_ULL(i);

	priv->iso->set(priv, priv->r->cpu_port, ports);
}

/* Registers, with one word for the ports or two */
static void otto_iso_83xx_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	/* The isolation mask also applies to frames routed in hardware, which
	 * may have to leave through the port they came in on. The SDK keeps a
	 * port in its own mask; a bridged frame is still not sent back out of
	 * its ingress port.
	 */
	u64 ports = dest_matrix | BIT_ULL(source);
	u32 row[] = { upper_32_bits(ports), lower_32_bits(ports) };
	int words = DIV_ROUND_UP(priv->r->cpu_port + 1, 32);

	regmap_bulk_write(priv->map, priv->iso->port_ctrl + source * words * 4,
			  &row[2 - words], words);
}

/* A table, with the ports in the upper bits of a row */
static void otto_iso_93xx_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	u64 ports = dest_matrix << priv->iso->table_shift;
	u32 row[] = { upper_32_bits(ports), lower_32_bits(ports) };
	int words = DIV_ROUND_UP(priv->r->cpu_port + 1, 32);

	otto_table_write_bytes(priv->iso->table, source, &row[2 - words], words * 4);
}

const struct otto_iso_cfg otto_iso_838x_cfg = {
	.masks_routes = true,
	.port_ctrl = RTL838X_PORT_ISO_CTRL,
	.set = otto_iso_83xx_set,
	.src_port_filter = RTL838X_L2_IGR_P_FLTR,
	.vlan_ctrl = RTL838X_PORT_ISO_VB_CTRL,
	.vlan_entries = RTL838X_PORT_ISO_VB_ISO_PM_CTRL,
};

const struct otto_iso_cfg otto_iso_839x_cfg = {
	.masks_routes = true,
	.port_ctrl = RTL839X_PORT_ISO_CTRL,
	.set = otto_iso_83xx_set,
	.src_port_filter = RTL839X_L2_IGR_P_FLTR,
	.vlan_ctrl = RTL839X_PORT_ISO_VB_CTRL,
	.vlan_entries = RTL839X_PORT_ISO_VB_ISO_PM_CTRL,
};

const struct otto_iso_cfg otto_iso_930x_cfg = {
	.set = otto_iso_93xx_set,
	.src_port_filter = RTL930X_L2_SRC_P_FLTR,
	.table = RTL9300_TBL_PORT_ISO_CTRL,
	.table_shift = 3,
};

const struct otto_iso_cfg otto_iso_931x_cfg = {
	.set = otto_iso_93xx_set,
	.src_port_filter = RTL931X_L2_SRC_P_FLTR,
	.table = RTL9310_TBL_PORT_ISO_CTRL,
	.table_shift = 7,
};
