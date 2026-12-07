// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Marvell 88E6xxx Switch PTP support
 *
 * Copyright (c) 2008 Marvell Semiconductor
 *
 * Copyright (c) 2017 National Instruments
 *      Erik Hons <erik.hons@ni.com>
 *      Brandon Streiff <brandon.streiff@ni.com>
 *      Dane Wagner <dane.wagner@ni.com>
 */

#include "chip.h"
#include "global1.h"
#include "global2.h"
#include "hwtstamp.h"
#include "ptp.h"

#define MV88E6XXX_MAX_ADJ_PPB	1000000

struct mv88e6xxx_cc_coeffs {
	u32 cc_shift;
	u32 cc_mult;
	u32 cc_mult_num;
	u32 cc_mult_dem;
};

/* Family MV88E6250, or any chip clocked from a 100 MHz external clock:
 * Raw timestamps are in units of 10-ns clock periods.
 *
 * clkadj = scaled_ppm * 10*2^28 / (10^6 * 2^16)
 * simplifies to
 * clkadj = scaled_ppm * 2^7 / 5^5
 */
#define MV88E6XXX_CC_10NS_SHIFT 28
static const struct mv88e6xxx_cc_coeffs mv88e6xxx_cc_10ns_coeffs = {
	.cc_shift = MV88E6XXX_CC_10NS_SHIFT,
	.cc_mult = 10 << MV88E6XXX_CC_10NS_SHIFT,
	.cc_mult_num = 1 << 7,
	.cc_mult_dem = 3125ULL,
};

/* Other families except MV88E6393X in internal clock mode:
 * Raw timestamps are in units of 8-ns clock periods.
 *
 * clkadj = scaled_ppm * 8*2^28 / (10^6 * 2^16)
 * simplifies to
 * clkadj = scaled_ppm * 2^9 / 5^6
 */
#define MV88E6XXX_CC_8NS_SHIFT 28
static const struct mv88e6xxx_cc_coeffs mv88e6xxx_cc_8ns_coeffs = {
	.cc_shift = MV88E6XXX_CC_8NS_SHIFT,
	.cc_mult = 8 << MV88E6XXX_CC_8NS_SHIFT,
	.cc_mult_num = 1 << 9,
	.cc_mult_dem = 15625ULL
};

/* Family MV88E6393X using internal clock:
 * Raw timestamps are in units of 4-ns clock periods.
 *
 * clkadj = scaled_ppm * 4*2^28 / (10^6 * 2^16)
 * simplifies to
 * clkadj = scaled_ppm * 2^8 / 5^6
 */
#define MV88E6XXX_CC_4NS_SHIFT 28
static const struct mv88e6xxx_cc_coeffs mv88e6xxx_cc_4ns_coeffs = {
	.cc_shift = MV88E6XXX_CC_4NS_SHIFT,
	.cc_mult = 4 << MV88E6XXX_CC_4NS_SHIFT,
	.cc_mult_num = 1 << 8,
	.cc_mult_dem = 15625ULL
};

#define TAI_EVENT_WORK_INTERVAL msecs_to_jiffies(100)

#define cc_to_chip(cc) container_of(cc, struct mv88e6xxx_chip, tstamp_cc)
#define dw_overflow_to_chip(dw) container_of(dw, struct mv88e6xxx_chip, \
					     overflow_work)
#define dw_tai_event_to_chip(dw) container_of(dw, struct mv88e6xxx_chip, \
					      tai_event_work)

static int mv88e6xxx_tai_read(struct mv88e6xxx_chip *chip, int addr,
			      u16 *data, int len)
{
	if (!chip->info->ops->avb_ops->tai_read)
		return -EOPNOTSUPP;

	return chip->info->ops->avb_ops->tai_read(chip, addr, data, len);
}

static int mv88e6xxx_tai_write(struct mv88e6xxx_chip *chip, int addr, u16 data)
{
	if (!chip->info->ops->avb_ops->tai_write)
		return -EOPNOTSUPP;

	return chip->info->ops->avb_ops->tai_write(chip, addr, data);
}

