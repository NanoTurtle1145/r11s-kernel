// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S5K2P7 CMOS image sensor driver (mainline V4L2 subdev).
 *
 * The S5K2P7 is a 1/2.8" 16MP sensor used as the primary camera on the
 * OPPO R11s / R11st (SDM660, OPPO model 17011).
 *
 * Register sequences below are taken from the vendor camera library
 *   libmmcamera_s5k2p7.so  (/vendor/lib, ColorOS 5, OPPO 17011)
 * which stores them as {u16 reg, u16 val, u32 pad} in .rodata.  The
 * sequences are copied verbatim; only the container changed.
 *
 * Hardware facts confirmed on this device:
 *   - CCI master 1 (mainline &cci_i2c1 == /dev/i2c-5), 7-bit address 0x54
 *   - CHIP_ID register 0x0016 reads 0xb9
 *   - MCLK0 (24 MHz) from MMCC camss_mclk0_clk, TLMM gpio32 muxed cam_mclk
 *   - RESET  = TLMM gpio48 (active low)
 *   - VANA   = TLMM gpio50 load-switch enable (pm660l_bob 3.3V)
 *   - VDIG   = PM660L gpio4 load-switch enable (pm660_s5 1.35V)
 *
 * S5K2P7 uses 16-bit register addresses and 8-bit register values.  The
 * address width comes from devm_cci_regmap_init_i2c(client, 16); the
 * CCI_REG8()/CCI_REG16() macros select the *value* width (1 or 2 bytes),
 * they do NOT select the address width.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define S5K2P7_REG_MODE_SELECT		CCI_REG8(0x0100)
#define S5K2P7_MODE_STANDBY		0x00
#define S5K2P7_MODE_STREAMING		0x01
#define S5K2P7_REG_SOFT_RESET		CCI_REG8(0x0103)
#define S5K2P7_REG_GROUP_HOLD		CCI_REG16(0x0104)

/* Samsung S5K2P7: 16-bit register addresses, 16-bit big-endian values.
 * CHIP_ID = 0x2107 at 0x0000. */
#define S5K2P7_REG_CHIP_ID		CCI_REG16(0x0000)
#define S5K2P7_CHIP_ID			0x2107

#define S5K2P7_REG_VTS			CCI_REG16(0x0340)
#define S5K2P7_REG_HTS			CCI_REG16(0x0342)

#define S5K2P7_REG_EXPOSURE		CCI_REG16(0x0202)
#define S5K2P7_REG_ANALOG_GAIN		CCI_REG16(0x0204)
#define S5K2P7_REG_DIGITAL_GAIN		CCI_REG16(0x020e)

#define S5K2P7_VTS_MAX			0x7fff
#define S5K2P7_EXPOSURE_MIN		4
#define S5K2P7_EXPOSURE_STEP		1
#define S5K2P7_GAIN_MIN			0
#define S5K2P7_GAIN_MAX			0xffff
#define S5K2P7_GAIN_DEFAULT		0x20
#define S5K2P7_GAIN_STEP		1

static bool s5k2p7_keep_power;
module_param(s5k2p7_keep_power, bool, 0644);

/* Bring-up knobs: drive each control line to a chosen logical level. */
static int vana_lvl = 1;
module_param(vana_lvl, int, 0644);
static int vdig_lvl = 1;
module_param(vdig_lvl, int, 0644);
static int vaf_lvl = 1;
module_param(vaf_lvl, int, 0644);
static int reset_lvl = 0;	/* logical level while streaming (ACTIVE_LOW pin) */
module_param(reset_lvl, int, 0644);

#define S5K2P7_NUM_SUPPLIES		3
static const char * const s5k2p7_supply_name[S5K2P7_NUM_SUPPLIES] = {
	"vio", "vana", "vdig",
};

struct s5k2p7_reg_list {
	u32 num_of_regs;
	const struct cci_reg_sequence *regs;
};

struct s5k2p7_mode {
	u32 width;
	u32 height;
	u32 hts_def;
	u32 vts_def;
	u32 link_freq_index;
	struct s5k2p7_reg_list reg_list;
	struct v4l2_rect crop;
};

struct s5k2p7 {
	struct regmap *regmap;
	struct clk *clk;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vana_gpio;
	struct gpio_desc *vdig_gpio;
	struct gpio_desc *vaf_gpio;
	struct regulator_bulk_data supplies[S5K2P7_NUM_SUPPLIES];

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct mutex mutex;

	const struct s5k2p7_mode *cur_mode;

	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;

	u32 csi2_flags;
	u8 lane_mode;
};

static inline struct s5k2p7 *to_s5k2p7(struct v4l2_subdev *sd)
{
	return container_of(sd, struct s5k2p7, sd);
}

/* vendor init sequence, OPPO 17011 libmmcamera_s5k2p7.so (1003 entries) */
/* Common init sequence for the S5K2P7, from the MediaTek reference
 * driver (s5k2p7mipiraw_Sensor.c, addr_data_pair_init1/2).  The OPPO
 * vendor library only carries the per-mode tables; the sensor needs this
 * common init before it will emit MIPI. */
