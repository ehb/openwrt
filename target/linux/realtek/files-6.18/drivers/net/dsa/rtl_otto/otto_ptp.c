// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/if_ether.h>
#include <linux/net_tstamp.h>
#include <linux/ptp_classify.h>
#include <linux/ptp_clock_kernel.h>
#include <linux/regmap.h>
#include <linux/timecounter.h>

#include "otto_dsa.h"
#include "otto_ptp.h"
#include "otto_rma.h"

/* The clock counts seconds and units of 8 ns. A command reads or sets it. */
#define RTL838X_PTP_CMD				(0xE3E4)
#define   RTL838X_PTP_CMD_EXEC			BIT(15)
#define   RTL838X_PTP_CMD_OP			GENMASK(13, 12)
#define   RTL838X_PTP_CMD_OP_READ		0
#define RTL838X_PTP_TIMER_CTRL			(0xE3F0)
#define   RTL838X_PTP_TIMER_EN			BIT(1)
#define RTL838X_PTP_ITAG_TPID			(0xE3F8)
#define RTL838X_PTP_TIME			(0xE408)
#define RTL838X_PTP_OFFLOAD_CTRL		(0xE418)
#define   RTL838X_PTP_OFFLOAD_EN		BIT(9)
#define   RTL838X_PTP_OFFLOAD_SAVE_TIME		BIT(8)

/* A port notes one event of each kind, with its sequence number and time, and ignores
 * further ones until its bit in EVENTS is cleared by writing 1. TIME shows the time of
 * the event whose sequence number was read last.
 */
#define RTL838X_PTP_PORT(block)			(0xE420 + (block) * 0x40)
#define   RTL838X_PTP_PORT_SEQ(event)		((event) * 4)
#define   RTL838X_PTP_PORT_TIME			(0x20)
#define   RTL838X_PTP_PORT_CTRL			(0x30)
#define     RTL838X_PTP_PORT_EN			BIT(8)
#define     RTL838X_PTP_PORT_EVENTS		GENMASK(7, 0)

#define OTTO_PTP_UNITS_PER_SEC			(NSEC_PER_SEC / 8)

/* 8 ns per unit. A u64 holds the product for 68 s, so read the clock earlier. */
#define OTTO_PTP_SHIFT				28
#define OTTO_PTP_MULT				(8U << OTTO_PTP_SHIFT)
#define OTTO_PTP_REFRESH			(20 * HZ)

#define OTTO_PTP_MAX_PORTS			10

/* Events are the PTP message types 0 to 3, first sent, then received */
#define OTTO_PTP_RX				4
#define OTTO_PTP_EVENTS				8

#define OTTO_PTP_TX_TIMEOUT			msecs_to_jiffies(40)

struct otto_ptp_port {
	struct kernel_hwtstamp_config config;
	u32 base;
	u64 units[OTTO_PTP_EVENTS];
	u16 seq[OTTO_PTP_EVENTS];
	u8 valid;	/* events with a timestamp nobody has taken yet */

	/* The frame whose transmit timestamp somebody waits for */
	struct sk_buff *tx_skb;
	unsigned long tx_timeout;
	u16 tx_seq;
	u8 tx_event;
};

struct otto_ptp {
	struct otto_dsa_priv *priv;
	struct ptp_clock_info info;
	struct ptp_clock *clock;
	spinlock_t lock;	/* clock command, timecounter, events of the ports */
	struct cyclecounter cc;
	struct timecounter tc;
	struct otto_ptp_port ports[OTTO_PTP_MAX_PORTS];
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

static struct otto_ptp_port *otto_ptp_port(struct otto_dsa_priv *priv, int port)
{
	u64 ports = priv->r->ptp_ports;

	if (!priv->ptp || !(ports & BIT_ULL(port)))
		return NULL;

