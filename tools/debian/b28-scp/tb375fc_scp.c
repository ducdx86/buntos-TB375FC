// SPDX-License-Identifier: GPL-2.0-only
/*
 * TB375FC (MT6897) SCP sensor hub: ambient light as an IIO device.
 *
 * Out-of-tree, insmod only. LK loads the SCP firmware; this module starts the core when it
 * is still held in reset, does the sensor-hub handshake over mailbox 1 (polled, there is no
 * IRQ in our DT), registers the shared-memory rings and reads light samples from the data
 * ring. Facts (addresses, slots, message layout) are in work/buntos-tb375fc/SCP-LIGHT-PLAN.md.
 *
 * stage=0  take the 26 MHz vote, log handoff/core/mailbox state, give the vote back
 * stage=1  + start the core if needed, wait for platform READY, logger handoff, clock sync
 * stage=2  + sensor-hub READY, ring registration, sensor list
 * stage=3  + enable light, accel & gyro, IIO devices tb375fc-als, tb375fc-accel, tb375fc-gyro, poll every poll_ms
 */
#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/iio/iio.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

static int stage;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "0 probe only, 1 platform, 2 sensor hub, 3 light + IIO");
static unsigned int poll_ms = 5000;
module_param(poll_ms, uint, 0644);
MODULE_PARM_DESC(poll_ms, "how often the data ring is read");
static unsigned int period_ms = 1000;
module_param(period_ms, uint, 0444);
MODULE_PARM_DESC(period_ms, "light sample period on the sensor hub");
static bool enable_accel = true;
module_param(enable_accel, bool, 0444);
MODULE_PARM_DESC(enable_accel, "expose icm4n607 accelerometer as tb375fc-accel");
static unsigned int accel_period_ms = 200;
module_param(accel_period_ms, uint, 0444);
MODULE_PARM_DESC(accel_period_ms, "accelerometer sample period on the sensor hub");
static bool enable_gyro = true;
module_param(enable_gyro, bool, 0444);
MODULE_PARM_DESC(enable_gyro, "expose icm4n607 gyroscope as tb375fc-gyro");
static unsigned int gyro_period_ms = 200;
module_param(gyro_period_ms, uint, 0444);
MODULE_PARM_DESC(gyro_period_ms, "gyroscope sample period on the sensor hub");

#define SIP_SCP_DVFS	0xc2000232
#define SIP_SCP_CTRL	0xc2000528
#define DVFS_RESOURCE	1
#define DVFS_ULPOSC_ON	2
#define DVFS_ULPOSC_OFF	3
#define CTRL_RESET_RELEASE 3

#define VLP_PHYS	0x1c013000
#define TOP_PHYS	0x10000000	/* topckgen freq meter; infracfg_ao is +0x1000 */
#define TCM_PHYS	0x1c400000
#define CLKSEL_PHYS	0x1cb21000
#define SYS_PHYS	0x1cb24000
#define CFG_PHYS	0x1cb30000
#define MBOX_PHYS	0x1cbfc000	/* mbox1; mbox2 is +0x1000 */

#define VLP_MUX_UPD	0x04
#define VLP_MUX		0x10
#define VLP_MUX_SET	0x14
#define VLP_MUX_CLR	0x18
#define VLP_MUX_MASK	0x8f
#define AWAKE_SET	0xb14
#define AWAKE_CLR	0xb18
#define MB_SET		0x100
#define MB_PEND		0x10c

#define W_LOG_TX	0
#define P_LOG_TX	BIT(0)
#define W_CTRL_TX	10
#define P_CTRL_TX	BIT(5)
#define W_NTFY_TX	26
#define P_NTFY_TX	BIT(13)
#define W_LOG_RX	44
#define P_LOG_RX	BIT(22)
#define W_READY		50
#define P_READY		BIT(25)
#define W_CTRL_RX	52
#define P_CTRL_RX	BIT(26)
#define W_NTFY_RX	54
#define P_NTFY_RX	BIT(27)

#define CMD_DISABLE	0
#define CMD_ENABLE	1
#define CMD_HUB_READY	4
#define CMD_LIST	5
#define CMD_SHARE	11
#define TYPE_ACCEL	1
#define TYPE_GYRO	4
#define TYPE_LIGHT	5

#define LOG_MAGIC	0x4c4f4701
#define LOG_PHYS	0x8f692700
#define LOG_BYTES	0x180000
#define TCM_SIZE	0x200000

#define RING_HDR	16
#define REC_BYTES	36
#define SHARE_LO	0x8f590000	/* covers the data ring */
#define SHARE_LO_LEN	0x104000
#define SHARE_HI	0x8f84c000	/* covers super, list, debug, cw, cr */
#define SHARE_HI_LEN	0x18000

