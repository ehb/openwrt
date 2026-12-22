// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/ptp_clock_kernel.h>
#include <linux/regmap.h>
#include <linux/timecounter.h>

#include "otto_dsa.h"
#include "otto_ptp.h"

/* The clock counts seconds and units of 8 ns. A command reads or sets it. */
#define RTL838X_PTP_CMD				(0xE3E4)
#define   RTL838X_PTP_CMD_EXEC			BIT(15)
#define   RTL838X_PTP_CMD_OP			GENMASK(13, 12)
#define   RTL838X_PTP_CMD_OP_READ		0
#define RTL838X_PTP_TIMER_CTRL			(0xE3F0)
#define   RTL838X_PTP_TIMER_EN			BIT(1)
#define RTL838X_PTP_TIME			(0xE408)

#define OTTO_PTP_UNITS_PER_SEC			(NSEC_PER_SEC / 8)

/* 8 ns per unit. A u64 holds the product for 68 s, so read the clock earlier. */
#define OTTO_PTP_SHIFT				28
#define OTTO_PTP_MULT				(8U << OTTO_PTP_SHIFT)
#define OTTO_PTP_REFRESH			(20 * HZ)

struct otto_ptp {
	struct otto_dsa_priv *priv;
	struct ptp_clock_info info;
	struct ptp_clock *clock;
	spinlock_t lock;	/* clock command and timecounter */
	struct cyclecounter cc;
	struct timecounter tc;
};

/* Four registers of 16 bits each: units low and high, seconds low and high */
static u64 otto_ptp_units(const u32 *reg)
{
	u32 units = (reg[1] & GENMASK(10, 0)) << 16 | (reg[0] & GENMASK(15, 0));
	u32 sec = (reg[3] & GENMASK(15, 0)) << 16 | (reg[2] & GENMASK(15, 0));

	return (u64)sec * OTTO_PTP_UNITS_PER_SEC + units;
}

static int otto_ptp_read(struct otto_ptp *ptp, u64 *units,
			 struct ptp_system_timestamp *sts)
{
	struct regmap *map = ptp->priv->map;
	u32 reg[4], val;
	int err;

	lockdep_assert_held(&ptp->lock);

	/* Two writes, as in the SDK: first the command, then run it */
	regmap_write_bits(map, RTL838X_PTP_CMD, RTL838X_PTP_CMD_OP, RTL838X_PTP_CMD_OP_READ);
	ptp_read_system_prets(sts);
	regmap_write_bits(map, RTL838X_PTP_CMD, RTL838X_PTP_CMD_EXEC, RTL838X_PTP_CMD_EXEC);
	err = regmap_read_poll_timeout_atomic(map, RTL838X_PTP_CMD, val,
					      !(val & RTL838X_PTP_CMD_EXEC), 0, 100);
	ptp_read_system_postts(sts);
	if (err)
		return err;

	err = regmap_bulk_read(map, RTL838X_PTP_TIME, reg, ARRAY_SIZE(reg));
	if (err)
		return err;

	*units = otto_ptp_units(reg);

	return 0;
}

static u64 otto_ptp_cc_read(struct cyclecounter *cc)
{
	struct otto_ptp *ptp = container_of(cc, struct otto_ptp, cc);
	u64 units;

	/* Rather stand still than jump when the switch does not answer */
	if (otto_ptp_read(ptp, &units, NULL))
		return ptp->tc.cycle_last;

	return units;
}

/* The hardware cannot change its rate, so the timecounter does all of it and
 * the clock in the switch runs freely.
 */
static int otto_ptp_adjfine(struct ptp_clock_info *info, long scaled_ppm)
{
	struct otto_ptp *ptp = container_of(info, struct otto_ptp, info);

	spin_lock_bh(&ptp->lock);
	timecounter_read(&ptp->tc);
	ptp->cc.mult = adjust_by_scaled_ppm(OTTO_PTP_MULT, scaled_ppm);
	spin_unlock_bh(&ptp->lock);

	return 0;
}

static int otto_ptp_adjtime(struct ptp_clock_info *info, s64 delta)
{
	struct otto_ptp *ptp = container_of(info, struct otto_ptp, info);

	spin_lock_bh(&ptp->lock);
	timecounter_adjtime(&ptp->tc, delta);
	spin_unlock_bh(&ptp->lock);

	return 0;
}