/* TODO: places where this are called should be using pinctrl */
static int mv88e6352_set_gpio_func(struct mv88e6xxx_chip *chip, int pin,
				   int func, int input)
{
	int err;

	if (!chip->info->ops->gpio_ops)
		return -EOPNOTSUPP;

	err = chip->info->ops->gpio_ops->set_dir(chip, pin, input);
	if (err)
		return err;

	return chip->info->ops->gpio_ops->set_pctl(chip, pin, func);
}

/* Fastest external PTP clock for which the 32-bit cycle counter still wraps
 * well outside MV88E6XXX_TAI_OVERFLOW_PERIOD.
 */
#define MV88E6XXX_PTP_EXTCLK_MAX_HZ	250000000UL

int mv88e6xxx_ptp_extclk_probe(struct mv88e6xxx_chip *chip)
{
	struct device *dev = chip->dev;
	unsigned long rate;
	u64 period_ps = 0;
	struct clk *clk;
	u32 pin;
	int err;

	err = device_property_read_u32(dev, "marvell,ptp-extclk-pin", &pin);
	if (err) {
		if (device_property_present(dev, "clocks")) {
			dev_err(dev, "external PTP clock given without a GPIO pin\n");
			return -EINVAL;
		}
		return 0;
	}

	clk = devm_clk_get_enabled(dev, "ptp-extclk");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to get external PTP clock\n");

	rate = clk_get_rate(clk);
	if (rate)
		period_ps = DIV_ROUND_CLOSEST_ULL(PSEC_PER_SEC, rate);
	if (!rate || rate > MV88E6XXX_PTP_EXTCLK_MAX_HZ || period_ps > U16_MAX) {
		dev_err(dev, "external PTP clock rate %lu Hz out of range\n",
			rate);
		return -EINVAL;
	}

	chip->ptp_extclk = clk;
	chip->ptp_extclk_pin = pin;
	chip->ptp_extclk_period_ps = period_ps;

	return 0;
}

static int mv88e6xxx_ptp_extclk_select(struct mv88e6xxx_chip *chip,
				       bool enable)
{
	u16 val;
	int err;

	err = mv88e6xxx_tai_read(chip, MV88E6352_TAI_CLK_CFG, &val, 1);
	if (err)
		return err;

	/* TrigGenInt is read-only-clear */
	val &= ~MV88E6352_TAI_CLK_CFG_TRIG_GEN_INT;
	if (enable)
		val |= MV88E6352_TAI_CLK_CFG_EXTCLK;
	else
		val &= ~MV88E6352_TAI_CLK_CFG_EXTCLK;

	return mv88e6xxx_tai_write(chip, MV88E6352_TAI_CLK_CFG, val);
}

/* Must be called with the register lock held */
static void mv88e6xxx_ptp_extclk_disable(struct mv88e6xxx_chip *chip)
{
	mv88e6xxx_ptp_extclk_select(chip, false);
	/* Setup may have rejected the pin before muxing it */
	if (chip->ptp_extclk_pin < mv88e6xxx_num_gpio(chip))
		mv88e6352_set_gpio_func(chip, chip->ptp_extclk_pin,
					MV88E6352_G2_SCRATCH_GPIO_PCTL_GPIO, true);
}

/* Route the external clock to the PTP core. The pin must carry the clock
 * before it is selected, and TSClkPer must hold its period before the cycle
 * counter coefficients are derived from it. A failure part way through is
 * undone by mv88e6xxx_ptp_free().
 * Must be called with the register lock held.
 */
static int mv88e6xxx_ptp_extclk_enable(struct mv88e6xxx_chip *chip)
{
	u32 pin = chip->ptp_extclk_pin;
	int err;

	if (!chip->info->ops->gpio_ops) {
		dev_err(chip->dev, "external PTP clock is not supported\n");
		return -EOPNOTSUPP;
	}

	if (pin >= mv88e6xxx_num_gpio(chip)) {
		dev_err(chip->dev, "invalid external PTP clock GPIO %u\n", pin);
		return -EINVAL;
	}

	err = mv88e6352_set_gpio_func(chip, pin,
				      MV88E6352_G2_SCRATCH_GPIO_PCTL_EXTCLK,
				      true);
	if (err)
		return err;

	err = mv88e6xxx_tai_write(chip, MV88E6XXX_TAI_CLOCK_PERIOD,
				  chip->ptp_extclk_period_ps);
	if (err)
		return err;

	err = mv88e6xxx_ptp_extclk_select(chip, true);
	if (err)
		return err;

	dev_info(chip->dev, "PTP clocked from GPIO %u with a %u ps period\n",
		 pin, chip->ptp_extclk_period_ps);

	return 0;
}

