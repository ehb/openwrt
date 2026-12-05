/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_LEDS_H
#define _OTTO_LEDS_H

#include <linux/kconfig.h>
#include <linux/types.h>

struct device_node;
struct otto_dsa_priv;

#if IS_ENABLED(CONFIG_NET_DSA_OTTO_LEDS)
void otto_leds_init(struct otto_dsa_priv *priv, struct device_node *parent);
void otto_leds_link(struct otto_dsa_priv *priv, int port, bool up);
#else
static inline void otto_leds_init(struct otto_dsa_priv *priv,
				  struct device_node *parent)
{
}

static inline void otto_leds_link(struct otto_dsa_priv *priv, int port, bool up)
{
}
#endif

#endif /* _OTTO_LEDS_H */
