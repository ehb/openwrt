// SPDX-License-Identifier: GPL-2.0-only
/*
 * Some changes have no notifier for the kernel's own code, only a message to the
 * listeners of rtnetlink, sent under rtnl. Listen to those.
 */

#include <linux/net.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/workqueue.h>
#include <net/sock.h>

#include "otto_netlink.h"

#define OTTO_NETLINK_BUDGET	1024	/* receives per run of the work */

/* Only that something changed matters, not what. The work calls this before it
 * looks, so a change after the look queues it again; the receive also clears the
 * congestion that an overflow left behind. Returns whether there was a message.
 */
bool otto_netlink_drain(struct otto_netlink *nl)
{
	char buf[NLMSG_HDRLEN];
	struct msghdr msg;
	struct kvec vec;
	bool any = false;
	int err, i;

	for (i = 0; i < OTTO_NETLINK_BUDGET; i++) {
		memset(&msg, 0, sizeof(msg));
		vec.iov_base = buf;
		vec.iov_len = sizeof(buf);
		err = kernel_recvmsg(nl->sock, &msg, &vec, 1, sizeof(buf),
				     MSG_DONTWAIT | MSG_TRUNC);
		if (err < 0 && err != -ENOBUFS)
			break;
		any = true;
	}
	/* Messages left behind would keep a congested socket refusing new ones */
	if (i == OTTO_NETLINK_BUDGET)
		queue_work(nl->wq, nl->work);

	return any;
}

static void otto_netlink_data_ready(struct sock *sk)
{
	struct otto_netlink *nl = sk->sk_user_data;

	queue_work(nl->wq, nl->work);
}

/* Queue @work on @wq for every message to one of @groups. It can run before this
 * returns.
 */
int otto_netlink_open(struct otto_netlink *nl, struct workqueue_struct *wq,
		      struct work_struct *work, u32 groups)
{
	struct sockaddr_nl snl = {
		.nl_family = AF_NETLINK,
		.nl_groups = groups,
	};
	struct socket *sock;
	int err;

	err = sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, &sock);
	if (err)
		return err;

	nl->sock = sock;
	nl->wq = wq;
	nl->work = work;

	/* Before the bind, which starts the messages. A message that cannot be
	 * cloned for this socket comes only as sk_error_report: netlink_overrun()
	 * sets ENOBUFS and marks the socket congested, which refuses every later
	 * message until a receive empties the queue, so queue the work for that
	 * too.
	 */
	write_lock_bh(&sock->sk->sk_callback_lock);
	sock->sk->sk_user_data = nl;
	sock->sk->sk_data_ready = otto_netlink_data_ready;
	sock->sk->sk_error_report = otto_netlink_data_ready;
	write_unlock_bh(&sock->sk->sk_callback_lock);

	err = kernel_bind(sock, (struct sockaddr *)&snl, sizeof(snl));
	if (err)
		otto_netlink_close(nl);

	return err;
}

/* The release takes the socket out of the groups once no broadcast is
 * delivering to it, so nothing queues the work after it.
 */
void otto_netlink_close(struct otto_netlink *nl)
{
	if (!nl->sock)
		return;

	sock_release(nl->sock);
	nl->sock = NULL;
}