static const struct { u8 type; u32 phys, bytes, item; } rings[6] = {
	{ 0, 0x8f592700, 0x100000, REC_BYTES },	/* data */
	{ 1, 0x8f84f700, 0x10000, 76 },		/* super */
	{ 2, 0x8f85f700, 0x1000, 40 },		/* list */
	{ 3, 0x8f860700, 0x2000, 4040 },	/* debug */
	{ 4, 0x8f862700, 0x100, 64 },		/* cw */
	{ 5, 0x8f862800, 0x100, 64 },		/* cr */
};

struct scp {
	void __iomem *vlp, *top, *infra, *tcm, *clksel, *sys, *cfg, *mb1, *mb2;
	void __iomem *share_lo, *share_hi;
	bool voted, mux_changed;
	u32 saved_mux, osc_cal;
	u8 seq;
	u32 light_gain, accel_gain, gyro_gain;
	s32 light_raw, accel_raw[3], gyro_raw[3];
	bool light_on, resume_light, have_sample;
	bool accel_on, resume_accel, have_accel;
	bool gyro_on, resume_gyro, have_gyro;
	struct mutex lock;
	struct delayed_work poll;
	struct platform_device *pdev;
	struct notifier_block pm;
};
static struct scp *scp;

static long sip(u32 fn, u32 a1, u32 a2)
{
	struct arm_smccc_res res;

	arm_smccc_smc(fn, a1, a2, 0, 0, 0, 0, 0, &res);
	return (long)res.a0;
}

static u8 crc8_8c(const u8 *b, int n)
{
	u8 c = 0;
	int i, k;

	for (i = 0; i < n; i++) {
		c ^= b[i];
		for (k = 0; k < 8; k++)
			c = (c & 1) ? (c >> 1) ^ 0x8c : c >> 1;
	}
	return c;
}

static void clock_give_back(struct scp *s)
{
	if (s->mux_changed) {
		writel(VLP_MUX_MASK, s->vlp + VLP_MUX_CLR);
		writel(s->saved_mux, s->vlp + VLP_MUX_SET);
		writel(1, s->vlp + VLP_MUX_UPD);
		s->mux_changed = false;
	}
	if (s->voted) {
		long r = sip(SIP_SCP_DVFS, DVFS_RESOURCE, 0);

		if (r)
			pr_warn("tb375fc-scp: giving back 26 MHz: %ld\n", r);
		s->voted = false;
	}
}

static int clock_take(struct scp *s)
{
	long r = sip(SIP_SCP_DVFS, DVFS_RESOURCE, 1);

	if (r) {
		pr_err("tb375fc-scp: 26 MHz vote refused: %ld\n", r);
		return -EIO;
	}
	s->voted = true;
	s->saved_mux = readl(s->vlp + VLP_MUX) & VLP_MUX_MASK;
	if (s->saved_mux) {
		writel(VLP_MUX_MASK, s->vlp + VLP_MUX_CLR);
		writel(1, s->vlp + VLP_MUX_UPD);
		s->mux_changed = true;
	}
	if (readl(s->vlp + VLP_MUX) & VLP_MUX_MASK) {
		clock_give_back(s);
		pr_err("tb375fc-scp: SCP clock mux did not switch\n");
		return -EIO;
	}
	return 0;
}

static void ack(struct scp *s, u32 pin)
{
	writel(pin, s->mb1 + MB_PEND);
	writel(1, s->sys + 0x94);
}

/* bit 0 asks the SCP to stay awake, bit 1 lets it go */
static int awake(struct scp *s, int bit)
{
	u32 req = 0xa0 | BIT(bit), st;
	int i, ret = -ETIMEDOUT;

	writel(req, s->infra + AWAKE_SET);
	for (i = 0; i < 500; i++) {
		st = readl(s->infra + AWAKE_SET);
		if ((st & 0xa0) != 0xa0) {
			ret = -EPROTO;
			break;
		}
		if (!(st & BIT(bit))) {
			ret = 0;
			break;
		}
		usleep_range(1000, 2000);
	}
	writel(req, s->infra + AWAKE_CLR);
	return ret;
}

static int send(struct scp *s, void __iomem *mb, u32 word, u32 pin, const u32 *w, int n)
{
	int i, ret = awake(s, 0);

	if (ret)
		return ret;
	for (i = 0; i < 50 && (readl(mb + MB_SET) & pin); i++)
		usleep_range(1000, 2000);
	if (readl(mb + MB_SET) & pin) {
		awake(s, 1);
		return -EBUSY;
	}
	for (i = 0; i < n; i++)
		writel(w[i], mb + (word + i) * 4);
	writel(pin, mb + MB_SET);
	return awake(s, 1);
}

static bool wait_pending(struct scp *s, u32 pin, unsigned int ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(ms);

	do {
		if (readl(s->mb1 + MB_PEND) & pin)
			return true;
		usleep_range(1000, 2000);
	} while (time_before(jiffies, end));
	return false;
}