	return &priv->ptp->ports[hweight64(ports & (BIT_ULL(port) - 1))];
}

/* Fetch what the port has noted, and let it note more */
static void otto_ptp_port_collect(struct otto_ptp *ptp, struct otto_ptp_port *pp)
{
	struct regmap *map = ptp->priv->map;
	u32 ctrl = 0, seen, seq;
	unsigned long todo;
	int event;

	lockdep_assert_held(&ptp->lock);

	regmap_read(map, pp->base + RTL838X_PTP_PORT_CTRL, &ctrl);
	todo = ctrl & RTL838X_PTP_PORT_EVENTS;

	for_each_set_bit(event, &todo, OTTO_PTP_EVENTS) {
		u32 reg[4] = {};

		/* Another event may come in and change what TIME shows. Then read it again. */
		do {
			seen = ctrl;
			seq = 0;
			regmap_read(map, pp->base + RTL838X_PTP_PORT_SEQ(event), &seq);
			regmap_bulk_read(map, pp->base + RTL838X_PTP_PORT_TIME, reg,
					 ARRAY_SIZE(reg));
			regmap_read(map, pp->base + RTL838X_PTP_PORT_CTRL, &ctrl);
		} while (ctrl != seen);

		pp->units[event] = otto_ptp_units(reg);
		pp->seq[event] = seq;
	}

	/* Clear only these, more may have come in meanwhile */
	ctrl = (ctrl & ~RTL838X_PTP_PORT_EVENTS) | todo;
	if (todo)
		regmap_write(map, pp->base + RTL838X_PTP_PORT_CTRL, ctrl);
	pp->valid |= todo;
}

static bool otto_ptp_port_take(struct otto_ptp *ptp, struct otto_ptp_port *pp, int event,
			       u16 seq, struct skb_shared_hwtstamps *hwtstamps)
{
	otto_ptp_port_collect(ptp, pp);
	if (!(pp->valid & BIT(event)) || pp->seq[event] != seq)
		return false;

	pp->valid &= ~BIT(event);
	memset(hwtstamps, 0, sizeof(*hwtstamps));
	hwtstamps->hwtstamp = ns_to_ktime(timecounter_cyc2time(&ptp->tc, pp->units[event]));

	return true;
}

/* Return the type of an event message over Ethernet, tagged or not, -1 for others */
static int otto_ptp_msgtype(struct sk_buff *skb, unsigned int type, u16 *seq)
{
	struct ptp_header *hdr;
	u8 msgtype;

	if ((type & ~PTP_CLASS_VLAN) != PTP_CLASS_V2_L2)
		return -1;

	hdr = ptp_parse_header(skb, type);
	if (!hdr)
		return -1;

	msgtype = ptp_get_msgtype(hdr, type);
	if (msgtype > PTP_MSGTYPE_PDELAY_RESP)
		return -1;

	*seq = be16_to_cpu(hdr->sequence_id);

	return msgtype;
}

/* The timestamp is there before the frame, so there is nothing to wait for */
bool otto_ptp_port_rxtstamp(struct dsa_switch *ds, int port, struct sk_buff *skb,
			    unsigned int type)
{
	struct otto_ptp_port *pp = otto_ptp_port(ds->priv, port);
	struct otto_dsa_priv *priv = ds->priv;
	int msgtype;
	u16 seq;

	if (!pp || pp->config.rx_filter == HWTSTAMP_FILTER_NONE)
		return false;

	msgtype = otto_ptp_msgtype(skb, type, &seq);
	if (msgtype < 0)
		return false;

	spin_lock_bh(&priv->ptp->lock);
	otto_ptp_port_take(priv->ptp, pp, OTTO_PTP_RX + msgtype, seq, skb_hwtstamps(skb));
	spin_unlock_bh(&priv->ptp->lock);

	return false;
}

void otto_ptp_port_txtstamp(struct dsa_switch *ds, int port, struct sk_buff *skb)
{
	struct otto_ptp_port *pp = otto_ptp_port(ds->priv, port);
	struct otto_dsa_priv *priv = ds->priv;
	struct sk_buff *clone;
	int msgtype;
	u16 seq;

	if (!pp || pp->config.tx_type != HWTSTAMP_TX_ON)
		return;

	msgtype = otto_ptp_msgtype(skb, ptp_classify_raw(skb), &seq);
	if (msgtype < 0)
		return;

	clone = skb_clone_sk(skb);
	if (!clone)
		return;

	spin_lock_bh(&priv->ptp->lock);
	if (!pp->tx_skb) {
		/* With an older event of this kind the switch would ignore the frame */
		otto_ptp_port_collect(priv->ptp, pp);
		pp->valid &= ~BIT(msgtype);

		skb_shinfo(clone)->tx_flags |= SKBTX_IN_PROGRESS;
		pp->tx_skb = clone;
		pp->tx_event = msgtype;
		pp->tx_seq = seq;
		pp->tx_timeout = jiffies + OTTO_PTP_TX_TIMEOUT;
		clone = NULL;
	}
	spin_unlock_bh(&priv->ptp->lock);

	/* One at a time, like mv88e6xxx. ptp4l waits for the timestamp of each. */
	if (clone)
		kfree_skb(clone);
	else
		ptp_schedule_worker(priv->ptp->clock, 0);
}

/* Return true if the port still waits for a timestamp */
static bool otto_ptp_port_tx_poll(struct otto_ptp *ptp, int port)
{
	struct otto_ptp_port *pp = otto_ptp_port(ptp->priv, port);
	struct skb_shared_hwtstamps hwtstamps;
	struct sk_buff *skb;
	bool done, waits;

	if (!pp)
		return false;

	spin_lock_bh(&ptp->lock);
	skb = pp->tx_skb;
	done = skb && otto_ptp_port_take(ptp, pp, pp->tx_event, pp->tx_seq, &hwtstamps);
	waits = skb && !done && time_before(jiffies, pp->tx_timeout);
	if (!waits)
		pp->tx_skb = NULL;
	spin_unlock_bh(&ptp->lock);

	if (done) {
		skb_complete_tx_timestamp(skb, &hwtstamps);
	} else if (skb && !waits) {
		dev_warn_ratelimited(ptp->priv->dev, "port %d: no transmit timestamp\n", port);
		kfree_skb(skb);
	}

	return waits;
}

static long otto_ptp_aux_work(struct ptp_clock_info *info)
{
	struct otto_ptp *ptp = container_of(info, struct otto_ptp, info);
	ktime_t end = ktime_add_ms(ktime_get(), 10);
	bool waits;

	/* ptp4l gives up after 10 ms, which is a jiffy. So sleep for less until then,
	 * the frame usually leaves at once.
	 */
	do {
		waits = false;
		for (int port = 0; port < ptp->priv->r->cpu_port; port++)
			waits |= otto_ptp_port_tx_poll(ptp, port);
		if (!waits)
			break;
		usleep_range(50, 100);
	} while (ktime_before(ktime_get(), end));

	spin_lock_bh(&ptp->lock);
	timecounter_read(&ptp->tc);
	spin_unlock_bh(&ptp->lock);

	return waits ? 1 : OTTO_PTP_REFRESH;
}

static void otto_ptp_port_configure(struct otto_dsa_priv *priv, int port,
				    const struct kernel_hwtstamp_config *config)
{
	struct otto_ptp_port *pp = otto_ptp_port(priv, port);
	bool rx = config->rx_filter != HWTSTAMP_FILTER_NONE;
	bool tx = config->tx_type != HWTSTAMP_TX_OFF;

	spin_lock_bh(&priv->ptp->lock);
	pp->config = *config;
	pp->valid = 0;
	regmap_write(priv->map, pp->base + RTL838X_PTP_PORT_CTRL,
		     RTL838X_PTP_PORT_EVENTS | (rx || tx ? RTL838X_PTP_PORT_EN : 0));
	spin_unlock_bh(&priv->ptp->lock);

	/* The switch must not forward them: PTP ends at this port */
	priv->rma->set_action(priv, port, OTTO_RMA_PTP,
			      rx ? OTTO_RMA_TRAP2CPU : OTTO_RMA_FORWARD);

	guard(mutex)(&priv->reg_mutex);
	if (rx || tx)
		priv->ptp_used |= BIT_ULL(port);
	else
		priv->ptp_used &= ~BIT_ULL(port);
	otto_mac_ptp_update(priv);
}

int otto_ptp_port_hwtstamp_get(struct dsa_switch *ds, int port,
			       struct kernel_hwtstamp_config *config)
{
	struct otto_ptp_port *pp = otto_ptp_port(ds->priv, port);