static const struct mv88e6xxx_cc_coeffs *
mv88e6xxx_cc_coeff_get(struct mv88e6xxx_chip *chip)
{
	u16 period_ps;
	int err;

	err = mv88e6xxx_tai_read(chip, MV88E6XXX_TAI_CLOCK_PERIOD, &period_ps, 1);
	if (err) {
		dev_err(chip->dev, "failed to read cycle counter period: %d\n",
			err);
		return ERR_PTR(err);
	}

	switch (period_ps) {
	case 4000:
		return &mv88e6xxx_cc_4ns_coeffs;
	case 8000:
		return &mv88e6xxx_cc_8ns_coeffs;
	case 10000:
		return &mv88e6xxx_cc_10ns_coeffs;
	default:
		dev_err(chip->dev, "unexpected cycle counter period of %u ps\n",
			period_ps);
		return ERR_PTR(-ENODEV);
	}
}

/* Read the 32-bit PTP global time counter at @addr. The caller holds reg_lock.
 * On failure, return the previous count so that the timecounter does not
 * advance, rather than 0, which it would see as a wrap of up to 2^32 cycles.
 */
static u64 mv88e6xxx_ptp_clock_read_time(struct mv88e6xxx_chip *chip, int addr)
{
	u16 phc_time[2];
	int err;

	err = mv88e6xxx_tai_read(chip, addr, phc_time, ARRAY_SIZE(phc_time));
	if (err) {
		dev_err_ratelimited(chip->dev, "failed to read PTP clock: %pe\n",
				    ERR_PTR(err));
		return chip->tstamp_cycles;
	}

	return ((u32)phc_time[1] << 16) | phc_time[0];
}

static u64 mv88e6352_ptp_clock_read(struct cyclecounter *cc)
{
	return mv88e6xxx_ptp_clock_read_time(cc_to_chip(cc),
					     MV88E6352_TAI_TIME_LO);
}

static u64 mv88e6165_ptp_clock_read(struct cyclecounter *cc)
{
	return mv88e6xxx_ptp_clock_read_time(cc_to_chip(cc),
					     MV88E6165_PTP_GC_TIME_LO);
}

/* mv88e6352_config_eventcap - configure TAI event capture
 * @rising: zero for falling-edge trigger, else rising-edge trigger
 *
 * This will also reset the capture sequence counter.
 */
static int mv88e6352_config_eventcap(struct mv88e6xxx_chip *chip, int rising)
{
	u16 evcap_config;
	int err;

	evcap_config = MV88E6352_TAI_CFG_CAP_OVERWRITE |
		       MV88E6352_TAI_CFG_CAP_CTR_START;
	if (!rising)
		evcap_config |= MV88E6352_TAI_CFG_EVREQ_FALLING;

	err = mv88e6xxx_tai_write(chip, MV88E6352_TAI_CFG, evcap_config);
	if (err)
		return err;

	/* Write the capture config; this also clears the capture counter */
	return mv88e6xxx_tai_write(chip, MV88E6352_TAI_EVENT_STATUS, 0);
}

static void mv88e6352_tai_event_work(struct work_struct *ugly)
{
	struct delayed_work *dw = to_delayed_work(ugly);
	struct mv88e6xxx_chip *chip = dw_tai_event_to_chip(dw);
	struct ptp_clock_event ev;
	u16 status[4];
	u32 raw_ts;
	int err;

	mv88e6xxx_reg_lock(chip);
	err = mv88e6xxx_tai_read(chip, MV88E6352_TAI_EVENT_STATUS,
				 status, ARRAY_SIZE(status));
	mv88e6xxx_reg_unlock(chip);

	if (err) {
		dev_err(chip->dev, "failed to read TAI status register\n");
		return;
	}
	if (status[0] & MV88E6352_TAI_EVENT_STATUS_ERROR) {
		dev_warn(chip->dev, "missed event capture\n");
		return;
	}
	if (!(status[0] & MV88E6352_TAI_EVENT_STATUS_VALID))
		goto out;

	raw_ts = ((u32)status[2] << 16) | status[1];

	/* Clear the valid bit so the next timestamp can come in */
	status[0] &= ~MV88E6352_TAI_EVENT_STATUS_VALID;
	mv88e6xxx_reg_lock(chip);
	err = mv88e6xxx_tai_write(chip, MV88E6352_TAI_EVENT_STATUS, status[0]);
	mv88e6xxx_reg_unlock(chip);
	if (err) {
		dev_err(chip->dev, "failed to write TAI status register\n");
		return;
	}

	/* This is an external timestamp */
	ev.type = PTP_CLOCK_EXTTS;

	/* We only have one timestamping channel. */
	ev.index = 0;
	ev.timestamp = mv88e6xxx_timecounter_cyc2time(chip, raw_ts);

	ptp_clock_event(chip->ptp_clock, &ev);
out:
	schedule_delayed_work(&chip->tai_event_work, TAI_EVENT_WORK_INTERVAL);
}

