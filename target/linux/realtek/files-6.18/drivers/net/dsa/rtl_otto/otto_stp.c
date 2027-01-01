// SPDX-License-Identifier: GPL-2.0-only

#include <linux/if_bridge.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <net/dsa.h>
#include <net/switchdev.h>

#include "otto_dsa.h"
#include "otto_stp.h"

#define RTL838X_VLAN_STP_CTRL			(0x3b20)
#define RTL839X_ST_CTRL				(0x27e4)
#define RTL930X_ST_CTRL				(0x8798)
#define RTL931X_ST_CTRL				(0x8000)

static void otto_stp_838x_init(struct otto_dsa_priv *priv)
{
	regmap_write(priv->map, RTL838X_VLAN_STP_CTRL, 0);
}

const struct otto_stp_cfg otto_stp_838x_cfg = {
	.msti_port_offset = 0,
	.msti_tbl = RTL8380_TBL_MSTI,
	.msti_words = 2,
	.n_mst = 64,

	.init = otto_stp_838x_init,
};

static void otto_stp_839x_init(struct otto_dsa_priv *priv)
{
	regmap_write(priv->map, RTL839X_ST_CTRL, 0);
}

const struct otto_stp_cfg otto_stp_839x_cfg = {
	.msti_port_offset = 12,
	.msti_tbl = RTL8390_TBL_MSTI,
	.msti_words = 4,
	.n_mst = 256,

	.init = otto_stp_839x_init,
};

static void otto_stp_930x_init(struct otto_dsa_priv *priv)
{
	regmap_write(priv->map, RTL930X_ST_CTRL, 0);
}

const struct otto_stp_cfg otto_stp_930x_cfg = {
	.msti_port_offset = 3,
	.msti_tbl = RTL9300_TBL_MSTI,
	.msti_words = 2,
	.n_mst = 64,

	.init = otto_stp_930x_init,
};

static void otto_stp_931x_init(struct otto_dsa_priv *priv)
{
	regmap_write(priv->map, RTL931X_ST_CTRL, 0);
}

const struct otto_stp_cfg otto_stp_931x_cfg = {
	.msti_port_offset = 8,
	.msti_tbl = RTL9310_TBL_MSTI,
	.msti_words = 4,
	.n_mst = 128,

	.init = otto_stp_931x_init,
};

/* Keep the buffer size passed to the table API equal to the MSTI row size. */
union otto_stp_row {
	u32 narrow[2];
	u32 wide[4];
};

/* Each word holds 16 two-bit states, starting in the last word of the row. */
static void otto_stp_port_field(const struct otto_stp_cfg *cfg, int port,
				int *word, int *shift)
{
	port += cfg->msti_port_offset;
	*word = cfg->msti_words - 1 - port / 16;
	*shift = 2 * (port % 16);
}

static int otto_stp_get(struct otto_dsa_priv *priv, u16 msti, int port)
{
	const struct otto_stp_cfg *cfg = priv->stp;
	union otto_stp_row row;
	int word, shift, err;

	otto_stp_port_field(cfg, port, &word, &shift);
	if (cfg->msti_words == 2)
		err = otto_table_read(cfg->msti_tbl, msti, &row.narrow);
	else
		err = otto_table_read(cfg->msti_tbl, msti, &row.wide);
	if (err)
		return err;

	return (row.wide[word] >> shift) & 3;
}

static void otto_stp_set(struct otto_dsa_priv *priv, u16 msti, int port, u32 state)
{
	const struct otto_stp_cfg *cfg = priv->stp;
	union otto_stp_row row;
	int word, shift, tbl, err;

	otto_stp_port_field(cfg, port, &word, &shift);
	tbl = otto_table_acquire(cfg->msti_tbl);
	if (tbl < 0)
		return;

	if (cfg->msti_words == 2)
		err = __otto_table_read(tbl, msti, &row.narrow);
	else
		err = __otto_table_read(tbl, msti, &row.wide);
	if (err)
		goto out;

	row.wide[word] = (row.wide[word] & ~(3U << shift)) | (state << shift);
	if (cfg->msti_words == 2)
		__otto_table_write(tbl, msti, &row.narrow);
	else
		__otto_table_write(tbl, msti, &row.wide);
out:
	otto_table_release(tbl);
}