	if (!pp)
		return -EOPNOTSUPP;

	*config = pp->config;

	return 0;
}

int otto_ptp_port_hwtstamp_set(struct dsa_switch *ds, int port,
			       struct kernel_hwtstamp_config *config,
			       struct netlink_ext_ack *extack)
{
	if (!otto_ptp_port(ds->priv, port))
		return -EOPNOTSUPP;

	if (config->tx_type != HWTSTAMP_TX_OFF && config->tx_type != HWTSTAMP_TX_ON)
		return -ERANGE;

	switch (config->rx_filter) {
	case HWTSTAMP_FILTER_NONE:
		break;
	case HWTSTAMP_FILTER_PTP_V2_L2_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_L2_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ:
		config->rx_filter = HWTSTAMP_FILTER_PTP_V2_L2_EVENT;
		break;
	default:
		return -ERANGE;
	}

	otto_ptp_port_configure(ds->priv, port, config);

	return 0;
}

void otto_ptp_get_ts_info(struct otto_dsa_priv *priv, int port,
			  struct kernel_ethtool_ts_info *info)
{
	if (!otto_ptp_port(priv, port))
		return;

	info->so_timestamping |= SOF_TIMESTAMPING_TX_HARDWARE | SOF_TIMESTAMPING_RX_HARDWARE |
				 SOF_TIMESTAMPING_RAW_HARDWARE;
	info->phc_index = ptp_clock_index(priv->ptp->clock);
	info->tx_types = BIT(HWTSTAMP_TX_OFF) | BIT(HWTSTAMP_TX_ON);
	info->rx_filters = BIT(HWTSTAMP_FILTER_NONE) | BIT(HWTSTAMP_FILTER_PTP_V2_L2_EVENT);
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

static void otto_ptp_enable(struct otto_dsa_priv *priv, bool enable)
{
	/* The offload writes a time into messages without the two-step flag, also into those
	 * the switch forwards. SAVE_TIME makes the ports note such messages when they send
	 * them, without it a Delay_Req would never get a timestamp.
	 */
	regmap_update_bits(priv->map, RTL838X_PTP_OFFLOAD_CTRL,
			   RTL838X_PTP_OFFLOAD_EN | RTL838X_PTP_OFFLOAD_SAVE_TIME,
			   enable ? RTL838X_PTP_OFFLOAD_SAVE_TIME : RTL838X_PTP_OFFLOAD_EN);
	regmap_assign_bits(priv->map, RTL838X_PTP_TIMER_CTRL, RTL838X_PTP_TIMER_EN, enable);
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
	for (int i = 0; i < ARRAY_SIZE(ptp->ports); i++)
		ptp->ports[i].base = RTL838X_PTP_PORT(i);

	otto_ptp_enable(priv, true);
	if (!otto_ptp_ticks(ptp)) {
		dev_info(priv->dev, "no PTP clock\n");
		err = 0;
		goto stop;
	}

	spin_lock_bh(&ptp->lock);
	timecounter_init(&ptp->tc, &ptp->cc, ktime_get_real_ns());
	spin_unlock_bh(&ptp->lock);

	/* Not the outer TPID: the kernel does not take S-tagged frames for PTP, so
	 * nobody would fetch what the port notes about them.
	 */
	regmap_write(priv->map, RTL838X_PTP_ITAG_TPID, ETH_P_8021Q);

	ptp->clock = ptp_clock_register(&ptp->info, priv->dev);
	if (IS_ERR(ptp->clock)) {
		err = PTR_ERR(ptp->clock);
		goto stop;
	}

	priv->ptp = ptp;
	ptp_schedule_worker(ptp->clock, OTTO_PTP_REFRESH);

	return 0;

stop:
	otto_ptp_enable(priv, false);

	return err;
}

void otto_ptp_exit(struct otto_dsa_priv *priv)
{
	const struct kernel_hwtstamp_config off = {};
	struct otto_ptp *ptp = priv->ptp;

	if (!ptp)
		return;

	for (int port = 0; port < priv->r->cpu_port; port++)
		if (otto_ptp_port(priv, port))
			otto_ptp_port_configure(priv, port, &off);

	ptp_clock_unregister(ptp->clock);
	for (int i = 0; i < ARRAY_SIZE(ptp->ports); i++)
		kfree_skb(ptp->ports[i].tx_skb);
	otto_ptp_enable(priv, false);
	priv->ptp = NULL;
}