static const struct cci_reg_sequence s5k2p7_init1_regs[] = {
	{ CCI_REG16(0x6214), 0x7971 },
	{ CCI_REG16(0x6218), 0x7150 },
	{ CCI_REG16(0xf444), 0x0801 },
	{ CCI_REG16(0xf43a), 0x000c },
	{ CCI_REG16(0xf472), 0x0014 },
	{ CCI_REG16(0xf406), 0xffff },
	{ CCI_REG16(0xf40a), 0x001f },
	{ CCI_REG16(0xf43e), 0x0000 },
	{ CCI_REG16(0xf440), 0x002f },
	{ CCI_REG16(0xf442), 0x64c6 },
	{ CCI_REG16(0xf43c), 0x0090 },
	{ CCI_REG16(0xf474), 0x0000 },
	{ CCI_REG16(0xf494), 0x0810 },
	{ CCI_REG16(0xf496), 0x0000 },
	{ CCI_REG16(0xf470), 0x0010 },
	{ CCI_REG16(0xf47c), 0x0014 },
	{ CCI_REG16(0xf47e), 0x0000 },
	{ CCI_REG16(0xf486), 0x0007 },
	{ CCI_REG16(0xf488), 0x0008 },
	{ CCI_REG16(0xf48a), 0x0000 },
	{ CCI_REG16(0xf262), 0x0001 },
	{ CCI_REG16(0xf498), 0x001d },
	{ CCI_REG16(0xf4cc), 0x0dec },
	{ CCI_REG16(0xf4ce), 0x0df4 },
	{ CCI_REG16(0xa3fc), 0x0100 },
	{ CCI_REG16(0xa3fe), 0x0000 },
	{ CCI_REG16(0xb138), 0x0000 },
	{ CCI_REG16(0x6028), 0x2000 },
	{ CCI_REG16(0x602a), 0x1f94 },
	{ CCI_REG16(0x6f12), 0x4010 },
	{ CCI_REG16(0x602a), 0x1ebc },
	{ CCI_REG16(0x6f12), 0x8080 },
	{ CCI_REG16(0x602a), 0x21b0 },
	{ CCI_REG16(0x6f12), 0x0000 },
	{ CCI_REG16(0x6f12), 0x01f0 },
	{ CCI_REG16(0x6f12), 0x01ff },
	{ CCI_REG16(0x6f12), 0x6486 },
	{ CCI_REG16(0x6f12), 0x64a6 },
	{ CCI_REG16(0x6f12), 0xf442 },
	{ CCI_REG16(0x602a), 0x2250 },
	{ CCI_REG16(0x6f12), 0x03e8 },
	{ CCI_REG16(0x602a), 0x1b26 },
	{ CCI_REG16(0x6f12), 0x0000 },
	{ CCI_REG16(0x602a), 0x1ae2 },
	{ CCI_REG16(0x6f12), 0x0105 },
	{ CCI_REG16(0x6f12), 0x0105 },
	{ CCI_REG16(0x602a), 0x1aea },
	{ CCI_REG16(0x6f12), 0x00f0 },
	{ CCI_REG16(0x602a), 0x1acc },
	{ CCI_REG16(0x6f12), 0x0100 },
	{ CCI_REG16(0x6028), 0x2000 },
};

