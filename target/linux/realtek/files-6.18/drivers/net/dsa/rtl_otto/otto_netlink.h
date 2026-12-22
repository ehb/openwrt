/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_NETLINK_H
#define _OTTO_NETLINK_H

#include <linux/types.h>

struct socket;
struct work_struct;
struct workqueue_struct;

struct otto_netlink {
	struct socket *sock;
	struct workqueue_struct *wq;
	struct work_struct *work;	/* queued for every message */
};

int otto_netlink_open(struct otto_netlink *nl, struct workqueue_struct *wq,
		      struct work_struct *work, u32 groups);
void otto_netlink_drain(struct otto_netlink *nl);
void otto_netlink_close(struct otto_netlink *nl);

#endif /* _OTTO_NETLINK_H */
