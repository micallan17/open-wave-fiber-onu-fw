// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTL8290C: BOSA-on-Board GPON/EPON laser driver and limiting amplifier
 *
 * Unlike SFF-8472 SFP modules with internal EEPROM, the RTL8290C keeps its
 * management pages (A0h at 0x50, A2h at 0x51 with paged control banks via
 * A2h[0x7f]) in volatile SRAM and relies on the host to load per-unit factory
 * calibration data (rtl8290c_dev0.data from the board's read-only hw flash
 * partition) on boot and to compute Digital Diagnostic Monitoring (DDM) values
 * from its internal Sigma-Delta ADC (SDADC) and laser bias DAC registers.
 *
 * This driver:
 *  - Verifies the RTL8290C chip ID (0x8290) and reads on-die eFuse constants.
 *  - Accepts a 4096-byte per-unit factory calibration image via the
 *    "calibration" binary sysfs attribute and performs full cold-boot
 *    initialization (A0h/A2h/LUT load, APC/ERC, TX, and RX configuration).
 *  - Exposes live, factory-calibrated temperature, supply voltage (VCC),
 *    laser bias current, TX optical power, and RX optical power via hwmon
 *    ("rtl8290c").
 *  - Drives the hardware TX_DISABLE GPIO and integrates with the Linux PON
 *    class (struct pon_optics).
 *
 * Provenance:
 *  The RTL8290C I2C paged register map, eFuse/SDADC DDM formulas, and
 *  cold-boot calibration sequence were derived from the GPL-2.0 Realtek
 *  Luna SDK rtl8290c BOSA driver published in vendor GPL source releases
 *  for RTL9601D/RTL9602C boards, re-implemented cleanly for Linux 6.18
 *  hwmon and struct pon_optics.
 */

#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pon.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

#define RTL8290C_CHIP_ID		0x8290
#define RTL8290C_CALIB_SIZE		4096
#define RTL8290C_USER_PARAM_OFF		0x780

/* A2h lower page select register */
#define RTL8290C_A2_PAGE_REG		0x7f

/* Chip identification and on-die calibration constants (page 0xff) */
#define RTL8290C_REG_CHIP_ID_HI		0x680
#define RTL8290C_REG_CHIP_ID_LO		0x681
#define RTL8290C_REG_CHIP_REV		0x684
#define RTL8290C_REG_RSSI_K_HI		0x687
#define RTL8290C_REG_MPD_K_HI		0x688
#define RTL8290C_REG_K_LO		0x689

/* eFuse indirect access registers (page 0x82) */
#define RTL8290C_REG_EFUSE_CMD		0x3da
#define RTL8290C_REG_EFUSE_CFG		0x3dd
#define RTL8290C_REG_EFUSE_EN		0x3de
#define RTL8290C_REG_EFUSE_DATA		0x3df

/* Read-only data window (page 0x80 / 0x81) */
#define RTL8290C_REG_RO_CTRL		0x2de
#define RTL8290C_REG_RO_DATA		0x305

/* Bias and modulation DAC readbacks (page 0x81) */
#define RTL8290C_REG_TX_BIAS_HI		0x302
#define RTL8290C_REG_TX_MOD_HI		0x303
#define RTL8290C_REG_TX_DAC_LO		0x304

/* Temperature calibration registers (page 0x80) */
#define RTL8290C_REG_TEMP_CAL0		0x29a
#define RTL8290C_REG_TEMP_CAL1		0x29b
#define RTL8290C_REG_TEMP_CAL2		0x29c
#define RTL8290C_REG_TEMP_CAL3		0x29d

/* Control / status registers (page 0x82) */
#define RTL8290C_REG_RESET		0x3cc
#define RTL8290C_REG_READY		0x384
#define RTL8290C_REG_PWR_STATUS		0x385
#define RTL8290C_REG_FAULT_STAT		0x39f

/* Fixed-point Kelvin offset: 273.15 * 1024 */
#define RTL8290C_KELVIN_ZERO_1024	279706

/* Default on-die calibration fallbacks */
#define RTL8290C_V0_UV			4000000U
#define RTL8290C_DEFAULT_RSSI_K		1273U
#define RTL8290C_DEFAULT_RSSI_R6400	6400U
#define RTL8290C_DEFAULT_MPD_K		2615U
#define RTL8290C_DEFAULT_MPD_R500	500U

/* SDADC channel indices (page 0x81) */
enum rtl8290c_sdadc_ch {
	SDADC_TEMP = 0,		/* 0x31d..0x31f (19-bit) */
	SDADC_VDD = 2,		/* 0x323..0x325 (22-bit) */
	SDADC_MPD = 3,		/* 0x326..0x328 (22-bit) */
	SDADC_VREF = 4,		/* 0x329..0x32b (22-bit) */
	SDADC_RSSI_RANGE = 9,	/* 0x334 (8-bit) */
	SDADC_RSSI = 10,	/* 0x335..0x337 (22-bit) */
	SDADC_GND = 16,		/* 0x347..0x349 (22-bit) */
	SDADC_MPD_GAIN = 17,	/* 0x314 bit 2 (1-bit) */
};

/* Temperature bin thresholds (-40 .. +120 C) for laser LUT lookup */
static const s32 rtl8290c_lut_temps[32] = {
	-40, -34, -28, -22, -17, -12,  -7,  -2,
	  3,   8,  13,  18,  23,  28,  33,  38,
	 43,  48,  53,  58,  63,  68,  73,  78,
	 83,  88,  93,  98, 103, 108, 114, 120,
};

struct rtl8290c_params {
	s8 temp_offset;
	u32 rssi_v0;
	u32 rssi_k;
	u32 rssi_r6400;
	s32 rx_a;
	s32 rx_b;
	s32 rx_c;
	u8 rx_shift_a;
	u8 rx_shift_b;
	u8 rx_shift_c;
	u32 mpd_v0;
	u32 mpd_k;
	u32 mpd_r500;
	u32 mpd_ibias_off;
	s32 tx_a;
	s32 tx_b;
	s32 tx_c;
	u8 tx_shift_a;
	u8 tx_shift_b;
	u8 tx_shift_c;
};

#define RTL8290C_HWMON_CACHE_MS		2000

enum rtl8290c_cache_id {
	RTL8290C_CACHE_TEMP = 0,
	RTL8290C_CACHE_VDD,
	RTL8290C_CACHE_BIAS,
	RTL8290C_CACHE_TX,
	RTL8290C_CACHE_RX,
	RTL8290C_CACHE_NR,
};

struct rtl8290c_cache_entry {
	bool valid;
	unsigned long updated;
	long val;
};

struct rtl8290c {
	struct i2c_client *client;
	struct i2c_client *a2;
	struct gpio_desc *tx_disable;
	struct pon_optics optics;
	struct mutex lock;
	struct i2c_adapter *adap;
	struct device *hwmon;
	u16 chip_id;
	u8 chip_rev;
	bool calibrated;
	struct rtl8290c_params p;
	u8 calib_buf[RTL8290C_CALIB_SIZE];
	size_t calib_len;
	struct rtl8290c_cache_entry cache[RTL8290C_CACHE_NR];
};

static void rtl8290c_lock(struct rtl8290c *rc)
{
	mutex_lock(&rc->lock);
	i2c_lock_bus(rc->client->adapter, I2C_LOCK_SEGMENT);
	rc->adap = rc->client->adapter;
}

static void rtl8290c_unlock(struct rtl8290c *rc)
{
	rc->adap = NULL;
	i2c_unlock_bus(rc->client->adapter, I2C_LOCK_SEGMENT);
	mutex_unlock(&rc->lock);
}

DEFINE_GUARD(rtl8290c, struct rtl8290c *, rtl8290c_lock(_T), rtl8290c_unlock(_T))

