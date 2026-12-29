// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/soc/realtek/otto_common.h>
#include <net/dsa.h>

#include "otto_mirror.h"
#include "otto_dsa.h"

#define RTL838X_MIR_CTRL_QID_EN			BIT(17)
#define RTL838X_MIR_CTRL_QID			GENMASK(16, 14)
#define RTL838X_MIR_SAMPLE_RATE_CTRL(group)	(0x5D34 + (((group) >> 1) << 2))
#define   RTL838X_MIR_SAMPLE_RATE_SHIFT(group)	(((group) & 1) << 4)
#define RTL838X_MIR_QID_CTRL(group)		(0xAD44 + ((group) << 2))
#define   RTL838X_MIR_QID_CTRL_QID		GENMASK(3, 1)
#define   RTL838X_MIR_QID_CTRL_EN		BIT(0)
#define RTL838X_MIR_RSPAN_VLAN_CTRL		0xA340
#define RTL838X_MIR_RSPAN_TX_CTRL		0xA350

#define RTL930X_MIR_CTRL			(0xA2A0)
#define RTL930X_MIR_DPM_CTRL			(0xA2C0)
#define RTL930X_MIR_SPM_CTRL			(0xA2B0)

#define RTL931X_MIR_CTRL			(0xAF00)
#define RTL931X_MIR_DPM_CTRL			(0xAF30)
#define RTL931X_MIR_SPM_CTRL			(0xAF10)

static int otto_mirror_838x_get_config(struct otto_mirror_config *config, int group, int port)
{
	config->ctrl = RTL838X_MIR_CTRL + group * 4;
	config->spm = RTL838X_MIR_SPM_CTRL + group * 4;
	config->dpm = RTL838X_MIR_DPM_CTRL + group * 4;

	/* Enable mirroring to destination port */
	config->val = BIT(0);
	config->val |= port << 4;

	/* Enable mirroring to port across VLANs */
	config->val |= BIT(11);

	/* A PIE rule picks the frames alone, whatever the port masks hold */
	config->val |= BIT(18);

	return 0;
}

static int otto_mirror_839x_get_config(struct otto_mirror_config *config, int group, int port)
{
	config->ctrl = RTL839X_MIR_CTRL + group * 4;
	config->spm = RTL839X_MIR_SPM_CTRL + group * 8;
	config->dpm = RTL839X_MIR_DPM_CTRL + group * 8;

	/* Enable mirroring to destination port */
	config->val = BIT(0);
	config->val |= port << 4;

	return 0;
}

static int otto_mirror_930x_get_config(struct otto_mirror_config *config, int group, int port)
{
	config->ctrl = RTL930X_MIR_CTRL + group * 4;
	config->spm = RTL930X_MIR_SPM_CTRL + group * 4;
	config->dpm = RTL930X_MIR_DPM_CTRL + group * 4;

	/* Enable mirroring to destination port */
	config->val = BIT(0);
	config->val |= port << 9;

	/* direction of traffic to be mirrored when a packet
	 * hits both SPM and DPM ports: prefer egress
	 */
	config->val |= BIT(4);

	return 0;
}

static int otto_mirror_931x_get_config(struct otto_mirror_config *config, int group, int port)
{
	config->ctrl = RTL931X_MIR_CTRL + group * 4;
	config->spm = RTL931X_MIR_SPM_CTRL + group * 8;
	config->dpm = RTL931X_MIR_DPM_CTRL + group * 8;

	/* Enable mirroring to destination port */
	config->val = BIT(0);
	config->val |= port << 9;

	/* direction of traffic to be mirrored when a packet
	 * hits both SPM and DPM ports: prefer egress
	 */
	config->val |= BIT(4);

	return 0;
}

const struct otto_mirror_cfg otto_mirror_838x_cfg = {
	.get_config = otto_mirror_838x_get_config,
	.set_target = otto_qos_838x_set_mirror_target,
	.pie_group = true,
	.tag_reg = RTL838X_MIR_RSPAN_VLAN_CTRL,
	.tag_add_reg = RTL838X_MIR_RSPAN_TX_CTRL,
};

const struct otto_mirror_cfg otto_mirror_839x_cfg = {
	.get_config = otto_mirror_839x_get_config,
	.pie_group = true,
};

const struct otto_mirror_cfg otto_mirror_930x_cfg = {
	.get_config = otto_mirror_930x_get_config,
};

const struct otto_mirror_cfg otto_mirror_931x_cfg = {
	.get_config = otto_mirror_931x_get_config,
};

/* Caller must hold priv->reg_mutex */
static int otto_mirror_group_find(struct otto_dsa_priv *priv, int port, u32 rate, u32 tag)
{
	int group;

	for (group = 0; group < 4; group++)
		if (priv->mirror_group_ports[group] == port &&
		    priv->mirror_group_rate[group] == rate &&
		    priv->mirror_group_tag[group] == tag)
			return group;
	for (group = 0; group < 4; group++)
		if (priv->mirror_group_ports[group] < 0)
			return group;

	return -ENOSPC;
}