/* Refresh the cached counter value that the read() callback returns. The
 * read cannot acquire the register lock whilst holding ptp_clock_lock
 * because MDIO reads can sleep. The caller must hold reg_lock, which
 * serializes against the other timecounter writers.
 */
static void mv88e6xxx_ptp_read_cycles(struct mv88e6xxx_chip *chip)
{
	const struct mv88e6xxx_ptp_ops *ptp_ops = chip->info->ops->ptp_ops;

	if (ptp_ops->clock_read)
		chip->tstamp_cycles = ptp_ops->clock_read(&chip->tstamp_cc);
}

u64 mv88e6xxx_timecounter_cyc2time(struct mv88e6xxx_chip *chip, u64 cycles)
{
	u64 ns;

	spin_lock_bh(&chip->ptp_clock_lock);
	ns = timecounter_cyc2time(&chip->tstamp_tc, cycles);
	spin_unlock_bh(&chip->ptp_clock_lock);

	return ns;
}

static int mv88e6xxx_ptp_adjfine(struct ptp_clock_info *ptp, long scaled_ppm)
{
	struct mv88e6xxx_chip *chip = ptp_to_chip(ptp);
	int neg_adj = 0;
	u32 diff, mult;
	u64 adj;

	if (scaled_ppm < 0) {
		neg_adj = 1;
		scaled_ppm = -scaled_ppm;
	}

	mult = chip->cc_coeffs->cc_mult;
	adj = chip->cc_coeffs->cc_mult_num;
	adj *= scaled_ppm;
	diff = div_u64(adj, chip->cc_coeffs->cc_mult_dem);

	mv88e6xxx_reg_lock(chip);
	mv88e6xxx_ptp_read_cycles(chip);

	spin_lock_bh(&chip->ptp_clock_lock);
	timecounter_read(&chip->tstamp_tc);
	chip->tstamp_cc.mult = neg_adj ? mult - diff : mult + diff;
	spin_unlock_bh(&chip->ptp_clock_lock);

	mv88e6xxx_reg_unlock(chip);

	return 0;
}

static int mv88e6xxx_ptp_adjtime(struct ptp_clock_info *ptp, s64 delta)
{
	struct mv88e6xxx_chip *chip = ptp_to_chip(ptp);

	/* No register access is needed here, but reg_lock still serialises
	 * this against the other timecounter writers, which drop it only
	 * after their hardware read has completed.
	 */
	mv88e6xxx_reg_lock(chip);

	spin_lock_bh(&chip->ptp_clock_lock);
	timecounter_adjtime(&chip->tstamp_tc, delta);
	spin_unlock_bh(&chip->ptp_clock_lock);

	mv88e6xxx_reg_unlock(chip);

	return 0;
}

static int mv88e6xxx_ptp_gettime(struct ptp_clock_info *ptp,
				 struct timespec64 *ts)
{
	struct mv88e6xxx_chip *chip = ptp_to_chip(ptp);
	u64 ns;

	mv88e6xxx_reg_lock(chip);
	mv88e6xxx_ptp_read_cycles(chip);

	spin_lock_bh(&chip->ptp_clock_lock);
	ns = timecounter_read(&chip->tstamp_tc);
	spin_unlock_bh(&chip->ptp_clock_lock);

	mv88e6xxx_reg_unlock(chip);

	*ts = ns_to_timespec64(ns);