static int rtl8290c_smbus_read(struct rtl8290c *rc, u16 addr, u8 sub, u8 *val)
{
	union i2c_smbus_data data;
	int err;

	lockdep_assert_held(&rc->lock);
	err = __i2c_smbus_xfer(rc->adap, addr, 0, I2C_SMBUS_READ, sub,
			       I2C_SMBUS_BYTE_DATA, &data);
	if (!err)
		*val = data.byte;
	return err;
}

static int rtl8290c_smbus_write(struct rtl8290c *rc, u16 addr, u8 sub, u8 val)
{
	union i2c_smbus_data data = { .byte = val };

	lockdep_assert_held(&rc->lock);
	return __i2c_smbus_xfer(rc->adap, addr, 0, I2C_SMBUS_WRITE, sub,
				I2C_SMBUS_BYTE_DATA, &data);
}

/*
 * Map a virtual register address (0x180..0x77f) to its A2h page number and
 * register offset within A2h upper half (0x80..0xff).
 */
static int rtl8290c_vreg_to_page(u16 reg, bool write, u8 *page, u8 *sub)
{
	u16 base;

	if (reg >= 0x180 && reg < 0x200) {
		*page = 0x00;
		base = 0x180;
	} else if (reg >= 0x200 && reg < 0x280) {
		*page = 0x02;
		base = 0x200;
	} else if (reg >= 0x280 && reg < 0x300) {
		*page = 0x80;
		base = 0x280;
	} else if (reg >= 0x300 && reg < 0x380) {
		if (write)
			return -EACCES;
		*page = 0x81;
		base = 0x300;
	} else if (reg >= 0x380 && reg < 0x400) {
		*page = 0x82;
		base = 0x380;
	} else if (reg >= 0x400 && reg < 0x480) {
		*page = 0x83;
		base = 0x400;
	} else if (reg >= 0x480 && reg < 0x500) {
		*page = 0x84;
		base = 0x480;
	} else if (reg >= 0x500 && reg < 0x580) {
		*page = 0x85;
		base = 0x500;
	} else if (reg >= 0x580 && reg < 0x600) {
		*page = 0x86;
		base = 0x580;
	} else if (reg >= 0x600 && reg < 0x680) {
		*page = 0xfe;
		base = 0x600;
	} else if (reg >= 0x680 && reg < 0x700) {
		*page = 0xff;
		base = 0x680;
	} else if (reg >= 0x700 && reg < 0x780) {
		*page = 0x87;
		base = 0x700;
	} else {
		return -EINVAL;
	}

	*sub = (reg - base) + 0x80;
	return 0;
}

static int rtl8290c_read(struct rtl8290c *rc, u16 reg, u8 *val)
{
	u16 a0 = rc->client->addr;
	u16 a2 = a0 + 1;
	u8 page, sub;
	int err;

	if (reg < 0x100)
		return rtl8290c_smbus_read(rc, a0, reg, val);
	if (reg < 0x180)
		return rtl8290c_smbus_read(rc, a2, reg - 0x100, val);

	err = rtl8290c_vreg_to_page(reg, false, &page, &sub);
	if (err)
		return err;

	err = rtl8290c_smbus_write(rc, a2, RTL8290C_A2_PAGE_REG, page);
	if (err)
		return err;

	return rtl8290c_smbus_read(rc, a2, sub, val);
}

static int rtl8290c_write(struct rtl8290c *rc, u16 reg, u8 val)
{
	u16 a0 = rc->client->addr;
	u16 a2 = a0 + 1;
	u8 page, sub;
	int err;

	if (reg < 0x100)
		return rtl8290c_smbus_write(rc, a0, reg, val);
	if (reg < 0x180)
		return rtl8290c_smbus_write(rc, a2, reg - 0x100, val);

	err = rtl8290c_vreg_to_page(reg, true, &page, &sub);
	if (err)
		return err;

	err = rtl8290c_smbus_write(rc, a2, RTL8290C_A2_PAGE_REG, page);
	if (err)
		return err;

	return rtl8290c_smbus_write(rc, a2, sub, val);
}

static int rtl8290c_read_bits(struct rtl8290c *rc, u16 reg, u8 mask, u8 *val)
{
	unsigned int shift = __ffs(mask);
	u8 raw;
	int err;

	err = rtl8290c_read(rc, reg, &raw);
	if (!err)
		*val = (raw & mask) >> shift;
	return err;
}

static int rtl8290c_write_bits(struct rtl8290c *rc, u16 reg, u8 mask, u8 val)
{
	unsigned int shift = __ffs(mask);
	u8 raw;
	int err;

	err = rtl8290c_read(rc, reg, &raw);
	if (err)
		return err;
	raw = (raw & ~mask) | (((u8)(val << shift)) & mask);
	return rtl8290c_write(rc, reg, raw);
}

static int rtl8290c_write_bit(struct rtl8290c *rc, u16 reg, unsigned int bit,
			      bool set)
{
	return rtl8290c_write_bits(rc, reg, BIT(bit), set ? 1 : 0);
}

static int rtl8290c_efuse_read(struct rtl8290c *rc, u8 addr, u8 *val)
{
	u8 status;
	int i, err;

	if (addr >= 40)
		return -EINVAL;

	err = rtl8290c_write(rc, RTL8290C_REG_EFUSE_CFG, 39) ?:
	      rtl8290c_write(rc, RTL8290C_REG_EFUSE_EN, 1) ?:
	      rtl8290c_write(rc, RTL8290C_REG_EFUSE_CMD, 0x80 | addr);
	if (err)
		return err;

	for (i = 0; i < 1000; i++) {
		err = rtl8290c_read(rc, RTL8290C_REG_EFUSE_CMD, &status);
		if (err)
			return err;
		if (!(status & 0x80))
			break;
		udelay(5);
	}
	if (status & 0x80)
		return -ETIMEDOUT;

	err = rtl8290c_read(rc, RTL8290C_REG_EFUSE_DATA, val);
	if (err)
		return err;

	return rtl8290c_write(rc, RTL8290C_REG_EFUSE_EN, 0);
}

static int rtl8290c_rodata_read(struct rtl8290c *rc, u8 bank, u8 idx, u8 *val)
{
	return rtl8290c_write_bit(rc, RTL8290C_REG_RO_CTRL, 3, bank != 0) ?:
	       rtl8290c_write_bits(rc, RTL8290C_REG_RO_CTRL, 0xf0, idx) ?:
	       rtl8290c_read(rc, RTL8290C_REG_RO_DATA, val);
}

static int rtl8290c_sdadc_read(struct rtl8290c *rc, enum rtl8290c_sdadc_ch ch,
			       u32 *code)
{
	u8 r0, r1, r2;
	u16 base;
	int err;

	switch (ch) {
	case SDADC_TEMP:
		err = rtl8290c_read(rc, 0x31d, &r0) ?:
		      rtl8290c_read(rc, 0x31e, &r1) ?:
		      rtl8290c_read(rc, 0x31f, &r2);
		if (!err)
			*code = ((u32)r0 << 11) | ((u32)r1 << 3) | ((r2 & 0xe0) >> 5);
		return err;

	case SDADC_RSSI_RANGE:
		err = rtl8290c_read(rc, 0x334, &r0);
		if (!err)
			*code = r0;
		return err;

	case SDADC_MPD_GAIN:
		err = rtl8290c_read(rc, 0x314, &r0);
		if (!err)
			*code = (r0 & 0x04) >> 2;
		return err;

	case SDADC_VDD:
		base = 0x323;
		break;
	case SDADC_MPD:
		base = 0x326;
		break;
	case SDADC_VREF:
		base = 0x329;
		break;
	case SDADC_RSSI:
		base = 0x335;
		break;
	case SDADC_GND:
		base = 0x347;
		break;
	default:
		return -EINVAL;
	}

	err = rtl8290c_read(rc, base, &r0) ?:
	      rtl8290c_read(rc, base + 1, &r1) ?:
	      rtl8290c_read(rc, base + 2, &r2);
	if (!err)
		*code = ((u32)r0 << 14) | ((u32)r1 << 6) | (r2 >> 2);
	return err;
}

