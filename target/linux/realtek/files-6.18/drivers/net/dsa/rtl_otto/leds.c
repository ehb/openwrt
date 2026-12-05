// SPDX-License-Identifier: GPL-2.0-only
/*
 * Software-controlled switch LEDs: each family hands single LEDs from its
 * LED engine to software and back.
 *
 * RTL838x boards may wire LED0 (green) and LED1 (orange) of a port to one
 * bi-color LED that stays dark when both are on ("realtek,led-bicolor" on
 * the switch node).
 * An LED on index 1 then marks the port as delivering PoE: the hardware
 * shows link/activity in orange instead of green, and without a link the
 * orange part blinks.
 */

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/leds.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "leds.h"
#include "otto_dsa.h"

#define RTL838X_LED_MODE_CTRL			(0xA004)
#define RTL838X_LED_MODE_CTRL_P23_0_LED01	GENMASK(9, 0)
/* One register per LED index, one bit per port */
#define RTL838X_LED_SW_P_EN_CTRL(l)		(0xA010 + ((l) << 2))
/* 3 bits per LED */
#define RTL838X_LED_SW_P_CTRL(p)		(0xA01C + ((p) << 2))
#define RTL838X_LED_SW_MODE_MASK(l)		(0x7 << ((l) * 3))
#define RTL838X_LED_SW_MODE_OFF			0
/* 1-4, 6, 7: blink at 32, 64, 128, 512, 256, 1024 ms */
#define RTL838X_LED_SW_MODE_ON			5
#define RTL838X_LED_SW_MODE_BLINK_1024MS	7
#define RTL838X_LED_GREEN			0
#define RTL838X_LED_ORANGE			1
#define RTL838X_LED_BICOLOR_PORTS		24

#define RTL930X_LED_SW_CTRL			(0xCC48)
#define RTL930X_LED_SW_CTRL_START		BIT(0)
/* 4 bits per port, set bits hand the LED from the scan engine to software */
#define RTL930X_LED_SW_P_EN_CTRL(p)		(0xCC4C + (((p) >> 3) << 2))
#define RTL930X_LED_SW_P_EN_SHIFT(p)		(((p) & 0x7) << 2)
/* 3 bits per LED, copper in 11:0 and fibre in 23:12 */
#define RTL930X_LED_SW_P_CTRL(p)		(0xCC5C + ((p) << 2))
#define RTL930X_LED_SW_MODE_SHIFT(l, fib)	(((fib) ? 12 : 0) + (l) * 3)
#define RTL930X_LED_SW_MODE_MASK(l, fib)	(0x7 << RTL930X_LED_SW_MODE_SHIFT(l, fib))
#define RTL930X_LED_SW_MODE_OFF			0
/* 1-6 blink, at rates doubling from 32 ms to 1024 ms */
#define RTL930X_LED_SW_MODE_ON			7

struct otto_led;

struct otto_led_family {
	u8 max_index;
	u32 mode_on;
	u32 mode_off;
	void (*own)(struct otto_led *led, int index, bool own);
	void (*mode_set)(struct otto_led *led, int index, u32 mode);
	bool (*is_on)(struct otto_led *led);
};

struct otto_led {
	struct led_classdev cdev;
	struct otto_dsa_priv *priv;
	const struct otto_led_family *fam;
	u8 port;
	u8 index;
	bool on;
	bool link;
	bool bicolor;
};

struct otto_leds {
	struct otto_dsa_priv *priv;
	bool bicolor;
	u32 mode_ctrl;
	struct otto_led *poe[RTL838X_LED_BICOLOR_PORTS];
};

static void rtl838x_led_own(struct otto_led *led, int index, bool own)
{
	u32 bit = BIT(led->port);

	regmap_update_bits(led->priv->map, RTL838X_LED_SW_P_EN_CTRL(index), bit, own ? bit : 0);
}

static void rtl838x_led_mode_set(struct otto_led *led, int index, u32 mode)
{
	regmap_update_bits(led->priv->map, RTL838X_LED_SW_P_CTRL(led->port),
			   RTL838X_LED_SW_MODE_MASK(index), mode << (index * 3));
}

static bool rtl838x_led_is_on(struct otto_led *led)
{
	u32 v;

	regmap_read(led->priv->map, RTL838X_LED_SW_P_CTRL(led->port), &v);

	return v & RTL838X_LED_SW_MODE_MASK(led->index);
}

static void rtl930x_led_own(struct otto_led *led, int index, bool own)
{
	u32 bit = BIT(index) << RTL930X_LED_SW_P_EN_SHIFT(led->port);

	sw_w32_mask(own ? 0 : bit, own ? bit : 0, RTL930X_LED_SW_P_EN_CTRL(led->port));
}

