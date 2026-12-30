/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_FDB_H
#define _OTTO_FDB_H

#include <net/dsa.h>

struct otto_dsa_priv;

/* Per-nexthop state for a route or flow holding an L2 entry. */
struct otto_fdb_nexthop {
	u64 mac;
	u64 l2_seed;	/* Seed used to claim the entry at l2_id */
	u64 l2_hold;	/* Generation of the hold, zero if none */
	u32 dev_id;	/* Stack device */
	int lag;	/* ifindex of the LAG the gateway is behind, 0 for none */
	u16 port;
	u16 rvid;	/* Relay VID/FID for the L2 entry */
	u16 l2_id;	/* L2 table index */
	u16 route_id;	/* What that entry names */
};

int otto_fdb_port_add(struct dsa_switch *ds, int port,
		      const unsigned char *addr, u16 vid,
		      const struct dsa_db db);
int otto_fdb_port_del(struct dsa_switch *ds, int port,
		      const unsigned char *addr, u16 vid,
		      const struct dsa_db db);
int otto_fdb_lag_add(struct dsa_switch *ds, struct dsa_lag lag,
		     const unsigned char *addr, u16 vid,
		     const struct dsa_db db);
int otto_fdb_lag_del(struct dsa_switch *ds, struct dsa_lag lag,
		     const unsigned char *addr, u16 vid,
		     const struct dsa_db db);
void otto_fdb_lag_primary_move(struct otto_dsa_priv *priv, int old, int new);
int otto_fdb_vlan_copy(struct otto_dsa_priv *priv, unsigned int num, u64 ports,
		       u16 from, u16 to, bool force);
void otto_fdb_vlan_users_changed(struct otto_dsa_priv *priv, u16 vid);
void otto_fdb_vlan_drop(struct otto_dsa_priv *priv, unsigned int num, u64 ports, u16 vid);
int otto_fdb_port_dump(struct dsa_switch *ds, int port,
		       dsa_fdb_dump_cb_t *cb, void *data);
int otto_fdb_port_mdb_add(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_mdb *mdb,
			  const struct dsa_db db);
int otto_fdb_port_mdb_del(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_mdb *mdb,
			  const struct dsa_db db);

int otto_fdb_vlan_macs_start(struct otto_dsa_priv *priv);
void otto_fdb_vlan_macs_stop(struct otto_dsa_priv *priv);
void otto_fdb_vlan_macs_drop(struct otto_dsa_priv *priv, u16 vid);
void otto_fdb_vlan_macs_changed(struct otto_dsa_priv *priv);

int otto_fdb_init(struct device *dev, struct otto_dsa_priv *priv);

int otto_fdb_nexthop_add(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh,
			 int port, int route_id);
void otto_fdb_nexthop_del(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh);
bool otto_fdb_nexthop_current(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh);
bool otto_fdb_nexthop_ready(struct otto_dsa_priv *priv, struct otto_fdb_nexthop *nh, int port);
void otto_fdb_port_nexthops_unpin(struct otto_dsa_priv *priv, int port);

void otto_fdb_dbgfs_init(struct otto_dsa_priv *priv);

#endif /* _OTTO_FDB_H */