static int build(u32 w[16], u8 seq, u8 sensor, u8 cmd, const void *payload, int len)
{
	u8 *b = (u8 *)w;

	if (len > 56)
		return 0;
	memset(w, 0, 64);
	b[0] = seq;
	b[1] = sensor;
	b[2] = cmd;
	b[3] = len;
	b[4] = crc8_8c(b, 4);
	if (len)
		memcpy(b + 8, payload, len);
	return (8 + len + 3) / 4;
}

/* Reads and acks one notify from the hub. Returns its command, or -1 if none. */
static int take_notify(struct scp *s, u32 *list_wp)
{
	u32 w[7];
	u8 *b = (u8 *)w;
	int i;

	if (!(readl(s->mb1 + MB_PEND) & P_NTFY_RX))
		return -1;
	for (i = 0; i < 7; i++)
		w[i] = readl(s->mb1 + (W_NTFY_RX + i) * 4);
	ack(s, P_NTFY_RX);
	if (b[4] != crc8_8c(b, 4))
		return -2;
	if (b[2] == CMD_LIST && list_wp)
		*list_wp = w[2];
	return b[2];
}

static int command(struct scp *s, u8 sensor, u8 cmd, const void *payload, int len)
{
	u32 w[16], a[2];
	u8 *r = (u8 *)a, seq = s->seq++;
	int n = build(w, seq, sensor, cmd, payload, len), ret;
	unsigned long end;

	if (!n)
		return -EINVAL;
	take_notify(s, NULL);
	ret = send(s, s->mb1, W_CTRL_TX, P_CTRL_TX, w, n);
	if (ret)
		return ret;
	end = jiffies + msecs_to_jiffies(750);
	do {
		take_notify(s, NULL);
		if (readl(s->mb1 + MB_PEND) & P_CTRL_RX) {
			a[0] = readl(s->mb1 + W_CTRL_RX * 4);
			a[1] = readl(s->mb1 + (W_CTRL_RX + 1) * 4);
			ack(s, P_CTRL_RX);
			if (r[4] != crc8_8c(r, 4))
				return -EPROTO;
			if (r[0] == seq && r[1] == sensor && r[2] == cmd)
				return (s8)r[3] < 0 ? -EPROTO : 0;
		}
		usleep_range(1000, 2000);
	} while (time_before(jiffies, end));
	pr_warn("tb375fc-scp: no ack for sensor %u cmd %u\n", sensor, cmd);
	return -ETIMEDOUT;
}

static int notify(struct scp *s, u8 cmd, u32 *list_wp, unsigned int ms)
{
	u32 w[16];
	unsigned long end;
	int ret;

	build(w, s->seq++, 0, cmd, NULL, 0);
	take_notify(s, NULL);
	ret = send(s, s->mb1, W_NTFY_TX, P_NTFY_TX, w, 7);
	if (ret)
		return ret;
	end = jiffies + msecs_to_jiffies(ms);
	do {
		if (take_notify(s, list_wp) == cmd)
			return 0;
		usleep_range(1000, 2000);
	} while (time_before(jiffies, end));
	return -ETIMEDOUT;
}

/* ULPOSC2 frequency in kHz from the topckgen meter, 0 on failure */
static u32 osc_measure(struct scp *s)
{
	void __iomem *t = s->top;
	u32 dbg, misc, c0, c1, cnt;
	int i;

	if (readl(t + 0x220) & 0x10)
		return 0;
	dbg = readl(t + 0x28c);
	misc = readl(t + 0x240);
	c0 = readl(t + 0x220);
	c1 = readl(t + 0x224);
	writel(c0 & ~0x8000, t + 0x220);
	writel(c0 | 0x8000, t + 0x220);
	writel((dbg & 0xff80fffc) | (62 << 16), t + 0x28c);
	writel((misc & 0x00ffffff) | (3 << 24), t + 0x240);
	writel(0x9000, t + 0x220);
	writel(0x9010, t + 0x220);
	for (i = 0; i < 100; i++) {
		udelay(10);
		if (!(readl(t + 0x220) & 0x10))
			break;
	}
	cnt = readl(t + 0x224) & 0xffff;
	writel(0x8000, t + 0x220);
	writel(dbg, t + 0x28c);
	writel(misc, t + 0x240);
	writel(c1, t + 0x224);
	writel(c0, t + 0x220);
	return i == 100 ? 0 : (u32)((u64)cnt * 26000 * 4 / 1024);
}

static u32 osc_trim(struct scp *s, bool coarse, u32 v)
{
	u32 mask = coarse ? 0x180 : 0x7f;

	writel((readl(s->vlp + 0x210) & ~mask) | (coarse ? v << 7 : v), s->vlp + 0x210);
	udelay(50);
	return osc_measure(s);
}