/*
 * Hardware measurement routines (called under rtl8290c_lock)
 */

static int rtl8290c_read_temp_k1024(struct rtl8290c *rc, s32 *temp_k1024)
{
	u8 c0, c1, c2, c3;
	u32 raw, cal;
	int err;

	err = rtl8290c_sdadc_read(rc, SDADC_TEMP, &raw) ?:
	      rtl8290c_read_bits(rc, RTL8290C_REG_TEMP_CAL0, 0x07, &c0) ?:
	      rtl8290c_read(rc, RTL8290C_REG_TEMP_CAL1, &c1) ?:
	      rtl8290c_read(rc, RTL8290C_REG_TEMP_CAL2, &c2) ?:
	      rtl8290c_read_bits(rc, RTL8290C_REG_TEMP_CAL3, 0xe0, &c3);
	if (err)
		return err;

	cal = ((u32)c0 << 19) | ((u32)c1 << 11) | ((u32)c2 << 3) | c3;
	if (cal)
		*temp_k1024 = sign_extend32(raw, 18) + RTL8290C_KELVIN_ZERO_1024;
	else
		*temp_k1024 = raw & 0x7ffff;
	return 0;
}

static int rtl8290c_read_temp_mc(struct rtl8290c *rc, long *temp_mc)
{
	s32 k1024, c1024;
	int err;

	err = rtl8290c_read_temp_k1024(rc, &k1024);
	if (err)
		return err;

	c1024 = k1024 - RTL8290C_KELVIN_ZERO_1024;
	*temp_mc = (long)div_s64((s64)c1024 * 1000LL, 1024) -
		   (long)rc->p.temp_offset * 1000L;
	return 0;
}

static int rtl8290c_read_vdd_mv(struct rtl8290c *rc, long *vdd_mv)
{
	u32 vdd, gnd, vref;
	u64 half_uv;
	int err;

	err = rtl8290c_sdadc_read(rc, SDADC_VDD, &vdd) ?:
	      rtl8290c_sdadc_read(rc, SDADC_GND, &gnd) ?:
	      rtl8290c_sdadc_read(rc, SDADC_VREF, &vref);
	if (err)
		return err;

	if (vref <= gnd || vdd <= gnd)
		return -ENODATA;

	/* Ratio against internal 1.2V bandgap reference, times 2x divider */
	half_uv = div_u64((u64)(vdd - gnd) * 1200000ULL, vref - gnd);
	*vdd_mv = DIV_ROUND_CLOSEST_ULL(half_uv * 2ULL, 1000U);
	return 0;
}

static int rtl8290c_read_bias_ua(struct rtl8290c *rc, u32 *bias_ua)
{
	u8 hi, lo;
	u32 code;
	int err;

	err = rtl8290c_read_bits(rc, RTL8290C_REG_TX_BIAS_HI, 0x7f, &hi) ?:
	      rtl8290c_read_bits(rc, RTL8290C_REG_TX_DAC_LO, 0xf0, &lo);
	if (err)
		return err;

	code = (((u32)hi << 4) | lo) & 0x7ff;
	*bias_ua = (code * 100000U) >> 11;
	return 0;
}

static void rtl8290c_scale_u32(u32 val, u32 *scaled, u32 *shift)
{
	int msb;

	if (val < 0x10000U) {
		*scaled = val;
		*shift = 0;
		return;
	}
	msb = fls(val) - 1;
	*shift = msb - 15;
	*scaled = (val >> *shift) & 0xffffU;
}

static int rtl8290c_read_rssi_current(struct rtl8290c *rc, u32 *i_rssi)
{
	u32 range, code, k_ratio;
	s32 term1, term2, off, res;
	int s, shift_off, shift_cur, err;

	err = rtl8290c_sdadc_read(rc, SDADC_RSSI_RANGE, &range) ?:
	      rtl8290c_sdadc_read(rc, SDADC_RSSI, &code);
	if (err)
		return err;

	if (!rc->p.rssi_r6400)
		return -ENODATA;

	k_ratio = rc->p.rssi_v0 / rc->p.rssi_r6400;
	term1 = (s32)(k_ratio * (code >> 10));
	term2 = (s32)(k_ratio * (rc->p.rssi_k & 0x3fffffU));

	s = ((int)range - 2) * 2;
	shift_off = s - 5;
	shift_cur = s + 7;

	off = shift_off >= 0 ? (200 >> shift_off) : (200 << -shift_off);
	if (shift_cur >= 0) {
		term1 >>= shift_cur;
		term2 >>= shift_cur;
	} else {
		term1 <<= -shift_cur;
		term2 <<= -shift_cur;
	}

	res = term1 - term2 + off;
	*i_rssi = res > 0 ? (u32)res : 0;
	return 0;
}

static int rtl8290c_read_rx_power_uw(struct rtl8290c *rc, long *rx_uw)
{
	const unsigned int samples = 4;
	u32 sum = 0, i_avg, scaled, sh;
	s64 t_a = 0, t_b = 0, t_c = 0, total, pwr_0p1uw;
	int sh_a, sh_b;
	unsigned int i;
	int err;

	if (!rc->p.rx_b) {
		*rx_uw = 0;
		return 0;
	}

	for (i = 0; i < samples; i++) {
		u32 cur;

		err = rtl8290c_read_rssi_current(rc, &cur);
		if (err)
			return err;
		sum += cur;
	}
	i_avg = (sum + samples / 2) / samples;
	if (!i_avg) {
		*rx_uw = 0;
		return 0;
	}

	rtl8290c_scale_u32(i_avg, &scaled, &sh);

	sh_a = (int)rc->p.rx_shift_a - (int)(2 * sh);
	if (rc->p.rx_a && sh_a >= 0 && sh_a < 31)
		t_a = div_s64((s64)scaled * (s64)scaled * (s64)rc->p.rx_a,
			      1LL << sh_a);

	sh_b = (int)rc->p.rx_shift_b - (int)sh;
	if (sh_b >= 0 && sh_b < 31)
		t_b = div_s64((s64)scaled * (s64)rc->p.rx_b, 1LL << sh_b);
	else if (sh_b < 0 && -sh_b < 31)
		t_b = ((s64)scaled * (s64)rc->p.rx_b) << (-sh_b);

	if (rc->p.rx_shift_c < 31)
		t_c = div_s64((s64)rc->p.rx_c, 1LL << rc->p.rx_shift_c);

	total = t_a + t_b + t_c;
	pwr_0p1uw = div_s64(total + 5, 10);
	if (pwr_0p1uw < 0)
		pwr_0p1uw = 0;

	/* Convert 0.1 uW to uW */
	*rx_uw = (long)DIV_ROUND_CLOSEST_ULL((u64)pwr_0p1uw, 10U);
	return 0;
}

static int rtl8290c_read_mpd_current(struct rtl8290c *rc, u32 *i_mpd)
{
	u32 gain, code, k_ratio;
	s32 term1, term2, off, res;
	int sel, shift_off, shift_cur, err;

	err = rtl8290c_sdadc_read(rc, SDADC_MPD_GAIN, &gain) ?:
	      rtl8290c_sdadc_read(rc, SDADC_MPD, &code);
	if (err)
		return err;

	if (!code || !rc->p.mpd_r500) {
		*i_mpd = 0;
		return 0;
	}

	sel = gain ? 0 : 2;
	shift_off = 5 - sel;
	shift_cur = sel + 7;

	k_ratio = rc->p.mpd_v0 / rc->p.mpd_r500;
	term1 = ((s32)(k_ratio * (code >> 10))) >> shift_cur;
	term2 = ((s32)(k_ratio * (rc->p.mpd_k & 0x3fffffU))) >> shift_cur;
	off = (s32)(rc->p.mpd_ibias_off << shift_off);

	res = off + term1 - term2;
	*i_mpd = res > 0 ? (u32)res : 0;
	return 0;
}