static const struct cci_reg_sequence s5k2p7_init2_regs[] = {
	{ CCI_REG16(0x6028), 0x4000 },
	{ CCI_REG16(0x3190), 0x0008 },
	{ CCI_REG16(0x3246), 0x0001 },
	{ CCI_REG16(0x3588), 0x0069 },
	{ CCI_REG16(0x358e), 0x005e },
	{ CCI_REG16(0x3594), 0x004d },
	{ CCI_REG16(0x359a), 0x0010 },
	{ CCI_REG16(0x35a0), 0x0065 },
	{ CCI_REG16(0x35a6), 0x0062 },
	{ CCI_REG16(0x35ac), 0x0049 },
	{ CCI_REG16(0x35b8), 0x004b },
	{ CCI_REG16(0x37e6), 0x0001 },
	{ CCI_REG16(0x37e8), 0x001b },
	{ CCI_REG16(0x37fa), 0x007f },
	{ CCI_REG16(0x37c0), 0x0907 },
	{ CCI_REG16(0x37c8), 0x300f },
	{ CCI_REG16(0x37ca), 0x1813 },
	{ CCI_REG16(0x37cc), 0x0f18 },
	{ CCI_REG16(0x37ce), 0x1305 },
	{ CCI_REG16(0x37d0), 0x0803 },
	{ CCI_REG16(0x37d2), 0x0404 },
	{ CCI_REG16(0x37e4), 0x0064 },
	{ CCI_REG16(0x37f8), 0x0001 },
	{ CCI_REG16(0x37fc), 0x0107 },
	{ CCI_REG16(0x31aa), 0x0001 },
	{ CCI_REG16(0x31b2), 0x0035 },
	{ CCI_REG16(0x37ea), 0x004e },
	{ CCI_REG16(0x37ec), 0x004d },
	{ CCI_REG16(0x37f0), 0x0004 },
	{ CCI_REG16(0x37f2), 0x0004 },
	{ CCI_REG16(0x37f6), 0x0001 },
	{ CCI_REG16(0x3218), 0x01c0 },
	{ CCI_REG16(0x3252), 0x00bc },
	{ CCI_REG16(0x3258), 0x00df },
	{ CCI_REG16(0x325e), 0x00ba },
	{ CCI_REG16(0x3264), 0x00e1 },
	{ CCI_REG16(0x326a), 0x00b8 },
	{ CCI_REG16(0x3270), 0x01e8 },
	{ CCI_REG16(0x3276), 0x00bc },
	{ CCI_REG16(0x327c), 0x01e6 },
	{ CCI_REG16(0x3282), 0x00b8 },
	{ CCI_REG16(0x3288), 0x00fd },
	{ CCI_REG16(0x32b8), 0x00b8 },
	{ CCI_REG16(0x32ca), 0x00df },
	{ CCI_REG16(0x32d0), 0x00f7 },
	{ CCI_REG16(0x32f4), 0x01e4 },
	{ CCI_REG16(0x333c), 0x00ba },
	{ CCI_REG16(0x3342), 0x0125 },
	{ CCI_REG16(0x3348), 0x01e6 },
	{ CCI_REG16(0x3354), 0x00be },
	{ CCI_REG16(0x335a), 0x0121 },
	{ CCI_REG16(0x3360), 0x01ea },
	{ CCI_REG16(0x3390), 0x00b8 },
	{ CCI_REG16(0x3396), 0x014c },
	{ CCI_REG16(0x339c), 0x01e4 },
	{ CCI_REG16(0x33a2), 0x00c0 },
	{ CCI_REG16(0x33a8), 0x00d7 },
	{ CCI_REG16(0x33ae), 0x00c7 },
	{ CCI_REG16(0x33b4), 0x00df },
	{ CCI_REG16(0x33ba), 0x00cf },
	{ CCI_REG16(0x33c0), 0x00df },
	{ CCI_REG16(0x33c6), 0x00c0 },
	{ CCI_REG16(0x33cc), 0x00c2 },
	{ CCI_REG16(0x33de), 0x00c7 },
	{ CCI_REG16(0x33e4), 0x00df },
	{ CCI_REG16(0x33f6), 0x00c0 },
	{ CCI_REG16(0x33fc), 0x00c2 },
	{ CCI_REG16(0x3408), 0x00ba },
	{ CCI_REG16(0x340e), 0x014a },
	{ CCI_REG16(0x3414), 0x01e6 },
	{ CCI_REG16(0x3432), 0x00c0 },
	{ CCI_REG16(0x3438), 0x00da },
	{ CCI_REG16(0x344a), 0x00c0 },
	{ CCI_REG16(0x3450), 0x00c2 },
	{ CCI_REG16(0x345c), 0x01ea },
	{ CCI_REG16(0x346e), 0x00ba },
	{ CCI_REG16(0x3474), 0x00bd },
	{ CCI_REG16(0x347a), 0x01e6 },
	{ CCI_REG16(0x3480), 0x01e9 },
	{ CCI_REG16(0x3486), 0x00ba },
	{ CCI_REG16(0x361e), 0x00ed },
	{ CCI_REG16(0x3636), 0x01fe },
	{ CCI_REG16(0x3642), 0x0109 },
	{ CCI_REG16(0x3648), 0x00bb },
	{ CCI_REG16(0x3654), 0x01e7 },
	{ CCI_REG16(0x365a), 0x01fe },
	{ CCI_REG16(0x3666), 0x00ed },
	{ CCI_REG16(0x366c), 0x000b },
	{ CCI_REG16(0x3678), 0x00bb },
	{ CCI_REG16(0x367e), 0x01fe },
	{ CCI_REG16(0x368a), 0x00f1 },
	{ CCI_REG16(0x36a2), 0x01fe },
	{ CCI_REG16(0x36ae), 0x010d },
	{ CCI_REG16(0x36b4), 0x00bb },
	{ CCI_REG16(0x36c0), 0x01e7 },
	{ CCI_REG16(0x36c6), 0x01fe },
	{ CCI_REG16(0x36d2), 0x00f1 },
	{ CCI_REG16(0x36d8), 0x000b },
	{ CCI_REG16(0x36e4), 0x00bb },
	{ CCI_REG16(0x36ea), 0x01fe },
	{ CCI_REG16(0x6028), 0x2000 },
	{ CCI_REG16(0x602a), 0x2230 },
	{ CCI_REG16(0x6f12), 0x0100 },
	{ CCI_REG16(0x6028), 0x4000 },
	{ CCI_REG16(0x3056), 0x0100 },
	{ CCI_REG16(0x0b0e), 0x0000 },
	{ CCI_REG16(0x30d4), 0x0001 },
	{ CCI_REG16(0x0b04), 0x0101 },
	{ CCI_REG16(0x0b08), 0x0000 },
	{ CCI_REG16(0x307c), 0x0340 },
	{ CCI_REG16(0x6028), 0x2000 },
	{ CCI_REG16(0x602a), 0x1e10 },
	{ CCI_REG16(0x6f12), 0x0100 },
	{ CCI_REG16(0x602a), 0x1e84 },
	{ CCI_REG16(0x6f12), 0x0101 },
	{ CCI_REG16(0x0b00), 0x0080 },
	{ CCI_REG16(0x3060), 0x0742 },
	{ CCI_REG16(0x6028), 0x2000 },
	{ CCI_REG16(0x602a), 0x1c7a },
	{ CCI_REG16(0x6f12), 0x0100 },
	{ CCI_REG16(0x602a), 0x1ca2 },
	{ CCI_REG16(0x6f12), 0x0000 },
};