static int osc_search(struct scp *s, bool coarse, u32 max, u32 *out)
{
	u32 lo = 0, hi = max, f, a, b;

	while (hi - lo > 1) {
		u32 mid = lo + (hi - lo) / 2;

		f = osc_trim(s, coarse, mid);
		if (!f)
			return -EIO;
		if (f > 800000)
			hi = mid;
		else
			lo = mid;
	}
	a = osc_trim(s, coarse, lo);
	b = osc_trim(s, coarse, hi);
	if (!a || !b)
		return -EIO;
	*out = abs((s32)a - 800000) < abs((s32)b - 800000) ? lo : hi;
	osc_trim(s, coarse, *out);
	return 0;
}

static int osc_calibrate(struct scp *s)
{
	u32 c, f, khz;

	if (readl(s->clksel) & 0xc00) {
		if (sip(SIP_SCP_DVFS, DVFS_ULPOSC_ON, 0))
			return -EIO;
		msleep(1);
	} else {
		if (sip(SIP_SCP_DVFS, DVFS_ULPOSC_OFF, 0))
			return -EIO;
		writel(0x041692c0, s->vlp + 0x210);
		writel(0x2400, s->vlp + 0x214);
		writel(0xc, s->vlp + 0x218);
		if (sip(SIP_SCP_DVFS, DVFS_ULPOSC_ON, 0))
			return -EIO;
		msleep(1);
		if (osc_search(s, true, 2, &c) || osc_search(s, false, 127, &f))
			return -EIO;
	}
	khz = osc_measure(s);
	s->osc_cal = readl(s->vlp + 0x210) & 0x1ff;
	pr_info("tb375fc-scp: ULPOSC2 %u kHz, cal 0x%x\n", khz, s->osc_cal);
	return (khz > 768000 && khz < 832000) ? 0 : -ERANGE;
}

static int logger_handoff(struct scp *s)
{
	static const u32 ctrl[8] = { 0x504c5402, 24, 0, 24, 32, 0x100000, 0, 0 };
	u32 req[6], resp[6] = { LOG_MAGIC, LOG_PHYS, LOG_BYTES, 0, 0, 0 };
	void __iomem *log, *ptr;
	int i;

	if (!wait_pending(s, P_LOG_RX, 500))
		return -ETIMEDOUT;
	for (i = 0; i < 6; i++)
		req[i] = readl(s->mb1 + (W_LOG_RX + i) * 4);
	ack(s, P_LOG_RX);
	if (req[0] != LOG_MAGIC || req[1] < 4 || (req[1] & 3) || req[1] > TCM_SIZE - 4)
		return -EPROTO;
	log = ioremap(LOG_PHYS, 32);
	ptr = ioremap(TCM_PHYS + req[1], 4);
	if (!log || !ptr) {
		if (log)
			iounmap(log);
		if (ptr)
			iounmap(ptr);
		return -ENOMEM;
	}
	for (i = 0; i < 8; i++)
		writel(ctrl[i], log + i * 4);
	writel(LOG_PHYS, ptr);
	iounmap(ptr);
	iounmap(log);
	return send(s, s->mb1, W_LOG_TX, P_LOG_TX, resp, 6);
}

static int clock_sync(struct scp *s)
{
	u32 cmd[2] = { 7, (s->osc_cal << 16) | 800 };
	unsigned long end;
	int ret;

	if (readl(s->mb2 + MB_PEND) & BIT(11))
		writel(BIT(11), s->mb2 + MB_PEND);
	ret = send(s, s->mb2, 2, BIT(1), cmd, 2);
	if (ret)
		return ret;
	end = jiffies + msecs_to_jiffies(500);
	do {
		if (readl(s->mb2 + MB_PEND) & BIT(11)) {
			u32 v = readl(s->mb2 + 22 * 4);

			writel(BIT(11), s->mb2 + MB_PEND);
			writel(1, s->sys + 0x94);
			pr_info("tb375fc-scp: clock sync ack 0x%x, clksel 0x%x\n", v, readl(s->clksel));
			return (readl(s->clksel) & 0xc00) ? 0 : -EPROTO;
		}
		usleep_range(1000, 2000);
	} while (time_before(jiffies, end));
	return -ETIMEDOUT;
}

static void ring_init(void __iomem *r, u32 bytes, u32 item)
{
	writel(0, r);
	writel(0, r + 4);
	writel((bytes - RING_HDR) / item * item, r + 8);
	writel(item, r + 12);
}

static void __iomem *ring_at(struct scp *s, u32 phys)
{
	if (phys >= SHARE_HI)
		return s->share_hi + (phys - SHARE_HI);
	return s->share_lo + (phys - SHARE_LO);
}