static int rtl8290c_read_tx_power_uw(struct rtl8290c *rc, long *tx_uw)
{
	const unsigned int samples = 2;
	u32 sum = 0, i_avg, scaled, sh;
	s64 t_a = 0, t_b = 0, total, pwr_0p1uw;
	int sh_a;
	unsigned int i;
	int err;

	if (!rc->p.tx_a) {
		*tx_uw = 0;
		return 0;
	}

	for (i = 0; i < samples; i++) {
		u32 cur;

		err = rtl8290c_read_mpd_current(rc, &cur);
		if (err)
			return err;
		sum += cur;
	}
	i_avg = sum / samples;
	if (!i_avg) {
		*tx_uw = 0;
		return 0;
	}

	rtl8290c_scale_u32(i_avg, &scaled, &sh);

	sh_a = (int)rc->p.tx_shift_a - (int)sh;
	if (sh_a >= 0 && sh_a < 31)
		t_a = div_s64((s64)scaled * (s64)rc->p.tx_a, 1LL << sh_a);
	else if (sh_a < 0 && -sh_a < 31)
		t_a = ((s64)scaled * (s64)rc->p.tx_a) << (-sh_a);

	if (rc->p.tx_shift_b < 31)
		t_b = div_s64((s64)rc->p.tx_b, 1LL << rc->p.tx_shift_b);

	total = t_a + t_b;
	pwr_0p1uw = div_s64(total + 5, 10);
	if (pwr_0p1uw < 0)
		pwr_0p1uw = 0;

	/* Convert 0.1 uW to uW */
	*tx_uw = (long)DIV_ROUND_CLOSEST_ULL((u64)pwr_0p1uw, 10U);
	return 0;
}

/*
 * On-die constants & cold-boot initialization from rtl8290c_dev0.data
 */

static int rtl8290c_load_ondie_params(struct rtl8290c *rc)
{
	u8 r_hi, r_lo, e18, e19, e33, e34;
	u32 val;
	s32 r6400, r500;
	int err;

	rc->p.rssi_v0 = RTL8290C_V0_UV;
	rc->p.mpd_v0 = RTL8290C_V0_UV;

	err = rtl8290c_read(rc, RTL8290C_REG_RSSI_K_HI, &r_hi) ?:
	      rtl8290c_read_bits(rc, RTL8290C_REG_K_LO, 0xf0, &r_lo);
	if (err)
		return err;
	val = ((u32)r_hi << 4) | (r_lo & 0x0f);
	rc->p.rssi_k = val ? val : RTL8290C_DEFAULT_RSSI_K;

	err = rtl8290c_efuse_read(rc, 18, &e18) ?:
	      rtl8290c_efuse_read(rc, 19, &e19);
	if (err)
		return err;
	r6400 = sign_extend32(((u32)e18 << 4) | ((e19 & 0xf0) >> 4), 11) + 6400;
	rc->p.rssi_r6400 = r6400 > 0 ? (u32)r6400 : RTL8290C_DEFAULT_RSSI_R6400;

	err = rtl8290c_efuse_read(rc, 34, &e34);
	if (err)
		return err;
	rc->p.mpd_ibias_off = (e34 & 0x40) ? 150 : 250;

	err = rtl8290c_read(rc, RTL8290C_REG_MPD_K_HI, &r_hi) ?:
	      rtl8290c_read_bits(rc, RTL8290C_REG_K_LO, 0x0f, &r_lo);
	if (err)
		return err;
	val = ((u32)r_hi << 4) | (r_lo & 0x0f);
	rc->p.mpd_k = val ? val : RTL8290C_DEFAULT_MPD_K;

	err = rtl8290c_efuse_read(rc, 33, &e33);
	if (err)
		return err;
	r500 = (s32)(s8)e33 + 500;
	rc->p.mpd_r500 = r500 > 0 ? (u32)r500 : RTL8290C_DEFAULT_MPD_R500;

	return 0;
}

static int rtl8290c_set_ibias_init(struct rtl8290c *rc, u16 code)
{
	code &= 0x7ff;
	return rtl8290c_write_bit(rc, 0x2ca, 7, false) ?:
	       rtl8290c_write_bits(rc, 0x2c7, 0x7f, (code >> 4) & 0x7f) ?:
	       rtl8290c_write_bits(rc, 0x2c9, 0xf0, code & 0x0f) ?:
	       rtl8290c_write_bit(rc, 0x2ca, 7, true);
}

static int rtl8290c_set_imod_init(struct rtl8290c *rc, u16 code)
{
	code &= 0x7ff;
	return rtl8290c_write_bit(rc, 0x2ca, 7, false) ?:
	       rtl8290c_write_bits(rc, 0x2c8, 0x7f, (code >> 4) & 0x7f) ?:
	       rtl8290c_write_bits(rc, 0x2c9, 0x0f, code & 0x0f) ?:
	       rtl8290c_write_bit(rc, 0x2ca, 7, true);
}

static int rtl8290c_set_erc_comp(struct rtl8290c *rc, u8 comp)
{
	u8 mag_reg, sign_reg, encoded;
	s32 val;
	int err;

	if (comp < 1 || comp > 3)
		return 0;

	err = rtl8290c_rodata_read(rc, 1, 8, &mag_reg) ?:
	      rtl8290c_rodata_read(rc, 1, 10, &sign_reg);
	if (err)
		return err;

	val = mag_reg & 0x7f;
	if (!(sign_reg & 0x01))
		val = -val;
	val -= (s32)comp * 15;
	if (val < -127)
		val = -127;

	encoded = (u8)(val < 0 ? -val : val);
	if (val > 0)
		encoded |= 0x80;

	return rtl8290c_write_bit(rc, 0x2d4, 5, false) ?:
	       rtl8290c_write(rc, 0x2d3, encoded) ?:
	       rtl8290c_write_bit(rc, 0x2d4, 5, true);
}

static int rtl8290c_laser_lut_default_load(struct rtl8290c *rc)
{
	s32 temp_k1024, temp_c;
	u8 bh, bl, mh, ml;
	u16 bias_code, mod_code;
	int idx, err;

	err = rtl8290c_read_temp_k1024(rc, &temp_k1024);
	if (err)
		return err;
	temp_c = (temp_k1024 / 1024) - 263;

	for (idx = 0; idx < 31; idx++) {
		if (temp_c <= rtl8290c_lut_temps[idx])
			break;
	}

	err = rtl8290c_read(rc, 0x400 + idx * 2, &bh) ?:
	      rtl8290c_read(rc, 0x400 + idx * 2 + 1, &bl) ?:
	      rtl8290c_read(rc, 0x440 + idx * 2, &mh) ?:
	      rtl8290c_read(rc, 0x440 + idx * 2 + 1, &ml);
	if (err)
		return err;

	bias_code = (((u16)bh << 4) | (bl & 0x0f)) & 0x7ff;
	mod_code = (((u16)mh << 4) | (ml & 0x0f)) & 0x7ff;

	return rtl8290c_set_ibias_init(rc, bias_code) ?:
	       rtl8290c_set_imod_init(rc, mod_code);
}

static bool rtl8290c_region_blank(const u8 *buf, size_t len)
{
	u8 first = buf[0];
	size_t i;

	if (first != 0x00 && first != 0xff)
		return false;
	for (i = 1; i < len; i++) {
		if (buf[i] != first)
			return false;
	}
	return true;
}