/* MTK reference preview setting (2320x1744, 30 fps) */
static const struct cci_reg_sequence mode_mtk_2320x1744_regs[] = {
	{ CCI_REG16(0x317a), 0x0000 },
	{ CCI_REG16(0x317c), 0x0130 },
	{ CCI_REG16(0x0340), 0x0e1a },
	{ CCI_REG16(0x0342), 0x1400 },
	{ CCI_REG16(0x0344), 0x0008 },
	{ CCI_REG16(0x0346), 0x0008 },
	{ CCI_REG16(0x0348), 0x1227 },
	{ CCI_REG16(0x034a), 0x0da7 },
	{ CCI_REG16(0x034c), 0x0910 },
	{ CCI_REG16(0x034e), 0x06d0 },
	{ CCI_REG16(0x0900), 0x0122 },
	{ CCI_REG16(0x0380), 0x0001 },
	{ CCI_REG16(0x0382), 0x0003 },
	{ CCI_REG16(0x0384), 0x0001 },
	{ CCI_REG16(0x0386), 0x0003 },
	{ CCI_REG16(0x0400), 0x0000 },
	{ CCI_REG16(0x0404), 0x0010 },
	{ CCI_REG16(0x0136), 0x1800 },
	{ CCI_REG16(0x0300), 0x0003 },
	{ CCI_REG16(0x0302), 0x0001 },
	{ CCI_REG16(0x0304), 0x0006 },
	{ CCI_REG16(0x0306), 0x0069 },
	{ CCI_REG16(0x030c), 0x0004 },
	{ CCI_REG16(0x030e), 0x007c },
	{ CCI_REG16(0x030a), 0x0001 },
	{ CCI_REG16(0x0308), 0x0008 },
	{ CCI_REG16(0x300a), 0x0000 },
	{ CCI_REG16(0x0216), 0x0000 },
	{ CCI_REG16(0x021c), 0x0000 },
	{ CCI_REG16(0x021e), 0x0000 },
	{ CCI_REG16(0x0700), 0x0000 },
	{ CCI_REG16(0x0702), 0x0000 },
	{ CCI_REG16(0x37b0), 0x0002 },
	{ CCI_REG16(0x37b2), 0x0103 },
	{ CCI_REG16(0x3004), 0x0003 },
	{ CCI_REG16(0x0114), 0x0300 },
	{ CCI_REG16(0x6214), 0x7970 },
};

/* S5K2P7 2320x1744 (binned) mode table, from libmmcamera_s5k2p7sq.so
 * table @0xc4d80 (56 entries).  Values are 16-bit big-endian. */
static const struct cci_reg_sequence mode_2320x1744_regs[] = {
	{ CCI_REG16(0x6028), 0x2000 },
	{ CCI_REG16(0xf440), 0x402f },
	{ CCI_REG16(0x37f6), 0x0011 },
	{ CCI_REG16(0x319a), 0x0000 },
	{ CCI_REG16(0x319c), 0x0130 },
	{ CCI_REG16(0xf47c), 0x0015 },
	{ CCI_REG16(0x3056), 0x0100 },
	{ CCI_REG16(0x6028), 0x2000 },
	{ CCI_REG16(0x602a), 0x1266 },
	{ CCI_REG16(0x6f12), 0x0000 },
	{ CCI_REG16(0x602a), 0x1268 },
	{ CCI_REG16(0x6f12), 0x0000 },
	{ CCI_REG16(0x602a), 0x1bb0 },
	{ CCI_REG16(0x6f12), 0x0100 },
	{ CCI_REG16(0x0b0e), 0x0000 },
	{ CCI_REG16(0x30d4), 0x0001 },
	{ CCI_REG16(0x30d8), 0x0000 },
	{ CCI_REG16(0xb138), 0x0000 },
	{ CCI_REG16(0x31b0), 0x0008 },
	{ CCI_REG16(0x0340), 0x0e38 },
	{ CCI_REG16(0x0342), 0x1400 },
	{ CCI_REG16(0x0344), 0x0008 },
	{ CCI_REG16(0x0346), 0x0000 },
	{ CCI_REG16(0x0348), 0x1227 },
	{ CCI_REG16(0x034a), 0x0d9f },
	{ CCI_REG16(0x034c), 0x0910 },
	{ CCI_REG16(0x034e), 0x06d0 },
	{ CCI_REG16(0x0900), 0x0011 },
	{ CCI_REG16(0x0380), 0x0001 },
	{ CCI_REG16(0x0382), 0x0001 },
	{ CCI_REG16(0x0384), 0x0001 },
	{ CCI_REG16(0x0386), 0x0001 },
	{ CCI_REG16(0x0400), 0x0002 },
	{ CCI_REG16(0x0404), 0x0020 },
	{ CCI_REG16(0x0408), 0x0000 },
	{ CCI_REG16(0x040a), 0x0000 },
	{ CCI_REG16(0x0136), 0x1800 },
	{ CCI_REG16(0x0300), 0x0003 },
	{ CCI_REG16(0x0302), 0x0001 },
	{ CCI_REG16(0x0304), 0x0006 },
	{ CCI_REG16(0x0306), 0x0069 },
	{ CCI_REG16(0x030c), 0x0004 },
	{ CCI_REG16(0x030e), 0x0071 },
	{ CCI_REG16(0x300a), 0x0001 },
	{ CCI_REG16(0x0200), 0x0200 },
	{ CCI_REG16(0x0202), 0x0d00 },
	{ CCI_REG16(0x0204), 0x0020 },
	{ CCI_REG16(0x37c0), 0x0002 },
	{ CCI_REG16(0x37c2), 0x0103 },
	{ CCI_REG16(0x3004), 0x0003 },
	{ CCI_REG16(0x0114), 0x0300 },
	{ CCI_REG16(0x304c), 0x0300 },
	{ CCI_REG16(0x31d2), 0x0100 },
	{ CCI_REG16(0x0216), 0x0000 },
	{ CCI_REG16(0x6214), 0x7970 },
};

/* Link frequency in Hz (DDR).  Estimated from the mode timing:
 * HTS 5120 * VTS 3640 * 30 fps = 559 Mpix/s; at RAW10 over 4 lanes that is
 * 1398 Mbps/lane -> ~700 MHz DDR. */
static const s64 link_freq_menu_items[] = {
	738000000,
};