	return 0;
}

static int mv88e6xxx_ptp_settime(struct ptp_clock_info *ptp,
				 const struct timespec64 *ts)
{
	struct mv88e6xxx_chip *chip = ptp_to_chip(ptp);
	u64 ns;

	ns = timespec64_to_ns(ts);

	mv88e6xxx_reg_lock(chip);
	mv88e6xxx_ptp_read_cycles(chip);

	spin_lock_bh(&chip->ptp_clock_lock);
	timecounter_init(&chip->tstamp_tc, &chip->tstamp_cc, ns);
	spin_unlock_bh(&chip->ptp_clock_lock);

	mv88e6xxx_reg_unlock(chip);

	return 0;
}

static int mv88e6352_ptp_enable_extts(struct mv88e6xxx_chip *chip,
				      struct ptp_clock_request *rq, int on)
{
	int rising = (rq->extts.flags & PTP_RISING_EDGE);
	int func;
	int pin;
	int err;

	/* Reject requests to enable time stamping on both edges. */
	if ((rq->extts.flags & PTP_STRICT_FLAGS) &&
	    (rq->extts.flags & PTP_ENABLE_FEATURE) &&
	    (rq->extts.flags & PTP_EXTTS_EDGES) == PTP_EXTTS_EDGES)
		return -EOPNOTSUPP;

	pin = ptp_find_pin(chip->ptp_clock, PTP_PF_EXTTS, rq->extts.index);

	if (pin < 0)
		return -EBUSY;

	mv88e6xxx_reg_lock(chip);

	if (on) {
		func = MV88E6352_G2_SCRATCH_GPIO_PCTL_EVREQ;

		err = mv88e6352_set_gpio_func(chip, pin, func, true);
		if (err)
			goto out;

		schedule_delayed_work(&chip->tai_event_work,
				      TAI_EVENT_WORK_INTERVAL);

		err = mv88e6352_config_eventcap(chip, rising);
	} else {
		func = MV88E6352_G2_SCRATCH_GPIO_PCTL_GPIO;

		err = mv88e6352_set_gpio_func(chip, pin, func, true);

		cancel_delayed_work_sync(&chip->tai_event_work);
	}

out:
	mv88e6xxx_reg_unlock(chip);

	return err;
}

static int mv88e6352_ptp_enable(struct ptp_clock_info *ptp,
				struct ptp_clock_request *rq, int on)
{
	struct mv88e6xxx_chip *chip = ptp_to_chip(ptp);

	switch (rq->type) {
	case PTP_CLK_REQ_EXTTS:
		return mv88e6352_ptp_enable_extts(chip, rq, on);
	default:
		return -EOPNOTSUPP;
	}
}

static int mv88e6352_ptp_verify(struct ptp_clock_info *ptp, unsigned int pin,
				enum ptp_pin_function func, unsigned int chan)
{
	struct mv88e6xxx_chip *chip = ptp_to_chip(ptp);

	if (func != PTP_PF_NONE && chip->ptp_extclk &&
	    pin == chip->ptp_extclk_pin)
		return -EBUSY;

	switch (func) {
	case PTP_PF_NONE:
	case PTP_PF_EXTTS:
		break;
	case PTP_PF_PEROUT:
	case PTP_PF_PHYSYNC:
		return -EOPNOTSUPP;
	}
	return 0;
}

const struct mv88e6xxx_ptp_ops mv88e6165_ptp_ops = {
	.clock_read = mv88e6165_ptp_clock_read,
	.global_enable = mv88e6165_global_enable,
	.global_disable = mv88e6165_global_disable,
	.arr0_sts_reg = MV88E6165_PORT_PTP_ARR0_STS,
	.arr1_sts_reg = MV88E6165_PORT_PTP_ARR1_STS,
	.dep_sts_reg = MV88E6165_PORT_PTP_DEP_STS,
	.rx_filters = (1 << HWTSTAMP_FILTER_NONE) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ) |
		(1 << HWTSTAMP_FILTER_PTP_V2_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_DELAY_REQ),
};

