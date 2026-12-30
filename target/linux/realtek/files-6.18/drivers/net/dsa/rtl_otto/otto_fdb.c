// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/hash.h>
#include <linux/hashtable.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/rculist.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/xarray.h>
#include <net/switchdev.h>

#include "otto_fdb.h"
#include "otto_l2.h"
#include "otto_lag.h"
#include "otto_dsa.h"

/* Where a database has an address, if not 0: on a port, plus 1, or on a LAG */
#define OTTO_FDB_DEST_PORT(port)	((port) + 1)
#define OTTO_FDB_DEST_LAG(group)	(BIT(7) | (group))

/* What keeps an L2 entry in the table besides the switch: the bridge that
 * added it, a local VLAN upper, and the routes forwarding through it. A key
 * has one record at most, at the L2 index it was last claimed at. Look it up
 * by index or key. When the row goes to another key, or the key to another row,
 * the switch has dropped the entry and its holds. The record of the
 * row starts over under a new generation, which no next hop of the old entry
 * carries, and the record the key left is freed. Records change under
 * reg_mutex.
 */
struct otto_l2_hold {
	struct hlist_node node;
	u64 seed;
	u64 gen;
	int row;
	unsigned int routes;
	bool fdb;	/* A database has the address, so one of these is set */
	u8 dest[OTTO_DSA_MAX_BRIDGES];	/* Where, by otto_fdb_db_num() */
	u16 vid;	/* That of the L2 entry, with @fdb */
	u16 vlan_mac_vid;	/* Zero when no VLAN upper holds this row */
	bool seen;	/* Found in the current VLAN upper scan */
};

/* A static address in a VLAN its bridge looks nothing up in, as it does not filter
 * VLANs or has no port in this one. The bridge enters such addresses all the same. An
 * L2 entry would take the frames of another bridge, so there is none until that changes.
 */
struct otto_fdb_waiting {
	struct hlist_node node;
	u64 mac;
	u16 vid;
	u8 num;
	u8 dest;
};

/* An address of standalone ports that has no L2 entry. They share VID 0, so an
 * entry for one of them serves all.
 */
struct otto_fdb_missing {
	struct hlist_node node;
	u64 mac;
	u64 ports;
};

/* Holds a route keeps for good, as one with a stale prefix row does, end here */
static void otto_fdb_holds_free(void *data)
{
	struct otto_dsa_priv *priv = data;
	struct otto_fdb_waiting *w;
	struct otto_fdb_missing *m;
	struct otto_l2_hold *h;
	struct hlist_node *tmp;
	unsigned long idx;

	hlist_for_each_entry_safe(m, tmp, &priv->host_uc_missing, node)
		kfree(m);
	hlist_for_each_entry_safe(w, tmp, &priv->fdb_waiting, node)
		kfree(w);
	xa_for_each(&priv->l2_holds, idx, h)
		kfree(h);
	xa_destroy(&priv->l2_holds);
}

static void otto_fdb_vlan_macs_work(struct work_struct *work);

int otto_fdb_init(struct device *dev, struct otto_dsa_priv *priv)
{
	INIT_DELAYED_WORK(&priv->vlan_mac_work, otto_fdb_vlan_macs_work);
	disable_delayed_work(&priv->vlan_mac_work);
	xa_init(&priv->l2_holds);
	hash_init(priv->l2_hold_keys);

	return devm_add_action_or_reset(dev, otto_fdb_holds_free, priv);
}

/* hash_min() keeps only the low 32 bits of a u64 key on a 32-bit kernel, and
 * the seed of some families has the VID above them
 */
static u32 otto_fdb_hold_hash(u64 seed)
{
	return hash_64(seed, 32);
}

/* The record of @seed, at the row its entry is at or was at last */
static struct otto_l2_hold *otto_fdb_hold_lookup(struct otto_dsa_priv *priv,
						 u64 seed)
{
	struct otto_l2_hold *h;

	lockdep_assert_held(&priv->reg_mutex);

	hash_for_each_possible(priv->l2_hold_keys, h, node,
			       otto_fdb_hold_hash(seed))
		if (h->seed == seed)
			return h;

	return NULL;
}

static void otto_fdb_hold_free(struct otto_dsa_priv *priv,
			       struct otto_l2_hold *h)
{
	hash_del(&h->node);
	xa_erase(&priv->l2_holds, h->row);
	kfree(h);
}

/* The record of the entry at @idx, which holds @seed or is about to. One that
 * stands for another key is left from an entry the switch dropped, as is one
 * of @seed at another row.
 */
static struct otto_l2_hold *otto_fdb_hold_claim(struct otto_dsa_priv *priv,
						int idx, u64 seed)
{
	struct otto_l2_hold *h, *left;
	int err;

	lockdep_assert_held(&priv->reg_mutex);

	h = xa_load(&priv->l2_holds, idx);
	if (h && h->seed == seed)
		return h;

	if (h) {
		hash_del(&h->node);
	} else {
		h = kzalloc(sizeof(*h), GFP_KERNEL);
		if (!h)
			return ERR_PTR(-ENOMEM);

		err = xa_err(xa_store(&priv->l2_holds, idx, h, GFP_KERNEL));
		if (err) {
			kfree(h);
			return ERR_PTR(err);
		}
	}

	left = otto_fdb_hold_lookup(priv, seed);
	if (left)
		otto_fdb_hold_free(priv, left);

	*h = (struct otto_l2_hold){
		.seed = seed,
		.gen = ++priv->l2_hold_gen,
		.row = idx,
	};
	hash_add(priv->l2_hold_keys, &h->node, otto_fdb_hold_hash(seed));

	return h;
}

static void otto_fdb_hold_put(struct otto_dsa_priv *priv,
			      struct otto_l2_hold *h)
{
	if (!h->routes && !h->fdb && !h->vlan_mac_vid)
		otto_fdb_hold_free(priv, h);
}

/* The record a next hop holds its entry by, while that hold still counts */
static struct otto_l2_hold *otto_fdb_nexthop_hold(struct otto_dsa_priv *priv,
						  struct otto_fdb_nexthop *nh)
{
	struct otto_l2_hold *h;

	lockdep_assert_held(&priv->reg_mutex);

	if (!nh->l2_hold)
		return NULL;

	h = xa_load(&priv->l2_holds, nh->l2_id);

	return h && h->gen == nh->l2_hold ? h : NULL;
}

/* Drop the hold of a next hop, and give its entry back once nothing forwards
 * through it any more
 */
static void otto_fdb_nexthop_release(struct otto_dsa_priv *priv,
				     struct otto_fdb_nexthop *nh)
{
	struct otto_l2_hold *h = otto_fdb_nexthop_hold(priv, nh);
	struct otto_l2_entry e = {};

	nh->l2_hold = 0;
	if (!h || --h->routes)
		return;

	/* The switch may have dropped the entry, and the row is not ours then */
	if (otto_l2_holds(priv, nh->l2_id, h->seed, &e) && e.next_hop) {
		/* Unless the bridge holds the entry or the switch learnt it
		 * on a port, it goes with its last route; otherwise it just
		 * stops being a next hop.
		 */
		if (!h->fdb && !h->vlan_mac_vid &&
		    (e.is_static || e.port == priv->r->port_ignore))
			e.valid = false;
		e.next_hop = false;
		/* A DMAC entry or a route id takes that field on the families
		 * that keep one, so what goes back is the relay VID, which the
		 * row still carries either way.
		 */
		e.vid = e.rvid;

		otto_l2_write(priv, nh->l2_id, &e);
	}

	otto_fdb_hold_put(priv, h);
}

static void otto_fdb_uc_entry_setup(struct otto_l2_entry *e, int port,
				    int vid, u64 mac)
{
	bool next_hop = e->valid && e->next_hop;
	u16 nh_route_id = next_hop ? e->nh_route_id : 0;

	memset(e, 0, sizeof(*e));

	e->type = L2_UNICAST;
	e->valid = true;

	/* A route may be forwarding through this address already, and the id
	 * it is known by lives nowhere else.
	 */
	e->next_hop = next_hop;
	e->nh_route_id = nh_route_id;

	e->age = 3;
	e->is_static = true;

	e->port = port;

	e->rvid = e->vid = vid;
	e->is_ip_mc = e->is_ipv6_mc = false;
	u64_to_ether_addr(mac, e->mac);
}

static bool otto_fdb_is_user_port(struct otto_dsa_priv *priv, int port)
{
	struct dsa_port *dp = dsa_to_port(priv->ds, port);

	return dp && dsa_port_is_user(dp);
}

/* The port @e sends to. An entry of RTL93xx for a LAG has the number of the LAG
 * instead, and its primary member stands for it.
 */
static int otto_fdb_entry_port(struct otto_dsa_priv *priv, const struct otto_l2_entry *e)
{
	int port = e->port;

	if (e->is_trunk)
		port = e->trunk < MAX_LAGS ? priv->lag_primary[e->trunk] : -1;

	return port < 0 ? priv->r->port_ignore : port;
}

/* In no bridge, by itself or as a member of a LAG */
static bool otto_fdb_port_alone(struct otto_dsa_priv *priv, int port)
{
	return otto_fdb_is_user_port(priv, port) && !priv->ports[port].bridged;
}

/* Whether @e sends to @port, or to LAG @group if that is not negative. RTL83xx
 * learns the address of a host behind a LAG on any of its members.
 */
