// SPDX-License-Identifier: GPL-2.0-only
/*
 * LEDs that software switches on and off instead of the LED engine, as LED class devices
 *
 * A board may wire LED 0 (green) and LED 1 (orange) of a port to one bi-color LED that stays
 * dark when both are on ("realtek,led-bicolor"). An LED on index 1 then marks the port as one
 * that delivers PoE: the engine shows link and activity in orange instead of green, and
 * without a link orange blinks.
 */

#include <linux/leds.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_led.h"

#define OTTO_LED_SW_OFF				0

/* One register per LED index, one bit per port */
#define RTL838X_LED_SW_P_EN_CTRL(i)		(0xa010 + 4 * (i))
/* 3 bits per LED. 1 to 4, 6 and 7 blink at 32, 64, 128, 512, 256 and 1024 ms */
#define RTL838X_LED_SW_P_CTRL(p)		(0xa01c + 4 * (p))
#define RTL838X_LED_SW_ON			5
#define RTL838X_LED_SW_BLINK_1024MS		7
#define RTL838X_LED_GREEN			0
#define RTL838X_LED_ORANGE			1

#define RTL930X_LED_SW_CTRL			0xcc48
#define RTL930X_LED_SW_CTRL_START		BIT(0)
/* 4 bits per port, set bits hand the LED from the scan engine to software */
#define RTL930X_LED_SW_P_EN_CTRL(p)		(0xcc4c + 4 * ((p) / 8))
#define RTL930X_LED_SW_P_EN(p, i)		(BIT(i) << (4 * ((p) % 8)))
/* 3 bits per LED, copper in 11:0 and fibre in 23:12. 1 to 6 blink, 32 ms doubling to 1024 ms */
#define RTL930X_LED_SW_P_CTRL(p)		(0xcc5c + 4 * (p))
#define RTL930X_LED_SW_FIBRE			12
#define RTL930X_LED_SW_ON			7

struct otto_led_sw {
	struct led_classdev cdev;
	struct otto_dsa_priv *priv;
	u8 port;
	u8 index;
	bool bicolor;
	bool link;
	bool on;
};

struct otto_led_sw_cfg {
	u8 max_index;
	u8 on;

	void (*own)(struct otto_dsa_priv *priv, int port, int index, bool own);
	void (*mode_set)(struct otto_dsa_priv *priv, int port, int index, u32 mode);
	u32 (*mode_get)(struct otto_dsa_priv *priv, int port, int index);
};

static void otto_led_sw_838x_own(struct otto_dsa_priv *priv, int port, int index, bool own)
{
	regmap_update_bits(priv->map, RTL838X_LED_SW_P_EN_CTRL(index), BIT(port),
			   own ? BIT(port) : 0);
}

static void otto_led_sw_838x_mode_set(struct otto_dsa_priv *priv, int port, int index, u32 mode)
{
	regmap_update_bits(priv->map, RTL838X_LED_SW_P_CTRL(port), 7 << (3 * index),
			   mode << (3 * index));
}

static u32 otto_led_sw_838x_mode_get(struct otto_dsa_priv *priv, int port, int index)
{
	u32 v = 0;

	regmap_read(priv->map, RTL838X_LED_SW_P_CTRL(port), &v);

	return (v >> (3 * index)) & 7;
}

const struct otto_led_sw_cfg otto_led_sw_838x_cfg = {
	.max_index = 2,
	.on = RTL838X_LED_SW_ON,

	.mode_get = otto_led_sw_838x_mode_get,
	.mode_set = otto_led_sw_838x_mode_set,
	.own = otto_led_sw_838x_own,
};

static void otto_led_sw_930x_own(struct otto_dsa_priv *priv, int port, int index, bool own)
{
	u32 bit = RTL930X_LED_SW_P_EN(port, index);

	regmap_update_bits(priv->map, RTL930X_LED_SW_P_EN_CTRL(port), bit, own ? bit : 0);
}

static void otto_led_sw_930x_mode_set(struct otto_dsa_priv *priv, int port, int index, u32 mode)
{
	/* Which half the scan engine reads depends on the port type masks */
	u32 both = BIT(3 * index) | BIT(3 * index + RTL930X_LED_SW_FIBRE);

	regmap_update_bits(priv->map, RTL930X_LED_SW_P_CTRL(port), 7 * both, mode * both);
	regmap_write(priv->map, RTL930X_LED_SW_CTRL, RTL930X_LED_SW_CTRL_START);
}

static u32 otto_led_sw_930x_mode_get(struct otto_dsa_priv *priv, int port, int index)
{
	u32 v = 0;

	regmap_read(priv->map, RTL930X_LED_SW_P_CTRL(port), &v);

	return (v >> (3 * index)) & 7;
}

const struct otto_led_sw_cfg otto_led_sw_930x_cfg = {
	.max_index = 3,
	.on = RTL930X_LED_SW_ON,

	.mode_get = otto_led_sw_930x_mode_get,
	.mode_set = otto_led_sw_930x_mode_set,
	.own = otto_led_sw_930x_own,
};