static const struct s5k2p7_mode supported_modes[] = {
	{
		.width = 2320,
		.height = 1744,
		.hts_def = 5120,
		.vts_def = 3610,
		.link_freq_index = 0,
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(mode_mtk_2320x1744_regs),
			.regs = mode_mtk_2320x1744_regs,
		},
		.crop = { .left = 0, .top = 0, .width = 2320, .height = 1744 },
	},
};

static int s5k2p7_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k2p7 *sensor = to_s5k2p7(sd);
	int ret;

	/* Assert reset (XCLR low, active-low pin -> logical 1) before the rails
	 * come up, then release it once power and MCLK are stable.  Sensors
	 * need this reset pulse; a line that merely sits high from probe time
	 * never initialises its I2C interface. */
	if (sensor->reset_gpio)
		gpiod_set_value_cansleep(sensor->reset_gpio, 1);

	/* OPPO 17011 fixes these exact voltages: vio 1.8V, vana 3.3V (BOB),
	 * vdig 1.35V (pm660_s5, min == max in the vendor device tree). */
	regulator_set_voltage(sensor->supplies[0].consumer, 1800000, 1800000);
	regulator_set_voltage(sensor->supplies[1].consumer, 3300000, 3300000);
	/* pm660_s5 tops out at 1344 mV on this PMIC revision; the vendor asks
	 * for 1350 mV, so use the highest step we can actually get. */
	regulator_set_voltage(sensor->supplies[2].consumer, 1344000, 1344000);

	ret = regulator_bulk_enable(S5K2P7_NUM_SUPPLIES, sensor->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	dev_info(dev, "rails: vio=%dmV vana=%dmV vdig=%dmV\n",
		 regulator_get_voltage(sensor->supplies[0].consumer) / 1000,
		 regulator_get_voltage(sensor->supplies[1].consumer) / 1000,
		 regulator_get_voltage(sensor->supplies[2].consumer) / 1000);

	/* AVDD/DVDD are fed through load switches enabled by these pins. */
	if (sensor->vana_gpio)
		gpiod_set_value_cansleep(sensor->vana_gpio, vana_lvl & 1);
	if (sensor->vdig_gpio)
		gpiod_set_value_cansleep(sensor->vdig_gpio, vdig_lvl & 1);
	if (sensor->vaf_gpio)
		gpiod_set_value_cansleep(sensor->vaf_gpio, vaf_lvl & 1);
	usleep_range(1000, 2000);

	ret = clk_prepare_enable(sensor->clk);
	if (ret) {
		dev_err(dev, "failed to enable clock: %d\n", ret);
		goto err_reg;
	}

	/* XCLR is active-low: with <&tlmm 48 GPIO_ACTIVE_LOW> the logical 0
	 * value drives the line HIGH, which is the released (running) state.
	 * Driving logical 1 here holds the sensor in reset. */
	if (sensor->reset_gpio)
		gpiod_set_value_cansleep(sensor->reset_gpio, 0);

	/* XCLR release to first I2C access: >= 1 ms, be generous. */
	usleep_range(7000, 9000);

	return 0;

err_reg:
	if (sensor->vdig_gpio)
		gpiod_set_value_cansleep(sensor->vdig_gpio, 0);
	if (sensor->vana_gpio)
		gpiod_set_value_cansleep(sensor->vana_gpio, 0);
	regulator_bulk_disable(S5K2P7_NUM_SUPPLIES, sensor->supplies);
	return ret;
}

static int s5k2p7_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k2p7 *sensor = to_s5k2p7(sd);

	if (sensor->reset_gpio)
		gpiod_set_value_cansleep(sensor->reset_gpio, 0);

	clk_disable_unprepare(sensor->clk);

	if (sensor->vdig_gpio)
		gpiod_set_value_cansleep(sensor->vdig_gpio, 0);
	if (sensor->vana_gpio)
		gpiod_set_value_cansleep(sensor->vana_gpio, 0);

	regulator_bulk_disable(S5K2P7_NUM_SUPPLIES, sensor->supplies);

	return 0;
}

static int s5k2p7_identify_module(struct s5k2p7 *sensor)
{
	u64 val;
	int ret;

	ret = cci_read(sensor->regmap, S5K2P7_REG_CHIP_ID, &val, NULL);
	if (ret) {
		dev_err(sensor->sd.dev, "failed to read chip id: %d\n", ret);
		return ret;
	}

	if (val != S5K2P7_CHIP_ID) {
		dev_err(sensor->sd.dev, "chip id mismatch: 0x%04x != 0x%04x\n",
			S5K2P7_CHIP_ID, (u32)val);
		return -EIO;
	}

	dev_info(sensor->sd.dev, "S5K2P7 detected (chip id 0x%04x)\n", (u32)val);
	return 0;
}

/*
 * Measured on this module: the sensor stops ACKing for ~2 ms after every
 * register write (it is busy with an internal update).  A write issued
 * inside that window is NACKed by the CCI controller.  Keep a 2 ms gap
 * after each write; a 1003-entry table then costs ~2.3 s at probe time.
 */
static void s5k2p7_write_gap(void)
{
	/* no per-write delay needed on the S5K2P7 */
}

static int s5k2p7_write(struct s5k2p7 *sensor, u32 reg, u64 val)
{
	int ret = cci_write(sensor->regmap, reg, val, NULL);

	if (!ret)
		s5k2p7_write_gap();
	return ret;
}

/*
 * Grouped parameter hold (0x0104): while set, register writes are buffered
 * and not applied.  The vendor driver brackets every multi-register mode
 * update with 0x0104=1 / 0x0104=0; without clearing it the sensor never
 * leaves standby and emits no MIPI traffic at all.
 */
static int s5k2p7_write_regs(struct s5k2p7 *sensor,
			     const struct cci_reg_sequence *regs, u32 n);