static bool otto_fdb_entry_at(struct otto_dsa_priv *priv, const struct otto_l2_entry *e,
			      int port, int group)
{
	if (e->is_trunk)
		return e->trunk == group;

	return e->port == port ||
	       (group >= 0 && (priv->lags_port_members[group] & BIT_ULL(e->port)));
}

/* A host cannot move off a port or a LAG in no bridge. A port that has joined a
 * LAG is no way to a gateway any more.
 */
static bool otto_fdb_nexthop_alone(struct otto_dsa_priv *priv,
				   const struct otto_fdb_nexthop *nh, int port)
{
	return otto_fdb_port_alone(priv, port) &&
	       (nh->lag || otto_lag_find_group_from_port(priv, port) < 0);
}

/* Find the L2 entry for the gateway @nh names behind @port, or a free one if nothing
 * is learnt there. Returns its index, or -ENOENT if a next hop cannot name it.
 */
static int otto_fdb_nexthop_find(struct otto_dsa_priv *priv, const struct otto_fdb_nexthop *nh,
				 int port, struct otto_l2_entry *e)
{
	u64 seed = priv->l2->hash_seed(nh->mac, nh->rvid);
	int idx;

	idx = otto_fdb_nexthop_alone(priv, nh, port) ? otto_l2_find_slot(priv, seed, e) :
						       otto_l2_find(priv, seed, e);

	return idx >= 0 && otto_l2_nexthop_reaches(priv, idx) ? idx : -ENOENT;
}

/* Whether somebody else needs the entry @e of a gateway behind @port. It is one per
 * address and VID, not per port. A standalone route must not take over an entry held
 * by the bridge, a VLAN upper, or @routes others, or learnt on another port. A bridge
 * route must not reuse an entry pointing at a standalone port or LAG.
 */
static bool otto_fdb_nexthop_taken(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh,
				   const struct otto_l2_entry *e, const struct otto_l2_hold *h,
				   int port, unsigned int routes)
{
	if (!e->valid)
		return false;

	if (!otto_fdb_nexthop_alone(priv, nh, port))
		return otto_fdb_port_alone(priv, otto_fdb_entry_port(priv, e));

	return !otto_fdb_entry_at(priv, e, port, otto_lag_find_group_from_port(priv, port)) &&
	       (routes || (h && (h->fdb || h->vlan_mac_vid)) ||
		(!e->is_static && (e->is_trunk || e->port != priv->r->port_ignore)));
}

/* Add an L2 nexthop entry for the L3 routing system / PIE forwarding in the SoC
 * Use VID and MAC in otto_l2_entry to find the entry the switch holds for the
 * gateway and mark it as a nexthop by setting its nexthop bit
 * @port is the port the gateway's device stands for, negative if it has none.
 * With a gateway behind a LAG, @nh names that and the members decide.
 * @route_id is the DMAC index or route ID stored in the L2 entry.
 * Its L2 index is filled into nh->l2_id
 */
int otto_fdb_nexthop_add(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh,
			 int port, int route_id)
{
	struct otto_l2_entry e = {};
	u64 seed = priv->l2->hash_seed(nh->mac, nh->rvid);
	struct otto_l2_hold *h;
	bool alone, trunk;
	int idx, group;

	pr_debug("%s searching for %08llx vid %d, seed: %016llx\n",
		 __func__, nh->mac, nh->rvid, seed);

	/* The search, the hold and the write are one step: anything else may
	 * claim the entry we settled on in between.
	 */
	guard(mutex)(&priv->reg_mutex);

	if (nh->lag) {
		port = otto_lag_port_from_ifindex(priv, nh->lag);
		/* Linux alone sends on this LAG, or nobody does. What another
		 * port has the address for is no way to the gateway.
		 */
		if (port < 0) {
			otto_fdb_nexthop_release(priv, nh);
			return port;
		}
	}
	group = port < 0 ? -ENOENT : otto_lag_find_group_from_port(priv, port);

	alone = otto_fdb_nexthop_alone(priv, nh, port);

	idx = otto_fdb_nexthop_find(priv, nh, port, &e);

	/* With a next hop that has no port, an RTL930x delivers every forwarded
	 * frame twice, once from the switch and once from the Linux stack, and
	 * an RTL839x cuts the gateway off from the switch. A row invented for a
	 * bridge port would be static, and nothing would replace it:
	 * dsa_user_fdb_event() drops an address the software bridge learns on
	 * an offloaded port before the driver sees it. The caller traps the
	 * route and lets the switch learn the address. So it does for an
	 * address in a CAM entry the next hops cannot name, and with no row
	 * free.
	 */
	if (idx < 0) {
		otto_fdb_nexthop_release(priv, nh);
		return idx;
	}

	h = otto_fdb_nexthop_hold(priv, nh);
	if (!h || nh->l2_id != idx || h->seed != seed) {
		otto_fdb_nexthop_release(priv, nh);

		h = otto_fdb_hold_claim(priv, idx, seed);
		if (IS_ERR(h))
			return PTR_ERR(h);

		h->routes++;
		nh->l2_id = idx;
		nh->l2_seed = seed;
		nh->l2_hold = h->gen;
	}

	if (otto_fdb_nexthop_taken(priv, nh, &e, h, port, h->routes - 1)) {
		otto_fdb_nexthop_release(priv, nh);
		return -EBUSY;
	}

	/* Nothing learns or refreshes the address on a port in no bridge, and
	 * an entry with a port only stays while it is static. The route that
	 * gives up the last hold removes it.
	 */
	trunk = group >= 0 && priv->lag->prepare_fdb;
	if (alone && !h->fdb && !h->vlan_mac_vid &&
	    (!e.valid || !e.is_static || e.is_trunk != trunk ||
	     (trunk ? e.trunk != group : e.port != port))) {
		otto_fdb_uc_entry_setup(&e, port, nh->rvid, nh->mac);
		if (trunk)
			priv->lag->prepare_fdb(&e, group);
		otto_l2_write(priv, idx, &e);
	}

	nh->port = otto_fdb_entry_port(priv, &e);
	nh->rvid = e.rvid;
	nh->dev_id = e.stack_dev;
	nh->route_id = route_id;
	/* If the entry is already a valid next hop entry, don't change it, but
	 * for the DMAC entry it names: every route through the entry holds that
	 * one, and the entry may still name one given up while it stayed a next
	 * hop, or, on RTL839x, the row of the device's old MAC.
	 */
	if (e.next_hop) {
		if (e.nh_route_id == route_id)
			return 0;
		e.nh_route_id = route_id;
		otto_l2_write(priv, idx, &e);
		return 0;
	}
	e.next_hop = true;
	e.nh_route_id = route_id;		/* DMAC entry or route ID takes place of VID */
	e.nh_vlan_target = false;

	otto_l2_write(priv, idx, &e);

	return 0;
}

/* Whether the row of @nh still holds the entry it took, as a next hop on the
 * same port
 */
bool otto_fdb_nexthop_current(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh)
{
	struct otto_l2_entry e = {};

	guard(mutex)(&priv->reg_mutex);

	return otto_fdb_nexthop_hold(priv, nh) &&
	       otto_l2_holds(priv, nh->l2_id, nh->l2_seed, &e) &&
	       e.next_hop && e.nh_route_id == nh->route_id &&
	       otto_fdb_entry_port(priv, &e) == nh->port;
}

/* Whether a route that waits for the L2 entry of the gateway @nh names can take it
 * now: the switch has learnt the address in its VID, in an entry a next hop can name.
 * Behind a standalone port nothing is learnt, there the route writes the entry
 * itself, and a free one will do.
 */
bool otto_fdb_nexthop_ready(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh, int port)
{
	struct otto_l2_entry e = {};
	struct otto_l2_hold *h;
	unsigned int routes;

	guard(mutex)(&priv->reg_mutex);

	if (nh->lag) {
		port = otto_lag_port_from_ifindex(priv, nh->lag);
		if (port < 0)
			return false;
	}

	if (otto_fdb_nexthop_find(priv, nh, port, &e) < 0)
		return false;

	h = otto_fdb_hold_lookup(priv, priv->l2->hash_seed(nh->mac, nh->rvid));

	routes = h ? h->routes : 0;
	/* A route that was refused may still hold it */
	if (h && otto_fdb_nexthop_hold(priv, nh) == h)
		routes--;

	return !otto_fdb_nexthop_taken(priv, nh, &e, h, port, routes);
}

void otto_fdb_nexthop_del(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh)
{
	guard(mutex)(&priv->reg_mutex);

	otto_fdb_nexthop_release(priv, nh);
}

/* The entries written for next hops on @port, which joins a bridge or a LAG,
 * go back to the switch to age and learn. A LAG joins a bridge as a whole, so
 * with a member of one, those of the LAG go as well.
 */
void otto_fdb_port_nexthops_unpin(struct otto_dsa_priv *priv, int port)
{
	int group = otto_lag_find_group_from_port(priv, port);
	struct otto_l2_hold *h;
	unsigned long row;

	lockdep_assert_held(&priv->reg_mutex);

	xa_for_each(&priv->l2_holds, row, h) {
		struct otto_l2_entry e = {};

		if (!h->routes || h->fdb)
			continue;

		if (!otto_l2_holds(priv, h->row, h->seed, &e) || !e.is_static ||
		    !otto_fdb_entry_at(priv, &e, port, group))
			continue;

		e.is_static = false;
		otto_l2_write(priv, h->row, &e);
	}
}