static int rtl8290c_validate_calibration(struct device *dev, const u8 *buf)
{
	const u8 *u = buf + RTL8290C_USER_PARAM_OFF;

	/*
	 * Require populated A0h and user-parameter regions (reject erased or
	 * zeroed hw flash). Note: the 0x400..0x47f open-loop LUT is legitimately
	 * all-zero on closed-loop APC/ERC boards such as Ubiquiti Wave Fiber.
	 */
	if (rtl8290c_region_blank(buf, 0x100) ||
	    rtl8290c_region_blank(u, 0x80)) {
		dev_err(dev, "calibration image has blank A0h or user-param region\n");
		return -EINVAL;
	}
	if (u[110] > 31 || u[111] > 31 || u[112] > 31 ||
	    u[119] > 31 || u[120] > 31 || u[121] > 31) {
		dev_err(dev, "calibration DDM shift out of range (rx=%u/%u/%u tx=%u/%u/%u)\n",
			u[110], u[111], u[112], u[119], u[120], u[121]);
		return -EINVAL;
	}
	return 0;
}

static int rtl8290c_apply_calibration(struct rtl8290c *rc, const u8 *buf)
{
	const u8 *u = buf + RTL8290C_USER_PARAM_OFF;
	struct device *dev = &rc->client->dev;
	u8 val, pwr_stat, fault;
	int i, err;

	err = rtl8290c_validate_calibration(dev, buf);
	if (err)
		return err;

	rc->calibrated = false;

	/* 1. Soft reset and settle */
	err = rtl8290c_write_bit(rc, RTL8290C_REG_RESET, 0, true);
	if (err)
		return err;
	msleep(20);

	/* 2. Load A0h (0x000..0x0ff), A2h lower (0x100..0x17e), Laser LUT (0x400..0x47f) */
	for (i = 0; i < 0x100; i++) {
		err = rtl8290c_write(rc, i, buf[i]);
		if (err)
			return err;
	}
	for (i = 0x100; i < 0x17f; i++) {
		err = rtl8290c_write(rc, i, buf[i]);
		if (err)
			return err;
	}
	for (i = 0x400; i < 0x480; i++) {
		err = rtl8290c_write(rc, i, buf[i]);
		if (err)
			return err;
	}

	/* 3. Enable TX latch & clear interrupt masks */
	err = rtl8290c_write_bit(rc, 0x2e4, 6, true) ?:
	      rtl8290c_write_bits(rc, 0x38a, 0x30, buf[0x7cf] & 0x03) ?:
	      rtl8290c_write(rc, 0x38d, 0) ?:
	      rtl8290c_write(rc, 0x38e, 0);
	if (err)
		return err;

	/* 4. Wait for power-on status (0x385[7:5] == 0xc0) */
	pwr_stat = 0;
	for (i = 0; i < 200; i++) {
		err = rtl8290c_read(rc, RTL8290C_REG_PWR_STATUS, &pwr_stat);
		if (err)
			return err;
		if ((pwr_stat & 0xe0) == 0xc0)
			break;
		usleep_range(500, 1000);
	}
	if ((pwr_stat & 0xe0) != 0xc0) {
		dev_warn(dev, "power-on status not ready (0x385=0x%02x)\n", pwr_stat);
		return -ETIMEDOUT;
	}

	/* 5. Kick init FSM and wait for ready bit (0x384 bit 2) */
	err = rtl8290c_write_bit(rc, 0x3bb, 0, true);
	if (err)
		return err;
	val = 0;
	for (i = 0; i < 200; i++) {
		err = rtl8290c_read_bits(rc, RTL8290C_REG_READY, BIT(2), &val);
		if (err)
			return err;
		if (val)
			break;
		usleep_range(1000, 2000);
	}
	if (!val)
		dev_warn(dev, "ready bit did not assert in time\n");

	/* 6. APC / ERC initialization (GPON mode) */
	err = rtl8290c_write_bit(rc, 0x3e8, 1, true) ?:
	      rtl8290c_write(rc, 0x2c0, 0xff) ?:
	      rtl8290c_write(rc, 0x2c1, 0xff) ?:
	      rtl8290c_write_bit(rc, 0x2de, 2, true) ?:
	      rtl8290c_write(rc, 0x380, 1);
	if (err)
		return err;
	usleep_range(10000, 12000);

	err = rtl8290c_write_bit(rc, 0x2d2, 4, u[55] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2cf, 0x07, u[56]) ?:
	      rtl8290c_write_bits(rc, 0x2cb, 0xff, u[17]) ?:
	      rtl8290c_write_bits(rc, 0x2cc, 0xf0, u[18]) ?:
	      rtl8290c_write_bits(rc, 0x2cc, 0x0c, u[33]) ?:
	      rtl8290c_write_bits(rc, 0x2cc, 0x03, u[34]) ?:
	      rtl8290c_write_bits(rc, 0x2c3, 0xe0, u[21]) ?:
	      /* APC calibration */
	      rtl8290c_write_bit(rc, 0x2dc, 6, false) ?:
	      rtl8290c_write_bit(rc, 0x2dc, 7, u[24] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2d4, 7, true) ?:
	      rtl8290c_write_bit(rc, 0x2d2, 3, false) ?:
	      rtl8290c_write_bit(rc, 0x2d2, 3, true) ?:
	      rtl8290c_set_erc_comp(rc, u[122]) ?:
	      /* APD LUT & TX LUT enables */
	      rtl8290c_write_bit(rc, 0x396, 3, u[123] != 0) ?:
	      (!u[123] ? rtl8290c_write_bit(rc, 0x396, 0, true) : 0) ?:
	      rtl8290c_write_bit(rc, 0x396, 2, u[124] != 0) ?:
	      rtl8290c_write_bit(rc, 0x396, 1, u[124] == 0);
	if (err)
		return err;

	if (u[2] == 1)
		err = rtl8290c_laser_lut_default_load(rc);
	else
		err = rtl8290c_set_ibias_init(rc, u[14]) ?:
		      rtl8290c_set_imod_init(rc, u[15]);
	if (err)
		return err;

	err = rtl8290c_write_bits(rc, 0x2d2, 0xe0, u[16]) ?:
	      rtl8290c_write_bits(rc, 0x2cf, 0xe0, u[12]) ?:
	      rtl8290c_write_bits(rc, 0x2ce, 0x03, u[13]) ?:
	      rtl8290c_write_bits(rc, 0x2d0, 0xe0, u[22]) ?:
	      rtl8290c_write_bits(rc, 0x2d0, 0x1c, u[23]) ?:
	      rtl8290c_write_bits(rc, 0x2cd, 0xf8, u[19]) ?:
	      rtl8290c_write_bits(rc, 0x2cd, 0x07, u[20]) ?:
	      rtl8290c_write_bit(rc, 0x2d2, 2, u[48] != 0) ?:
	      /* Mod/Bias safety ceilings (latched via 0x2db bits 3/1/0) */
	      rtl8290c_write_bit(rc, 0x2db, 3, false) ?:
	      rtl8290c_write(rc, 0x2d7, u[27]) ?:
	      rtl8290c_write_bit(rc, 0x2db, 3, true) ?:
	      rtl8290c_write_bit(rc, 0x2db, 1, false) ?:
	      rtl8290c_write(rc, 0x2d9, u[29]) ?:
	      rtl8290c_write_bit(rc, 0x2db, 1, true) ?:
	      rtl8290c_write_bit(rc, 0x2db, 0, false) ?:
	      rtl8290c_write(rc, 0x2da, u[31]) ?:
	      rtl8290c_write_bit(rc, 0x2db, 0, true) ?:
	      rtl8290c_write_bit(rc, 0x2db, 7, u[28] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2db, 5, u[30] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2db, 4, u[32] != 0) ?:
	      rtl8290c_write(rc, 0x2ea, u[26]) ?:
	      rtl8290c_write_bit(rc, 0x2e9, 0, u[25] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2e5, 4, true) ?:
	      rtl8290c_read_bits(rc, 0x301, 0x30, &val) ?:
	      rtl8290c_write_bits(rc, 0x2e7, 0xc0, val);
	if (err)
		return err;

	/* 7. TX path initialization */
	err = rtl8290c_write_bits(rc, 0x2bd, 0x0c, 3) ?:
	      rtl8290c_write_bits(rc, 0x2bd, 0x70, 6) ?:
	      rtl8290c_write_bit(rc, 0x2bd, 7, true) ?:
	      rtl8290c_write(rc, 0x3e8, 10) ?:
	      rtl8290c_write_bit(rc, 0x2e3, 5, u[10] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2e3, 4, u[11] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2e3, 0xc0, u[6]) ?:
	      rtl8290c_write_bit(rc, 0x2e9, 1, u[125] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2c4, 0x03, u[126]);
	if (err)
		return err;

	for (i = 0; i < 8; i++) {
		err = rtl8290c_write(rc, 0x71b + i, u[127 + i]);
		if (err)
			return err;
	}

	err = rtl8290c_write_bits(rc, 0x2b2, 0x07, u[135]) ?:
	      rtl8290c_write_bits(rc, 0x2ec, 0x07, u[136]) ?:
	      rtl8290c_write_bit(rc, 0x2e6, 7, u[4] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2e6, 0x7e, u[5]) ?:
	      rtl8290c_write_bit(rc, 0x2e9, 7, u[7] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2e9, 6, u[8] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2e9, 0x3c, u[9]) ?:
	      rtl8290c_write_bit(rc, 0x2e4, 6, false);
	if (err)
		return err;

	/* 8. RX path and LOS/TX_DIS pin initialization */
	err = rtl8290c_write_bit(rc, 0x2ac, 6, u[52] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2ac, 0x30, u[53]) ?:
	      rtl8290c_write_bit(rc, 0x2ac, 7, u[54] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2b0, 6, u[67] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2b0, 7, u[68] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2b2, 0xe0, u[61]) ?:
	      rtl8290c_write_bit(rc, 0x2b0, 1, u[62] != 0) ?:
	      rtl8290c_write_bits(rc, 0x2b1, 0x7f, u[60]) ?:
	      rtl8290c_write_bit(rc, 0x2b0, 4, u[69] != 0) ?:
	      rtl8290c_write_bit(rc, 0x2b0, 3, u[70] != 0) ?:
	      rtl8290c_write_bits(rc, 0x38b, 0xc0, u[63]) ?:
	      rtl8290c_write_bit(rc, 0x3c8, 0, u[64] != 0) ?:
	      rtl8290c_write_bit(rc, 0x3c8, 1, u[65] != 0) ?:
	      rtl8290c_write_bit(rc, 0x398, 0, u[71] != 0) ?:
	      rtl8290c_write_bits(rc, 0x386, 0xe0, u[59]) ?:
	      rtl8290c_write_bit(rc, 0x388, 7, u[58] != 0) ?:
	      rtl8290c_write_bit(rc, 0x388, 6, u[72] != 0) ?:
	      rtl8290c_write_bit(rc, 0x38b, 0, u[73] != 0) ?:
	      /* txDisPinEn is active-low in 0x3c8 bit 4 */
	      rtl8290c_write_bit(rc, 0x3c8, 4, u[57] == 0);
	if (err)
		return err;

	/* 9. Finalize runtime enables and check fault status */
	err = rtl8290c_write_bits(rc, 0x292, 0x03, 2) ?:
	      rtl8290c_write(rc, 0x2eb, 0xf8) ?:
	      rtl8290c_write(rc, 0x399, 0) ?:
	      rtl8290c_write(rc, 0x39a, 0) ?:
	      rtl8290c_read(rc, RTL8290C_REG_FAULT_STAT, &fault);
	if (err)
		return err;

	if (fault) {
		err = rtl8290c_read(rc, RTL8290C_REG_PWR_STATUS, &pwr_stat);
		if (!err && (pwr_stat & 0x10))
			rtl8290c_write_bit(rc, 0x3e8, 3, u[1] != 0);
	}

	/* 10. Apply user calibration parameters */
	if (u[87] & 0x3f) {
		err = rtl8290c_write(rc, 0x397, u[87]);
		if (err)
			return err;
	}
	err = rtl8290c_write(rc, 0x3a5, u[137]);
	if (err)
		return err;

	rc->p.temp_offset = (s8)u[86];
	rc->p.rx_a = (s16)get_unaligned_be16(u + 104);
	rc->p.rx_b = (s16)get_unaligned_be16(u + 106);
	rc->p.rx_c = (s16)get_unaligned_be16(u + 108);
	rc->p.rx_shift_a = u[110];
	rc->p.rx_shift_b = u[111];
	rc->p.rx_shift_c = u[112];
	rc->p.tx_a = (s16)get_unaligned_be16(u + 113);
	rc->p.tx_b = (s16)get_unaligned_be16(u + 115);
	rc->p.tx_c = (s16)get_unaligned_be16(u + 117);
	rc->p.tx_shift_a = u[119];
	rc->p.tx_shift_b = u[120];
	rc->p.tx_shift_c = u[121];

	err = rtl8290c_load_ondie_params(rc);
	if (err)
		return err;

	rc->calibrated = true;
	dev_info(dev,
		 "initialized from factory calibration (chip 0x%04x rev 0x%02x, rssi_k=%u r6400=%u mpd_k=%u r500=%u, rx=[%d,%d,%d]>>[%u,%u,%u] tx=[%d,%d]>>[%u,%u])\n",
		 rc->chip_id, rc->chip_rev,
		 rc->p.rssi_k, rc->p.rssi_r6400, rc->p.mpd_k, rc->p.mpd_r500,
		 rc->p.rx_a, rc->p.rx_b, rc->p.rx_c,
		 rc->p.rx_shift_a, rc->p.rx_shift_b, rc->p.rx_shift_c,
		 rc->p.tx_a, rc->p.tx_b, rc->p.tx_shift_a, rc->p.tx_shift_b);
	return 0;
}