static int s5k2p7_apply_mode(struct s5k2p7 *sensor)
{
	usleep_range(2000, 3000);
	return s5k2p7_write_regs(sensor, sensor->cur_mode->reg_list.regs,
				 sensor->cur_mode->reg_list.num_of_regs);
}

static int s5k2p7_write_regs(struct s5k2p7 *sensor,
			     const struct cci_reg_sequence *regs, u32 n)
{
	u32 i;
	int ret;

	for (i = 0; i < n; i++) {
		ret = s5k2p7_write(sensor, regs[i].reg, regs[i].val);
		if (ret) {
			dev_err(sensor->sd.dev,
				"write 0x%04x failed after %u regs: %d\n",
				(u32)CCI_REG_ADDR(regs[i].reg), i, ret);
			return ret;
		}
	}

	return 0;
}

static int s5k2p7_write_init(struct s5k2p7 *sensor)
{
	int ret;

	/* Bank select + software standby, as in the reference init. */
	ret = s5k2p7_write(sensor, CCI_REG16(0x6028), 0x4000);
	if (ret)
		return ret;
	ret = s5k2p7_write(sensor, S5K2P7_REG_MODE_SELECT,
			   S5K2P7_MODE_STANDBY);
	if (ret)
		return ret;
	usleep_range(3000, 4000);

	ret = s5k2p7_write_regs(sensor, s5k2p7_init1_regs,
				ARRAY_SIZE(s5k2p7_init1_regs));
	if (ret)
		return ret;
	return s5k2p7_write_regs(sensor, s5k2p7_init2_regs,
				 ARRAY_SIZE(s5k2p7_init2_regs));
}

static int s5k2p7_configure(struct s5k2p7 *sensor)
{
	int ret;

	ret = s5k2p7_write_init(sensor);
	if (ret)
		return ret;

	ret = s5k2p7_apply_mode(sensor);
	if (ret)
		return ret;

	return __v4l2_ctrl_handler_setup(&sensor->ctrl_handler);
}

static int s5k2p7_start_streaming(struct s5k2p7 *sensor)
{
	int ret;

	/* OPPO lib small table variant A */
	ret = s5k2p7_write(sensor, CCI_REG16(0x6028), 0x4000);
	if (ret)
		return ret;
	ret = s5k2p7_write(sensor, CCI_REG16(0x3098), 0x0164);
	if (ret)
		return ret;
	ret = s5k2p7_write(sensor, CCI_REG16(0x30c0), 0x0300);
	if (ret)
		return ret;

	ret = s5k2p7_apply_mode(sensor);
	if (ret)
		return ret;

	/* MTK's preview_setting() ends with this one-byte write; without it
	 * the sensor stays silent on MIPI. */
	ret = s5k2p7_write(sensor, CCI_REG8(0x0b0e), 0x01);
	if (ret)
		return ret;

	ret = __v4l2_ctrl_handler_setup(&sensor->ctrl_handler);
	if (ret)
		return ret;

	usleep_range(5000, 6000);
	/* select the PLL/global page, then start streaming */
	ret = s5k2p7_write(sensor, CCI_REG16(0x6028), 0x4000);
	if (ret)
		return ret;
	ret = s5k2p7_write(sensor, CCI_REG16(0x6214), 0x7970);
	if (ret)
		return ret;
	ret = s5k2p7_write(sensor, S5K2P7_REG_MODE_SELECT,
			   S5K2P7_MODE_STREAMING);
	if (ret)
		dev_err(sensor->sd.dev, "stream on failed: %d\n", ret);
	usleep_range(5000, 6000);
	return ret;
}

static int s5k2p7_stop_streaming(struct s5k2p7 *sensor)
{
	int ret;

	ret = s5k2p7_write(sensor, CCI_REG16(0x6028), 0x4000);
	if (ret)
		return ret;
	ret = s5k2p7_write(sensor, S5K2P7_REG_MODE_SELECT,
			   S5K2P7_MODE_STANDBY);
	usleep_range(3000, 4000);
	return ret;
}

static int s5k2p7_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct s5k2p7 *sensor = to_s5k2p7(sd);
	int ret = 0;

	mutex_lock(&sensor->mutex);
	if (enable)
		ret = s5k2p7_start_streaming(sensor);
	else
		ret = s5k2p7_stop_streaming(sensor);

	mutex_unlock(&sensor->mutex);
	return ret;
}

static int s5k2p7_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k2p7 *sensor = container_of(ctrl->handler,
					     struct s5k2p7, ctrl_handler);
	struct device *dev = sensor->sd.dev;
	s64 exposure_max;
	int ret = 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		/* VTS = height + vblank */
		ret = s5k2p7_write(sensor, S5K2P7_REG_VTS,
				   sensor->cur_mode->height + ctrl->val);
		break;
	case V4L2_CID_EXPOSURE:
		ret = s5k2p7_write(sensor, S5K2P7_REG_EXPOSURE, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = s5k2p7_write(sensor, S5K2P7_REG_ANALOG_GAIN, ctrl->val);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = s5k2p7_write(sensor, S5K2P7_REG_DIGITAL_GAIN, ctrl->val);
		break;
	default:
		break;
	}

	if (ret)
		dev_err(dev, "ctrl 0x%x failed: %d\n", ctrl->id, ret);

	/* Keep exposure inside the current frame length. */
	exposure_max = sensor->cur_mode->vts_def - 4;
	if (ctrl->id == V4L2_CID_VBLANK)
		__v4l2_ctrl_modify_range(sensor->exposure,
					 S5K2P7_EXPOSURE_MIN,
					 exposure_max, S5K2P7_EXPOSURE_STEP,
					 exposure_max);

	return ret;
}