static void otto_stp_port_slot_state_set(struct otto_dsa_priv *priv, int port,
					 u8 state, u16 mst_slot)
					 __must_hold(&priv->reg_mutex)
{
	struct dsa_port *dp;
	int hw_state;

	if (port >= priv->r->cpu_port)
		return;

	if (mst_slot)
		priv->msts[mst_slot - 1].port_req[port] = state;

	/* With tx_uses_member_mask, a LAG member that may not transmit is
	 * taken out of the hardware trunk. With link up it then floods and
	 * learns as a port of its own, next to the trunk the bridge sees as
	 * one port: a loop STP cannot break. Keep such a port blocking until
	 * it may transmit, in the CIST and in every MSTI; the state to return
	 * to stays in dp->stp_state (CIST) and in port_req (MSTI). Only ports
	 * that are members in the driver count: DSA still has dp->lag set
	 * while it rolls back a failed join, and for a LAG the driver does not
	 * offload.
	 */
	dp = dsa_to_port(priv->ds, port);
	if (priv->lag->tx_uses_member_mask && dp &&
	    (priv->lagmembers & BIT_ULL(port)) &&
	    !dp->lag_tx_enabled && state != BR_STATE_DISABLED)
		state = BR_STATE_BLOCKING;

	switch (state) {
	case BR_STATE_DISABLED:
		hw_state = 0;
		break;
	case BR_STATE_BLOCKING:
	case BR_STATE_LISTENING:
		hw_state = 1;
		break;
	case BR_STATE_LEARNING:
		hw_state = 2;
		break;
	case BR_STATE_FORWARDING:
		hw_state = 3;
		break;
	default:
		dev_err(priv->dev, "stp state %d not supported\n", state);
		return;
	}

	otto_stp_set(priv, mst_slot, port, hw_state);
}

/*
 * The state that the bridge has for a port in an MSTI. It can be another one than disabled if the
 * port joins a LAG that has been in the bridge before. Look for a VLAN in the MSTI first:
 * br_mst_get_state() must not be called for a port without any.
 */
static u8 otto_stp_port_bridge_state(struct dsa_port *dp, u16 msti)
{
	struct net_device *brport = dsa_port_to_bridge_port(dp);
	DECLARE_BITMAP(vids, VLAN_N_VID) = {};
	struct bridge_vlan_info info;
	u8 state = BR_STATE_DISABLED;
	unsigned int vid;

	br_mst_get_info(dsa_port_bridge_dev_get(dp), msti, vids);
	for_each_set_bit(vid, vids, VLAN_N_VID)
		if (!br_vlan_get_info(brport, vid, &info) &&
		    !br_mst_get_state(brport, msti, &state))
			break;

	return state;
}

/* The state last requested for a port in an MSTI of its bridge, in whichever slot that is */
static u8 otto_stp_port_msti_state(struct otto_dsa_priv *priv, struct dsa_port *dp, u16 msti)
				   __must_hold(&priv->reg_mutex)
{
	unsigned int bridge_num = dsa_port_bridge_num_get(dp);
	unsigned int i;

	if (!msti)
		return dp->stp_state;

	for (i = 0; i < priv->stp->n_mst - 1; i++)
		if (priv->msts[i].msti[bridge_num] == msti)
			return priv->msts[i].port_req[dp->index];

	return otto_stp_port_bridge_state(dp, msti);
}

/**
 * otto_stp_slot_init() - Initialize newly "allocated" MST HW slot
 * @priv: private data of rtldsa switch
 * @mst_slot: MST slot of MSTI
 * @msti: MSTI per bridge number
 */
static void otto_stp_slot_init(struct otto_dsa_priv *priv, u16 mst_slot, const u16 *msti)
			       __must_hold(&priv->reg_mutex)
{
	struct dsa_port *dp;
	u8 state;

	dsa_switch_for_each_user_port(dp, priv->ds) {
		state = otto_stp_port_msti_state(priv, dp, msti[dsa_port_bridge_num_get(dp)]);
		otto_stp_port_slot_state_set(priv, dp->index, state, mst_slot);
	}

	/* Not before: a recycled slot can be the only one that has the states */
	memcpy(priv->msts[mst_slot - 1].msti, msti, sizeof(priv->msts[0].msti));
}

/**
 * otto_stp_slot_get() - Get (or allocate) HW MST slot for a set of MSTIs
 * @priv: private data of rtldsa switch
 * @msti: MSTI per bridge number for which a HW slot is needed
 *
 * Return: allocated slot (with increased reference count) or negative encoded error value
 */
static int otto_stp_slot_get(struct otto_dsa_priv *priv, const u16 *msti)
			     __must_hold(&priv->reg_mutex)
{
	size_t size = sizeof(priv->msts[0].msti);
	unsigned int i;

	/* CIST is always mapped to 0 and doesn't need reference counting */
	if (!memchr_inv(msti, 0, size))
		return 0;

	/* search for existing entry */
	for (i = 0; i < priv->stp->n_mst - 1; i++) {
		if (memcmp(priv->msts[i].msti, msti, size))
			continue;

		kref_get(&priv->msts[i].refcount);
		return i + 1;
	}

	/* search for free slot */
	for (i = 0; i < priv->stp->n_mst - 1; i++) {
		if (kref_read(&priv->msts[i].refcount))
			continue;

		kref_init(&priv->msts[i].refcount);
		otto_stp_slot_init(priv, i + 1, msti);
		return i + 1;
	}

	return -ENOSPC;
}