/*
 * Sysfs binary attribute for loading per-unit rtl8290c_dev0.data at boot
 */

static ssize_t rtl8290c_calibration_write(struct file *filp, struct kobject *kobj,
					  const struct bin_attribute *attr,
					  char *buf, loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct rtl8290c *rc = dev_get_drvdata(dev);
	int err;

	if (off < 0 || off + count > RTL8290C_CALIB_SIZE)
		return -EINVAL;

	guard(rtl8290c)(rc);
	if (off == 0)
		rc->calib_len = 0;
	memcpy(rc->calib_buf + off, buf, count);
	if (off + count > rc->calib_len)
		rc->calib_len = off + count;

	if (rc->calib_len == RTL8290C_CALIB_SIZE) {
		err = rtl8290c_apply_calibration(rc, rc->calib_buf);
		if (err)
			return err;
	}
	return count;
}

static const struct bin_attribute rtl8290c_calib_attr = {
	.attr = {
		.name = "calibration",
		.mode = 0200,
	},
	.size = RTL8290C_CALIB_SIZE,
	.write = rtl8290c_calibration_write,
};

/*
 * hwmon interface
 */

#if IS_ENABLED(CONFIG_HWMON)

/*
 * ITU-T G.984.2 Class B+ optical alarm thresholds (hwmon units: mdegC, mV,
 * mA, uW). The RTL8290C's volatile A2h SRAM does not carry an SFF-8472
 * threshold table, so expose conservative Class B+ alarm limits for OMCI
 * ANI-G policy checks (when the OLT leaves thresholds at 0xFF).
 */