/* Databases can share an entry. A bridge goes by its number here, they start at
 * 1, and all standalone ports together are 0.
 */
static unsigned int otto_fdb_db_num(const struct dsa_db *db)
{
	return db->type == DSA_DB_BRIDGE ? db->bridge.num : 0;
}

/* An address of a standalone port, which DSA enters without a VID */
static bool otto_fdb_is_standalone_host(struct otto_dsa_priv *priv, int port, u16 vid,
					const struct dsa_db *db)
{
	return port == priv->r->cpu_port && !vid && db->type == DSA_DB_PORT;
}

/* A port traps its lookup misses while any address of it has no entry */
static void otto_fdb_missing_sync(struct otto_dsa_priv *priv)
{
	struct otto_fdb_missing *m;
	u64 changed, ports = 0;

	lockdep_assert_held(&priv->reg_mutex);

	hlist_for_each_entry(m, &priv->host_uc_missing, node)
		ports |= m->ports;

	scoped_guard(spinlock_bh, &priv->uc_lm_lock) {
		changed = priv->host_uc_missing_ports ^ ports;
		priv->host_uc_missing_ports = ports;
	}

	for (; changed; changed &= changed - 1)
		otto_l2_port_sync_uc_lm(priv, __ffs64(changed));
}

static struct otto_fdb_missing *otto_fdb_missing_find(struct otto_dsa_priv *priv, u64 mac)
{
	struct otto_fdb_missing *m;

	lockdep_assert_held(&priv->reg_mutex);

	hlist_for_each_entry(m, &priv->host_uc_missing, node) {
		if (m->mac == mac)
			return m;
	}

	return NULL;
}

static int otto_fdb_missing_add(struct otto_dsa_priv *priv, u64 mac, int port)
{
	struct otto_fdb_missing *m = otto_fdb_missing_find(priv, mac);

	if (!m) {
		m = kzalloc(sizeof(*m), GFP_KERNEL);
		if (!m)
			return -ENOMEM;
		m->mac = mac;
		hlist_add_head(&m->node, &priv->host_uc_missing);
	}

	m->ports |= BIT_ULL(port);
	otto_fdb_missing_sync(priv);

	return 0;
}

/* @ports need no entry for @mac any more, or have got one */
static void otto_fdb_missing_del(struct otto_dsa_priv *priv, u64 mac, u64 ports)
{
	struct otto_fdb_missing *m = otto_fdb_missing_find(priv, mac);

	if (!m)
		return;

	m->ports &= ~ports;
	if (!m->ports) {
		hlist_del(&m->node);
		kfree(m);
	}
	otto_fdb_missing_sync(priv);
}

/* DSA does not bring up a port whose own address has no entry, and gives up on
 * any other. A standalone port gets along without one while it traps what the
 * switch does not know.
 */
static int otto_fdb_add_failed(struct otto_dsa_priv *priv, int port, const unsigned char *addr,
			       u16 vid, const struct dsa_db *db, int err)
{
	if (!otto_fdb_is_standalone_host(priv, port, vid, db))
		return err;

	dev_warn_ratelimited(priv->dev, "port %d: no L2 entry for %pM: %d\n",
			     db->dp->index, addr, err);

	return otto_fdb_missing_add(priv, ether_addr_to_u64(addr), db->dp->index);
}

/* A static entry for database @num. RTL83xx names a member of a LAG, which stands
 * for all of them. Where databases share the entry the last one decides.
 */
static int otto_fdb_static_add(struct otto_dsa_priv *priv, unsigned int num, u8 dest,
			       u64 mac, u16 hw_vid)
{
	int lag_group = dest & OTTO_FDB_DEST_LAG(0) ? dest ^ OTTO_FDB_DEST_LAG(0) : -1;
	int port = lag_group < 0 ? dest - 1 : priv->lag_primary[lag_group];
	u64 seed = priv->l2->hash_seed(mac, hw_vid);
	struct otto_l2_entry e = {};
	struct otto_l2_hold *h;
	int idx, old;

	lockdep_assert_held(&priv->reg_mutex);

	idx = otto_l2_find_slot(priv, seed, &e);
	if (idx < 0)
		return idx;

	h = otto_fdb_hold_claim(priv, idx, seed);
	if (IS_ERR(h))
		return PTR_ERR(h);
	h->fdb = true;
	h->vid = hw_vid;
	h->dest[num] = dest;

	/* Routes forwarding through this entry to another port would follow it
	 * to this one. Those of a port that is alone trap when they are placed
	 * again; otto_fdb_nexthop_add() leaves the entry to the bridge.
	 */
	old = otto_fdb_entry_port(priv, &e);
	if (e.valid && e.next_hop && h->routes && old != port &&
	    otto_fdb_is_user_port(priv, old))
		otto_dsa_fdb_port_changed(priv, old);

	otto_fdb_uc_entry_setup(&e, port, hw_vid, mac);
	if (lag_group >= 0 && priv->lag->prepare_fdb)
		priv->lag->prepare_fdb(&e, lag_group);

	otto_l2_write(priv, idx, &e);

	return 0;
}

static struct otto_fdb_waiting *otto_fdb_waiting_find(struct otto_dsa_priv *priv,
						      unsigned int num, u64 mac, u16 vid)
{
	struct otto_fdb_waiting *w;

	lockdep_assert_held(&priv->reg_mutex);

	hlist_for_each_entry(w, &priv->fdb_waiting, node)
		if (w->num == num && w->mac == mac && w->vid == vid)
			return w;

	return NULL;
}

static int otto_fdb_waiting_add(struct otto_dsa_priv *priv, unsigned int num, u8 dest,
				u64 mac, u16 vid)
{
	struct otto_fdb_waiting *w = otto_fdb_waiting_find(priv, num, mac, vid);

	if (!w) {
		w = kzalloc(sizeof(*w), GFP_KERNEL);
		if (!w)
			return -ENOMEM;
		w->num = num;
		w->mac = mac;
		w->vid = vid;
		hlist_add_head(&w->node, &priv->fdb_waiting);
	}
	w->dest = dest;

	return 0;
}

static void otto_fdb_waiting_free(struct otto_fdb_waiting *w)
{
	hlist_del(&w->node);
	kfree(w);
}

/* Database @num has a static address in VLAN @vid, which the switch keeps in @hw_vid */
static int otto_fdb_db_add(struct otto_dsa_priv *priv, unsigned int num, u8 dest,
			   u64 mac, u16 vid, u16 hw_vid)
{
	struct otto_fdb_waiting *w;

	if (num && vid && !(otto_vlan_users(priv, vid) & BIT(num)))
		return otto_fdb_waiting_add(priv, num, dest, mac, vid);

	/* The bridge has turned VLAN filtering on, and the ports have not heard of it yet */
	w = otto_fdb_waiting_find(priv, num, mac, vid);
	if (w)
		otto_fdb_waiting_free(w);

	return otto_fdb_static_add(priv, num, dest, mac, hw_vid);
}

int otto_fdb_port_add(struct dsa_switch *ds, int port,
		      const unsigned char *addr, u16 vid,
		      const struct dsa_db db)
{
	struct otto_dsa_priv *priv = ds->priv;
	u64 mac = ether_addr_to_u64(addr);
	int err;

	guard(mutex)(&priv->reg_mutex);

	err = otto_fdb_db_add(priv, otto_fdb_db_num(&db), OTTO_FDB_DEST_PORT(port), mac, vid,
			      otto_vlan_db_vid(priv, &db, vid));
	if (err)
		return otto_fdb_add_failed(priv, port, addr, vid, &db, err);

	if (otto_fdb_is_standalone_host(priv, port, vid, &db))
		otto_fdb_missing_del(priv, mac, U64_MAX);

	return 0;
}

int otto_fdb_lag_add(struct dsa_switch *ds, struct dsa_lag lag,
		     const unsigned char *addr, u16 vid,
		     const struct dsa_db db)
{
	struct otto_dsa_priv *priv = ds->priv;

	guard(mutex)(&priv->reg_mutex);

	return otto_fdb_db_add(priv, otto_fdb_db_num(&db), OTTO_FDB_DEST_LAG(lag.id - 1),
			       ether_addr_to_u64(addr), vid, otto_vlan_db_vid(priv, &db, vid));
}

/* The static entries of a LAG on RTL83xx name member @old, which stops
 * transmitting or leaves. Frames to it would be lost: have them name @new.
 */
void otto_fdb_lag_primary_move(struct otto_dsa_priv *priv, int old, int new)
{
	struct otto_l2_hold *h;
	unsigned long row;

	lockdep_assert_held(&priv->reg_mutex);

	xa_for_each(&priv->l2_holds, row, h) {
		struct otto_l2_entry e = {};

		if ((!h->fdb && !h->routes) || !otto_l2_holds(priv, h->row, h->seed, &e) ||
		    !e.is_static || e.is_trunk || e.port != old)
			continue;

		if (e.next_hop && h->routes)
			otto_dsa_fdb_port_changed(priv, old);

		e.port = new;
		otto_l2_write(priv, h->row, &e);
	}
}

