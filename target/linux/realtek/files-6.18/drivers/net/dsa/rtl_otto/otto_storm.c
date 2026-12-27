// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_storm.h"

#define RTL838X_STORM_CTRL_CTRL			0x4700
#define RTL83XX_STORM_CTRL_CTRL_MODE_BYTES	  BIT(5)
#define RTL83XX_STORM_CTRL_CTRL_ADMIT		  GENMASK(4, 0)
#define RTL838X_STORM_CTRL_LB_TICK_TKN_CTRL	0x4704
#define RTL83XX_STORM_CTRL_LB_TICK_TKN_CTRL_TICK  GENMASK(19, 10)
#define RTL83XX_STORM_CTRL_LB_TICK_TKN_CTRL_TKN	  GENMASK(9, 0)
#define RTL838X_STORM_CTRL_PORT_BC(port)	(0x4800 + (port) * 4)
#define RTL838X_STORM_CTRL_PORT_BC_RATE		  GENMASK(17, 0)
#define RTL838X_STORM_CTRL_BURST		0x4874
#define RTL838X_STORM_CTRL_BURST_BC_PPS		  GENMASK(15, 0)	/* in the second word */
#define RTL838X_STORM_CTRL_LB_CTRL(port)	(0x4884 + (port) * 4)
#define RTL838X_STORM_CTRL_LB_CTRL_BC_LB_EN	  BIT(0)

#define RTL839X_STORM_CTRL_CTRL			0x1800
#define RTL839X_STORM_CTRL_LB_TICK_TKN_CTRL	0x1804	/* + 4: all but 10G ports */
/* Two words per port, the second one holds the burst */
#define RTL839X_STORM_CTRL_PORT_UC(port)	(0x185c + (port) * 8)
#define RTL839X_STORM_CTRL_PORT_MC(port)	(0x19fc + (port) * 8)
#define RTL839X_STORM_CTRL_PORT_BC(port)	(0x1b9c + (port) * 8)
#define RTL839X_STORM_CTRL_PORT_RATE		  GENMASK(19, 0)	/* all ones: no limit */
#define RTL839X_STORM_CTRL_PORT_BURST		  GENMASK(15, 0)

#define RTL930X_STORM_LB_PPS_CTRL		0x8a68
#define RTL930X_STORM_PORT_BC_CTRL		0x8c50
#define RTL930X_STORM_PORT_BC_LB_RST		0x8d38
#define RTL930X_STORM_PORT_CTRL			0x8a6c
#define RTL930X_STORM_PORT_MC_CTRL		0x8b60
#define RTL930X_STORM_PORT_UC_CTRL		0x8a70

#define RTL931X_STORM_LB_PPS_CTRL		0xb008
#define RTL931X_STORM_PORT_BC_CTRL		0xb3c4
#define RTL931X_STORM_PORT_BC_LB_RST		0xb58c
#define RTL931X_STORM_PORT_CTRL			0xb00c
#define RTL931X_STORM_PORT_MC_CTRL		0xb1ec
#define RTL931X_STORM_PORT_UC_CTRL		0xb014

#define RTL931X_SYS_CLK_SEL			  GENMASK(14, 13)
#define RTL931X_SYS_CLK_SEL_325MHZ		  1
#define RTL931X_SYS_CLK_SEL_175MHZ		  2

#define RTL93XX_STORM_LB_PPS_CTRL_TICK		  GENMASK(15, 4)
#define RTL93XX_STORM_LB_PPS_CTRL_TKN		  GENMASK(3, 0)

#define RTL93XX_STORM_PORT_TYPE_CTRL(base, port)  ((base) + (port) * 8)
#define RTL93XX_STORM_CTRL_ENABLE		  BIT(24)
#define RTL93XX_STORM_CTRL_RATE			  GENMASK(23, 0)
#define RTL93XX_STORM_PORT_TYPE_BURST(base, port) ((base) + (port) * 8 + 4)
#define RTL93XX_STORM_CTRL_BURST		  GENMASK(15, 0)

#define RTL93XX_STORM_PORT_MASK(base, port)	  ((base) + (port) / 32 * 4)

static void otto_storm_83xx_init(struct otto_dsa_priv *priv, u32 ctrl, u32 pps_ctrl, u32 tick)
{
	/* Count frames, and let none pass by the limiters, such as ARP requests */
	regmap_clear_bits(priv->map, ctrl,
			  RTL83XX_STORM_CTRL_CTRL_MODE_BYTES | RTL83XX_STORM_CTRL_CTRL_ADMIT);
	regmap_write(priv->map, pps_ctrl,
		     FIELD_PREP(RTL83XX_STORM_CTRL_LB_TICK_TKN_CTRL_TICK, tick) |
		     FIELD_PREP(RTL83XX_STORM_CTRL_LB_TICK_TKN_CTRL_TKN, 1));
}