static void read_list(struct scp *s, u32 head)
{
	void __iomem *r = ring_at(s, rings[2].phys);
	u32 cap = (rings[2].bytes - RING_HDR) / 40 * 40, tail = readl(r);
	int n = 0, j;

	if (head >= cap || tail >= cap || head % 40 || tail % 40) {
		pr_warn("tb375fc-scp: sensor list position %u/%u is not valid\n", head, tail);
		return;
	}
	while (tail != head && n < 40) {
		u32 e[10];
		char name[17], vendor[17];

		for (j = 0; j < 10; j++)
			e[j] = readl(r + RING_HDR + tail + j * 4);
		memcpy(name, &e[2], 16);
		memcpy(vendor, &e[6], 16);
		name[16] = vendor[16] = 0;
		for (j = 0; j < 16; j++) {
			if (name[j] && (name[j] < 0x20 || name[j] > 0x7e))
				name[j] = '.';
			if (vendor[j] && (vendor[j] < 0x20 || vendor[j] > 0x7e))
				vendor[j] = '.';
		}
		pr_info("tb375fc-scp: sensor type %u gain %u \"%s\" \"%s\"\n",
			e[0] & 0xff, e[1], name, vendor);
		if ((e[0] & 0xff) == TYPE_LIGHT)
			s->light_gain = e[1];
		else if ((e[0] & 0xff) == TYPE_ACCEL)
			s->accel_gain = e[1];
		else if ((e[0] & 0xff) == TYPE_GYRO)
			s->gyro_gain = e[1];
		tail = (tail + 40) % cap;
		n++;
	}
	writel(tail, r);
}

static int hub_start(struct scp *s)
{
	u8 share[36];
	u32 list_wp = 0;
	int i, k, ret;

	ret = notify(s, CMD_HUB_READY, NULL, 5000);
	if (ret) {
		pr_err("tb375fc-scp: sensor hub did not answer READY: %d\n", ret);
		return ret;
	}
	pr_info("tb375fc-scp: sensor hub ready\n");
	s->share_lo = ioremap_wc(SHARE_LO, SHARE_LO_LEN);
	s->share_hi = ioremap_wc(SHARE_HI, SHARE_HI_LEN);
	if (!s->share_lo || !s->share_hi)
		return -ENOMEM;
	for (i = 0; i < 6; i++)
		ring_init(ring_at(s, rings[i].phys), rings[i].bytes, rings[i].item);
	for (k = 0; k < 6; k += 4) {
		int count = min(4, 6 - k);

		memset(share, 0, sizeof(share));
		share[0] = count;
		for (i = 0; i < count; i++) {
			share[1 + 8 * i] = rings[k + i].type;
			memcpy(share + 5 + 8 * i, &rings[k + i].phys, 4);
		}
		ret = command(s, 0, CMD_SHARE, share, sizeof(share));
		if (ret) {
			pr_err("tb375fc-scp: ring registration failed: %d\n", ret);
			return ret;
		}
	}
	if (!notify(s, CMD_LIST, &list_wp, 500))
		read_list(s, list_wp);
	else
		pr_warn("tb375fc-scp: no sensor list\n");
	return 0;
}

static int light_enable(struct scp *s, bool on)
{
	u64 p[2] = { (u64)max(period_ms, 100u) * 1000000ULL, 0 };
	int ret;

	ret = on ? command(s, TYPE_LIGHT, CMD_ENABLE, p, sizeof(p))
		 : command(s, TYPE_LIGHT, CMD_DISABLE, NULL, 0);
	if (!ret)
		s->light_on = on;
	return ret;
}

static int accel_enable(struct scp *s, bool on)
{
	u64 p[2] = { (u64)max(accel_period_ms, 50u) * 1000000ULL, 0 };
	int ret;

	ret = on ? command(s, TYPE_ACCEL, CMD_ENABLE, p, sizeof(p))
		 : command(s, TYPE_ACCEL, CMD_DISABLE, NULL, 0);
	if (!ret)
		s->accel_on = on;
	return ret;
}

static int gyro_enable(struct scp *s, bool on)
{
	u64 p[2] = { (u64)max(gyro_period_ms, 50u) * 1000000ULL, 0 };
	int ret;

	ret = on ? command(s, TYPE_GYRO, CMD_ENABLE, p, sizeof(p))
		 : command(s, TYPE_GYRO, CMD_DISABLE, NULL, 0);
	if (!ret)
		s->gyro_on = on;
	return ret;
}

static void drain_data(struct scp *s)
{
	void __iomem *r = ring_at(s, rings[0].phys);
	u32 cap = readl(r + 8), rd = readl(r), wr = readl(r + 4);
	int guard = 0;

	if (!cap || rd >= cap || wr >= cap || rd % REC_BYTES || wr % REC_BYTES)
		return;
	while (rd != wr && guard++ < 4096) {
		u32 h = readl(r + RING_HDR + rd);

		if (((h >> 8) & 0xff) == 0) {
			u8 stype = h & 0xff;

			if (stype == TYPE_LIGHT) {
				s->light_raw = (s32)readl(r + RING_HDR + rd + 12);
				s->have_sample = true;
			} else if (stype == TYPE_ACCEL) {
				s->accel_raw[0] = (s32)readl(r + RING_HDR + rd + 12);
				s->accel_raw[1] = (s32)readl(r + RING_HDR + rd + 16);
				s->accel_raw[2] = (s32)readl(r + RING_HDR + rd + 20);
				s->have_accel = true;
			} else if (stype == TYPE_GYRO) {
				s->gyro_raw[0] = (s32)readl(r + RING_HDR + rd + 12);
				s->gyro_raw[1] = (s32)readl(r + RING_HDR + rd + 16);
				s->gyro_raw[2] = (s32)readl(r + RING_HDR + rd + 20);
				s->have_gyro = true;
			}
		}
		rd = (rd + REC_BYTES) % cap;
	}
	writel(rd, r);
}