const struct mv88e6xxx_ptp_ops mv88e6352_ptp_ops = {
	.clock_read = mv88e6352_ptp_clock_read,
	.ptp_enable = mv88e6352_ptp_enable,
	.ptp_verify = mv88e6352_ptp_verify,
	.event_work = mv88e6352_tai_event_work,
	.port_enable = mv88e6352_hwtstamp_port_enable,
	.port_disable = mv88e6352_hwtstamp_port_disable,
	.n_ext_ts = 1,
	.arr0_sts_reg = MV88E6XXX_PORT_PTP_ARR0_STS,
	.arr1_sts_reg = MV88E6XXX_PORT_PTP_ARR1_STS,
	.dep_sts_reg = MV88E6XXX_PORT_PTP_DEP_STS,
	.rx_filters = (1 << HWTSTAMP_FILTER_NONE) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L4_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L4_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L4_DELAY_REQ) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ) |
		(1 << HWTSTAMP_FILTER_PTP_V2_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_DELAY_REQ),
};

const struct mv88e6xxx_ptp_ops mv88e6390_ptp_ops = {
	.clock_read = mv88e6352_ptp_clock_read,
	.ptp_enable = mv88e6352_ptp_enable,
	.ptp_verify = mv88e6352_ptp_verify,
	.event_work = mv88e6352_tai_event_work,
	.port_enable = mv88e6352_hwtstamp_port_enable,
	.port_disable = mv88e6352_hwtstamp_port_disable,
	.set_ptp_cpu_port = mv88e6390_g1_set_ptp_cpu_port,
	.n_ext_ts = 1,
	.arr0_sts_reg = MV88E6XXX_PORT_PTP_ARR0_STS,
	.arr1_sts_reg = MV88E6XXX_PORT_PTP_ARR1_STS,
	.dep_sts_reg = MV88E6XXX_PORT_PTP_DEP_STS,
	.rx_filters = (1 << HWTSTAMP_FILTER_NONE) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L4_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L4_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L4_DELAY_REQ) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ) |
		(1 << HWTSTAMP_FILTER_PTP_V2_EVENT) |
		(1 << HWTSTAMP_FILTER_PTP_V2_SYNC) |
		(1 << HWTSTAMP_FILTER_PTP_V2_DELAY_REQ),
};

/* Return the value most recently fetched by mv88e6xxx_ptp_read_cycles()
 * rather than reading the hardware over MDIO.
 */
static u64 mv88e6xxx_ptp_clock_read(struct cyclecounter *cc)
{
	return cc_to_chip(cc)->tstamp_cycles;
}

/* With a 250MHz input clock, the 32-bit timestamp counter overflows in ~17.2
 * seconds; this task forces periodic reads so that we don't miss any.
 */
#define MV88E6XXX_TAI_OVERFLOW_PERIOD (HZ * 8)
static void mv88e6xxx_ptp_overflow_check(struct work_struct *work)
{
	struct delayed_work *dw = to_delayed_work(work);
	struct mv88e6xxx_chip *chip = dw_overflow_to_chip(dw);
	struct timespec64 ts;

	mv88e6xxx_ptp_gettime(&chip->ptp_clock_info, &ts);

	schedule_delayed_work(&chip->overflow_work,
			      MV88E6XXX_TAI_OVERFLOW_PERIOD);
}