static void otto_storm_838x_init(struct otto_dsa_priv *priv)
{
	struct dsa_port *dp;

	/* The tick the chip has after a reset */
	otto_storm_83xx_init(priv, RTL838X_STORM_CTRL_CTRL,
			     RTL838X_STORM_CTRL_LB_TICK_TKN_CTRL, 433);

	dsa_switch_for_each_user_port(dp, priv->ds)
		regmap_write(priv->map, RTL838X_STORM_CTRL_LB_CTRL(dp->index), 0);
}

static int otto_storm_838x_bcast_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst)
{
	int err;

	if (!rate)
		return regmap_clear_bits(priv->map, RTL838X_STORM_CTRL_LB_CTRL(port),
					 RTL838X_STORM_CTRL_LB_CTRL_BC_LB_EN);

	err = regmap_update_bits(priv->map, RTL838X_STORM_CTRL_BURST + 4,
				 RTL838X_STORM_CTRL_BURST_BC_PPS,
				 FIELD_PREP(RTL838X_STORM_CTRL_BURST_BC_PPS, burst));
	if (!err)
		err = regmap_write(priv->map, RTL838X_STORM_CTRL_PORT_BC(port),
				   FIELD_PREP(RTL838X_STORM_CTRL_PORT_BC_RATE, rate));
	if (!err)
		err = regmap_set_bits(priv->map, RTL838X_STORM_CTRL_LB_CTRL(port),
				      RTL838X_STORM_CTRL_LB_CTRL_BC_LB_EN);

	return err;
}

const struct otto_storm_cfg otto_storm_838x_cfg = {
	.max_burst = RTL838X_STORM_CTRL_BURST_BC_PPS,
	.max_rate = RTL838X_STORM_CTRL_PORT_BC_RATE - 1,	/* all ones: no limit */
	.milli_pkts = 1000,
	.shared_burst = true,

	.bcast_set = otto_storm_838x_bcast_set,
	.init = otto_storm_838x_init,
};

static void otto_storm_839x_init(struct otto_dsa_priv *priv)
{
	struct dsa_port *dp;

	/* The tick for a system clock of 250 MHz */
	otto_storm_83xx_init(priv, RTL839X_STORM_CTRL_CTRL,
			     RTL839X_STORM_CTRL_LB_TICK_TKN_CTRL + 4, 238);

	dsa_switch_for_each_user_port(dp, priv->ds) {
		regmap_set_bits(priv->map, RTL839X_STORM_CTRL_PORT_UC(dp->index),
				RTL839X_STORM_CTRL_PORT_RATE);
		regmap_set_bits(priv->map, RTL839X_STORM_CTRL_PORT_MC(dp->index),
				RTL839X_STORM_CTRL_PORT_RATE);
		regmap_set_bits(priv->map, RTL839X_STORM_CTRL_PORT_BC(dp->index),
				RTL839X_STORM_CTRL_PORT_RATE);
	}
}

static int otto_storm_839x_bcast_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst)
{
	u32 reg = RTL839X_STORM_CTRL_PORT_BC(port);
	int err;

	if (!rate)
		return regmap_set_bits(priv->map, reg, RTL839X_STORM_CTRL_PORT_RATE);

	err = regmap_write(priv->map, reg + 4, FIELD_PREP(RTL839X_STORM_CTRL_PORT_BURST, burst));

	return err ?: regmap_write(priv->map, reg, FIELD_PREP(RTL839X_STORM_CTRL_PORT_RATE, rate));
}

const struct otto_storm_cfg otto_storm_839x_cfg = {
	.max_burst = RTL839X_STORM_CTRL_PORT_BURST,
	.max_rate = RTL839X_STORM_CTRL_PORT_RATE - 1,
	.milli_pkts = 1000,

	.bcast_set = otto_storm_839x_bcast_set,
	.init = otto_storm_839x_init,
};