static void otto_fdb_static_put(struct otto_dsa_priv *priv, struct otto_l2_hold *h)
{
	struct otto_l2_entry e = {};

	if (h->fdb || h->vlan_mac_vid)
		return;

	/* A hardware flush may have freed or repurposed this row. */
	if (otto_l2_holds(priv, h->row, h->seed, &e) && e.is_static) {
		/* A route still forwarding through this address keeps it, as
		 * the next hop it already is, reachable through no port of its
		 * own. It turns dynamic, as a flush of the port leaves it, so
		 * that the switch learns the address again where it shows up.
		 */
		if (h->routes && e.next_hop) {
			e.is_trunk = false;
			e.stack_dev = 0;
			e.port = priv->r->port_ignore;
			e.age = 0;
			e.is_static = false;
		} else {
			e.valid = false;
		}

		otto_l2_write(priv, h->row, &e);
	}

	otto_fdb_hold_put(priv, h);
}

/* Database @num gives up its entry. If another one has the address, that is
 * where the entry goes.
 */
static void otto_fdb_static_drop(struct otto_dsa_priv *priv, struct otto_l2_hold *h,
				 unsigned int num, u64 mac, u16 hw_vid)
{
	h->dest[num] = 0;
	for (num = 0; num < OTTO_DSA_MAX_BRIDGES; num++) {
		if (h->dest[num]) {
			otto_fdb_static_add(priv, num, h->dest[num], mac, hw_vid);
			return;
		}
	}
	h->fdb = false;

	if (h->vlan_mac_vid)
		otto_fdb_vlan_macs_changed(priv);
	otto_fdb_static_put(priv, h);
}

/* The bridge may have moved the address to another place before it deletes it at @dest */
static void otto_fdb_static_del(struct otto_dsa_priv *priv, unsigned int num, u8 dest,
				u64 mac, u16 vid, u16 hw_vid)
{
	struct otto_fdb_waiting *w = otto_fdb_waiting_find(priv, num, mac, vid);
	struct otto_l2_hold *h;

	if (w && w->dest == dest) {
		otto_fdb_waiting_free(w);
		return;
	}

	h = otto_fdb_hold_lookup(priv, priv->l2->hash_seed(mac, hw_vid));
	if (h && h->dest[num] == dest)
		otto_fdb_static_drop(priv, h, num, mac, hw_vid);
}

int otto_fdb_port_del(struct dsa_switch *ds, int port,
		      const unsigned char *addr, u16 vid,
		      const struct dsa_db db)
{
	struct otto_dsa_priv *priv = ds->priv;
	u64 mac = ether_addr_to_u64(addr);

	pr_debug("In %s, mac %llx, vid: %d\n", __func__, mac, vid);

	guard(mutex)(&priv->reg_mutex);

	if (otto_fdb_is_standalone_host(priv, port, vid, &db))
		otto_fdb_missing_del(priv, mac, BIT_ULL(db.dp->index));

	/* DSA knows which of the standalone ports have it */
	if (dsa_is_cpu_port(ds, port) && db.type == DSA_DB_PORT &&
	    dsa_fdb_present_in_other_db(ds, port, addr, vid, db))
		return 0;

	otto_fdb_static_del(priv, otto_fdb_db_num(&db), OTTO_FDB_DEST_PORT(port), mac, vid,
			    otto_vlan_db_vid(priv, &db, vid));

	return 0;
}

int otto_fdb_lag_del(struct dsa_switch *ds, struct dsa_lag lag,
		     const unsigned char *addr, u16 vid,
		     const struct dsa_db db)
{
	struct otto_dsa_priv *priv = ds->priv;

	guard(mutex)(&priv->reg_mutex);

	otto_fdb_static_del(priv, otto_fdb_db_num(&db), OTTO_FDB_DEST_LAG(lag.id - 1),
			    ether_addr_to_u64(addr), vid, otto_vlan_db_vid(priv, &db, vid));

	return 0;
}

/* Drop upper claims for one VID, or all VIDs when a port admits any tag.
 * VID 0 is never claimed by a VLAN upper.
 */
void otto_fdb_vlan_macs_drop(struct otto_dsa_priv *priv, u16 vid)
{
	struct otto_l2_hold *h;
	unsigned long idx;

	lockdep_assert_held(&priv->reg_mutex);
	xa_for_each(&priv->l2_holds, idx, h) {
		if (!h->vlan_mac_vid || (vid && h->vlan_mac_vid != vid))
			continue;

		h->vlan_mac_vid = 0;
		otto_fdb_static_put(priv, h);
	}
}

/* The bridge has seen @addr on a port of the switch. Two routers that share a
 * virtual MAC address both have a device with it, also the one that is backup.
 */
static bool otto_fdb_on_port(struct otto_dsa_priv *priv, const struct net_device *br,
			     const u8 *addr, u16 vid)
{
	const struct net_device *dev;

	dev = br_fdb_find_port(br, addr, br_vlan_enabled(br) ? vid : 0);

	return dev && dsa_tree_offloads_bridge_port(priv->ds->dst, dev);
}

/* The frames to @addr from the ports of @br go where the switch sends them,
 * and to the CPU as well
 */
static int otto_fdb_copy_write(struct otto_dsa_priv *priv, int i, const u8 *addr, u64 ports)
{
	struct pie_rule pr = {};

	if (addr) {
		pr.valid = true;
		ether_addr_copy(pr.dmac, addr);
		eth_broadcast_addr(pr.dmac_m);
		/* An SPM of 0 under the mask: the ingress port is none of the others */
		pr.spm_m = GENMASK_ULL(priv->r->cpu_port, 0) & ~ports;
		pr.fwd_sel = true;
		pr.fwd_act = PIE_ACT_COPY_TO_PORT;
		pr.fwd_data = priv->r->cpu_port;
	}

	return otto_pie_region_write(priv, OTTO_PIE_COPY, i, &pr);
}

static int otto_fdb_copy_keep(struct otto_dsa_priv *priv, const struct net_device *br,
			      const u8 *addr)
{
	int n = priv->pie->regions[OTTO_PIE_COPY].n, err;
	struct otto_fdb_copy *c, *new = NULL;
	struct dsa_port *dp;
	u64 ports = 0;

	if (!n)
		return 0;

	dsa_switch_for_each_user_port(dp, priv->ds)
		if (dsa_port_bridge_dev_get(dp) == br)
			ports |= BIT_ULL(dp->index);

	for (c = priv->fdb_copies; c < priv->fdb_copies + n; c++) {
		if (!c->br)
			new = new ?: c;
		else if (c->br == br && ether_addr_equal(c->addr, addr))
			break;
	}
	if (c == priv->fdb_copies + n)
		c = new;
	if (!c) {
		dev_warn_ratelimited(priv->dev, "%s: no rule left to copy %pM\n", br->name, addr);
		return -ENOSPC;
	}

	c->seen = true;
	if (c->br && c->ports == ports)
		return 0;

	err = otto_fdb_copy_write(priv, c - priv->fdb_copies, addr, ports);
	c->br = err ? NULL : br;
	c->ports = ports;
	ether_addr_copy(c->addr, addr);

	return err;
}

/* Keep a separate claim so removing a VLAN upper cannot delete a bridge
 * entry for the same key. An explicit bridge destination takes precedence.
 * Where a port uses the address as well, the entry would take the frames away
 * from it: copy them to the CPU instead.
 */
static int otto_fdb_vlan_mac_keep(struct otto_dsa_priv *priv,
				  const struct net_device *br, const u8 *addr, u16 vid)
{
	u64 mac = ether_addr_to_u64(addr);
	u64 seed = priv->l2->hash_seed(mac, vid);
	struct otto_l2_hold *h = otto_fdb_hold_lookup(priv, seed);
	struct otto_vlan_info info;
	struct otto_l2_entry e;
	int idx;

	if (h && h->seen)
		return 0;

	if (otto_fdb_on_port(priv, br, addr, otto_vlan_user_vid(priv, vid)))
		return otto_fdb_copy_keep(priv, br, addr);

	priv->vlan->tables_read(vid, &info);
	if (otto_vlan_has_other_bridge(priv->ds, vid, info.member_ports, br)) {
		dev_dbg_ratelimited(priv->dev, "%s: skip VLAN %u MAC %pM due to bridge overlap\n",
				    br->name, vid, addr);
		return otto_fdb_copy_keep(priv, br, addr);
	}

	idx = otto_l2_find_slot(priv, seed, &e);
	if (idx < 0)
		return idx;

	/* Leave independently owned static entries to their owner. */
	if (e.valid && e.is_static &&
	    (!h || h->row != idx || (!h->fdb && !h->vlan_mac_vid)))
		return 0;

	h = otto_fdb_hold_claim(priv, idx, seed);
	if (IS_ERR(h))
		return PTR_ERR(h);

	h->seen = true;
	h->vlan_mac_vid = vid;
	if (!e.valid || !e.is_static ||
	    (!h->fdb && (e.port != priv->r->cpu_port || e.is_trunk))) {
		otto_fdb_uc_entry_setup(&e, priv->r->cpu_port, vid, mac);
		otto_l2_write(priv, idx, &e);
	}

	return 0;
}

/* Keep an address that somebody on top of the bridge receives; true: try again later */
static bool otto_fdb_addr_keep(struct otto_dsa_priv *priv, const struct net_device *br,
			       const u8 *addr, u16 vid)
{
	int err = otto_fdb_vlan_mac_keep(priv, br, addr, vid);

	if (err)
		dev_warn_ratelimited(priv->dev, "VLAN %u MAC %pM: %d\n", vid, addr, err);

	return err;
}

static bool otto_fdb_uc_list_has(const struct net_device *dev, const u8 *addr)
{
	struct netdev_hw_addr *ha;

	list_for_each_entry_rcu(ha, &dev->uc.list, list)
		if (ether_addr_equal(ha->addr, addr))
			return true;

	return false;
}