static void rtl930x_led_mode_set(struct otto_led *led, int index, u32 mode)
{
	/* Which half the scan engine reads depends on the port type masks */
	u32 clear = RTL930X_LED_SW_MODE_MASK(index, false) |
		    RTL930X_LED_SW_MODE_MASK(index, true);
	u32 set = mode << RTL930X_LED_SW_MODE_SHIFT(index, false) |
		  mode << RTL930X_LED_SW_MODE_SHIFT(index, true);

	sw_w32_mask(clear, set, RTL930X_LED_SW_P_CTRL(led->port));
	sw_w32(RTL930X_LED_SW_CTRL_START, RTL930X_LED_SW_CTRL);
}

static bool rtl930x_led_is_on(struct otto_led *led)
{
	u32 v = sw_r32(RTL930X_LED_SW_P_CTRL(led->port));

	return v & RTL930X_LED_SW_MODE_MASK(led->index, false);
}

static const struct otto_led_family rtl838x_led_family = {
	.max_index = 2,
	.mode_on = RTL838X_LED_SW_MODE_ON,
	.mode_off = RTL838X_LED_SW_MODE_OFF,
	.own = rtl838x_led_own,
	.mode_set = rtl838x_led_mode_set,
	.is_on = rtl838x_led_is_on,
};

static const struct otto_led_family rtl930x_led_family = {
	.max_index = 3,
	.mode_on = RTL930X_LED_SW_MODE_ON,
	.mode_off = RTL930X_LED_SW_MODE_OFF,
	.own = rtl930x_led_own,
	.mode_set = rtl930x_led_mode_set,
	.is_on = rtl930x_led_is_on,
};

/*
 * Bi-color PoE LED: never let both colors be on while switching, so the
 * color that goes dark is taken to software first.
 */
static void otto_led_bicolor_apply(struct otto_led *led)
{
	const struct otto_led_family *fam = led->fam;

	if (!led->on) {
		fam->mode_set(led, RTL838X_LED_ORANGE, RTL838X_LED_SW_MODE_OFF);
		fam->own(led, RTL838X_LED_ORANGE, true);
		fam->own(led, RTL838X_LED_GREEN, false);
	} else if (led->link) {
		fam->mode_set(led, RTL838X_LED_GREEN, RTL838X_LED_SW_MODE_OFF);
		fam->own(led, RTL838X_LED_GREEN, true);
		fam->own(led, RTL838X_LED_ORANGE, false);
	} else {
		fam->mode_set(led, RTL838X_LED_GREEN, RTL838X_LED_SW_MODE_OFF);
		fam->own(led, RTL838X_LED_GREEN, true);
		fam->mode_set(led, RTL838X_LED_ORANGE, RTL838X_LED_SW_MODE_BLINK_1024MS);
		fam->own(led, RTL838X_LED_ORANGE, true);
	}
}

static void otto_led_apply(struct otto_led *led)
{
	if (led->bicolor)
		otto_led_bicolor_apply(led);
	else
		led->fam->mode_set(led, led->index,
				   led->on ? led->fam->mode_on : led->fam->mode_off);
}

static int otto_led_brightness_set(struct led_classdev *cdev, enum led_brightness brightness)
{
	struct otto_led *led = container_of(cdev, struct otto_led, cdev);

	mutex_lock(&led->priv->reg_mutex);
	led->on = brightness != LED_OFF;
	otto_led_apply(led);
	mutex_unlock(&led->priv->reg_mutex);

	return 0;
}

static enum led_brightness otto_led_brightness_get(struct led_classdev *cdev)
{
	struct otto_led *led = container_of(cdev, struct otto_led, cdev);

	if (led->bicolor)
		return led->on ? LED_ON : LED_OFF;

	return led->fam->is_on(led) ? LED_ON : LED_OFF;
}

void otto_leds_link(struct otto_dsa_priv *priv, int port, bool up)
{
	struct otto_leds *leds = priv->leds;
	struct otto_led *led;

	if (!leds || port >= RTL838X_LED_BICOLOR_PORTS || !leds->poe[port])
		return;

	led = leds->poe[port];
	mutex_lock(&priv->reg_mutex);
	led->link = up;
	otto_led_apply(led);
	mutex_unlock(&priv->reg_mutex);
}

/* Hand the LED back to the LED engine */
static void otto_led_release(void *data)
{
	struct otto_led *led = data;

	mutex_lock(&led->priv->reg_mutex);
	if (led->bicolor) {
		led->fam->own(led, RTL838X_LED_GREEN, false);
		led->fam->own(led, RTL838X_LED_ORANGE, false);
	} else {
		led->fam->own(led, led->index, false);
	}
	mutex_unlock(&led->priv->reg_mutex);
}