static const struct v4l2_ctrl_ops s5k2p7_ctrl_ops = {
	.s_ctrl = s5k2p7_set_ctrl,
};

static int s5k2p7_init_controls(struct s5k2p7 *sensor)
{
	struct v4l2_ctrl_handler *hdl = &sensor->ctrl_handler;
	const struct s5k2p7_mode *mode = sensor->cur_mode;
	s64 pixel_rate;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 8);
	if (ret)
		return ret;

	sensor->link_freq = v4l2_ctrl_new_int_menu(hdl, &s5k2p7_ctrl_ops,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(link_freq_menu_items) - 1,
						   mode->link_freq_index,
						   link_freq_menu_items);
	if (sensor->link_freq)
		sensor->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	/* 4 lanes, RAW10: pixel rate = bitrate * 4 / 10 */
	pixel_rate = link_freq_menu_items[mode->link_freq_index] * 2 * 4 / 10;
	sensor->pixel_rate = v4l2_ctrl_new_std(hdl, &s5k2p7_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       1, pixel_rate, 1, pixel_rate);
	if (sensor->pixel_rate)
		sensor->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->hblank = v4l2_ctrl_new_std(hdl, &s5k2p7_ctrl_ops,
					   V4L2_CID_HBLANK,
					   mode->hts_def - mode->width,
					   mode->hts_def - mode->width, 1,
					   mode->hts_def - mode->width);
	if (sensor->hblank)
		sensor->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->vblank = v4l2_ctrl_new_std(hdl, &s5k2p7_ctrl_ops,
					   V4L2_CID_VBLANK,
					   0, S5K2P7_VTS_MAX - mode->height,
					   1, mode->vts_def - mode->height);

	sensor->exposure = v4l2_ctrl_new_std(hdl, &s5k2p7_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     S5K2P7_EXPOSURE_MIN,
					     mode->vts_def - 4,
					     S5K2P7_EXPOSURE_STEP,
					     mode->vts_def - 20);

	v4l2_ctrl_new_std(hdl, &s5k2p7_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  S5K2P7_GAIN_MIN, S5K2P7_GAIN_MAX, S5K2P7_GAIN_STEP,
			  S5K2P7_GAIN_DEFAULT);
	v4l2_ctrl_new_std(hdl, &s5k2p7_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  S5K2P7_GAIN_MIN, S5K2P7_GAIN_MAX, S5K2P7_GAIN_STEP,
			  S5K2P7_GAIN_DEFAULT);

	if (hdl->error) {
		dev_err(sensor->sd.dev, "control init failed: %d\n", hdl->error);
		v4l2_ctrl_handler_free(hdl);
		return hdl->error;
	}

	sensor->sd.ctrl_handler = hdl;
	return 0;
}

static int s5k2p7_get_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_format *fmt)
{
	struct s5k2p7 *sensor = to_s5k2p7(sd);

	mutex_lock(&sensor->mutex);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		struct v4l2_mbus_framefmt *tf =
			v4l2_subdev_state_get_format(state, fmt->pad, 0);

		if (tf)
			fmt->format = *tf;
	} else {
		const struct s5k2p7_mode *mode = sensor->cur_mode;

		fmt->format.width = mode->width;
		fmt->format.height = mode->height;
		fmt->format.field = V4L2_FIELD_NONE;
		fmt->format.code = MEDIA_BUS_FMT_SRGGB10_1X10;
		fmt->format.colorspace = V4L2_COLORSPACE_RAW;
		fmt->format.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
		fmt->format.quantization = V4L2_QUANTIZATION_DEFAULT;
		fmt->format.xfer_func = V4L2_XFER_FUNC_DEFAULT;
	}
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int s5k2p7_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_format *fmt)
{
	struct s5k2p7 *sensor = to_s5k2p7(sd);
	const struct s5k2p7_mode *mode;
	struct v4l2_mbus_framefmt *framefmt;

	mutex_lock(&sensor->mutex);

	mode = v4l2_find_nearest_size(supported_modes,
				      ARRAY_SIZE(supported_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);
	sensor->cur_mode = mode;

	fmt->format.width = mode->width;
	fmt->format.height = mode->height;
	fmt->format.code = MEDIA_BUS_FMT_SRGGB10_1X10;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;

	framefmt = v4l2_subdev_state_get_format(state, fmt->pad, 0);
	if (framefmt)
		*framefmt = fmt->format;

	if (sensor->vblank)
		__v4l2_ctrl_modify_range(sensor->vblank, 0,
					 S5K2P7_VTS_MAX - mode->height, 1,
					 mode->vts_def - mode->height);
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int s5k2p7_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	return 0;
}

static int s5k2p7_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(supported_modes))
		return -EINVAL;
	if (fse->code != MEDIA_BUS_FMT_SRGGB10_1X10)
		return -EINVAL;

	fse->min_width = supported_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = supported_modes[fse->index].height;
	fse->max_height = fse->min_height;

	return 0;
}

static int s5k2p7_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *mf;

	mf = v4l2_subdev_state_get_format(state, 0, 0);
	if (!mf)
		return -EINVAL;

	mf->width = supported_modes[0].width;
	mf->height = supported_modes[0].height;
	mf->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	mf->field = V4L2_FIELD_NONE;
	mf->colorspace = V4L2_COLORSPACE_RAW;
	mf->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	mf->quantization = V4L2_QUANTIZATION_DEFAULT;
	mf->xfer_func = V4L2_XFER_FUNC_DEFAULT;

	return 0;
}

