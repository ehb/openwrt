/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_VLANDEV_H
#define _OTTO_VLANDEV_H

#include "otto_pie.h"

struct otto_dsa_priv;

struct otto_vlandev {
	struct otto_pie_set rules;
};

int otto_vlandev_init(struct otto_dsa_priv *priv);
int otto_vlandev_sync(struct otto_dsa_priv *priv);

#endif /* _OTTO_VLANDEV_H */