/* The list of a bridge with VLAN filtering also has the address of each VLAN upper and
 * those in its list. They are for the VLAN of that upper: in the PVID an address only
 * counts if somebody else has added it as well.
 */
static bool otto_fdb_from_vlan_uppers(struct net_device *br, const struct netdev_hw_addr *ha)
{
	struct net_device *upper;
	struct list_head *iter;
	int refs = 0;

	netdev_for_each_upper_dev_rcu(br, upper, iter)
		if (is_vlan_dev(upper) && (upper->flags & IFF_UP))
			refs += ether_addr_equal(upper->dev_addr, ha->addr) +
				otto_fdb_uc_list_has(upper, ha->addr);

	return ha->refcount <= refs;
}

/* Keep the addresses @dev receives besides its own, such as those of the
 * macvlans on it. Writing an entry may sleep, the lock of the list does not
 * allow that.
 */
static bool otto_fdb_uc_list_keep(struct otto_dsa_priv *priv, const struct net_device *br,
				  struct net_device *dev, u16 vid)
{
	struct netdev_hw_addr *ha;
	u8 (*addrs)[ETH_ALEN];
	bool retry = false;
	int n = 0;

	netif_addr_lock_bh(dev);
	addrs = kmalloc_array(netdev_uc_count(dev), sizeof(*addrs), GFP_ATOMIC);
	if (addrs)
		netdev_for_each_uc_addr(ha, dev)
			if (dev != br || !br_vlan_enabled(br) || !otto_fdb_from_vlan_uppers(dev, ha))
				ether_addr_copy(addrs[n++], ha->addr);
	netif_addr_unlock_bh(dev);
	if (!addrs)
		return true;

	while (n--)
		retry |= otto_fdb_addr_keep(priv, br, addrs[n], vid);
	kfree(addrs);

	return retry;
}

static void otto_fdb_vlan_macs_prune(struct otto_dsa_priv *priv)
{
	struct otto_fdb_copy *c = priv->fdb_copies;
	struct otto_l2_hold *h;
	unsigned long idx;

	for (int i = 0; i < ARRAY_SIZE(priv->fdb_copies); i++, c++) {
		if (c->br && !c->seen && !otto_fdb_copy_write(priv, i, NULL, 0))
			c->br = NULL;
		c->seen = false;
	}

	xa_for_each(&priv->l2_holds, idx, h) {
		if (h->vlan_mac_vid && !h->seen) {
			h->vlan_mac_vid = 0;
			otto_fdb_static_put(priv, h);
		} else {
			h->seen = false;
		}
	}
}

/* RTNL keeps the port list and bridge associations stable for the scan. */
static bool otto_fdb_first_bridge_port(struct dsa_switch *ds,
				       struct dsa_port *first, struct net_device *br)
{
	struct dsa_port *dp;

	dsa_switch_for_each_user_port(dp, ds) {
		if (dsa_port_bridge_dev_get(dp) == br)
			return dp == first;
	}

	return false;
}

/* Both the bridge itself and a port of the switch are in the VLAN */
static bool otto_fdb_bridge_has_vid(struct dsa_switch *ds, struct net_device *br, u16 vid)
{
	struct bridge_vlan_info info;
	struct dsa_port *dp;

	if (br_vlan_get_info(br, vid, &info) || !(info.flags & BRIDGE_VLAN_INFO_BRENTRY))
		return false;

	dsa_switch_for_each_user_port(dp, ds) {
		if (dsa_port_bridge_dev_get(dp) == br &&
		    !br_vlan_get_info(dsa_port_to_bridge_port(dp), vid, &info))
			return true;
	}

	return false;
}

/* Whether somebody wants all frames of the bridge or of this port of it, for example a
 * packet capture on them or on a VLAN device on top. DSA cannot tell, as the bridge has
 * made its ports promiscuous already. That request does not count, nor does the one of a
 * bridge with more addresses in its list, which are in the L2 table.
 */
static bool otto_fdb_port_promisc(struct dsa_port *dp, const struct net_device *br)
{
	const struct net_device *brport = dsa_port_to_bridge_port(dp);

	return br->promiscuity > br->uc_promisc ||
	       brport->promiscuity > br_port_flag_is_set(brport, BR_PROMISC);
}

/* Linux floods unknown unicast to the bridge ports that the switch cannot reach,
 * such as a WLAN, a tunnel or a LAG that is not offloaded, so it needs a copy.
 * The switch has one setting per port for that, not per VLAN: a port that shares
 * a VLAN with one of them also copies what comes in for its other VLANs.
 */
static void otto_fdb_uc_copy_sync(struct otto_dsa_priv *priv, struct net_device *br)
{
	DECLARE_BITMAP(foreign, VLAN_N_VID) = {};
	struct bridge_vlan_info info;
	struct net_device *lower;
	struct list_head *iter;
	struct dsa_port *dp;
	u16 vid;

	netdev_for_each_lower_dev(br, lower, iter) {
		if (dsa_tree_offloads_bridge_port(priv->ds->dst, lower))
			continue;

		if (!br_vlan_enabled(br)) {
			bitmap_fill(foreign, VLAN_N_VID);
			break;
		}

		for (vid = 0; vid < VLAN_N_VID; vid++)
			if (!br_vlan_get_info(lower, vid, &info))
				__set_bit(vid, foreign);
	}

	dsa_switch_for_each_user_port(dp, priv->ds) {
		if (dsa_port_bridge_dev_get(dp) != br)
			continue;

		for_each_set_bit(vid, foreign, VLAN_N_VID)
			if (!br_vlan_enabled(br) ||
			    !br_vlan_get_info(dsa_port_to_bridge_port(dp), vid, &info))
				break;

		scoped_guard(spinlock_bh, &priv->uc_lm_lock)
			priv->ports[dp->index].uc_copy = vid < VLAN_N_VID ||
							 otto_fdb_port_promisc(dp, br);
		otto_l2_port_sync_uc_lm(priv, dp->index);
	}
}

/* The VLAN uppers of @dev, a bridge with VLAN filtering or one of its ports, receive in
 * the VLAN of their own. The bridge enters its own address in its VLANs, so of its own
 * uppers only those with another address need an entry for it.
 */
static bool otto_fdb_upper_macs_keep(struct otto_dsa_priv *priv, struct net_device *br,
				     unsigned int num, struct net_device *dev, u16 proto)
{
	struct net_device *upper;
	struct list_head *iter;
	bool retry = false;
	u16 vid;

	netdev_for_each_upper_dev_rcu(dev, upper, iter) {
		if (!is_vlan_dev(upper) || !(upper->flags & IFF_UP) ||
		    vlan_dev_vlan_proto(upper) != htons(proto))
			continue;

		vid = vlan_dev_vlan_id(upper);
		if (!vid || vid >= OTTO_VLAN_RSV_START)
			continue;

		if (dev == br && !otto_fdb_bridge_has_vid(priv->ds, br, vid))
			continue;

		vid = otto_vlan_bridge_vid(priv, num, vid);
		if (dev != br || !ether_addr_equal(upper->dev_addr, br->dev_addr))
			retry |= otto_fdb_addr_keep(priv, br, upper->dev_addr, vid);
		retry |= otto_fdb_uc_list_keep(priv, br, upper, vid);
	}

	return retry;
}

static void otto_fdb_vlan_macs_work(struct work_struct *work)
{
	struct otto_dsa_priv *priv = container_of(to_delayed_work(work),
						  struct otto_dsa_priv, vlan_mac_work);
	struct net_device *br, *lower;
	struct list_head *iter;
	struct dsa_port *dp;
	bool retry = false;
	unsigned int num;
	u16 proto, vid;
	bool first;

	rtnl_lock();
	mutex_lock(&priv->reg_mutex);
	dsa_switch_for_each_user_port(dp, priv->ds) {
		br = dsa_port_bridge_dev_get(dp);
		if (!br)
			continue;

		num = dsa_port_bridge_num_get(dp);
		first = otto_fdb_first_bridge_port(priv->ds, dp, br);
		if (first)
			otto_fdb_uc_copy_sync(priv, br);

		if (!br_vlan_enabled(br)) {
			/* All frames are looked up in the VID of the bridge, also those
			 * for the VLAN uppers of the port
			 */
			vid = otto_vlan_bridge_vid(priv, num, 0);
			retry |= otto_fdb_uc_list_keep(priv, br, dp->user, vid);
			if (first)
				retry |= otto_fdb_uc_list_keep(priv, br, br, vid);
			continue;
		}

		if (!first || br_vlan_get_proto(br, &proto))
			continue;

		retry |= otto_fdb_upper_macs_keep(priv, br, num, br, proto);
		netdev_for_each_lower_dev(br, lower, iter) {
			if (dsa_tree_offloads_bridge_port(priv->ds->dst, lower))
				retry |= otto_fdb_upper_macs_keep(priv, br, num, lower, proto);
		}

		/* The bridge itself receives in its PVID */
		if (!br_vlan_get_pvid(br, &vid) && otto_fdb_bridge_has_vid(priv->ds, br, vid))
			retry |= otto_fdb_uc_list_keep(priv, br, br,
						       otto_vlan_bridge_vid(priv, num, vid));
	}
	otto_fdb_vlan_macs_prune(priv);
	retry |= otto_vlandev_sync(priv);

	/* Queue once per scan. Never postpone an immediate topology event. */
	if (retry) {
		unsigned long delay = HZ << priv->vlan_mac_retry_shift;

		queue_delayed_work(system_long_wq, &priv->vlan_mac_work, delay);
		if (priv->vlan_mac_retry_shift < 5)
			priv->vlan_mac_retry_shift++;
	} else {
		priv->vlan_mac_retry_shift = 0;
	}

	mutex_unlock(&priv->reg_mutex);
	rtnl_unlock();
}