#define RTL8290C_TEMP_LCRIT_MC		(-40000)
#define RTL8290C_TEMP_CRIT_MC		85000
#define RTL8290C_VCC_LCRIT_MV		2970
#define RTL8290C_VCC_CRIT_MV		3630
#define RTL8290C_BIAS_CRIT_MA		80
#define RTL8290C_TX_LCRIT_UW		708	/* -1.5 dBm (Class B+ min +0.5 dBm) */
#define RTL8290C_TX_CRIT_UW		5012	/* +7.0 dBm (Class B+ max +5.0 dBm) */
#define RTL8290C_RX_LCRIT_UW		1	/* -30.0 dBm (Class B+ sens -28 dBm) */
#define RTL8290C_RX_CRIT_UW		251	/* -6.0 dBm (Class B+ ovld -8 dBm) */

static int rtl8290c_read_cached(struct rtl8290c *rc, enum rtl8290c_cache_id id,
				long *val)
{
	struct rtl8290c_cache_entry *e = &rc->cache[id];
	u32 bias_ua;
	long v = 0;
	int err;

	guard(rtl8290c)(rc);

	if (e->valid &&
	    time_before(jiffies,
			e->updated + msecs_to_jiffies(RTL8290C_HWMON_CACHE_MS))) {
		*val = e->val;
		return 0;
	}

	switch (id) {
	case RTL8290C_CACHE_TEMP:
		err = rtl8290c_read_temp_mc(rc, &v);
		break;
	case RTL8290C_CACHE_VDD:
		err = rtl8290c_read_vdd_mv(rc, &v);
		break;
	case RTL8290C_CACHE_BIAS:
		err = rtl8290c_read_bias_ua(rc, &bias_ua);
		if (!err)
			v = DIV_ROUND_CLOSEST(bias_ua, 1000U);
		break;
	case RTL8290C_CACHE_TX:
		err = rtl8290c_read_tx_power_uw(rc, &v);
		break;
	case RTL8290C_CACHE_RX:
		err = rtl8290c_read_rx_power_uw(rc, &v);
		break;
	default:
		return -EINVAL;
	}
	if (err)
		return err;

	e->val = v;
	e->updated = jiffies;
	e->valid = true;
	*val = v;
	return 0;
}

static int rtl8290c_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			       u32 attr, int channel, long *val)
{
	struct rtl8290c *rc = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_temp:
		if (attr == hwmon_temp_lcrit) {
			*val = RTL8290C_TEMP_LCRIT_MC;
			return 0;
		}
		if (attr == hwmon_temp_crit) {
			*val = RTL8290C_TEMP_CRIT_MC;
			return 0;
		}
		if (attr != hwmon_temp_input)
			return -EOPNOTSUPP;
		return rtl8290c_read_cached(rc, RTL8290C_CACHE_TEMP, val);
	case hwmon_in:
		if (attr == hwmon_in_lcrit) {
			*val = RTL8290C_VCC_LCRIT_MV;
			return 0;
		}
		if (attr == hwmon_in_crit) {
			*val = RTL8290C_VCC_CRIT_MV;
			return 0;
		}
		if (attr != hwmon_in_input)
			return -EOPNOTSUPP;
		return rtl8290c_read_cached(rc, RTL8290C_CACHE_VDD, val);
	case hwmon_curr:
		if (attr == hwmon_curr_crit) {
			*val = RTL8290C_BIAS_CRIT_MA;
			return 0;
		}
		if (attr != hwmon_curr_input)
			return -EOPNOTSUPP;
		return rtl8290c_read_cached(rc, RTL8290C_CACHE_BIAS, val);
	case hwmon_power:
		if (channel == 0) {
			if (attr == hwmon_power_lcrit) {
				*val = RTL8290C_TX_LCRIT_UW;
				return 0;
			}
			if (attr == hwmon_power_crit) {
				*val = RTL8290C_TX_CRIT_UW;
				return 0;
			}
			if (attr != hwmon_power_input)
				return -EOPNOTSUPP;
			return rtl8290c_read_cached(rc, RTL8290C_CACHE_TX, val);
		}
		if (channel == 1) {
			if (attr == hwmon_power_lcrit) {
				*val = RTL8290C_RX_LCRIT_UW;
				return 0;
			}
			if (attr == hwmon_power_crit) {
				*val = RTL8290C_RX_CRIT_UW;
				return 0;
			}
			if (attr != hwmon_power_input)
				return -EOPNOTSUPP;
			return rtl8290c_read_cached(rc, RTL8290C_CACHE_RX, val);
		}
		return -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}
}

static int rtl8290c_hwmon_read_string(struct device *dev,
				      enum hwmon_sensor_types type, u32 attr,
				      int channel, const char **str)
{
	switch (type) {
	case hwmon_temp:
		*str = "temperature";
		return 0;
	case hwmon_in:
		*str = "VCC";
		return 0;
	case hwmon_curr:
		*str = "bias";
		return 0;
	case hwmon_power:
		*str = channel ? "RX_power" : "TX_power";
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static umode_t rtl8290c_hwmon_is_visible(const void *data,
					 enum hwmon_sensor_types type, u32 attr,
					 int channel)
{
	return 0444;
}

static const struct hwmon_channel_info * const rtl8290c_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL |
			   HWMON_T_LCRIT | HWMON_T_CRIT),
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT | HWMON_I_LABEL |
			   HWMON_I_LCRIT | HWMON_I_CRIT),
	HWMON_CHANNEL_INFO(curr, HWMON_C_INPUT | HWMON_C_LABEL |
			   HWMON_C_CRIT),
	HWMON_CHANNEL_INFO(power,
			   HWMON_P_INPUT | HWMON_P_LABEL |
			   HWMON_P_LCRIT | HWMON_P_CRIT,
			   HWMON_P_INPUT | HWMON_P_LABEL |
			   HWMON_P_LCRIT | HWMON_P_CRIT),
	NULL
};

static const struct hwmon_ops rtl8290c_hwmon_ops = {
	.is_visible = rtl8290c_hwmon_is_visible,
	.read = rtl8290c_hwmon_read,
	.read_string = rtl8290c_hwmon_read_string,
};

static const struct hwmon_chip_info rtl8290c_chip_info = {
	.ops = &rtl8290c_hwmon_ops,
	.info = rtl8290c_hwmon_info,
};

static int rtl8290c_hwmon_register(struct rtl8290c *rc)
{
	rc->hwmon = devm_hwmon_device_register_with_info(&rc->client->dev,
							 "rtl8290c", rc,
							 &rtl8290c_chip_info,
							 NULL);
	return PTR_ERR_OR_ZERO(rc->hwmon);
}

#else
static int rtl8290c_hwmon_register(struct rtl8290c *rc) { return 0; }
#endif

/*
 * PON optics interface
 */

static int rtl8290c_tx_disable(struct pon_optics *optics, bool disable)
{
	struct rtl8290c *rc = container_of(optics, struct rtl8290c, optics);

	if (rc->tx_disable)
		gpiod_set_value_cansleep(rc->tx_disable, disable);
	return 0;
}

static int rtl8290c_start(struct pon_optics *optics)
{
	struct rtl8290c *rc = container_of(optics, struct rtl8290c, optics);

	guard(rtl8290c)(rc);
	if (!rc->calibrated) {
		dev_err(&rc->client->dev,
			"refusing to start PON transmitter without factory calibration\n");
		return -ENODEV;
	}
	return 0;
}

static const struct pon_optics_ops rtl8290c_optics_ops = {
	.tx_disable = rtl8290c_tx_disable,
	.start = rtl8290c_start,
};

/*
 * DebugFS diagnostic view
 */

#if IS_ENABLED(CONFIG_DEBUG_FS)