static void otto_leds_release(void *data)
{
	struct otto_leds *leds = data;

	leds->priv->leds = NULL;
	if (leds->bicolor)
		regmap_write(leds->priv->map, RTL838X_LED_MODE_CTRL, leds->mode_ctrl);
}

static int otto_led_add(struct otto_leds *leds, const struct otto_led_family *fam,
			struct device_node *np, u32 port, u32 index, bool bicolor)
{
	struct otto_dsa_priv *priv = leds->priv;
	struct led_init_data init_data = {};
	struct otto_led *led;
	int err;

	/* Past the CPU port the per-port control array runs into other registers */
	if (port >= priv->r->cpu_port || index > fam->max_index)
		return -EINVAL;
	if (bicolor && (port >= RTL838X_LED_BICOLOR_PORTS || index != RTL838X_LED_ORANGE))
		return -EINVAL;

	led = devm_kzalloc(priv->dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;

	led->priv = priv;
	led->fam = fam;
	led->port = port;
	led->index = index;
	led->bicolor = bicolor;
	led->cdev.max_brightness = LED_ON;
	led->cdev.brightness_set_blocking = otto_led_brightness_set;
	led->cdev.brightness_get = otto_led_brightness_get;

	switch (led_init_default_state_get(of_fwnode_handle(np))) {
	case LEDS_DEFSTATE_ON:
		led->on = true;
		break;
	case LEDS_DEFSTATE_KEEP:
		led->on = !led->bicolor && fam->is_on(led);
		break;
	default:
		led->on = false;
		break;
	}
	led->cdev.brightness = led->on ? LED_ON : LED_OFF;

	/*
	 * Registration reads the brightness back from the hardware, so the
	 * LED is taken over and set to its default state first.
	 */
	mutex_lock(&priv->reg_mutex);
	if (!led->bicolor)
		fam->own(led, led->index, true);
	otto_led_apply(led);
	mutex_unlock(&priv->reg_mutex);

	err = devm_add_action_or_reset(priv->dev, otto_led_release, led);
	if (err)
		return err;
	if (led->bicolor)
		leds->poe[led->port] = led;

	init_data.fwnode = of_fwnode_handle(np);

	return devm_led_classdev_register_ext(priv->dev, &led->cdev, &init_data);
}

/*
 * Port LEDs live in the "leds" node of their port (reg = LED index), as
 * for other DSA switches. LEDs of the scan engine that belong to no port
 * are described in a "leds" child of @parent with reg = <slot index>.
 */
void otto_leds_init(struct otto_dsa_priv *priv, struct device_node *parent)
{
	const struct otto_led_family *fam;
	struct otto_leds *leds;
	struct device_node *np;
	struct dsa_port *dp;
	u32 reg[2];
	int err;

	switch (priv->family_id) {
	case RTL8380_FAMILY_ID:
		fam = &rtl838x_led_family;
		break;
	case RTL9300_FAMILY_ID:
		fam = &rtl930x_led_family;
		break;
	default:
		return;
	}

	leds = devm_kzalloc(priv->dev, sizeof(*leds), GFP_KERNEL);
	if (!leds)
		return;
	leds->priv = priv;
	leds->bicolor = fam == &rtl838x_led_family &&
			of_property_read_bool(priv->dev->of_node, "realtek,led-bicolor");
	if (leds->bicolor)
		regmap_read(priv->map, RTL838X_LED_MODE_CTRL, &leds->mode_ctrl);
	if (devm_add_action_or_reset(priv->dev, otto_leds_release, leds))
		return;
	priv->leds = leds;

	dsa_switch_for_each_user_port(dp, priv->ds) {
		np = of_get_child_by_name(dp->dn, "leds");
		if (!np)
			continue;
		for_each_available_child_of_node_scoped(np, child) {
			err = of_property_read_u32(child, "reg", &reg[1]);
			if (!err)
				err = otto_led_add(leds, fam, child, dp->index, reg[1],
						   leds->bicolor);
			if (err)
				dev_err(priv->dev, "failed to add LED %pOF: %d\n", child, err);
		}
		of_node_put(np);
	}

	np = parent ? of_get_child_by_name(parent, "leds") : NULL;
	if (np) {
		for_each_available_child_of_node_scoped(np, child) {
			err = of_property_read_u32_array(child, "reg", reg, ARRAY_SIZE(reg));
			if (!err)
				err = otto_led_add(leds, fam, child, reg[0], reg[1], false);
			if (err)
				dev_err(priv->dev, "failed to add LED %pOF: %d\n", child, err);
		}
		of_node_put(np);
	}

	/* Every bi-color LED has taken orange off, so LED1 may now show link/activity */
	if (leds->bicolor)
		regmap_update_bits(priv->map, RTL838X_LED_MODE_CTRL,
				   RTL838X_LED_MODE_CTRL_P23_0_LED01, 0);
}