/* Re-read the committed bridge topology after the RTNL operation ends. */
void otto_fdb_vlan_macs_changed(struct otto_dsa_priv *priv)
{
	mod_delayed_work(system_long_wq, &priv->vlan_mac_work, 0);
}

/* Only such a message tells that a device became promiscuous, or that the bridge itself
 * has another PVID
 */
static void otto_fdb_link_work(struct work_struct *work)
{
	struct otto_dsa_priv *priv = container_of(work, struct otto_dsa_priv, link_work);

	otto_netlink_drain(&priv->link_nl);
	otto_fdb_vlan_macs_changed(priv);
}

static int otto_fdb_vlan_mac_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct otto_dsa_priv *priv = container_of(nb, struct otto_dsa_priv, vlan_mac_nb);

	/* Any kind of device can sit on a bridge and have an address of its own */
	if (event == NETDEV_CHANGEUPPER || event == NETDEV_UP || event == NETDEV_DOWN ||
	    event == NETDEV_CHANGEADDR)
		otto_fdb_vlan_macs_changed(priv);

	return NOTIFY_DONE;
}

/* DSA counts the VLANs of ports that are not its own at the CPU port, so the
 * driver only hears of the first and the last one
 */
static int otto_fdb_vlan_obj_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct otto_dsa_priv *priv = container_of(nb, struct otto_dsa_priv, vlan_obj_nb);
	struct switchdev_notifier_port_attr_info *attr = ptr;
	struct switchdev_notifier_port_obj_info *info = ptr;

	if (((event == SWITCHDEV_PORT_OBJ_ADD || event == SWITCHDEV_PORT_OBJ_DEL) &&
	     info->obj->id == SWITCHDEV_OBJ_ID_PORT_VLAN) ||
	    (event == SWITCHDEV_PORT_ATTR_SET &&
	     (attr->attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING ||
	      attr->attr->id == SWITCHDEV_ATTR_ID_BRIDGE_AGEING_TIME)))
		otto_fdb_vlan_macs_changed(priv);

	return NOTIFY_DONE;
}

/* The bridge saw an address on a port for the first time, or no longer. Only
 * those that a device on top of it has as well are of interest: there may be
 * many others, and the scan takes the RTNL.
 */
static int otto_fdb_learn_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct otto_dsa_priv *priv = container_of(nb, struct otto_dsa_priv, vlan_mac_fdb_nb);
	struct switchdev_notifier_fdb_info *info = ptr;
	struct net_device *br, *dev;
	struct dsa_port *dp;
	bool ours;

	if (event != SWITCHDEV_FDB_ADD_TO_DEVICE && event != SWITCHDEV_FDB_DEL_TO_DEVICE)
		return NOTIFY_DONE;

	/* An address of the bridge itself is on the bridge */
	dev = switchdev_notifier_info_to_dev(&info->info);
	br = netif_is_bridge_master(dev) ? dev : netdev_master_upper_dev_get_rcu(dev);
	if (!br || !netif_is_bridge_master(br))
		return NOTIFY_DONE;

	otto_vlandev_fdb_changed(priv, br, dev, info, event == SWITCHDEV_FDB_ADD_TO_DEVICE);
	if (dev == br)
		return NOTIFY_DONE;

	ours = otto_fdb_uc_list_has(br, info->addr);
	dsa_switch_for_each_user_port(dp, priv->ds)
		if (!ours && netdev_master_upper_dev_get_rcu(dp->user) == br)
			ours = otto_fdb_uc_list_has(dp->user, info->addr);

	if (ours)
		otto_fdb_vlan_macs_changed(priv);

	return NOTIFY_DONE;
}

int otto_fdb_vlan_macs_start(struct otto_dsa_priv *priv)
{
	int err;

	err = otto_vlandev_init(priv);
	if (err)
		return err;

	priv->vlan_mac_fdb_nb.notifier_call = otto_fdb_learn_event;
	err = register_switchdev_notifier(&priv->vlan_mac_fdb_nb);
	if (err)
		return err;

	priv->vlan_mac_nb.notifier_call = otto_fdb_vlan_mac_event;
	err = register_netdevice_notifier(&priv->vlan_mac_nb);
	if (err)
		goto err_fdb_nb;

	priv->vlan_obj_nb.notifier_call = otto_fdb_vlan_obj_event;
	err = register_switchdev_blocking_notifier(&priv->vlan_obj_nb);
	if (err)
		goto err_mac_nb;

	INIT_WORK(&priv->link_work, otto_fdb_link_work);
	err = otto_netlink_open(&priv->link_nl, priv->wq, &priv->link_work,
				BIT(RTNLGRP_LINK - 1));
	if (err)
		goto err_obj_nb;

	enable_delayed_work(&priv->vlan_mac_work);
	otto_fdb_vlan_macs_changed(priv);
	return 0;

err_obj_nb:
	unregister_switchdev_blocking_notifier(&priv->vlan_obj_nb);
err_mac_nb:
	unregister_netdevice_notifier(&priv->vlan_mac_nb);
err_fdb_nb:
	unregister_switchdev_notifier(&priv->vlan_mac_fdb_nb);

	return err;
}

void otto_fdb_vlan_macs_stop(struct otto_dsa_priv *priv)
{
	disable_work_sync(&priv->link_work);
	otto_netlink_close(&priv->link_nl);
	unregister_switchdev_blocking_notifier(&priv->vlan_obj_nb);
	unregister_netdevice_notifier(&priv->vlan_mac_nb);
	unregister_switchdev_notifier(&priv->vlan_mac_fdb_nb);
	disable_delayed_work_sync(&priv->vlan_mac_work);
	guard(mutex)(&priv->reg_mutex);
	otto_fdb_vlan_macs_prune(priv);
}

int otto_fdb_port_dump(struct dsa_switch *ds, int port,
		       dsa_fdb_dump_cb_t *cb, void *data)
{
	struct otto_dsa_priv *priv = ds->priv;
	int err;

	guard(mutex)(&priv->reg_mutex);

	for (int i = 0; i < priv->l2_rows; i++) {
		struct otto_l2_entry e = {};

		if (!((i + 1) % 64))
			cond_resched();

		otto_l2_read(priv, i, &e);

		if (!e.valid || e.type != L2_UNICAST || e.is_trunk)
			continue;

		if (e.port != port && e.port != priv->r->port_ignore)
			continue;

		err = cb(e.mac, otto_vlan_user_vid(priv, e.rvid), e.is_static, data);
		if (err)
			return err;
	}

	return 0;
}

static const u8 ipv4_ll_mcast_addr_base[ETH_ALEN] = {
	0x01, 0x00, 0x5e, 0x00, 0x00, 0x00
};

static const u8 ipv4_ll_mcast_addr_mask[ETH_ALEN] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0x00
};

static const u8 ipv6_all_hosts_mcast_addr_base[ETH_ALEN] = {
	0x33, 0x33, 0x00, 0x00, 0x00, 0x01
};

static const u8 ipv6_all_hosts_mcast_addr_mask[ETH_ALEN] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};

/* All allocatable port masks must fit in the per-group state. */
static_assert(MC_PMASK_GROUPS <= MAX_MC_GROUPS);

static bool otto_fdb_mdb_entry_valid(const struct otto_l2_entry *e)
{
	return e->type == L2_MULTICAST &&
	       e->mc_portmask_index < MC_PMASK_GROUPS;
}

static int otto_fdb_mc_group_alloc(struct otto_dsa_priv *priv, u64 ports)
{
	int mc_group = find_first_zero_bit(priv->mc_group_bm, MC_PMASK_GROUPS);

	if (mc_group >= MC_PMASK_GROUPS)
		return -1;

	set_bit(mc_group, priv->mc_group_bm);
	priv->mc_host_dbs[mc_group] = 0;
	priv->l2->write_mcast_pmask(mc_group, ports);

	return mc_group;
}

static int otto_fdb_mc_group_add_ports(struct otto_dsa_priv *priv, int mc_group, u64 ports)
{
	u64 portmask;
	int ret;

	pr_debug("%s: %llx\n", __func__, ports);

	ret = priv->l2->read_mcast_pmask(mc_group, &portmask);
	if (ret)
		return ret;

	portmask |= ports;
	priv->l2->write_mcast_pmask(mc_group, portmask);

	return 0;
}

static int otto_fdb_mc_group_del_port(struct otto_dsa_priv *priv, int mc_group, int port,
				      bool *empty)
{
	u64 portmask;
	int ret;

	pr_debug("%s: %d\n", __func__, port);

	ret = priv->l2->read_mcast_pmask(mc_group, &portmask);
	if (ret)
		return ret;

	portmask &= ~BIT_ULL(port);
	priv->l2->write_mcast_pmask(mc_group, portmask);
	*empty = !portmask;
	if (*empty)
		clear_bit(mc_group, priv->mc_group_bm);

	return 0;
}