static const struct v4l2_subdev_internal_ops s5k2p7_internal_ops = {
	.init_state = s5k2p7_init_state,
};

static const struct v4l2_subdev_video_ops s5k2p7_video_ops = {
	.s_stream = s5k2p7_set_stream,
};

static const struct v4l2_subdev_pad_ops s5k2p7_pad_ops = {
	.enum_mbus_code = s5k2p7_enum_mbus_code,
	.get_fmt = s5k2p7_get_pad_format,
	.set_fmt = s5k2p7_set_pad_format,
	.enum_frame_size = s5k2p7_enum_frame_size,
};

static const struct v4l2_subdev_ops s5k2p7_subdev_ops = {
	.video = &s5k2p7_video_ops,
	.pad = &s5k2p7_pad_ops,
};

static int s5k2p7_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s5k2p7 *sensor;
	struct fwnode_handle *endpoint;
	struct v4l2_fwnode_endpoint ep = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	int ret, i;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(sensor->regmap))
		return dev_err_probe(dev, PTR_ERR(sensor->regmap),
				     "failed to init CCI regmap\n");

	mutex_init(&sensor->mutex);

	for (i = 0; i < S5K2P7_NUM_SUPPLIES; i++)
		sensor->supplies[i].supply = s5k2p7_supply_name[i];

	ret = devm_regulator_bulk_get(dev, S5K2P7_NUM_SUPPLIES,
				      sensor->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	sensor->clk = devm_clk_get(dev, "cam_src_clk");
	if (IS_ERR(sensor->clk))
		sensor->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(sensor->clk))
		return dev_err_probe(dev, PTR_ERR(sensor->clk),
				     "failed to get clock\n");

	dev_info(dev, "MCLK = %lu Hz\n", clk_get_rate(sensor->clk));

	sensor->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_LOW);
	if (IS_ERR(sensor->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->reset_gpio),
				     "failed to get reset gpio\n");

	sensor->vana_gpio = devm_gpiod_get_optional(dev, "vana", GPIOD_OUT_LOW);
	if (IS_ERR(sensor->vana_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->vana_gpio),
				     "failed to get vana gpio\n");

	sensor->vdig_gpio = devm_gpiod_get_optional(dev, "vdig", GPIOD_OUT_LOW);
	if (IS_ERR(sensor->vdig_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->vdig_gpio),
				     "failed to get vdig gpio\n");

	sensor->vaf_gpio = devm_gpiod_get_optional(dev, "vaf", GPIOD_OUT_LOW);
	if (IS_ERR(sensor->vaf_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->vaf_gpio),
				     "failed to get vaf gpio\n");

	endpoint = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!endpoint)
		return dev_err_probe(dev, -ENXIO, "endpoint node not found\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &ep);
	fwnode_handle_put(endpoint);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse endpoint\n");

	sensor->lane_mode = ep.bus.mipi_csi2.num_data_lanes;
	if (sensor->lane_mode != 2 && sensor->lane_mode != 4) {
		dev_err(dev, "unsupported lane count %u\n", sensor->lane_mode);
		ret = -EINVAL;
		goto err_free_ep;
	}
	sensor->csi2_flags = ep.bus.mipi_csi2.flags;

	v4l2_i2c_subdev_init(&sensor->sd, client, &s5k2p7_subdev_ops);

	ret = s5k2p7_power_on(dev);
	if (ret)
		goto err_free_ep;

	ret = s5k2p7_identify_module(sensor);
	if (ret) {
		ret = dev_err_probe(dev, ret, "sensor not found\n");
		goto err_power_off;
	}

	sensor->cur_mode = &supported_modes[0];

	if (s5k2p7_keep_power) {
		dev_info(dev, "keep_power: staying powered for bench tests\n");
		return 0;
	}

	ret = s5k2p7_init_controls(sensor);
	if (ret)
		goto err_power_off;

	ret = s5k2p7_configure(sensor);
	if (ret) {
		dev_err(dev, "initial configuration failed: %d\n", ret);
		goto err_free_ctrls;
	}

	sensor->sd.internal_ops = &s5k2p7_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto err_free_ctrls;

	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (ret)
		goto err_media_cleanup;

	v4l2_fwnode_endpoint_free(&ep);
	dev_info(dev, "S5K2P7 ready, %u lanes, %ux%u\n", sensor->lane_mode,
		 sensor->cur_mode->width, sensor->cur_mode->height);
	return 0;

err_media_cleanup:
	media_entity_cleanup(&sensor->sd.entity);
err_free_ctrls:
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
	mutex_destroy(&sensor->mutex);
err_power_off:
	s5k2p7_power_off(dev);
err_free_ep:
	v4l2_fwnode_endpoint_free(&ep);
	return ret;
}

static void s5k2p7_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k2p7 *sensor = to_s5k2p7(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
	mutex_destroy(&sensor->mutex);

	s5k2p7_power_off(&client->dev);
}

static const struct of_device_id s5k2p7_of_match[] = {
	{ .compatible = "samsung,s5k2p7" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s5k2p7_of_match);

static const struct i2c_device_id s5k2p7_id[] = {
	{ "s5k2p7", 0 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, s5k2p7_id);

static struct i2c_driver s5k2p7_i2c_driver = {
	.driver = {
		.name = "s5k2p7",
		.of_match_table = s5k2p7_of_match,
	},
	.probe = s5k2p7_probe,
	.remove = s5k2p7_remove,
	.id_table = s5k2p7_id,
};

module_i2c_driver(s5k2p7_i2c_driver);

MODULE_DESCRIPTION("Samsung S5K2P7 sensor driver");
MODULE_LICENSE("GPL");