int mv88e6xxx_ptp_setup(struct mv88e6xxx_chip *chip)
{
	const struct mv88e6xxx_ptp_ops *ptp_ops = chip->info->ops->ptp_ops;
	struct ptp_clock *ptp_clock;
	int err;
	int i;

	if (chip->ptp_extclk) {
		err = mv88e6xxx_ptp_extclk_enable(chip);
		if (err)
			return err;
	}

	/* Set up the cycle counter */
	chip->cc_coeffs = mv88e6xxx_cc_coeff_get(chip);
	if (IS_ERR(chip->cc_coeffs))
		return PTR_ERR(chip->cc_coeffs);

	memset(&chip->tstamp_cc, 0, sizeof(chip->tstamp_cc));
	chip->tstamp_cc.read	= mv88e6xxx_ptp_clock_read;
	chip->tstamp_cc.mask	= CYCLECOUNTER_MASK(32);
	chip->tstamp_cc.mult	= chip->cc_coeffs->cc_mult;
	chip->tstamp_cc.shift	= chip->cc_coeffs->cc_shift;

	/* Prime the cycle counter cache for the timecounter_init() below.
	 * The caller holds reg_lock, and nothing can reach the PTP clock
	 * until ptp_clock_register() below, so no locking is needed here.
	 */
	mv88e6xxx_ptp_read_cycles(chip);

	timecounter_init(&chip->tstamp_tc, &chip->tstamp_cc,
			 ktime_to_ns(ktime_get_real()));

	INIT_DELAYED_WORK(&chip->overflow_work, mv88e6xxx_ptp_overflow_check);
	if (ptp_ops->event_work)
		INIT_DELAYED_WORK(&chip->tai_event_work, ptp_ops->event_work);

	chip->ptp_clock_info.owner = THIS_MODULE;
	snprintf(chip->ptp_clock_info.name, sizeof(chip->ptp_clock_info.name),
		 "%s", dev_name(chip->dev));

	chip->ptp_clock_info.n_ext_ts	= ptp_ops->n_ext_ts;
	chip->ptp_clock_info.n_per_out	= 0;
	chip->ptp_clock_info.n_pins	= mv88e6xxx_num_gpio(chip);
	chip->ptp_clock_info.pps	= 0;

	for (i = 0; i < chip->ptp_clock_info.n_pins; ++i) {
		struct ptp_pin_desc *ppd = &chip->pin_config[i];

		snprintf(ppd->name, sizeof(ppd->name), "mv88e6xxx_gpio%d", i);
		ppd->index = i;
		ppd->func = PTP_PF_NONE;
	}
	chip->ptp_clock_info.pin_config = chip->pin_config;

	chip->ptp_clock_info.max_adj    = MV88E6XXX_MAX_ADJ_PPB;
	chip->ptp_clock_info.adjfine	= mv88e6xxx_ptp_adjfine;
	chip->ptp_clock_info.adjtime	= mv88e6xxx_ptp_adjtime;
	chip->ptp_clock_info.gettime64	= mv88e6xxx_ptp_gettime;
	chip->ptp_clock_info.settime64	= mv88e6xxx_ptp_settime;
	chip->ptp_clock_info.enable	= ptp_ops->ptp_enable;
	chip->ptp_clock_info.verify	= ptp_ops->ptp_verify;
	chip->ptp_clock_info.do_aux_work = mv88e6xxx_hwtstamp_work;

	chip->ptp_clock_info.supported_extts_flags = PTP_RISING_EDGE |
						     PTP_FALLING_EDGE |
						     PTP_STRICT_FLAGS;

	if (ptp_ops->set_ptp_cpu_port) {
		struct dsa_port *dp;
		int upstream = 0;

		dsa_switch_for_each_user_port(dp, chip->ds) {
			upstream = dsa_upstream_port(chip->ds, dp->index);
			break;
		}

		err = ptp_ops->set_ptp_cpu_port(chip, upstream);
		if (err) {
			dev_err(chip->dev, "Failed to set PTP CPU destination port!\n");
			return err;
		}
	}

	ptp_clock = ptp_clock_register(&chip->ptp_clock_info, chip->dev);
	if (IS_ERR(ptp_clock))
		return PTR_ERR(ptp_clock);
	chip->ptp_clock = ptp_clock;

	schedule_delayed_work(&chip->overflow_work,
			      MV88E6XXX_TAI_OVERFLOW_PERIOD);

	return 0;
}

/* Cancel any pending PTP polling work. Safe to call from .shutdown
 * paths where the PTP clock itself stays registered.
 * This must never be called holding the register lock.
 */
void mv88e6xxx_ptp_shutdown(struct mv88e6xxx_chip *chip)
{
	if (chip->ptp_clock) {
		cancel_delayed_work_sync(&chip->overflow_work);
		if (chip->info->ops->ptp_ops->event_work)
			cancel_delayed_work_sync(&chip->tai_event_work);
	}
}

/* This must never be called holding the register lock */
void mv88e6xxx_ptp_free(struct mv88e6xxx_chip *chip)
{
	if (chip->ptp_clock) {
		mv88e6xxx_ptp_shutdown(chip);
		ptp_clock_unregister(chip->ptp_clock);
		chip->ptp_clock = NULL;
	}

	if (chip->ptp_extclk) {
		mv88e6xxx_reg_lock(chip);
		mv88e6xxx_ptp_extclk_disable(chip);
		mv88e6xxx_reg_unlock(chip);
	}
}