static void otto_fdb_mc_entry_setup(struct otto_l2_entry *e, int vid, u64 mac, int mc_group)
{
	memset(e, 0, sizeof(*e));

	e->type = L2_MULTICAST;
	e->valid = true;
	e->is_local_forward = true;

	e->mc_portmask_index = mc_group;

	e->rvid = e->vid = vid;
	e->is_ip_mc = e->is_ipv6_mc = false;
	u64_to_ether_addr(mac, e->mac);
}

static bool otto_fdb_mac_is_unsnoop(const unsigned char *addr)
{
	/*
	 * RFC4541, section 2.1.2.2 + section 3:
	 * Unsnoopable address ranges must always be flooded.
	 *
	 * mapped MAC for 224.0.0.x -> 01:00:5e:00:00:xx
	 * mapped MAC for ff02::1 -> 33:33:00:00:00:01
	 */
	if (ether_addr_equal_masked(addr, ipv4_ll_mcast_addr_base,
				    ipv4_ll_mcast_addr_mask) ||
	    ether_addr_equal_masked(addr, ipv6_all_hosts_mcast_addr_base,
				    ipv6_all_hosts_mcast_addr_mask))
		return true;

	return false;
}

/*
 * A LAG is represented by its primary member in the group, but the bridge
 * deletes an entry once per member. Only the last deletion of a LAG may drop
 * the entry: a member that leaves the LAG (and the bridge) must not take the
 * group of the remaining members with it. Caller must hold priv->reg_mutex.
 */
static int otto_fdb_mc_group_del_lag_port(struct otto_dsa_priv *priv,
					  int mc_group, int port, bool *empty)
{
	int g;

	for (g = 0; g < MAX_LAGS; g++) {
		u64 members = priv->lags_port_members[g];

		if (!(members & BIT_ULL(port)) || members == BIT_ULL(port))
			continue;

		priv->mc_lag_del[mc_group] |= BIT_ULL(port);
		if ((priv->mc_lag_del[mc_group] & members) != members) {
			*empty = false;
			return 0;
		}

		/* Only this LAG's bits: another LAG may share the group */
		priv->mc_lag_del[mc_group] &= ~members;
		port = priv->lag_primary[g];
		break;
	}

	return otto_fdb_mc_group_del_port(priv, mc_group, port, empty);
}

/* Add @ports to the group of @mac in @hw_vid, and return its number */
static int otto_fdb_mc_add(struct otto_dsa_priv *priv, u64 mac, u16 hw_vid, u64 ports,
			   u32 host_dbs)
{
	struct otto_l2_entry e;
	int err, idx, mc_group;

	idx = otto_l2_find_slot(priv, priv->l2->hash_seed(mac, hw_vid), &e);
	if (idx < 0)
		return idx;

	if (e.valid) {
		if (!otto_fdb_mdb_entry_valid(&e))
			return -EIO;

		mc_group = e.mc_portmask_index;
		err = otto_fdb_mc_group_add_ports(priv, mc_group, ports);
		if (err)
			return err;
	} else {
		mc_group = otto_fdb_mc_group_alloc(priv, ports);
		if (mc_group < 0)
			return -ENOSPC;

		otto_fdb_mc_entry_setup(&e, hw_vid, mac, mc_group);
		otto_l2_write(priv, idx, &e);
	}
	priv->mc_host_dbs[mc_group] |= host_dbs;

	return mc_group;
}

int otto_fdb_port_mdb_add(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_mdb *mdb,
			  const struct dsa_db db)
{
	u64 mac = ether_addr_to_u64(mdb->addr);
	struct otto_dsa_priv *priv = ds->priv;
	int ret;

	pr_debug("In %s port %d, mac %llx, vid: %d\n", __func__, port, mac, mdb->vid);

	/* The groups of a standalone port are flooded to the CPU anyway */
	if (db.type == DSA_DB_PORT)
		return 0;

	if (priv->lag_non_primary & BIT_ULL(port)) {
		pr_debug("%s: %d is lag slave. ignore\n", __func__, port);
		return 0;
	}

	if (otto_fdb_mac_is_unsnoop(mdb->addr)) {
		dev_dbg(priv->dev,
			"%s: %pM might belong to an unsnoopable IP. ignore\n",
			__func__, mdb->addr);
		return -EADDRNOTAVAIL;
	}

	guard(mutex)(&priv->reg_mutex);

	ret = otto_fdb_mc_add(priv, mac, otto_vlan_db_vid(priv, &db, mdb->vid), BIT_ULL(port),
			      dsa_is_cpu_port(ds, port) ? BIT(db.bridge.num) : 0);

	return min(ret, 0);
}

int otto_fdb_port_mdb_del(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_mdb *mdb,
			  const struct dsa_db db)
{
	u64 seed, mac = ether_addr_to_u64(mdb->addr);
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_l2_entry e;
	int idx, vid, ret;
	bool empty;

	pr_debug("In %s, port %d, mac %llx, vid: %d\n", __func__, port, mac, mdb->vid);

	if (db.type == DSA_DB_PORT)
		return 0;

	if (otto_fdb_mac_is_unsnoop(mdb->addr)) {
		dev_dbg(priv->dev,
			"%s: %pM might belong to an unsnoopable IP. ignore\n",
			__func__, mdb->addr);
		return 0;
	}

	guard(mutex)(&priv->reg_mutex);

	vid = otto_vlan_db_vid(priv, &db, mdb->vid);
	seed = priv->l2->hash_seed(mac, vid);
	idx = otto_l2_find(priv, seed, &e);
	if (idx < 0)
		return 0; /* TODO: Re-enable with a newer kernel: return idx; */

	if (!otto_fdb_mdb_entry_valid(&e))
		return -EIO;

	if (dsa_is_cpu_port(ds, port)) {
		priv->mc_host_dbs[e.mc_portmask_index] &= ~BIT(db.bridge.num);
		if (priv->mc_host_dbs[e.mc_portmask_index])
			return 0;
	}

	ret = otto_fdb_mc_group_del_lag_port(priv, e.mc_portmask_index, port, &empty);
	if (ret)
		return ret;
	if (empty) {
		e.valid = false;
		otto_l2_write(priv, idx, &e);
	}

	return 0;
}

/* The first group in @vid from @row on, with its entry in @e, or -1 */
static int otto_fdb_mc_next(struct otto_dsa_priv *priv, int row, u16 vid,
			    struct otto_l2_entry *e)
{
	if (bitmap_empty(priv->mc_group_bm, MAX_MC_GROUPS))
		return -1;

	for (; row < priv->l2_rows; row++) {
		if (!((row + 1) % 64))
			cond_resched();

		memset(e, 0, sizeof(*e));
		otto_l2_read(priv, row, e);
		if (e->valid && e->rvid == vid && otto_fdb_mdb_entry_valid(e))
			return row;
	}

	return -1;
}

/* Take @ports, and the CPU port for bridge @num, out of the group of @e in @row */
static void otto_fdb_mc_drop(struct otto_dsa_priv *priv, int row, struct otto_l2_entry *e,
			     unsigned int num, u64 ports)
{
	int group = e->mc_portmask_index;
	u64 mask = 0;

	/* What is in a VID of the pool belongs to one bridge and goes, whatever the mask is */
	if (e->rvid < OTTO_VLAN_RSV_START && priv->l2->read_mcast_pmask(group, &mask)) {
		dev_warn(priv->dev, "VLAN %u: group %pM keeps ports of another bridge\n",
			 e->rvid, e->mac);
		return;
	}

	priv->mc_host_dbs[group] &= ~BIT(num);
	priv->mc_lag_del[group] &= ~ports;
	mask &= ~ports;
	if (!priv->mc_host_dbs[group])
		mask &= ~BIT_ULL(priv->r->cpu_port);
	priv->l2->write_mcast_pmask(group, mask);
	if (mask)
		return;

	clear_bit(group, priv->mc_group_bm);
	e->valid = false;
	otto_l2_write(priv, row, e);
}

static int otto_fdb_mc_copy(struct otto_dsa_priv *priv, int row, struct otto_l2_entry *e,
			    unsigned int num, u64 ports, u16 to, bool force)
{
	u64 lag_del, mask, cpu = BIT_ULL(priv->r->cpu_port);
	int err, group = e->mc_portmask_index;
	u64 mac = ether_addr_to_u64(e->mac);
	u32 host_dbs;

	err = priv->l2->read_mcast_pmask(group, &mask);
	if (err)
		return err;

	host_dbs = priv->mc_host_dbs[group] & BIT(num);
	lag_del = priv->mc_lag_del[group] & ports;
	mask = (mask & ports & ~cpu) | (host_dbs ? cpu : 0);
	if (!mask)
		return 0;

	group = otto_fdb_mc_add(priv, mac, to, mask, host_dbs);
	if (group < 0 && force) {
		/* All groups may be in use, but this one is about to go */
		otto_fdb_mc_drop(priv, row, e, num, ports);
		group = otto_fdb_mc_add(priv, mac, to, mask, host_dbs);
	}
	if (group < 0)
		return group;
	priv->mc_lag_del[group] |= lag_del;

	return 0;
}

/* Bridge @num, with @ports, is about to keep a VLAN in VID @to instead of @from:
 * enter its static addresses and groups there as well. This ends with the first
 * one there is no room for, unless @force, which goes on without it.
 */