static void poll_fn(struct work_struct *w)
{
	struct scp *s = container_of(to_delayed_work(w), struct scp, poll);

	mutex_lock(&s->lock);
	while (take_notify(s, NULL) >= 0)
		;
	drain_data(s);
	mutex_unlock(&s->lock);
	schedule_delayed_work(&s->poll, msecs_to_jiffies(max(poll_ms, 100u)));
}

static int als_read_raw(struct iio_dev *indio, struct iio_chan_spec const *ch,
			int *val, int *val2, long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!scp->have_sample)
			return -EAGAIN;
		*val = scp->light_raw;
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = 1;
		*val2 = scp->light_gain ? scp->light_gain : 1;
		return IIO_VAL_FRACTIONAL;
	}
	return -EINVAL;
}

static const struct iio_info als_info = { .read_raw = als_read_raw };
static const struct iio_chan_spec als_chan[] = { {
	.type = IIO_LIGHT,
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) | BIT(IIO_CHAN_INFO_SCALE),
} };

static int accel_read_raw(struct iio_dev *indio, struct iio_chan_spec const *ch,
			  int *val, int *val2, long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (ch->scan_index < 0 || ch->scan_index > 2)
			return -EINVAL;
		mutex_lock(&scp->lock);
		if (!scp->have_accel) {
			mutex_unlock(&scp->lock);
			return -EAGAIN;
		}
		*val = scp->accel_raw[ch->scan_index];
		mutex_unlock(&scp->lock);
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = 1;
		*val2 = scp->accel_gain ? scp->accel_gain : 1000;
		return IIO_VAL_FRACTIONAL;
	}
	return -EINVAL;
}

static const struct iio_info accel_info = { .read_raw = accel_read_raw };

#define SCP_ACCEL_CH(axis, idx) { \
	.type = IIO_ACCEL, \
	.modified = 1, \
	.channel2 = IIO_MOD_##axis, \
	.scan_index = idx, \
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW), \
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE), \
}

static const struct iio_chan_spec accel_chan[] = {
	SCP_ACCEL_CH(X, 0),
	SCP_ACCEL_CH(Y, 1),
	SCP_ACCEL_CH(Z, 2),
};

static int gyro_read_raw(struct iio_dev *indio, struct iio_chan_spec const *ch,
			 int *val, int *val2, long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (ch->scan_index < 0 || ch->scan_index > 2)
			return -EINVAL;
		mutex_lock(&scp->lock);
		if (!scp->have_gyro) {
			mutex_unlock(&scp->lock);
			return -EAGAIN;
		}
		*val = scp->gyro_raw[ch->scan_index];
		mutex_unlock(&scp->lock);
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = 1;
		*val2 = scp->gyro_gain ? scp->gyro_gain : 1000000;
		return IIO_VAL_FRACTIONAL;
	}
	return -EINVAL;
}

static const struct iio_info gyro_info = { .read_raw = gyro_read_raw };

#define SCP_GYRO_CH(axis, idx) { \
	.type = IIO_ANGL_VEL, \
	.modified = 1, \
	.channel2 = IIO_MOD_##axis, \
	.scan_index = idx, \
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW), \
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE), \
}

static const struct iio_chan_spec gyro_chan[] = {
	SCP_GYRO_CH(X, 0),
	SCP_GYRO_CH(Y, 1),
	SCP_GYRO_CH(Z, 2),
};

static int pm_event(struct notifier_block *nb, unsigned long ev, void *unused)
{
	struct scp *s = container_of(nb, struct scp, pm);

	if (ev == PM_SUSPEND_PREPARE) {
		cancel_delayed_work_sync(&s->poll);
		mutex_lock(&s->lock);
		s->resume_light = s->light_on;
		s->resume_accel = s->accel_on;
		s->resume_gyro = s->gyro_on;
		if (s->light_on)
			light_enable(s, false);
		if (s->accel_on)
			accel_enable(s, false);
		if (s->gyro_on)
			gyro_enable(s, false);
		mutex_unlock(&s->lock);
	} else if (ev == PM_POST_SUSPEND) {
		mutex_lock(&s->lock);
		if (s->resume_light)
			light_enable(s, true);
		if (s->resume_accel)
			accel_enable(s, true);
		if (s->resume_gyro)
			gyro_enable(s, true);
		mutex_unlock(&s->lock);
		schedule_delayed_work(&s->poll, 0);
	}
	return NOTIFY_OK;
}