/**
 * otto_stp_slot_recycle() - Reuse the old slot when no free slot is available
 * @priv: private data of rtldsa switch
 * @msti: MSTI per bridge number for which a HW slot is needed
 * @old_mst_slot: old mst slot which will be released "soon"
 *
 * If a VLAN should be moved from one MSTI to another one, it is possible that there are currently
 * not enough slots still available to perform a get+put operation. But if this slot is used
 * by a single VLAN anyway, it is not needed to really allocate a new slow - reassigning it to
 * the new MSTI is good enough.
 *
 * This is only allowed when holding the reg_mutex over both calls otto_stp_slot_get() and
 * otto_stp_slot_recycle(). After otto_stp_slot_recycle(), otto_stp_slot_put() must no longer
 * be called for @old_mst_slot.
 *
 * Return: allocated slot (with increased reference count) or negative encoded error value
 */
static int otto_stp_slot_recycle(struct otto_dsa_priv *priv, const u16 *msti, u16 old_mst_slot)
				 __must_hold(&priv->reg_mutex)
{
	u16 index;

	if (old_mst_slot == 0)
		return -ENOSPC;

	index = old_mst_slot - 1;

	/* it is only allowed to swap when no other VLAN is using this MST slot */
	if (kref_read(&priv->msts[index].refcount) != 1)
		return -ENOSPC;

	otto_stp_slot_init(priv, old_mst_slot, msti);

	return old_mst_slot;
}

static void otto_stp_slot_release(struct kref *ref)
{
	struct otto_stp_mst *slot = container_of(ref, struct otto_stp_mst, refcount);

	memset(slot->msti, 0, sizeof(slot->msti));
}

/**
 * otto_stp_slot_put() - Decrement VLAN use counter for MST slot
 * @priv: private data of rtldsa switch
 * @mst_slot: MST slot which should be put
 *
 * Return: false when MST slot reference counter was only decreased or an invalid @mst_slot was
 * given, true when @mst_slot is now unused
 */
bool otto_stp_slot_put(struct otto_dsa_priv *priv, u16 mst_slot)
		       __must_hold(&priv->reg_mutex)
{
	unsigned int index;

	/* CIST is always mapped to 0 and cannot be put */
	if (mst_slot == 0)
		return 0;

	if (mst_slot >= priv->stp->n_mst)
		return 0;

	index = mst_slot - 1;

	/* this slot is unused and must not release a reference */
	if (!kref_read(&priv->msts[index].refcount))
		return 0;

	return kref_put(&priv->msts[index].refcount, otto_stp_slot_release);
}

/**
 * otto_stp_slot_replace() - Get HW slot for @msti and drop old HW slot
 * @priv: private data of rtldsa switch
 * @bridge_num: number of the bridge that moves its VLAN
 * @msti: MSTI for which a HW slot is needed
 * @old_mst_slot: old mst slot which will no longer be assigned to VLAN
 *
 * The VLAN can exist in other bridges as well and stays in their MSTIs.
 *
 * Return: allocated slot (with increased reference count) or negative encoded error value
 */
int otto_stp_slot_replace(struct otto_dsa_priv *priv, unsigned int bridge_num, u16 msti,
			  u16 old_mst_slot)
			  __must_hold(&priv->reg_mutex)
{
	u16 mstis[OTTO_DSA_MAX_BRIDGES] = {};
	int mst_slot_new;

	if (old_mst_slot)
		memcpy(mstis, priv->msts[old_mst_slot - 1].msti, sizeof(mstis));
	mstis[bridge_num] = msti;

	mst_slot_new = otto_stp_slot_get(priv, mstis);
	if (mst_slot_new == -ENOSPC)
		return otto_stp_slot_recycle(priv, mstis, old_mst_slot);

	/* directly return errors and don't free old slot */
	if (mst_slot_new < 0)
		return mst_slot_new;

	otto_stp_slot_put(priv, old_mst_slot);

	return mst_slot_new;
}

/**
 * otto_stp_slot_check() - Get HW slot for a VLAN that a bridge adds to a port
 * @priv: private data of rtldsa switch
 * @dp: the port
 * @vid: VLAN
 * @members: ports that have been in the VLAN before
 * @mst_slot: mst slot of the VLAN
 *
 * A bridge that deletes a VLAN and adds it again starts in the CIST and does not tell. If another
 * bridge has kept the VLAN, its slot still has the MSTI from before.
 *
 * Return: slot for the VLAN or negative encoded error value
 */