int otto_fdb_vlan_copy(struct otto_dsa_priv *priv, unsigned int num, u64 ports,
		       u16 from, u16 to, bool force)
{
	struct otto_l2_entry e = {};
	struct otto_l2_hold *h;
	unsigned long idx;
	int err, row;

	lockdep_assert_held(&priv->reg_mutex);
	if (from >= OTTO_VLAN_RSV_START)
		ports = U64_MAX;

	xa_for_each(&priv->l2_holds, idx, h) {
		if (!h->dest[num] || !otto_l2_holds(priv, h->row, h->seed, &e) || e.rvid != from)
			continue;

		/* A VID of the pool is in use, whatever VLAN it will stand for */
		err = otto_fdb_db_add(priv, num, h->dest[num], ether_addr_to_u64(e.mac),
				      to < OTTO_VLAN_RSV_START ? to : 0, to);
		if (err && !force)
			return err;
		if (err)
			dev_warn(priv->dev, "VLAN %u: lost the entry of %pM: %d\n", to, e.mac, err);
	}

	for (row = otto_fdb_mc_next(priv, 0, from, &e); row >= 0;
	     row = otto_fdb_mc_next(priv, row + 1, from, &e)) {
		err = otto_fdb_mc_copy(priv, row, &e, num, ports, to, force);
		if (err && !force)
			return err;
		if (err)
			dev_warn(priv->dev, "VLAN %u: lost the group %pM: %d\n", to, e.mac, err);
	}

	return 0;
}

/* The bridge no longer uses @vid. What the switch has learnt is left to the caller. */
void otto_fdb_vlan_drop(struct otto_dsa_priv *priv, unsigned int num, u64 ports, u16 vid)
{
	struct otto_l2_entry e = {};
	struct otto_l2_hold *h;
	unsigned long idx;

	lockdep_assert_held(&priv->reg_mutex);
	if (vid >= OTTO_VLAN_RSV_START)
		ports = U64_MAX;

	/* The next scan finds the addresses of VLAN uppers again */
	otto_fdb_vlan_macs_drop(priv, vid);

	xa_for_each(&priv->l2_holds, idx, h)
		if (h->dest[num] && otto_l2_holds(priv, h->row, h->seed, &e) && e.rvid == vid)
			otto_fdb_static_drop(priv, h, num, ether_addr_to_u64(e.mac), vid);

	for (int row = otto_fdb_mc_next(priv, 0, vid, &e); row >= 0;
	     row = otto_fdb_mc_next(priv, row + 1, vid, &e))
		otto_fdb_mc_drop(priv, row, &e, num, ports);
}

/* Take the static addresses of bridges that do not use a VLAN out of the table */
static void otto_fdb_vlan_idle_drop(struct otto_dsa_priv *priv, u16 vid)
{
	struct otto_l2_entry e = {};
	struct otto_l2_hold *h;
	unsigned long idx;

	xa_for_each(&priv->l2_holds, idx, h) {
		unsigned long idle = 0;
		unsigned int num;
		u16 in = h->vid;
		u64 mac;

		/* In a VID of the pool is only what one bridge uses */
		if (!h->fdb || !in || in >= OTTO_VLAN_RSV_START || (vid && in != vid))
			continue;

		for (num = 1; num < OTTO_DSA_MAX_BRIDGES; num++)
			if (h->dest[num])
				idle |= BIT(num);
		if (idle)
			idle &= ~otto_vlan_users(priv, in);
		if (!idle || !otto_l2_holds(priv, h->row, h->seed, &e))
			continue;

		mac = ether_addr_to_u64(e.mac);
		for_each_set_bit(num, &idle, OTTO_DSA_MAX_BRIDGES) {
			int err = 0;

			/* Unless a newer one waits already */
			if (!otto_fdb_waiting_find(priv, num, mac, in))
				err = otto_fdb_waiting_add(priv, num, h->dest[num], mac, in);
			if (err)
				dev_warn(priv->dev, "VLAN %u: lost the entry of %pM: %d\n",
					 in, e.mac, err);
			/* The last one frees the hold */
			otto_fdb_static_drop(priv, h, num, mac, in);
		}
	}
}

/* Bridges have begun to use VLAN @vid, or no longer do, or any VLAN if @vid is 0. Their
 * static addresses in it come into the table, or go.
 */
void otto_fdb_vlan_users_changed(struct otto_dsa_priv *priv, u16 vid)
{
	struct otto_fdb_waiting *w;
	struct hlist_node *tmp;
	u8 mac[ETH_ALEN];
	u32 bridges = 0;
	int err;

	lockdep_assert_held(&priv->reg_mutex);

	for (int port = 0; port < priv->r->cpu_port; port++)
		if (priv->ports[port].bridge_dev)
			bridges |= BIT(priv->ports[port].bridge_num);
	if (!vid || (bridges & ~otto_vlan_users(priv, vid)))
		otto_fdb_vlan_idle_drop(priv, vid);

	hlist_for_each_entry_safe(w, tmp, &priv->fdb_waiting, node) {
		if ((vid && w->vid != vid) || !(otto_vlan_users(priv, w->vid) & BIT(w->num)))
			continue;

		err = otto_fdb_static_add(priv, w->num, w->dest, w->mac,
					  otto_vlan_bridge_vid(priv, w->num, w->vid));
		if (err) {
			u64_to_ether_addr(w->mac, mac);
			dev_warn(priv->dev, "VLAN %u: lost the entry of %pM: %d\n",
				 w->vid, mac, err);
		}
		otto_fdb_waiting_free(w);
	}
}

static void otto_fdb_dump_entry(struct seq_file *m, struct otto_dsa_priv *priv,
				struct otto_l2_entry *e)
{
	u64 portmask;

	if (e->type == L2_UNICAST) {
		seq_puts(m, "L2_UNICAST\n");

		seq_printf(m, "  mac %02x:%02x:%02x:%02x:%02x:%02x vid %u rvid %u\n",
			   e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5],
			   e->vid, e->rvid);

		seq_printf(m, "  port %d age %d", e->port, e->age);
		if (e->is_trunk) {
			if (e->trunk < ARRAY_SIZE(priv->lags_port_members))
				seq_printf(m, "  trunk %d trunk_members: 0x%08llx non-primary: 0x%08llx primary-port: %d",
					   e->trunk,
					   priv->lags_port_members[e->trunk],
					   priv->lag_non_primary,
					   priv->lag_primary[e->trunk]);
			else
				seq_printf(m, "  trunk %d (out of range)", e->trunk);
		}
		if (e->is_static)
			seq_puts(m, " static");
		if (e->block_da)
			seq_puts(m, " block_da");
		if (e->block_sa)
			seq_puts(m, " block_sa");
		if (e->suspended)
			seq_puts(m, " suspended");
		if (e->next_hop)
			seq_printf(m, " next_hop route_id %u", e->nh_route_id);
		seq_puts(m, "\n");

	} else {
		if (e->type == L2_MULTICAST) {
			seq_puts(m, "L2_MULTICAST\n");

			seq_printf(m, "  mac %02x:%02x:%02x:%02x:%02x:%02x vid %u rvid %u\n",
				   e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5],
				   e->vid, e->rvid);
		}

		if (e->type == IP4_MULTICAST || e->type == IP6_MULTICAST) {
			seq_puts(m, (e->type == IP4_MULTICAST) ?
				 "IP4_MULTICAST\n" : "IP6_MULTICAST\n");

			seq_printf(m, "  gip %08x sip %08x vid %u rvid %u\n",
				   e->mc_gip, e->mc_sip, e->vid, e->rvid);
		}

		seq_printf(m, "  index %u ports", e->mc_portmask_index);
		if (priv->l2->read_mcast_pmask(e->mc_portmask_index, &portmask)) {
			seq_puts(m, " unreadable");
			portmask = 0;
		}
		for (int i = 0; i < 64; i++) {
			if (portmask & BIT_ULL(i))
				seq_printf(m, " %d", i);
		}
		seq_puts(m, "\n");
	}

	seq_puts(m, "\n");
}

static int otto_fdb_show(struct seq_file *m, void *v)
{
	struct otto_dsa_priv *priv = m->private;

	guard(mutex)(&priv->reg_mutex);

	for (int i = 0; i < priv->l2_rows; i++) {
		struct otto_l2_entry e = {};

		if (!((i + 1) % 64))
			cond_resched();

		otto_l2_read(priv, i, &e);
		if (!e.valid)
			continue;

		if (i < priv->l2_hash_rows)
			seq_printf(m, "Hash table bucket %d index %d ", i >> 2, i & 0x3);
		else
			seq_printf(m, "CAM index %d ", i - priv->l2_hash_rows);
		otto_fdb_dump_entry(m, priv, &e);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(otto_fdb);

static void otto_fdb_dbgfs_remove(void *data)
{
	debugfs_remove_recursive(data);
}

#define OTTO_FDB_DBG_ROOT_DIR	"realtek_otto_fdb"

void otto_fdb_dbgfs_init(struct otto_dsa_priv *priv)
{
	struct device *dev = priv->dev;
	struct dentry *root;

	root = debugfs_create_dir(OTTO_FDB_DBG_ROOT_DIR, NULL);
	if (IS_ERR(root)) {
		/* -ENODEV is a kernel built without debugfs, not a failure */
		if (PTR_ERR(root) != -ENODEV)
			dev_warn(dev, "could not create %s debugfs directory\n",
				 OTTO_FDB_DBG_ROOT_DIR);
		return;
	}

	if (devm_add_action_or_reset(dev, otto_fdb_dbgfs_remove, root))
		return;

	debugfs_create_file("fdb", 0400, root, priv, &otto_fdb_fops);
}