static void unmap_all(struct scp *s)
{
	void __iomem **m[] = { &s->vlp, &s->top, &s->tcm, &s->clksel, &s->sys, &s->cfg,
			       &s->mb1, &s->share_lo, &s->share_hi };
	int i;

	for (i = 0; i < ARRAY_SIZE(m); i++) {
		if (*m[i])
			iounmap(*m[i]);
		*m[i] = NULL;
	}
}

static int bring_up(struct scp *s)
{
	u32 loader, lsz, dram, dsz, pend;
	int ret;

	s->vlp = ioremap(VLP_PHYS, 0x1000);
	s->top = ioremap(TOP_PHYS, 0x2000);
	if (!s->vlp || !s->top)
		return -ENOMEM;
	s->infra = s->top + 0x1000;
	s->clksel = ioremap(CLKSEL_PHYS, 0x1000);
	if (!s->clksel)
		return -ENOMEM;
	/*
	 * ULPOSC selected means an earlier load started the core and finished the platform
	 * handshake: never touch its clocks again, go straight to the sensor hub.
	 */
	/* fresh from LK it reads 0x100; a running core shows 0x2xx (idle) or 0x4xx (ULPOSC) */
	if (readl(s->clksel) & 0xe00) {
		pr_info("tb375fc-scp: the sensor hub already runs (clksel 0x%x)\n", readl(s->clksel));
		if (stage < 2)
			return 0;
		s->sys = ioremap(SYS_PHYS, 0x1000);
		s->mb1 = ioremap(MBOX_PHYS, 0x2000);
		if (!s->sys || !s->mb1)
			return -ENOMEM;
		s->mb2 = s->mb1 + 0x1000;
		goto hub;
	}
	ret = clock_take(s);
	if (ret)
		return ret;
	s->tcm = ioremap(TCM_PHYS, 0x1000);
	s->sys = ioremap(SYS_PHYS, 0x1000);
	s->cfg = ioremap(CFG_PHYS, 0x1000);
	s->mb1 = ioremap(MBOX_PHYS, 0x2000);
	if (!s->tcm || !s->clksel || !s->sys || !s->cfg || !s->mb1) {
		ret = -ENOMEM;
		goto out_clock;
	}
	s->mb2 = s->mb1 + 0x1000;

	loader = readl(s->tcm + 4);
	lsz = readl(s->tcm + 8);
	dram = readl(s->tcm + 20);
	dsz = readl(s->tcm + 24);
	pend = readl(s->mb1 + MB_PEND);
	pr_info("tb375fc-scp: handoff loader 0x%x/0x%x dram 0x%x/0x%x core 0x%x pc 0x%x clksel 0x%x mbox pending 0x%x\n",
		loader, lsz, dram, dsz, readl(s->cfg + 0x70), readl(s->cfg + 0x80),
		readl(s->clksel), pend);
	if (!loader || loader == U32_MAX || lsz != 0x2000 || dram < 0xbf300000 ||
	    dram >= 0xbfe00000 || !dsz || dsz > 0xbfe00000 - dram) {
		pr_err("tb375fc-scp: no valid LK handoff, the firmware is not loaded\n");
		ret = -ENODEV;
		goto out_clock;
	}
	if (stage < 1) {
		pr_info("tb375fc-scp: stage 0 done\n");
		ret = 0;
		goto out_clock;
	}

	if (!(pend & P_READY)) {
		ret = osc_calibrate(s);
		if (ret)
			goto out_clock;
		if (sip(SIP_SCP_CTRL, CTRL_RESET_RELEASE, 0)) {
			pr_err("tb375fc-scp: reset release refused\n");
			ret = -EIO;
			goto out_clock;
		}
		pr_info("tb375fc-scp: core released from reset\n");
	} else {
		ret = osc_calibrate(s);
		if (ret)
			goto out_clock;
	}
	if (!wait_pending(s, P_READY, 3600)) {
		pr_err("tb375fc-scp: no platform READY (core 0x%x pc 0x%x pending 0x%x)\n",
		       readl(s->cfg + 0x70), readl(s->cfg + 0x80), readl(s->mb1 + MB_PEND));
		ret = -ETIMEDOUT;
		goto out_clock;
	}
	pend = readl(s->mb1 + W_READY * 4);
	ack(s, P_READY);
	if (pend != TCM_SIZE) {
		pr_err("tb375fc-scp: READY reports sram 0x%x\n", pend);
		ret = -EPROTO;
		goto out_clock;
	}
	pr_info("tb375fc-scp: platform ready\n");
	ret = logger_handoff(s);
	if (!ret)
		ret = clock_sync(s);
	clock_give_back(s);
	if (ret) {
		pr_err("tb375fc-scp: logger/clock step failed: %d\n", ret);
		return ret;
	}
	if (stage < 2)
		return 0;
hub:
	ret = hub_start(s);
	if (ret || stage < 3)
		return ret;
	if (!s->light_gain)
		pr_warn("tb375fc-scp: the list has no light sensor\n");
	return light_enable(s, true);

out_clock:
	clock_give_back(s);
	return ret;
}