static int rtl8290c_info_show(struct seq_file *s, void *unused)
{
	struct rtl8290c *rc = s->private;
	long temp_mc = 0, vdd_mv = 0, tx_uw = 0, rx_uw = 0;
	u32 bias_ua = 0, i_rssi = 0, i_mpd = 0;
	u32 sd_temp = 0, sd_vdd = 0, sd_vref = 0, sd_gnd = 0;
	u32 sd_rssi = 0, sd_rrng = 0, sd_mpd = 0, sd_mgain = 0;

	guard(rtl8290c)(rc);
	rtl8290c_sdadc_read(rc, SDADC_TEMP, &sd_temp);
	rtl8290c_sdadc_read(rc, SDADC_VDD, &sd_vdd);
	rtl8290c_sdadc_read(rc, SDADC_VREF, &sd_vref);
	rtl8290c_sdadc_read(rc, SDADC_GND, &sd_gnd);
	rtl8290c_sdadc_read(rc, SDADC_RSSI_RANGE, &sd_rrng);
	rtl8290c_sdadc_read(rc, SDADC_RSSI, &sd_rssi);
	rtl8290c_sdadc_read(rc, SDADC_MPD_GAIN, &sd_mgain);
	rtl8290c_sdadc_read(rc, SDADC_MPD, &sd_mpd);

	rtl8290c_read_temp_mc(rc, &temp_mc);
	rtl8290c_read_vdd_mv(rc, &vdd_mv);
	rtl8290c_read_bias_ua(rc, &bias_ua);
	rtl8290c_read_rssi_current(rc, &i_rssi);
	rtl8290c_read_mpd_current(rc, &i_mpd);
	rtl8290c_read_tx_power_uw(rc, &tx_uw);
	rtl8290c_read_rx_power_uw(rc, &rx_uw);

	seq_printf(s, "chip_id     0x%04x rev 0x%02x\n", rc->chip_id, rc->chip_rev);
	seq_printf(s, "calibrated  %s\n", rc->calibrated ? "yes" : "no");
	seq_printf(s, "ondie       rssi_k=%u r6400=%u mpd_k=%u r500=%u mpd_off=%u\n",
		   rc->p.rssi_k, rc->p.rssi_r6400, rc->p.mpd_k, rc->p.mpd_r500,
		   rc->p.mpd_ibias_off);
	seq_printf(s, "rx_coeff    a=%d b=%d c=%d shift=[%u,%u,%u]\n",
		   rc->p.rx_a, rc->p.rx_b, rc->p.rx_c,
		   rc->p.rx_shift_a, rc->p.rx_shift_b, rc->p.rx_shift_c);
	seq_printf(s, "tx_coeff    a=%d b=%d c=%d shift=[%u,%u,%u]\n",
		   rc->p.tx_a, rc->p.tx_b, rc->p.tx_c,
		   rc->p.tx_shift_a, rc->p.tx_shift_b, rc->p.tx_shift_c);
	seq_printf(s, "sdadc       temp=0x%x vdd=0x%x vref=0x%x gnd=0x%x\n",
		   sd_temp, sd_vdd, sd_vref, sd_gnd);
	seq_printf(s, "sdadc_pwr   rssi=0x%x range=%u mpd=0x%x gain=%u\n",
		   sd_rssi, sd_rrng, sd_mpd, sd_mgain);
	seq_printf(s, "temperature %ld.%03ld C (offset %d C)\n",
		   temp_mc / 1000, abs(temp_mc % 1000), rc->p.temp_offset);
	seq_printf(s, "vcc         %ld.%03ld V\n", vdd_mv / 1000, vdd_mv % 1000);
	seq_printf(s, "tx_bias     %u uA\n", bias_ua);
	seq_printf(s, "i_mpd       %u  -> tx_power %ld uW\n", i_mpd, tx_uw);
	seq_printf(s, "i_rssi      %u  -> rx_power %ld uW\n", i_rssi, rx_uw);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(rtl8290c_info);

static void rtl8290c_debugfs_init(struct rtl8290c *rc)
{
	debugfs_create_file("info", 0400, rc->client->debugfs, rc,
			    &rtl8290c_info_fops);
}
#else
static void rtl8290c_debugfs_init(struct rtl8290c *rc) { }
#endif

/*
 * I2C probe / remove
 */

static void rtl8290c_calib_attr_remove(void *data)
{
	struct device *dev = data;

	sysfs_remove_bin_file(&dev->kobj, &rtl8290c_calib_attr);
}

static int rtl8290c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct rtl8290c *rc;
	u8 id_hi = 0, id_lo = 0, rev = 0;
	int err;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -ENODEV;

	rc = devm_kzalloc(dev, sizeof(*rc), GFP_KERNEL);
	if (!rc)
		return -ENOMEM;
	rc->client = client;
	err = devm_mutex_init(dev, &rc->lock);
	if (err)
		return err;
	i2c_set_clientdata(client, rc);

	/* Assert TX_DISABLE immediately until the PON MAC enables the laser. */
	rc->tx_disable = devm_gpiod_get_optional(dev, "tx-disable", GPIOD_OUT_HIGH);
	if (IS_ERR(rc->tx_disable))
		return dev_err_probe(dev, PTR_ERR(rc->tx_disable),
				     "cannot get the tx-disable gpio\n");

	rc->a2 = devm_i2c_new_dummy_device(dev, client->adapter, client->addr + 1);
	if (IS_ERR(rc->a2))
		return dev_err_probe(dev, PTR_ERR(rc->a2),
				     "cannot claim A2h address\n");

	scoped_guard(rtl8290c, rc) {
		err = rtl8290c_read(rc, RTL8290C_REG_CHIP_ID_HI, &id_hi) ?:
		      rtl8290c_read(rc, RTL8290C_REG_CHIP_ID_LO, &id_lo) ?:
		      rtl8290c_read(rc, RTL8290C_REG_CHIP_REV, &rev);
		if (!err) {
			rc->chip_id = ((u16)id_hi << 8) | id_lo;
			rc->chip_rev = rev;
			if (rc->chip_id == RTL8290C_CHIP_ID)
				rtl8290c_load_ondie_params(rc);
		}
	}
	if (err)
		dev_warn(dev, "could not read chip ID at probe (%pe)\n", ERR_PTR(err));
	else if (rc->chip_id != RTL8290C_CHIP_ID)
		dev_warn(dev, "unexpected chip ID 0x%04x (expected 0x%04x)\n",
			 rc->chip_id, RTL8290C_CHIP_ID);
	else
		dev_info(dev, "Realtek RTL8290C detected (id 0x%04x, rev 0x%02x)\n",
			 rc->chip_id, rc->chip_rev);

	err = sysfs_create_bin_file(&dev->kobj, &rtl8290c_calib_attr);
	if (err)
		return err;
	err = devm_add_action_or_reset(dev, rtl8290c_calib_attr_remove, dev);
	if (err)
		return err;

	err = rtl8290c_hwmon_register(rc);
	if (err)
		dev_warn(dev, "no diagnostics: %pe\n", ERR_PTR(err));
	rtl8290c_debugfs_init(rc);

	/* Register optics last so the PON MAC attaches once everything is ready. */
	rc->optics.ops = &rtl8290c_optics_ops;
	return devm_pon_optics_register(dev, &rc->optics);
}

static const struct of_device_id rtl8290c_of_match[] = {
	{ .compatible = "realtek,rtl8290c" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtl8290c_of_match);

static const struct i2c_device_id rtl8290c_id[] = {
	{ "rtl8290c" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rtl8290c_id);

static struct i2c_driver rtl8290c_driver = {
	.driver = {
		.name		= "rtl8290c",
		.of_match_table	= rtl8290c_of_match,
	},
	.probe		= rtl8290c_probe,
	.id_table	= rtl8290c_id,
};
module_i2c_driver(rtl8290c_driver);

MODULE_DESCRIPTION("Realtek RTL8290C BOSA-on-Board PON laser driver");
MODULE_AUTHOR("Open Wave Fiber Contributors");
MODULE_LICENSE("GPL");