static void otto_storm_93xx_init(struct otto_dsa_priv *priv, u32 tick)
{
	const struct otto_storm_cfg *cfg = priv->storm;
	struct dsa_port *dp;

	regmap_write(priv->map, cfg->lb_pps_ctrl,
		     FIELD_PREP(RTL93XX_STORM_LB_PPS_CTRL_TICK, tick) |
		     FIELD_PREP(RTL93XX_STORM_LB_PPS_CTRL_TKN, 1));

	dsa_switch_for_each_user_port(dp, priv->ds) {
		regmap_clear_bits(priv->map,
				  RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_uc_ctrl, dp->index),
				  RTL93XX_STORM_CTRL_ENABLE);
		regmap_clear_bits(priv->map,
				  RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_mc_ctrl, dp->index),
				  RTL93XX_STORM_CTRL_ENABLE);
		regmap_clear_bits(priv->map,
				  RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_bc_ctrl, dp->index),
				  RTL93XX_STORM_CTRL_ENABLE);
	}
}

static void otto_storm_930x_init(struct otto_dsa_priv *priv)
{
	otto_storm_93xx_init(priv, 16);
}

static void otto_storm_931x_init(struct otto_dsa_priv *priv)
{
	u32 tick, val = 0;

	regmap_read(priv->map, RTL931X_MAC_L2_GLOBAL_CTRL2, &val);

	switch (FIELD_GET(RTL931X_SYS_CLK_SEL, val)) {
	case RTL931X_SYS_CLK_SEL_325MHZ:
		tick = 77;
		break;
	case RTL931X_SYS_CLK_SEL_175MHZ:
		tick = 42;
		break;
	default:
		tick = 39;
		break;
	}

	otto_storm_93xx_init(priv, tick);
}

static int otto_storm_93xx_bcast_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst)
{
	const struct otto_storm_cfg *cfg = priv->storm;
	u32 ctrl = RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_bc_ctrl, port);
	int err;

	if (!rate)
		return regmap_clear_bits(priv->map, ctrl, RTL93XX_STORM_CTRL_ENABLE);

	err = regmap_clear_bits(priv->map, RTL93XX_STORM_PORT_MASK(cfg->port_ctrl, port),
				BIT(port % 32));
	if (!err)
		err = regmap_write(priv->map,
				   RTL93XX_STORM_PORT_TYPE_BURST(cfg->port_bc_ctrl, port),
				   FIELD_PREP(RTL93XX_STORM_CTRL_BURST, burst));
	if (!err)
		err = regmap_write(priv->map, ctrl,
				   RTL93XX_STORM_CTRL_ENABLE |
				   FIELD_PREP(RTL93XX_STORM_CTRL_RATE, rate));
	if (!err)
		err = regmap_write(priv->map, RTL93XX_STORM_PORT_MASK(cfg->port_bc_lb_rst, port),
				   BIT(port % 32));
	if (err)
		regmap_clear_bits(priv->map, ctrl, RTL93XX_STORM_CTRL_ENABLE);

	return err;
}

const struct otto_storm_cfg otto_storm_930x_cfg = {
	.lb_pps_ctrl = RTL930X_STORM_LB_PPS_CTRL,
	.max_burst = RTL93XX_STORM_CTRL_BURST,
	.max_rate = RTL93XX_STORM_CTRL_RATE,
	.milli_pkts = 1014,
	.port_bc_ctrl = RTL930X_STORM_PORT_BC_CTRL,
	.port_bc_lb_rst = RTL930X_STORM_PORT_BC_LB_RST,
	.port_ctrl = RTL930X_STORM_PORT_CTRL,
	.port_mc_ctrl = RTL930X_STORM_PORT_MC_CTRL,
	.port_uc_ctrl = RTL930X_STORM_PORT_UC_CTRL,

	.bcast_set = otto_storm_93xx_bcast_set,
	.init = otto_storm_930x_init,
};

const struct otto_storm_cfg otto_storm_931x_cfg = {
	.lb_pps_ctrl = RTL931X_STORM_LB_PPS_CTRL,
	.max_burst = RTL93XX_STORM_CTRL_BURST,
	.max_rate = RTL93XX_STORM_CTRL_RATE,
	.milli_pkts = 994,
	.port_bc_ctrl = RTL931X_STORM_PORT_BC_CTRL,
	.port_bc_lb_rst = RTL931X_STORM_PORT_BC_LB_RST,
	.port_ctrl = RTL931X_STORM_PORT_CTRL,
	.port_mc_ctrl = RTL931X_STORM_PORT_MC_CTRL,
	.port_uc_ctrl = RTL931X_STORM_PORT_UC_CTRL,

	.bcast_set = otto_storm_93xx_bcast_set,
	.init = otto_storm_931x_init,
};