static int __init scp_init(void)
{
	struct iio_dev *indio;
	int ret;

	scp = kzalloc(sizeof(*scp), GFP_KERNEL);
	if (!scp)
		return -ENOMEM;
	mutex_init(&scp->lock);
	INIT_DELAYED_WORK(&scp->poll, poll_fn);
	ret = bring_up(scp);
	if (ret || stage < 3) {
		unmap_all(scp);
		kfree(scp);
		scp = NULL;
		/* stages 0-2 are diagnostics: report and unload */
		return ret ? ret : -ECANCELED;
	}

	scp->pdev = platform_device_register_simple("tb375fc-scp", -1, NULL, 0);
	if (IS_ERR(scp->pdev)) {
		ret = PTR_ERR(scp->pdev);
		goto fail;
	}
	indio = devm_iio_device_alloc(&scp->pdev->dev, 0);
	if (!indio) {
		ret = -ENOMEM;
		goto fail_dev;
	}
	indio->name = "tb375fc-als";
	indio->info = &als_info;
	indio->channels = als_chan;
	indio->num_channels = ARRAY_SIZE(als_chan);
	indio->modes = INDIO_DIRECT_MODE;
	ret = devm_iio_device_register(&scp->pdev->dev, indio);
	if (ret)
		goto fail_dev;
	if (enable_accel && scp->accel_gain) {
		if (!accel_enable(scp, true)) {
			struct iio_dev *accel = devm_iio_device_alloc(&scp->pdev->dev, 0);

			if (accel) {
				accel->name = "tb375fc-accel";
				accel->info = &accel_info;
				accel->channels = accel_chan;
				accel->num_channels = ARRAY_SIZE(accel_chan);
				accel->modes = INDIO_DIRECT_MODE;
				if (devm_iio_device_register(&scp->pdev->dev, accel)) {
					pr_warn("tb375fc-scp: accel register failed, light only\n");
					accel_enable(scp, false);
				} else {
					pr_info("tb375fc-scp: accel sensor up (gain %u)\n",
						scp->accel_gain);
				}
			}
		} else {
			pr_warn("tb375fc-scp: could not enable accel sensor\n");
		}
	}
	if (enable_gyro && scp->gyro_gain) {
		if (!gyro_enable(scp, true)) {
			struct iio_dev *gyro = devm_iio_device_alloc(&scp->pdev->dev, 0);

			if (gyro) {
				gyro->name = "tb375fc-gyro";
				gyro->info = &gyro_info;
				gyro->channels = gyro_chan;
				gyro->num_channels = ARRAY_SIZE(gyro_chan);
				gyro->modes = INDIO_DIRECT_MODE;
				if (devm_iio_device_register(&scp->pdev->dev, gyro)) {
					pr_warn("tb375fc-scp: gyro register failed\n");
					gyro_enable(scp, false);
				} else {
					pr_info("tb375fc-scp: gyro sensor up (gain %u)\n",
						scp->gyro_gain);
				}
			}
		} else {
			pr_warn("tb375fc-scp: could not enable gyro sensor\n");
		}
	}
	scp->pm.notifier_call = pm_event;
	register_pm_notifier(&scp->pm);
	schedule_delayed_work(&scp->poll, msecs_to_jiffies(200));
	pr_info("tb375fc-scp: light sensor up (gain %u)\n", scp->light_gain);
	return 0;

fail_dev:
	platform_device_unregister(scp->pdev);
fail:
	mutex_lock(&scp->lock);
	light_enable(scp, false);
	mutex_unlock(&scp->lock);
	unmap_all(scp);
	kfree(scp);
	scp = NULL;
	return ret;
}

static void __exit scp_exit(void)
{
	if (!scp)
		return;
	unregister_pm_notifier(&scp->pm);
	cancel_delayed_work_sync(&scp->poll);
	platform_device_unregister(scp->pdev);
	mutex_lock(&scp->lock);
	if (scp->light_on)
		light_enable(scp, false);
	if (scp->accel_on)
		accel_enable(scp, false);
	if (scp->gyro_on)
		gyro_enable(scp, false);
	mutex_unlock(&scp->lock);
	/* the SCP keeps running until reboot: there is no known way to stop it */
	unmap_all(scp);
	kfree(scp);
}

module_init(scp_init);
module_exit(scp_exit);
MODULE_DESCRIPTION("TB375FC SCP sensor hub ambient light, accelerometer, and gyroscope");
MODULE_LICENSE("GPL");