/* Have a group pass one frame in @rate, into the queue for samples, or all of them for 0 */
static int otto_mirror_838x_group_sample(struct otto_dsa_priv *priv, int group, u32 rate)
{
	int shift = RTL838X_MIR_SAMPLE_RATE_SHIFT(group);
	u32 qid = 0;
	int err;

	/* The register holds how many frames to leave out in between */
	err = regmap_update_bits(priv->map, RTL838X_MIR_SAMPLE_RATE_CTRL(group),
				 0xffff << shift, (rate ? rate - 1 : 0) << shift);
	if (err)
		return err;

	/* The vendor SDK sets the queue here and in RTL838X_MIR_CTRL */
	if (rate)
		qid = RTL838X_MIR_QID_CTRL_EN |
		      FIELD_PREP(RTL838X_MIR_QID_CTRL_QID, RTL838X_CPU_QUEUE_SAMPLE);
	err = regmap_write(priv->map, RTL838X_MIR_QID_CTRL(group), qid);
	if (!err)
		priv->mirror_group_rate[group] = rate;

	return err;
}

/* Have a group put a VLAN tag in front of its copies, or none for 0 */
static int otto_mirror_group_tag_set(struct otto_dsa_priv *priv, int group, u32 tag)
{
	int err = 0;

	if (tag == priv->mirror_group_tag[group])
		return 0;

	if (tag)
		err = regmap_write(priv->map, priv->mirror->tag_reg + group * 4, tag);
	if (!err)
		err = regmap_update_bits(priv->map, priv->mirror->tag_add_reg, BIT(group),
					 tag ? BIT(group) : 0);
	if (!err)
		priv->mirror_group_tag[group] = tag;

	return err;
}

/* Caller must hold priv->reg_mutex */
static void otto_mirror_group_release(struct otto_dsa_priv *priv, int group,
				      struct otto_mirror_config *config)
{
	int port = priv->mirror_group_ports[group];
	bool target = false;
	u32 val;

	if (priv->mirror_group_flower[group])
		return;

	for (int i = 0; i < DIV_ROUND_UP(priv->r->cpu_port + 1, 32); i++) {
		if (regmap_read(priv->map, config->spm + i * 4, &val) || val)
			return;
		if (regmap_read(priv->map, config->dpm + i * 4, &val) || val)
			return;
	}

	priv->mirror_group_ports[group] = -1;
	regmap_write(priv->map, config->ctrl, 0);
	otto_mirror_group_tag_set(priv, group, 0);
	for (int i = 0; i < 4; i++)
		target |= priv->mirror_group_ports[i] == port;
	/* The target of a group for samples is the CPU port, it keeps its thresholds */
	if (priv->mirror->set_target && port != priv->r->cpu_port && !target)
		priv->mirror->set_target(priv, port, false);
	if (priv->mirror_group_rate[group])
		otto_mirror_838x_group_sample(priv, group, 0);
}

/* RTL838x has no sampler for a port. A mirror group can pass one frame in n, and the CPU port
 * can be its target. Ports with the same rate share a group, and its count of frames.
 */
int otto_mirror_838x_port_sample_set(struct otto_dsa_priv *priv, int port, u32 rate)
{
	int cpu_port = priv->r->cpu_port, group, err;
	struct otto_mirror_config config;

	lockdep_assert_held(&priv->reg_mutex);

	if (!rate) {
		for (group = 0; group < 4; group++) {
			if (priv->mirror_group_ports[group] != cpu_port)
				continue;

			otto_mirror_838x_get_config(&config, group, cpu_port);
			regmap_clear_bits(priv->map, config.spm, BIT(port));
			otto_mirror_group_release(priv, group, &config);
		}

		return 0;
	}

	group = otto_mirror_group_find(priv, cpu_port, rate, 0);
	if (group < 0)
		return group;

	/* Taken from here on, for otto_mirror_sample_copy() and the release */
	WRITE_ONCE(priv->mirror_group_ports[group], cpu_port);
	otto_mirror_838x_get_config(&config, group, cpu_port);
	config.val |= RTL838X_MIR_CTRL_QID_EN |
		      FIELD_PREP(RTL838X_MIR_CTRL_QID, RTL838X_CPU_QUEUE_SAMPLE);

	err = otto_mirror_838x_group_sample(priv, group, rate);
	if (!err)
		err = regmap_set_bits(priv->map, config.spm, BIT(port));
	if (!err)
		err = regmap_write(priv->map, config.ctrl, config.val);
	if (err) {
		regmap_clear_bits(priv->map, config.spm, BIT(port));
		otto_mirror_group_release(priv, group, &config);
	}

	return err;
}

/* Whether a frame is a copy for psample, made by one of the mirror @groups in its CPU tag.
 * A group with the CPU port as target and no rate mirrors for tc, to a foreign device. After
 * a rule is deleted a last copy may still come from a group that is free by then.
 */