int otto_stp_slot_check(struct otto_dsa_priv *priv, struct dsa_port *dp, u16 vid, u64 members,
			u16 mst_slot)
			__must_hold(&priv->reg_mutex)
{
	unsigned int bridge_num = dsa_port_bridge_num_get(dp);
	DECLARE_BITMAP(vids, VLAN_N_VID) = {};
	struct dsa_port *other;
	u16 msti;

	msti = mst_slot ? priv->msts[mst_slot - 1].msti[bridge_num] : 0;
	if (!msti)
		return mst_slot;

	dsa_switch_for_each_user_port(other, priv->ds)
		if ((members & BIT_ULL(other->index)) && dsa_port_bridge_same(other, dp))
			return mst_slot;

	br_mst_get_info(dsa_port_bridge_dev_get(dp), msti, vids);
	if (test_bit(vid, vids))
		return mst_slot;

	return otto_stp_slot_replace(priv, bridge_num, 0, mst_slot);
}

/*
 * Common code takes care of the CIST only, and the bridge does not repeat the MST states of a LAG
 * that it has already. Ask the bridge only for the first member: it names the state of one VLAN in
 * the MSTI, and that is the one of the CIST if the VLAN came later.
 */
void otto_stp_port_bridge_join(struct otto_dsa_priv *priv, int port, unsigned int bridge_num)
			       __must_hold(&priv->reg_mutex)
{
	struct dsa_port *dp = dsa_to_port(priv->ds, port);
	struct dsa_port *member = NULL;
	struct otto_stp_mst *slot;
	struct dsa_port *other;
	unsigned int i;
	u8 state;

	if (dp->lag)
		dsa_lag_foreach_port(other, priv->ds->dst, dp->lag)
			if (other != dp && dsa_port_bridge_same(other, dp))
				member = other;

	for (i = 1; i < priv->stp->n_mst; i++) {
		slot = &priv->msts[i - 1];
		if (!slot->msti[bridge_num])
			continue;

		if (member)
			state = slot->port_req[member->index];
		else
			state = otto_stp_port_bridge_state(dp, slot->msti[bridge_num]);
		otto_stp_port_slot_state_set(priv, port, state, i);
	}
}

/* Back to the state of the CIST. After the last port another bridge can get the number. */
void otto_stp_port_bridge_leave(struct otto_dsa_priv *priv, int port, unsigned int bridge_num)
				__must_hold(&priv->reg_mutex)
{
	u8 state = dsa_to_port(priv->ds, port)->stp_state;
	unsigned int i;

	for (i = 1; i < priv->stp->n_mst; i++) {
		if (!priv->msts[i - 1].msti[bridge_num])
			continue;

		otto_stp_port_slot_state_set(priv, port, state, i);
		if (!priv->bridge_vid_ports[bridge_num])
			priv->msts[i - 1].msti[bridge_num] = 0;
	}
}

int otto_stp_port_state_get(struct otto_dsa_priv *priv, int port)
{
	int state;

	if (port >= priv->r->cpu_port)
		return -EINVAL;

	mutex_lock(&priv->reg_mutex);
	state = otto_stp_get(priv, 0, port);
	mutex_unlock(&priv->reg_mutex);

	return state;
}

void otto_stp_port_state_set(struct dsa_switch *ds, int port, u8 state)
{
	unsigned int bridge_num = dsa_port_bridge_num_get(dsa_to_port(ds, port));
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_stp_mst *slot;
	unsigned int i;

	mutex_lock(&priv->reg_mutex);
	otto_stp_port_slot_state_set(priv, port, state, 0);

	/*
	 * The slots without an MSTI of the bridge follow the CIST. In the others the slot state
	 * setter keeps a LAG member that may not transmit blocking; once it may transmit, this
	 * restores what the bridge asked for.
	 */
	for (i = 1; i < priv->stp->n_mst; i++) {
		slot = &priv->msts[i - 1];
		if (!kref_read(&slot->refcount))
			continue;

		if (slot->msti[bridge_num])
			otto_stp_port_slot_state_set(priv, port, slot->port_req[port], i);
		else
			otto_stp_port_slot_state_set(priv, port, state, i);
	}

	mutex_unlock(&priv->reg_mutex);
}

int otto_stp_port_mst_state_set(struct dsa_switch *ds, int port,
				const struct switchdev_mst_state *st)
{
	unsigned int bridge_num = dsa_port_bridge_num_get(dsa_to_port(ds, port));
	struct otto_dsa_priv *priv = ds->priv;
	int err = -ENOENT;
	unsigned int i;

	mutex_lock(&priv->reg_mutex);

	for (i = 1; i < priv->stp->n_mst; i++) {
		if (priv->msts[i - 1].msti[bridge_num] != st->msti)
			continue;

		otto_stp_port_slot_state_set(priv, port, st->state, i);
		err = 0;
	}

	mutex_unlock(&priv->reg_mutex);

	return err;
}