/* The two colors must not be on together: the one that goes dark comes first */
static void otto_led_sw_apply_bicolor(struct otto_led_sw *led)
{
	const struct otto_led_sw_cfg *sw = led->priv->led->sw;
	int dark = led->on ? RTL838X_LED_GREEN : RTL838X_LED_ORANGE;
	bool blink = led->on && !led->link;

	sw->mode_set(led->priv, led->port, dark, OTTO_LED_SW_OFF);
	sw->own(led->priv, led->port, dark, true);
	if (blink)
		sw->mode_set(led->priv, led->port, !dark, RTL838X_LED_SW_BLINK_1024MS);
	sw->own(led->priv, led->port, !dark, blink);
}

static void otto_led_sw_apply(struct otto_led_sw *led)
{
	const struct otto_led_sw_cfg *sw = led->priv->led->sw;

	if (led->bicolor)
		otto_led_sw_apply_bicolor(led);
	else
		sw->mode_set(led->priv, led->port, led->index, led->on ? sw->on : OTTO_LED_SW_OFF);
}

static int otto_led_sw_brightness_set(struct led_classdev *cdev, enum led_brightness brightness)
{
	struct otto_led_sw *led = container_of(cdev, struct otto_led_sw, cdev);

	guard(mutex)(&led->priv->reg_mutex);
	led->on = brightness != LED_OFF;
	otto_led_sw_apply(led);

	return 0;
}

void otto_led_sw_link(struct otto_dsa_priv *priv, int port, bool up)
{
	struct otto_led_sw *led = priv->ports[port].led.bicolor;

	if (!led)
		return;

	guard(mutex)(&priv->reg_mutex);
	led->link = up;
	otto_led_sw_apply(led);
}

/* Hand the LED back to the LED engine */
static void otto_led_sw_release(void *data)
{
	struct otto_led_sw *led = data;
	const struct otto_led_sw_cfg *sw = led->priv->led->sw;

	guard(mutex)(&led->priv->reg_mutex);
	if (led->bicolor) {
		led->priv->ports[led->port].led.bicolor = NULL;
		led->on = false;
		otto_led_sw_apply(led);
		return;
	}
	sw->own(led->priv, led->port, led->index, false);
}

static int otto_led_sw_add(struct otto_dsa_priv *priv, struct device_node *np, u32 port, u32 index,
			   bool bicolor)
{
	const struct otto_led_sw_cfg *sw = priv->led->sw;
	struct led_init_data init_data = {};
	struct otto_led_sw *led;
	int err;

	/* Past the CPU port the registers belong to something else */
	if (port >= priv->r->cpu_port || index > sw->max_index)
		return -EINVAL;
	if (bicolor && index != RTL838X_LED_ORANGE)
		return -EINVAL;

	led = devm_kzalloc(priv->dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;

	led->priv = priv;
	led->port = port;
	led->index = index;
	led->bicolor = bicolor;
	led->cdev.max_brightness = LED_ON;
	led->cdev.brightness_set_blocking = otto_led_sw_brightness_set;

	switch (led_init_default_state_get(of_fwnode_handle(np))) {
	case LEDS_DEFSTATE_ON:
		led->on = true;
		break;
	case LEDS_DEFSTATE_KEEP:
		led->on = !bicolor && sw->mode_get(priv, port, index) != OTTO_LED_SW_OFF;
		break;
	default:
		break;
	}
	led->cdev.brightness = led->on ? LED_ON : LED_OFF;

	scoped_guard(mutex, &priv->reg_mutex) {
		otto_led_sw_apply(led);
		if (bicolor)
			priv->ports[port].led.bicolor = led;
		else
			sw->own(priv, port, index, true);
	}

	err = devm_add_action_or_reset(priv->dev, otto_led_sw_release, led);
	if (err)
		return err;

	init_data.fwnode = of_fwnode_handle(np);

	return devm_led_classdev_register_ext(priv->dev, &led->cdev, &init_data);
}

/* LEDs of a port are in the "leds" node of the port, with their index as reg */
static void otto_led_sw_add_port(struct otto_dsa_priv *priv, struct dsa_port *dp, bool bicolor)
{
	struct device_node *leds __free(device_node) = of_get_child_by_name(dp->dn, "leds");
	int err;
	u32 index;

	if (!leds)
		return;

	for_each_available_child_of_node_scoped(leds, child) {
		err = of_property_read_u32(child, "reg", &index);
		if (!err)
			err = otto_led_sw_add(priv, child, dp->index, index, bicolor);
		if (err)
			dev_err(priv->dev, "failed to add LED %pOF: %d\n", child, err);
	}
}

/* LEDs in slots of the scan chain that belong to no port are in a "leds" node of the LED
 * engine, with <slot index> as reg
 */
void otto_led_sw_init(struct otto_dsa_priv *priv, const struct device_node *node)
{
	struct device_node *leds __free(device_node) = of_get_child_by_name(node, "leds");
	struct dsa_port *dp;
	u32 reg[2];
	bool bicolor;
	int err;

	if (!priv->led->sw)
		return;

	bicolor = priv->led->can_bicolor && of_property_read_bool(node, "realtek,led-bicolor");
	dsa_switch_for_each_user_port(dp, priv->ds)
		otto_led_sw_add_port(priv, dp, bicolor);

	if (!leds)
		return;

	for_each_available_child_of_node_scoped(leds, child) {
		err = of_property_read_u32_array(child, "reg", reg, ARRAY_SIZE(reg));
		if (!err)
			err = otto_led_sw_add(priv, child, reg[0], reg[1], false);
		if (err)
			dev_err(priv->dev, "failed to add LED %pOF: %d\n", child, err);
	}
}