bool otto_mirror_sample_copy(struct net_device *conduit, unsigned int groups)
{
	struct dsa_port *cpu_dp = conduit->dsa_ptr;
	struct otto_dsa_priv *priv;

	if (!cpu_dp)
		return false;

	priv = cpu_dp->ds->priv;
	for (int group = 0; group < 4; group++) {
		if (groups & BIT(group) && (READ_ONCE(priv->mirror_group_ports[group]) < 0 ||
					    READ_ONCE(priv->mirror_group_rate[group])))
			return true;
	}

	return false;
}

int otto_mirror_port_add(struct dsa_switch *ds, int port,
			 struct dsa_mall_mirror_tc_entry *mirror,
			 bool ingress, struct netlink_ext_ack *extack)
{
	/* We support 4 mirror groups, one destination port per group */
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_mirror_config config;
	u32 pm_bit = BIT(port % 32), val;
	int pm_offset, pm_reg, group, r;

	if (!priv->mirror->get_config)
		return -EOPNOTSUPP;

	guard(mutex)(&priv->tc_flow_lock);

	pm_offset = (priv->r->cpu_port >= 32 && port < 32) ? 4 : 0;
	scoped_guard(mutex, &priv->reg_mutex) {
		if (ingress && priv->ports[port].tc_rules) {
			NL_SET_ERR_MSG_MOD(extack, "the port has flower rules");
			return -EBUSY;
		}

		if (ingress && priv->ports[port].sample_cookie) {
			NL_SET_ERR_MSG_MOD(extack, "the port samples its frames");
			return -EBUSY;
		}

		if (ingress && priv->ports[port].storm_bcast) {
			NL_SET_ERR_MSG_MOD(extack, "the port polices broadcast frames");
			return -EBUSY;
		}

		if (ingress && priv->ports[port].rate_police_ingress == OTTO_TC_POLICER_MATCHALL) {
			NL_SET_ERR_MSG_MOD(extack, "the port polices all frames");
			return -EBUSY;
		}

		group = otto_mirror_group_find(priv, mirror->to_local_port, 0, 0);
		if (group < 0)
			return group;

		r = priv->mirror->get_config(&config, group, mirror->to_local_port);
		if (r < 0)
			return r;

		regmap_write(priv->map, config.ctrl, config.val);

		pm_reg = ingress ? config.spm : config.dpm;
		r = regmap_read(priv->map, pm_reg + pm_offset, &val);
		if (r)
			return r;
		if (val & pm_bit)
			return -EEXIST;

		regmap_set_bits(priv->map, pm_reg + pm_offset, pm_bit);
		priv->mirror_group_ports[group] = mirror->to_local_port;
		if (priv->mirror->set_target)
			priv->mirror->set_target(priv, mirror->to_local_port, true);
		if (ingress)
			priv->ports[port].ingress_mirrors++;
	}

	return 0;
}

void otto_mirror_port_del(struct dsa_switch *ds, int port,
			  struct dsa_mall_mirror_tc_entry *mirror)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_mirror_config config;
	int pm_offset, pm_reg, group, r;
	u32 pm_bit = BIT(port % 32);

	if (!priv->mirror->get_config)
		return;

	pm_offset = (priv->r->cpu_port >= 32 && port < 32) ? 4 : 0;
	scoped_guard(mutex, &priv->reg_mutex) {
		if (mirror->ingress)
			priv->ports[port].ingress_mirrors--;

		for (group = 0; group < 4; group++) {
			if (priv->mirror_group_ports[group] == mirror->to_local_port &&
			    !priv->mirror_group_rate[group] && !priv->mirror_group_tag[group])
				break;
		}
		if (group >= 4)
			return;

		r = priv->mirror->get_config(&config, group, mirror->to_local_port);
		if (r < 0)
			return;

		pm_reg = mirror->ingress ? config.spm : config.dpm;
		regmap_clear_bits(priv->map, pm_reg + pm_offset, pm_bit);

		otto_mirror_group_release(priv, group, &config);
	}
}

/* A flower rule mirrors through the group of its mirror port and VLAN tag: the ACL mirror
 * action picks the frames, the group's port masks stay as they are.
 */
int otto_mirror_group_get(struct otto_dsa_priv *priv, int port, u32 tag)
{
	struct otto_mirror_config config;
	int group, r;

	if (!priv->mirror->get_config)
		return -EOPNOTSUPP;

	scoped_guard(mutex, &priv->reg_mutex) {
		group = otto_mirror_group_find(priv, port, 0, tag);
		if (group < 0)
			return group;

		r = priv->mirror->get_config(&config, group, port);
		if (r < 0)
			return r;
		r = otto_mirror_group_tag_set(priv, group, tag);
		if (r)
			return r;

		regmap_write(priv->map, config.ctrl, config.val);
		priv->mirror_group_ports[group] = port;
		if (priv->mirror->set_target)
			priv->mirror->set_target(priv, port, true);
		priv->mirror_group_flower[group]++;
	}

	return group;
}

void otto_mirror_group_put(struct otto_dsa_priv *priv, int group)
{
	struct otto_mirror_config config;

	scoped_guard(mutex, &priv->reg_mutex) {
		priv->mirror_group_flower[group]--;
		if (!priv->mirror->get_config(&config, group, priv->mirror_group_ports[group]))
			otto_mirror_group_release(priv, group, &config);
	}
}