static int otto_ptp_gettimex64(struct ptp_clock_info *info, struct timespec64 *ts,
			       struct ptp_system_timestamp *sts)
{
	struct otto_ptp *ptp = container_of(info, struct otto_ptp, info);
	u64 units, ns = 0;
	int err;

	spin_lock_bh(&ptp->lock);
	err = otto_ptp_read(ptp, &units, sts);
	if (!err)
		ns = timecounter_cyc2time(&ptp->tc, units);
	spin_unlock_bh(&ptp->lock);
	if (err)
		return err;

	*ts = ns_to_timespec64(ns);

	return 0;
}

static int otto_ptp_settime64(struct ptp_clock_info *info, const struct timespec64 *ts)
{
	struct otto_ptp *ptp = container_of(info, struct otto_ptp, info);

	spin_lock_bh(&ptp->lock);
	timecounter_init(&ptp->tc, &ptp->cc, timespec64_to_ns(ts));
	spin_unlock_bh(&ptp->lock);

	return 0;
}

static long otto_ptp_aux_work(struct ptp_clock_info *info)
{
	struct otto_ptp *ptp = container_of(info, struct otto_ptp, info);

	spin_lock_bh(&ptp->lock);
	timecounter_read(&ptp->tc);
	spin_unlock_bh(&ptp->lock);

	return OTTO_PTP_REFRESH;
}

static const struct ptp_clock_info otto_ptp_info = {
	.owner		= THIS_MODULE,
	.name		= "rtl838x-ptp",
	.max_adj	= 1000000,
	.adjfine	= otto_ptp_adjfine,
	.adjtime	= otto_ptp_adjtime,
	.gettimex64	= otto_ptp_gettimex64,
	.settime64	= otto_ptp_settime64,
	.do_aux_work	= otto_ptp_aux_work,
};

/* The documents do not say which models have the clock */
static bool otto_ptp_ticks(struct otto_ptp *ptp)
{
	u64 before = 0, after = 0;
	int err;

	spin_lock_bh(&ptp->lock);
	err = otto_ptp_read(ptp, &before, NULL);
	udelay(1);
	if (!err)
		err = otto_ptp_read(ptp, &after, NULL);
	spin_unlock_bh(&ptp->lock);

	return !err && before != after;
}

int otto_ptp_init(struct otto_dsa_priv *priv)
{
	struct otto_ptp *ptp;
	int err;

	if (!priv->r->ptp_ports)
		return 0;

	ptp = devm_kzalloc(priv->dev, sizeof(*ptp), GFP_KERNEL);
	if (!ptp)
		return -ENOMEM;

	ptp->priv = priv;
	ptp->info = otto_ptp_info;
	ptp->cc.read = otto_ptp_cc_read;
	ptp->cc.mask = CYCLECOUNTER_MASK(64);
	ptp->cc.mult = OTTO_PTP_MULT;
	ptp->cc.shift = OTTO_PTP_SHIFT;
	spin_lock_init(&ptp->lock);

	regmap_set_bits(priv->map, RTL838X_PTP_TIMER_CTRL, RTL838X_PTP_TIMER_EN);
	if (!otto_ptp_ticks(ptp)) {
		dev_info(priv->dev, "no PTP clock\n");
		err = 0;
		goto stop;
	}

	spin_lock_bh(&ptp->lock);
	timecounter_init(&ptp->tc, &ptp->cc, ktime_get_real_ns());
	spin_unlock_bh(&ptp->lock);

	ptp->clock = ptp_clock_register(&ptp->info, priv->dev);
	if (IS_ERR(ptp->clock)) {
		err = PTR_ERR(ptp->clock);
		goto stop;
	}

	priv->ptp = ptp;
	ptp_schedule_worker(ptp->clock, OTTO_PTP_REFRESH);

	return 0;

stop:
	regmap_clear_bits(priv->map, RTL838X_PTP_TIMER_CTRL, RTL838X_PTP_TIMER_EN);

	return err;
}

void otto_ptp_exit(struct otto_dsa_priv *priv)
{
	struct otto_ptp *ptp = priv->ptp;

	if (!ptp)
		return;

	ptp_clock_unregister(ptp->clock);
	regmap_clear_bits(priv->map, RTL838X_PTP_TIMER_CTRL, RTL838X_PTP_TIMER_EN);
	priv->ptp = NULL;
}
