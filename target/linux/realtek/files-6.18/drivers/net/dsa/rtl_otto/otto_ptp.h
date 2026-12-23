/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_PTP_H
#define _OTTO_PTP_H

struct dsa_switch;
struct kernel_ethtool_ts_info;
struct kernel_hwtstamp_config;
struct netlink_ext_ack;
struct otto_dsa_priv;
struct sk_buff;

#if IS_ENABLED(CONFIG_NET_DSA_RTL83XX_PTP)

int otto_ptp_init(struct otto_dsa_priv *priv);
void otto_ptp_exit(struct otto_dsa_priv *priv);

void otto_ptp_get_ts_info(struct otto_dsa_priv *priv, int port,
			  struct kernel_ethtool_ts_info *info);
int otto_ptp_port_hwtstamp_get(struct dsa_switch *ds, int port,
			       struct kernel_hwtstamp_config *config);
int otto_ptp_port_hwtstamp_set(struct dsa_switch *ds, int port,
			       struct kernel_hwtstamp_config *config,
			       struct netlink_ext_ack *extack);
bool otto_ptp_port_rxtstamp(struct dsa_switch *ds, int port, struct sk_buff *skb,
			    unsigned int type);
void otto_ptp_port_txtstamp(struct dsa_switch *ds, int port, struct sk_buff *skb);

#else

static inline int otto_ptp_init(struct otto_dsa_priv *priv)
{
	return 0;
}

static inline void otto_ptp_exit(struct otto_dsa_priv *priv)
{
}

static inline void otto_ptp_get_ts_info(struct otto_dsa_priv *priv, int port,
					struct kernel_ethtool_ts_info *info)
{
}

/* DSA classifies every received frame if there is a port_rxtstamp() */
#define otto_ptp_port_hwtstamp_get NULL
#define otto_ptp_port_hwtstamp_set NULL
#define otto_ptp_port_rxtstamp NULL
#define otto_ptp_port_txtstamp NULL

#endif

#endif /* _OTTO_PTP_H */
