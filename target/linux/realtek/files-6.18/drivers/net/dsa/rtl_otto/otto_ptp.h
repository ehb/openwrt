/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_PTP_H
#define _OTTO_PTP_H

struct otto_dsa_priv;

#if IS_ENABLED(CONFIG_NET_DSA_RTL83XX_PTP)

int otto_ptp_init(struct otto_dsa_priv *priv);
void otto_ptp_exit(struct otto_dsa_priv *priv);

#else

static inline int otto_ptp_init(struct otto_dsa_priv *priv)
{
	return 0;
}

static inline void otto_ptp_exit(struct otto_dsa_priv *priv)
{
}

#endif

#endif /* _OTTO_PTP_H */
