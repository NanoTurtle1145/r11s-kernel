// SPDX-License-Identifier: GPL-2.0
/*
 * Sony IMX398 CMOS image sensor driver (mainline V4L2 subdev).
 *
 * The IMX398 is a 1/2.8" 16MP sensor used as the primary camera on the
 * OPPO R11s / R11st (SDM660, OPPO model 17011).
 *
 * Register sequences below are taken from the vendor camera library
 *   libmmcamera_imx398.so  (/vendor/lib, ColorOS 5, OPPO 17011)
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
 * IMX398 uses 16-bit register addresses and 8-bit register values.  The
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

#define IMX398_REG_MODE_SELECT		CCI_REG8(0x0100)
#define IMX398_MODE_STANDBY		0x00
#define IMX398_MODE_STREAMING		0x01
#define IMX398_REG_SOFT_RESET		CCI_REG8(0x0103)

/* Device ID, 0x0016 == 0xb9 on this module */
#define IMX398_REG_CHIP_ID		CCI_REG8(0x0016)
#define IMX398_CHIP_ID			0xb9

#define IMX398_REG_VTS			CCI_REG16(0x0340)
#define IMX398_REG_HTS			CCI_REG16(0x0342)

#define IMX398_REG_EXPOSURE		CCI_REG16(0x0202)
#define IMX398_REG_ANALOG_GAIN		CCI_REG16(0x0204)
#define IMX398_REG_DIGITAL_GAIN		CCI_REG16(0x020e)

#define IMX398_VTS_MAX			0x7fff
#define IMX398_EXPOSURE_MIN		4
#define IMX398_EXPOSURE_STEP		1
#define IMX398_GAIN_MIN			0
#define IMX398_GAIN_MAX			0xffff
#define IMX398_GAIN_DEFAULT		0
#define IMX398_GAIN_STEP		1

static bool imx398_keep_power;
module_param(imx398_keep_power, bool, 0644);

#define IMX398_NUM_SUPPLIES		3
static const char * const imx398_supply_name[IMX398_NUM_SUPPLIES] = {
	"vio", "vana", "vdig",
};

struct imx398_reg_list {
	u32 num_of_regs;
	const struct cci_reg_sequence *regs;
};

struct imx398_mode {
	u32 width;
	u32 height;
	u32 hts_def;
	u32 vts_def;
	u32 link_freq_index;
	struct imx398_reg_list reg_list;
	struct v4l2_rect crop;
};

struct imx398 {
	struct regmap *regmap;
	struct clk *clk;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vana_gpio;
	struct gpio_desc *vdig_gpio;
	struct regulator_bulk_data supplies[IMX398_NUM_SUPPLIES];

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct mutex mutex;

	const struct imx398_mode *cur_mode;

	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;

	u32 csi2_flags;
	u8 lane_mode;
};

static inline struct imx398 *to_imx398(struct v4l2_subdev *sd)
{
	return container_of(sd, struct imx398, sd);
}

/* vendor init sequence, OPPO 17011 libmmcamera_imx398.so (1003 entries) */
static const struct cci_reg_sequence imx398_init_regs[] = {
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x0136), 0x18 },
	{ CCI_REG8(0x0137), 0x00 },
	{ CCI_REG8(0x307b), 0x01 },
	{ CCI_REG8(0x307c), 0x01 },
	{ CCI_REG8(0x307d), 0x01 },
	{ CCI_REG8(0x307e), 0x01 },
	{ CCI_REG8(0x30f4), 0x01 },
	{ CCI_REG8(0x30f5), 0x7a },
	{ CCI_REG8(0x30f6), 0x00 },
	{ CCI_REG8(0x30f7), 0xec },
	{ CCI_REG8(0x30fc), 0x01 },
	{ CCI_REG8(0x3101), 0x01 },
	{ CCI_REG8(0x3103), 0x00 },
	{ CCI_REG8(0x5b2f), 0x08 },
	{ CCI_REG8(0x5d32), 0x05 },
	{ CCI_REG8(0x5d7c), 0x00 },
	{ CCI_REG8(0x5d7d), 0x00 },
	{ CCI_REG8(0x5db9), 0x01 },
	{ CCI_REG8(0x5e43), 0x00 },
	{ CCI_REG8(0x6300), 0x00 },
	{ CCI_REG8(0x6301), 0xea },
	{ CCI_REG8(0x6302), 0x00 },
	{ CCI_REG8(0x6303), 0xb4 },
	{ CCI_REG8(0x6564), 0x00 },
	{ CCI_REG8(0x6565), 0xb6 },
	{ CCI_REG8(0x6566), 0x00 },
	{ CCI_REG8(0x6567), 0xe6 },
	{ CCI_REG8(0x6714), 0x01 },
	{ CCI_REG8(0x6758), 0x0b },
	{ CCI_REG8(0x6910), 0x04 },
	{ CCI_REG8(0x6916), 0x01 },
	{ CCI_REG8(0x6918), 0x04 },
	{ CCI_REG8(0x691e), 0x01 },
	{ CCI_REG8(0x6931), 0x01 },
	{ CCI_REG8(0x6937), 0x02 },
	{ CCI_REG8(0x693b), 0x02 },
	{ CCI_REG8(0x6d00), 0x4a },
	{ CCI_REG8(0x6d01), 0x41 },
	{ CCI_REG8(0x6d02), 0x23 },
	{ CCI_REG8(0x6d05), 0x4c },
	{ CCI_REG8(0x6d06), 0x10 },
	{ CCI_REG8(0x6d08), 0x30 },
	{ CCI_REG8(0x6d09), 0x38 },
	{ CCI_REG8(0x6d0a), 0x2c },
	{ CCI_REG8(0x6d0b), 0x2d },
	{ CCI_REG8(0x6d0c), 0x34 },
	{ CCI_REG8(0x6d0d), 0x42 },
	{ CCI_REG8(0x6d19), 0x1c },
	{ CCI_REG8(0x6d1a), 0x71 },
	{ CCI_REG8(0x6d1b), 0xc6 },
	{ CCI_REG8(0x6d1c), 0x94 },
	{ CCI_REG8(0x6d24), 0xe4 },
	{ CCI_REG8(0x6d30), 0x0a },
	{ CCI_REG8(0x6d31), 0x01 },
	{ CCI_REG8(0x6d33), 0x0b },
	{ CCI_REG8(0x6d34), 0x05 },
	{ CCI_REG8(0x6d35), 0x00 },
	{ CCI_REG8(0x83c2), 0x03 },
	{ CCI_REG8(0x83c3), 0x08 },
	{ CCI_REG8(0x83c4), 0x48 },
	{ CCI_REG8(0x83c7), 0x08 },
	{ CCI_REG8(0x83cb), 0x00 },
	{ CCI_REG8(0x927c), 0x00 },
	{ CCI_REG8(0x927d), 0x00 },
	{ CCI_REG8(0x927e), 0x00 },
	{ CCI_REG8(0x927f), 0x00 },
	{ CCI_REG8(0xb101), 0xff },
	{ CCI_REG8(0xb103), 0xff },
	{ CCI_REG8(0xb105), 0xff },
	{ CCI_REG8(0xb107), 0xff },
	{ CCI_REG8(0xb109), 0xff },
	{ CCI_REG8(0xb10b), 0xff },
	{ CCI_REG8(0xb10d), 0xff },
	{ CCI_REG8(0xb10f), 0xff },
	{ CCI_REG8(0xb111), 0xff },
	{ CCI_REG8(0xb163), 0x3c },
	{ CCI_REG8(0xb2d6), 0x80 },
	{ CCI_REG8(0xc2a0), 0x08 },
	{ CCI_REG8(0xc2a3), 0x03 },
	{ CCI_REG8(0xc2a5), 0x08 },
	{ CCI_REG8(0xc2a6), 0x48 },
	{ CCI_REG8(0xc2a9), 0x00 },
	{ CCI_REG8(0xf800), 0x5e },
	{ CCI_REG8(0xf801), 0x5e },
	{ CCI_REG8(0xf802), 0xcd },
	{ CCI_REG8(0xf803), 0x20 },
	{ CCI_REG8(0xf804), 0x55 },
	{ CCI_REG8(0xf805), 0xd4 },
	{ CCI_REG8(0xf806), 0x1f },
	{ CCI_REG8(0xf808), 0xf8 },
	{ CCI_REG8(0xf809), 0x3a },
	{ CCI_REG8(0xf80a), 0xf1 },
	{ CCI_REG8(0xf80b), 0x7e },
	{ CCI_REG8(0xf80c), 0x55 },
	{ CCI_REG8(0xf80d), 0x38 },
	{ CCI_REG8(0xf80e), 0xe3 },
	{ CCI_REG8(0xf810), 0x74 },
	{ CCI_REG8(0xf811), 0x41 },
	{ CCI_REG8(0xf812), 0xbf },
	{ CCI_REG8(0xf844), 0x40 },
	{ CCI_REG8(0xf845), 0xba },
	{ CCI_REG8(0xf846), 0x70 },
	{ CCI_REG8(0xf847), 0x47 },
	{ CCI_REG8(0xf848), 0xc0 },
	{ CCI_REG8(0xf849), 0xba },
	{ CCI_REG8(0xf84a), 0x70 },
	{ CCI_REG8(0xf84b), 0x47 },
	{ CCI_REG8(0xf84c), 0x82 },
	{ CCI_REG8(0xf84d), 0xf6 },
	{ CCI_REG8(0xf84e), 0x32 },
	{ CCI_REG8(0xf84f), 0xfd },
	{ CCI_REG8(0xf851), 0xf0 },
	{ CCI_REG8(0xf852), 0x02 },
	{ CCI_REG8(0xf853), 0xf8 },
	{ CCI_REG8(0xf854), 0x81 },
	{ CCI_REG8(0xf855), 0xf6 },
	{ CCI_REG8(0xf856), 0xc0 },
	{ CCI_REG8(0xf857), 0xff },
	{ CCI_REG8(0xf858), 0x10 },
	{ CCI_REG8(0xf859), 0xb5 },
	{ CCI_REG8(0xf85a), 0x0d },
	{ CCI_REG8(0xf85b), 0x48 },
	{ CCI_REG8(0xf85c), 0x40 },
	{ CCI_REG8(0xf85d), 0x7a },
	{ CCI_REG8(0xf85e), 0x01 },
	{ CCI_REG8(0xf85f), 0x28 },
	{ CCI_REG8(0xf860), 0x15 },
	{ CCI_REG8(0xf861), 0xd1 },
	{ CCI_REG8(0xf862), 0x0c },
	{ CCI_REG8(0xf863), 0x49 },
	{ CCI_REG8(0xf864), 0x0c },
	{ CCI_REG8(0xf865), 0x46 },
	{ CCI_REG8(0xf866), 0x40 },
	{ CCI_REG8(0xf867), 0x3c },
	{ CCI_REG8(0xf868), 0x48 },
	{ CCI_REG8(0xf869), 0x8a },
	{ CCI_REG8(0xf86a), 0x62 },
	{ CCI_REG8(0xf86b), 0x8a },
	{ CCI_REG8(0xf86c), 0x80 },
	{ CCI_REG8(0xf86d), 0x1a },
	{ CCI_REG8(0xf86e), 0x8a },
	{ CCI_REG8(0xf86f), 0x89 },
	{ CCI_REG8(0xf871), 0xb2 },
	{ CCI_REG8(0xf872), 0x10 },
	{ CCI_REG8(0xf873), 0x18 },
	{ CCI_REG8(0xf874), 0x0a },
	{ CCI_REG8(0xf875), 0x46 },
	{ CCI_REG8(0xf876), 0x20 },
	{ CCI_REG8(0xf877), 0x32 },
	{ CCI_REG8(0xf878), 0x12 },
	{ CCI_REG8(0xf879), 0x88 },
	{ CCI_REG8(0xf87a), 0x90 },
	{ CCI_REG8(0xf87b), 0x42 },
	{ CCI_REG8(0xf87d), 0xda },
	{ CCI_REG8(0xf87e), 0x10 },
	{ CCI_REG8(0xf87f), 0x46 },
	{ CCI_REG8(0xf880), 0x80 },
	{ CCI_REG8(0xf881), 0xb2 },
	{ CCI_REG8(0xf882), 0x88 },
	{ CCI_REG8(0xf883), 0x81 },
	{ CCI_REG8(0xf884), 0x84 },
	{ CCI_REG8(0xf885), 0xf6 },
	{ CCI_REG8(0xf886), 0xd2 },
	{ CCI_REG8(0xf887), 0xf9 },
	{ CCI_REG8(0xf888), 0xe0 },
	{ CCI_REG8(0xf889), 0x67 },
	{ CCI_REG8(0xf88a), 0x85 },
	{ CCI_REG8(0xf88b), 0xf6 },
	{ CCI_REG8(0xf88c), 0xa1 },
	{ CCI_REG8(0xf88d), 0xfc },
	{ CCI_REG8(0xf88e), 0x10 },
	{ CCI_REG8(0xf88f), 0xbd },
	{ CCI_REG8(0xf891), 0x18 },
	{ CCI_REG8(0xf892), 0x21 },
	{ CCI_REG8(0xf893), 0x24 },
	{ CCI_REG8(0xf895), 0x18 },
	{ CCI_REG8(0xf896), 0x19 },
	{ CCI_REG8(0xf897), 0xb4 },
	{ CCI_REG8(0x4e29), 0x01 },
	{ CCI_REG8(0x3013), 0x07 },
	{ CCI_REG8(0x3035), 0x01 },
	{ CCI_REG8(0x3051), 0x00 },
	{ CCI_REG8(0x3056), 0x02 },
	{ CCI_REG8(0x3057), 0x01 },
	{ CCI_REG8(0x3060), 0x00 },
	{ CCI_REG8(0x310b), 0x48 },
	{ CCI_REG8(0x310e), 0x02 },
	{ CCI_REG8(0x310f), 0x2a },
	{ CCI_REG8(0x3150), 0x0f },
	{ CCI_REG8(0x3158), 0x02 },
	{ CCI_REG8(0x3159), 0x02 },
	{ CCI_REG8(0x315a), 0x02 },
	{ CCI_REG8(0x315b), 0x03 },
	{ CCI_REG8(0x3160), 0x18 },
	{ CCI_REG8(0x8349), 0x00 },
	{ CCI_REG8(0x8435), 0x00 },
	{ CCI_REG8(0x8455), 0x00 },
	{ CCI_REG8(0x847c), 0x00 },
	{ CCI_REG8(0x84fb), 0x01 },
	{ CCI_REG8(0x8865), 0x8c },
	{ CCI_REG8(0x8867), 0x4b },
	{ CCI_REG8(0x8869), 0x8c },
	{ CCI_REG8(0x886b), 0x4b },
	{ CCI_REG8(0x886d), 0x8c },
	{ CCI_REG8(0x886f), 0x4b },
	{ CCI_REG8(0x8870), 0x40 },
	{ CCI_REG8(0x90a8), 0x1a },
	{ CCI_REG8(0x90a9), 0x04 },
	{ CCI_REG8(0x90aa), 0x20 },
	{ CCI_REG8(0x90ab), 0x20 },
	{ CCI_REG8(0x90ac), 0x13 },
	{ CCI_REG8(0x90ad), 0x13 },
	{ CCI_REG8(0x9236), 0x04 },
	{ CCI_REG8(0x9257), 0x96 },
	{ CCI_REG8(0x9258), 0x03 },
	{ CCI_REG8(0x9308), 0xaa },
	{ CCI_REG8(0x933a), 0x02 },
	{ CCI_REG8(0x933b), 0x02 },
	{ CCI_REG8(0x933d), 0x05 },
	{ CCI_REG8(0x933e), 0x05 },
	{ CCI_REG8(0x933f), 0x05 },
	{ CCI_REG8(0x934b), 0x1b },
	{ CCI_REG8(0x934c), 0x0a },
	{ CCI_REG8(0x9356), 0x8c },
	{ CCI_REG8(0x9357), 0x50 },
	{ CCI_REG8(0x9358), 0x1b },
	{ CCI_REG8(0x9359), 0x8c },
	{ CCI_REG8(0x935a), 0x1b },
	{ CCI_REG8(0x935b), 0x0a },
	{ CCI_REG8(0x9360), 0x1b },
	{ CCI_REG8(0x9361), 0x0a },
	{ CCI_REG8(0x9362), 0x8c },
	{ CCI_REG8(0x9363), 0x50 },
	{ CCI_REG8(0x9364), 0x1b },
	{ CCI_REG8(0x9365), 0x8c },
	{ CCI_REG8(0x9366), 0x1b },
	{ CCI_REG8(0x9367), 0x0a },
	{ CCI_REG8(0x940d), 0x07 },
	{ CCI_REG8(0x940e), 0x07 },
	{ CCI_REG8(0x9414), 0x06 },
	{ CCI_REG8(0x942f), 0x09 },
	{ CCI_REG8(0x9430), 0x09 },
	{ CCI_REG8(0x9431), 0x09 },
	{ CCI_REG8(0x9432), 0x09 },
	{ CCI_REG8(0x9433), 0x09 },
	{ CCI_REG8(0x9434), 0x09 },
	{ CCI_REG8(0x9435), 0x09 },
	{ CCI_REG8(0x9436), 0x09 },
	{ CCI_REG8(0x9437), 0x09 },
	{ CCI_REG8(0x9438), 0x09 },
	{ CCI_REG8(0x9439), 0x09 },
	{ CCI_REG8(0x943a), 0x09 },
	{ CCI_REG8(0x943b), 0x09 },
	{ CCI_REG8(0x943c), 0x0b },
	{ CCI_REG8(0x943d), 0x0b },
	{ CCI_REG8(0x943f), 0x09 },
	{ CCI_REG8(0x9441), 0x09 },
	{ CCI_REG8(0x9443), 0x09 },
	{ CCI_REG8(0x9445), 0x09 },
	{ CCI_REG8(0x9447), 0x09 },
	{ CCI_REG8(0x9449), 0x09 },
	{ CCI_REG8(0x944b), 0x09 },
	{ CCI_REG8(0x944d), 0x09 },
	{ CCI_REG8(0x944f), 0x09 },
	{ CCI_REG8(0x9451), 0x09 },
	{ CCI_REG8(0x9453), 0x09 },
	{ CCI_REG8(0x9455), 0x09 },
	{ CCI_REG8(0x9456), 0x0a },
	{ CCI_REG8(0x9458), 0x09 },
	{ CCI_REG8(0x945a), 0x09 },
	{ CCI_REG8(0x945b), 0x09 },
	{ CCI_REG8(0x945c), 0x09 },
	{ CCI_REG8(0x945d), 0x09 },
	{ CCI_REG8(0x945e), 0x09 },
	{ CCI_REG8(0x945f), 0x07 },
	{ CCI_REG8(0x9460), 0x0b },
	{ CCI_REG8(0x9461), 0x07 },
	{ CCI_REG8(0x9462), 0x0b },
	{ CCI_REG8(0x9463), 0x09 },
	{ CCI_REG8(0x9464), 0x09 },
	{ CCI_REG8(0x9465), 0x09 },
	{ CCI_REG8(0x9466), 0x09 },
	{ CCI_REG8(0x9467), 0x09 },
	{ CCI_REG8(0x9468), 0x09 },
	{ CCI_REG8(0x9469), 0x09 },
	{ CCI_REG8(0x946a), 0x09 },
	{ CCI_REG8(0x9473), 0x08 },
	{ CCI_REG8(0x9474), 0x08 },
	{ CCI_REG8(0x9475), 0x08 },
	{ CCI_REG8(0x9476), 0x08 },
	{ CCI_REG8(0x9477), 0x08 },
	{ CCI_REG8(0x9478), 0x08 },
	{ CCI_REG8(0x9479), 0x08 },
	{ CCI_REG8(0x947a), 0x08 },
	{ CCI_REG8(0x947b), 0x08 },
	{ CCI_REG8(0x9480), 0x01 },
	{ CCI_REG8(0x9481), 0x01 },
	{ CCI_REG8(0x9484), 0x01 },
	{ CCI_REG8(0x9485), 0x01 },
	{ CCI_REG8(0x9503), 0x07 },
	{ CCI_REG8(0x9504), 0x07 },
	{ CCI_REG8(0x9505), 0x07 },
	{ CCI_REG8(0x9506), 0x00 },
	{ CCI_REG8(0x9507), 0x00 },
	{ CCI_REG8(0x9508), 0x00 },
	{ CCI_REG8(0x950b), 0x14 },
	{ CCI_REG8(0x950d), 0x14 },
	{ CCI_REG8(0x950f), 0x14 },
	{ CCI_REG8(0x9510), 0x01 },
	{ CCI_REG8(0x9511), 0x00 },
	{ CCI_REG8(0x9512), 0x01 },
	{ CCI_REG8(0x9513), 0x00 },
	{ CCI_REG8(0x9514), 0x01 },
	{ CCI_REG8(0x9515), 0x00 },
	{ CCI_REG8(0x9526), 0x18 },
	{ CCI_REG8(0x9527), 0x18 },
	{ CCI_REG8(0x9528), 0x18 },
	{ CCI_REG8(0x9619), 0xa0 },
	{ CCI_REG8(0x961b), 0xa0 },
	{ CCI_REG8(0x961d), 0xa0 },
	{ CCI_REG8(0x961f), 0x20 },
	{ CCI_REG8(0x9621), 0x20 },
	{ CCI_REG8(0x9623), 0x20 },
	{ CCI_REG8(0x9625), 0xa0 },
	{ CCI_REG8(0x9627), 0xa0 },
	{ CCI_REG8(0x9629), 0xa0 },
	{ CCI_REG8(0x962b), 0x20 },
	{ CCI_REG8(0x962d), 0x20 },
	{ CCI_REG8(0x962f), 0x20 },
	{ CCI_REG8(0x970d), 0x2c },
	{ CCI_REG8(0x9711), 0xc8 },
	{ CCI_REG8(0x9713), 0xaa },
	{ CCI_REG8(0x9715), 0x72 },
	{ CCI_REG8(0x9717), 0x64 },
	{ CCI_REG8(0x9719), 0xa0 },
	{ CCI_REG8(0x971b), 0xa0 },
	{ CCI_REG8(0x971d), 0xa0 },
	{ CCI_REG8(0x971f), 0x20 },
	{ CCI_REG8(0x9721), 0x20 },
	{ CCI_REG8(0x9723), 0x20 },
	{ CCI_REG8(0x9725), 0xa0 },
	{ CCI_REG8(0x9727), 0xa0 },
	{ CCI_REG8(0x9729), 0xa0 },
	{ CCI_REG8(0x972b), 0x20 },
	{ CCI_REG8(0x972d), 0x20 },
	{ CCI_REG8(0x972f), 0x20 },
	{ CCI_REG8(0x9795), 0x0a },
	{ CCI_REG8(0x9797), 0x02 },
	{ CCI_REG8(0x9799), 0x00 },
	{ CCI_REG8(0x979d), 0x0e },
	{ CCI_REG8(0x979f), 0x0a },
	{ CCI_REG8(0x97a0), 0x20 },
	{ CCI_REG8(0x97a1), 0x13 },
	{ CCI_REG8(0x97a2), 0x10 },
	{ CCI_REG8(0x97a3), 0x20 },
	{ CCI_REG8(0x97a4), 0x13 },
	{ CCI_REG8(0x97a5), 0x10 },
	{ CCI_REG8(0x9901), 0x35 },
	{ CCI_REG8(0x9903), 0x23 },
	{ CCI_REG8(0x9905), 0x23 },
	{ CCI_REG8(0x9906), 0x00 },
	{ CCI_REG8(0x9907), 0x31 },
	{ CCI_REG8(0x9908), 0x00 },
	{ CCI_REG8(0x9909), 0x1b },
	{ CCI_REG8(0x990a), 0x00 },
	{ CCI_REG8(0x990b), 0x15 },
	{ CCI_REG8(0x990d), 0x3f },
	{ CCI_REG8(0x990f), 0x3f },
	{ CCI_REG8(0x9911), 0x3f },
	{ CCI_REG8(0x9913), 0x64 },
	{ CCI_REG8(0x9915), 0x64 },
	{ CCI_REG8(0x9917), 0x64 },
	{ CCI_REG8(0x9919), 0x50 },
	{ CCI_REG8(0x991b), 0x60 },
	{ CCI_REG8(0x991d), 0x65 },
	{ CCI_REG8(0x991f), 0x01 },
	{ CCI_REG8(0x9921), 0x01 },
	{ CCI_REG8(0x9923), 0x01 },
	{ CCI_REG8(0x9925), 0x23 },
	{ CCI_REG8(0x9927), 0x23 },
	{ CCI_REG8(0x9929), 0x23 },
	{ CCI_REG8(0x992b), 0x2f },
	{ CCI_REG8(0x992d), 0x1a },
	{ CCI_REG8(0x992f), 0x14 },
	{ CCI_REG8(0x9931), 0x3f },
	{ CCI_REG8(0x9933), 0x3f },
	{ CCI_REG8(0x9935), 0x3f },
	{ CCI_REG8(0x9937), 0x6b },
	{ CCI_REG8(0x9939), 0x7c },
	{ CCI_REG8(0x993b), 0x81 },
	{ CCI_REG8(0x9943), 0x0f },
	{ CCI_REG8(0x9945), 0x0f },
	{ CCI_REG8(0x9947), 0x0f },
	{ CCI_REG8(0x9949), 0x0f },
	{ CCI_REG8(0x994b), 0x0f },
	{ CCI_REG8(0x994d), 0x0f },
	{ CCI_REG8(0x994f), 0x42 },
	{ CCI_REG8(0x9951), 0x0f },
	{ CCI_REG8(0x9953), 0x0b },
	{ CCI_REG8(0x9955), 0x5a },
	{ CCI_REG8(0x9957), 0x13 },
	{ CCI_REG8(0x9959), 0x0c },
	{ CCI_REG8(0x995a), 0x00 },
	{ CCI_REG8(0x995b), 0x00 },
	{ CCI_REG8(0x995c), 0x00 },
	{ CCI_REG8(0x996b), 0x00 },
	{ CCI_REG8(0x996d), 0x10 },
	{ CCI_REG8(0x996f), 0x10 },
	{ CCI_REG8(0x9971), 0xc8 },
	{ CCI_REG8(0x9973), 0x32 },
	{ CCI_REG8(0x9975), 0x04 },
	{ CCI_REG8(0x9976), 0x0a },
	{ CCI_REG8(0x9977), 0x0a },
	{ CCI_REG8(0x9978), 0x0a },
	{ CCI_REG8(0x99a4), 0x2f },
	{ CCI_REG8(0x99a5), 0x2f },
	{ CCI_REG8(0x99a6), 0x2f },
	{ CCI_REG8(0x99a7), 0x0a },
	{ CCI_REG8(0x99a8), 0x0a },
	{ CCI_REG8(0x99a9), 0x0a },
	{ CCI_REG8(0x99aa), 0x2f },
	{ CCI_REG8(0x99ab), 0x2f },
	{ CCI_REG8(0x99ac), 0x2f },
	{ CCI_REG8(0x99ad), 0x00 },
	{ CCI_REG8(0x99ae), 0x00 },
	{ CCI_REG8(0x99af), 0x00 },
	{ CCI_REG8(0x99b0), 0x40 },
	{ CCI_REG8(0x99b1), 0x40 },
	{ CCI_REG8(0x99b2), 0x40 },
	{ CCI_REG8(0x99b3), 0x30 },
	{ CCI_REG8(0x99b4), 0x30 },
	{ CCI_REG8(0x99b5), 0x30 },
	{ CCI_REG8(0x99bb), 0x0a },
	{ CCI_REG8(0x99bd), 0x0a },
	{ CCI_REG8(0x99bf), 0x0a },
	{ CCI_REG8(0x99c0), 0x09 },
	{ CCI_REG8(0x99c1), 0x09 },
	{ CCI_REG8(0x99c2), 0x09 },
	{ CCI_REG8(0x99c6), 0x3c },
	{ CCI_REG8(0x99c7), 0x3c },
	{ CCI_REG8(0x99c8), 0x3c },
	{ CCI_REG8(0x99c9), 0xff },
	{ CCI_REG8(0x99ca), 0xff },
	{ CCI_REG8(0x99cb), 0xff },
	{ CCI_REG8(0x9a01), 0x35 },
	{ CCI_REG8(0x9a03), 0x14 },
	{ CCI_REG8(0x9a05), 0x14 },
	{ CCI_REG8(0x9a07), 0x31 },
	{ CCI_REG8(0x9a09), 0x1b },
	{ CCI_REG8(0x9a0b), 0x15 },
	{ CCI_REG8(0x9a0d), 0x1e },
	{ CCI_REG8(0x9a0f), 0x1e },
	{ CCI_REG8(0x9a11), 0x1e },
	{ CCI_REG8(0x9a13), 0x64 },
	{ CCI_REG8(0x9a15), 0x64 },
	{ CCI_REG8(0x9a17), 0x64 },
	{ CCI_REG8(0x9a19), 0x50 },
	{ CCI_REG8(0x9a1b), 0x60 },
	{ CCI_REG8(0x9a1d), 0x65 },
	{ CCI_REG8(0x9a1f), 0x01 },
	{ CCI_REG8(0x9a21), 0x01 },
	{ CCI_REG8(0x9a23), 0x01 },
	{ CCI_REG8(0x9a25), 0x14 },
	{ CCI_REG8(0x9a27), 0x14 },
	{ CCI_REG8(0x9a29), 0x14 },
	{ CCI_REG8(0x9a2b), 0x2f },
	{ CCI_REG8(0x9a2d), 0x1a },
	{ CCI_REG8(0x9a2f), 0x14 },
	{ CCI_REG8(0x9a31), 0x1e },
	{ CCI_REG8(0x9a33), 0x1e },
	{ CCI_REG8(0x9a35), 0x1e },
	{ CCI_REG8(0x9a37), 0x6b },
	{ CCI_REG8(0x9a39), 0x7c },
	{ CCI_REG8(0x9a3b), 0x81 },
	{ CCI_REG8(0x9a3d), 0x00 },
	{ CCI_REG8(0x9a3f), 0x00 },
	{ CCI_REG8(0x9a41), 0x00 },
	{ CCI_REG8(0x9a4f), 0x42 },
	{ CCI_REG8(0x9a51), 0x0f },
	{ CCI_REG8(0x9a53), 0x0b },
	{ CCI_REG8(0x9a55), 0x5a },
	{ CCI_REG8(0x9a57), 0x13 },
	{ CCI_REG8(0x9a59), 0x0c },
	{ CCI_REG8(0x9a5a), 0x00 },
	{ CCI_REG8(0x9a5b), 0x00 },
	{ CCI_REG8(0x9a5c), 0x00 },
	{ CCI_REG8(0x9a6b), 0x00 },
	{ CCI_REG8(0x9a6d), 0x10 },
	{ CCI_REG8(0x9a6f), 0x10 },
	{ CCI_REG8(0x9a71), 0xc8 },
	{ CCI_REG8(0x9a73), 0x32 },
	{ CCI_REG8(0x9a75), 0x04 },
	{ CCI_REG8(0x9aa4), 0x3f },
	{ CCI_REG8(0x9aa5), 0x3f },
	{ CCI_REG8(0x9aa6), 0x3f },
	{ CCI_REG8(0x9aa7), 0x0a },
	{ CCI_REG8(0x9aa8), 0x0a },
	{ CCI_REG8(0x9aa9), 0x0a },
	{ CCI_REG8(0x9aaa), 0x25 },
	{ CCI_REG8(0x9aab), 0x25 },
	{ CCI_REG8(0x9aac), 0x25 },
	{ CCI_REG8(0x9aad), 0x00 },
	{ CCI_REG8(0x9aae), 0x00 },
	{ CCI_REG8(0x9aaf), 0x00 },
	{ CCI_REG8(0x9ab0), 0x40 },
	{ CCI_REG8(0x9ab1), 0x40 },
	{ CCI_REG8(0x9ab2), 0x40 },
	{ CCI_REG8(0x9ab3), 0x30 },
	{ CCI_REG8(0x9ab4), 0x30 },
	{ CCI_REG8(0x9ab5), 0x30 },
	{ CCI_REG8(0x9ab6), 0xa0 },
	{ CCI_REG8(0x9ab7), 0xa0 },
	{ CCI_REG8(0x9ab8), 0xa0 },
	{ CCI_REG8(0x9abb), 0x0a },
	{ CCI_REG8(0x9abd), 0x0a },
	{ CCI_REG8(0x9abf), 0x0a },
	{ CCI_REG8(0x9ac0), 0x09 },
	{ CCI_REG8(0x9ac1), 0x09 },
	{ CCI_REG8(0x9ac2), 0x09 },
	{ CCI_REG8(0x9ac6), 0x2d },
	{ CCI_REG8(0x9ac7), 0x2d },
	{ CCI_REG8(0x9ac8), 0x2d },
	{ CCI_REG8(0x9ac9), 0xff },
	{ CCI_REG8(0x9aca), 0xff },
	{ CCI_REG8(0x9acb), 0xff },
	{ CCI_REG8(0x9b01), 0x35 },
	{ CCI_REG8(0x9b03), 0x14 },
	{ CCI_REG8(0x9b05), 0x14 },
	{ CCI_REG8(0x9b07), 0x31 },
	{ CCI_REG8(0x9b09), 0x1b },
	{ CCI_REG8(0x9b0b), 0x15 },
	{ CCI_REG8(0x9b0d), 0x1e },
	{ CCI_REG8(0x9b0f), 0x1e },
	{ CCI_REG8(0x9b11), 0x1e },
	{ CCI_REG8(0x9b13), 0x64 },
	{ CCI_REG8(0x9b15), 0x64 },
	{ CCI_REG8(0x9b17), 0x64 },
	{ CCI_REG8(0x9b19), 0x50 },
	{ CCI_REG8(0x9b1b), 0x60 },
	{ CCI_REG8(0x9b1d), 0x65 },
	{ CCI_REG8(0x9b1f), 0x01 },
	{ CCI_REG8(0x9b21), 0x01 },
	{ CCI_REG8(0x9b23), 0x01 },
	{ CCI_REG8(0x9b25), 0x14 },
	{ CCI_REG8(0x9b27), 0x14 },
	{ CCI_REG8(0x9b29), 0x14 },
	{ CCI_REG8(0x9b2b), 0x2f },
	{ CCI_REG8(0x9b2d), 0x1a },
	{ CCI_REG8(0x9b2f), 0x14 },
	{ CCI_REG8(0x9b31), 0x1e },
	{ CCI_REG8(0x9b33), 0x1e },
	{ CCI_REG8(0x9b35), 0x1e },
	{ CCI_REG8(0x9b37), 0x6b },
	{ CCI_REG8(0x9b39), 0x7c },
	{ CCI_REG8(0x9b3b), 0x81 },
	{ CCI_REG8(0x9b43), 0x0f },
	{ CCI_REG8(0x9b45), 0x0f },
	{ CCI_REG8(0x9b47), 0x0f },
	{ CCI_REG8(0x9b49), 0x0f },
	{ CCI_REG8(0x9b4b), 0x0f },
	{ CCI_REG8(0x9b4d), 0x0f },
	{ CCI_REG8(0x9b4f), 0x2d },
	{ CCI_REG8(0x9b51), 0x0b },
	{ CCI_REG8(0x9b53), 0x08 },
	{ CCI_REG8(0x9b55), 0x40 },
	{ CCI_REG8(0x9b57), 0x0d },
	{ CCI_REG8(0x9b59), 0x08 },
	{ CCI_REG8(0x9b5a), 0x00 },
	{ CCI_REG8(0x9b5b), 0x00 },
	{ CCI_REG8(0x9b5c), 0x00 },
	{ CCI_REG8(0x9b6b), 0x00 },
	{ CCI_REG8(0x9b6d), 0x10 },
	{ CCI_REG8(0x9b6f), 0x10 },
	{ CCI_REG8(0x9b71), 0xc8 },
	{ CCI_REG8(0x9b73), 0x32 },
	{ CCI_REG8(0x9b75), 0x04 },
	{ CCI_REG8(0x9bb0), 0x40 },
	{ CCI_REG8(0x9bb1), 0x40 },
	{ CCI_REG8(0x9bb2), 0x40 },
	{ CCI_REG8(0x9bb3), 0x30 },
	{ CCI_REG8(0x9bb4), 0x30 },
	{ CCI_REG8(0x9bb5), 0x30 },
	{ CCI_REG8(0x9bbb), 0x0a },
	{ CCI_REG8(0x9bbd), 0x0a },
	{ CCI_REG8(0x9bbf), 0x0a },
	{ CCI_REG8(0x9bc0), 0x09 },
	{ CCI_REG8(0x9bc1), 0x09 },
	{ CCI_REG8(0x9bc2), 0x09 },
	{ CCI_REG8(0x9bc6), 0x18 },
	{ CCI_REG8(0x9bc7), 0x18 },
	{ CCI_REG8(0x9bc8), 0x18 },
	{ CCI_REG8(0x9bc9), 0xff },
	{ CCI_REG8(0x9bca), 0xff },
	{ CCI_REG8(0x9bcb), 0xff },
	{ CCI_REG8(0x9c01), 0x35 },
	{ CCI_REG8(0x9c03), 0x14 },
	{ CCI_REG8(0x9c05), 0x14 },
	{ CCI_REG8(0x9c07), 0x31 },
	{ CCI_REG8(0x9c09), 0x1b },
	{ CCI_REG8(0x9c0b), 0x15 },
	{ CCI_REG8(0x9c0d), 0x1e },
	{ CCI_REG8(0x9c0f), 0x1e },
	{ CCI_REG8(0x9c11), 0x1e },
	{ CCI_REG8(0x9c13), 0x64 },
	{ CCI_REG8(0x9c15), 0x64 },
	{ CCI_REG8(0x9c17), 0x64 },
	{ CCI_REG8(0x9c19), 0x50 },
	{ CCI_REG8(0x9c1b), 0x60 },
	{ CCI_REG8(0x9c1d), 0x65 },
	{ CCI_REG8(0x9c1f), 0x01 },
	{ CCI_REG8(0x9c21), 0x01 },
	{ CCI_REG8(0x9c23), 0x01 },
	{ CCI_REG8(0x9c25), 0x14 },
	{ CCI_REG8(0x9c27), 0x14 },
	{ CCI_REG8(0x9c29), 0x14 },
	{ CCI_REG8(0x9c2b), 0x2f },
	{ CCI_REG8(0x9c2d), 0x1a },
	{ CCI_REG8(0x9c2f), 0x14 },
	{ CCI_REG8(0x9c31), 0x1e },
	{ CCI_REG8(0x9c33), 0x1e },
	{ CCI_REG8(0x9c35), 0x1e },
	{ CCI_REG8(0x9c37), 0x6b },
	{ CCI_REG8(0x9c39), 0x7c },
	{ CCI_REG8(0x9c3b), 0x81 },
	{ CCI_REG8(0x9c3d), 0x00 },
	{ CCI_REG8(0x9c3f), 0x00 },
	{ CCI_REG8(0x9c41), 0x00 },
	{ CCI_REG8(0x9c4f), 0x42 },
	{ CCI_REG8(0x9c51), 0x0b },
	{ CCI_REG8(0x9c53), 0x08 },
	{ CCI_REG8(0x9c55), 0x5a },
	{ CCI_REG8(0x9c57), 0x0d },
	{ CCI_REG8(0x9c59), 0x08 },
	{ CCI_REG8(0x9c5a), 0x00 },
	{ CCI_REG8(0x9c5b), 0x00 },
	{ CCI_REG8(0x9c5c), 0x00 },
	{ CCI_REG8(0x9c6b), 0x00 },
	{ CCI_REG8(0x9c6d), 0x10 },
	{ CCI_REG8(0x9c6f), 0x10 },
	{ CCI_REG8(0x9c71), 0xc8 },
	{ CCI_REG8(0x9c73), 0x32 },
	{ CCI_REG8(0x9c75), 0x04 },
	{ CCI_REG8(0x9cb0), 0x50 },
	{ CCI_REG8(0x9cb1), 0x50 },
	{ CCI_REG8(0x9cb2), 0x50 },
	{ CCI_REG8(0x9cb3), 0x40 },
	{ CCI_REG8(0x9cb4), 0x40 },
	{ CCI_REG8(0x9cb5), 0x40 },
	{ CCI_REG8(0x9cbb), 0x0a },
	{ CCI_REG8(0x9cbd), 0x0a },
	{ CCI_REG8(0x9cbf), 0x0a },
	{ CCI_REG8(0x9cc0), 0x09 },
	{ CCI_REG8(0x9cc1), 0x09 },
	{ CCI_REG8(0x9cc2), 0x09 },
	{ CCI_REG8(0x9cc6), 0x18 },
	{ CCI_REG8(0x9cc7), 0x18 },
	{ CCI_REG8(0x9cc8), 0x18 },
	{ CCI_REG8(0x9cc9), 0xff },
	{ CCI_REG8(0x9cca), 0xff },
	{ CCI_REG8(0x9ccb), 0xff },
	{ CCI_REG8(0x9d01), 0x35 },
	{ CCI_REG8(0x9d03), 0x14 },
	{ CCI_REG8(0x9d05), 0x14 },
	{ CCI_REG8(0x9d07), 0x31 },
	{ CCI_REG8(0x9d09), 0x1b },
	{ CCI_REG8(0x9d0b), 0x15 },
	{ CCI_REG8(0x9d0d), 0x1e },
	{ CCI_REG8(0x9d0f), 0x1e },
	{ CCI_REG8(0x9d11), 0x1e },
	{ CCI_REG8(0x9d13), 0x64 },
	{ CCI_REG8(0x9d15), 0x64 },
	{ CCI_REG8(0x9d17), 0x64 },
	{ CCI_REG8(0x9d19), 0x50 },
	{ CCI_REG8(0x9d1b), 0x60 },
	{ CCI_REG8(0x9d1d), 0x65 },
	{ CCI_REG8(0x9d25), 0x14 },
	{ CCI_REG8(0x9d27), 0x14 },
	{ CCI_REG8(0x9d29), 0x14 },
	{ CCI_REG8(0x9d2b), 0x2f },
	{ CCI_REG8(0x9d2d), 0x1a },
	{ CCI_REG8(0x9d2f), 0x14 },
	{ CCI_REG8(0x9d31), 0x1e },
	{ CCI_REG8(0x9d33), 0x1e },
	{ CCI_REG8(0x9d35), 0x1e },
	{ CCI_REG8(0x9d37), 0x6b },
	{ CCI_REG8(0x9d39), 0x7c },
	{ CCI_REG8(0x9d3b), 0x81 },
	{ CCI_REG8(0x9d3d), 0x00 },
	{ CCI_REG8(0x9d3f), 0x00 },
	{ CCI_REG8(0x9d41), 0x00 },
	{ CCI_REG8(0x9d4f), 0x42 },
	{ CCI_REG8(0x9d51), 0x0f },
	{ CCI_REG8(0x9d53), 0x0b },
	{ CCI_REG8(0x9d55), 0x5a },
	{ CCI_REG8(0x9d57), 0x13 },
	{ CCI_REG8(0x9d59), 0x0c },
	{ CCI_REG8(0x9d5b), 0x35 },
	{ CCI_REG8(0x9d5d), 0x14 },
	{ CCI_REG8(0x9d5f), 0x14 },
	{ CCI_REG8(0x9d61), 0x35 },
	{ CCI_REG8(0x9d63), 0x14 },
	{ CCI_REG8(0x9d65), 0x14 },
	{ CCI_REG8(0x9d67), 0x31 },
	{ CCI_REG8(0x9d69), 0x1b },
	{ CCI_REG8(0x9d6b), 0x15 },
	{ CCI_REG8(0x9d6d), 0x31 },
	{ CCI_REG8(0x9d6f), 0x1b },
	{ CCI_REG8(0x9d71), 0x15 },
	{ CCI_REG8(0x9d73), 0x1e },
	{ CCI_REG8(0x9d75), 0x1e },
	{ CCI_REG8(0x9d77), 0x1e },
	{ CCI_REG8(0x9d79), 0x1e },
	{ CCI_REG8(0x9d7b), 0x1e },
	{ CCI_REG8(0x9d7d), 0x1e },
	{ CCI_REG8(0x9d7f), 0x64 },
	{ CCI_REG8(0x9d81), 0x64 },
	{ CCI_REG8(0x9d83), 0x64 },
	{ CCI_REG8(0x9d85), 0x64 },
	{ CCI_REG8(0x9d87), 0x64 },
	{ CCI_REG8(0x9d89), 0x64 },
	{ CCI_REG8(0x9d8b), 0x50 },
	{ CCI_REG8(0x9d8d), 0x60 },
	{ CCI_REG8(0x9d8f), 0x65 },
	{ CCI_REG8(0x9d91), 0x50 },
	{ CCI_REG8(0x9d93), 0x60 },
	{ CCI_REG8(0x9d95), 0x65 },
	{ CCI_REG8(0x9d97), 0x01 },
	{ CCI_REG8(0x9d99), 0x01 },
	{ CCI_REG8(0x9d9b), 0x01 },
	{ CCI_REG8(0x9d9d), 0x01 },
	{ CCI_REG8(0x9d9f), 0x01 },
	{ CCI_REG8(0x9da1), 0x01 },
	{ CCI_REG8(0x9e01), 0x35 },
	{ CCI_REG8(0x9e03), 0x14 },
	{ CCI_REG8(0x9e05), 0x14 },
	{ CCI_REG8(0x9e07), 0x31 },
	{ CCI_REG8(0x9e09), 0x1b },
	{ CCI_REG8(0x9e0b), 0x15 },
	{ CCI_REG8(0x9e0d), 0x1e },
	{ CCI_REG8(0x9e0f), 0x1e },
	{ CCI_REG8(0x9e11), 0x1e },
	{ CCI_REG8(0x9e13), 0x64 },
	{ CCI_REG8(0x9e15), 0x64 },
	{ CCI_REG8(0x9e17), 0x64 },
	{ CCI_REG8(0x9e19), 0x50 },
	{ CCI_REG8(0x9e1b), 0x60 },
	{ CCI_REG8(0x9e1d), 0x65 },
	{ CCI_REG8(0x9e25), 0x14 },
	{ CCI_REG8(0x9e27), 0x14 },
	{ CCI_REG8(0x9e29), 0x14 },
	{ CCI_REG8(0x9e2b), 0x2f },
	{ CCI_REG8(0x9e2d), 0x1a },
	{ CCI_REG8(0x9e2f), 0x14 },
	{ CCI_REG8(0x9e31), 0x1e },
	{ CCI_REG8(0x9e33), 0x1e },
	{ CCI_REG8(0x9e35), 0x1e },
	{ CCI_REG8(0x9e37), 0x6b },
	{ CCI_REG8(0x9e39), 0x7c },
	{ CCI_REG8(0x9e3b), 0x81 },
	{ CCI_REG8(0x9e3d), 0x00 },
	{ CCI_REG8(0x9e3f), 0x00 },
	{ CCI_REG8(0x9e41), 0x00 },
	{ CCI_REG8(0x9e4f), 0x42 },
	{ CCI_REG8(0x9e51), 0x0b },
	{ CCI_REG8(0x9e53), 0x08 },
	{ CCI_REG8(0x9e55), 0x5a },
	{ CCI_REG8(0x9e57), 0x0d },
	{ CCI_REG8(0x9e59), 0x08 },
	{ CCI_REG8(0x9e5b), 0x35 },
	{ CCI_REG8(0x9e5d), 0x14 },
	{ CCI_REG8(0x9e5f), 0x14 },
	{ CCI_REG8(0x9e61), 0x35 },
	{ CCI_REG8(0x9e63), 0x14 },
	{ CCI_REG8(0x9e65), 0x14 },
	{ CCI_REG8(0x9e67), 0x31 },
	{ CCI_REG8(0x9e69), 0x1b },
	{ CCI_REG8(0x9e6b), 0x15 },
	{ CCI_REG8(0x9e6d), 0x31 },
	{ CCI_REG8(0x9e6f), 0x1b },
	{ CCI_REG8(0x9e71), 0x15 },
	{ CCI_REG8(0x9e73), 0x1e },
	{ CCI_REG8(0x9e75), 0x1e },
	{ CCI_REG8(0x9e77), 0x1e },
	{ CCI_REG8(0x9e79), 0x1e },
	{ CCI_REG8(0x9e7b), 0x1e },
	{ CCI_REG8(0x9e7d), 0x1e },
	{ CCI_REG8(0x9e7f), 0x64 },
	{ CCI_REG8(0x9e81), 0x64 },
	{ CCI_REG8(0x9e83), 0x64 },
	{ CCI_REG8(0x9e85), 0x64 },
	{ CCI_REG8(0x9e87), 0x64 },
	{ CCI_REG8(0x9e89), 0x64 },
	{ CCI_REG8(0x9e8b), 0x50 },
	{ CCI_REG8(0x9e8d), 0x60 },
	{ CCI_REG8(0x9e8f), 0x65 },
	{ CCI_REG8(0x9e91), 0x50 },
	{ CCI_REG8(0x9e93), 0x60 },
	{ CCI_REG8(0x9e95), 0x65 },
	{ CCI_REG8(0x9e97), 0x01 },
	{ CCI_REG8(0x9e99), 0x01 },
	{ CCI_REG8(0x9e9b), 0x01 },
	{ CCI_REG8(0x9e9d), 0x01 },
	{ CCI_REG8(0x9e9f), 0x01 },
	{ CCI_REG8(0x9ea1), 0x01 },
	{ CCI_REG8(0x9f01), 0x14 },
	{ CCI_REG8(0x9f03), 0x14 },
	{ CCI_REG8(0x9f05), 0x14 },
	{ CCI_REG8(0x9f07), 0x14 },
	{ CCI_REG8(0x9f09), 0x14 },
	{ CCI_REG8(0x9f0b), 0x14 },
	{ CCI_REG8(0x9f0d), 0x2f },
	{ CCI_REG8(0x9f0f), 0x1a },
	{ CCI_REG8(0x9f11), 0x14 },
	{ CCI_REG8(0x9f13), 0x2f },
	{ CCI_REG8(0x9f15), 0x1a },
	{ CCI_REG8(0x9f17), 0x14 },
	{ CCI_REG8(0x9f19), 0x1e },
	{ CCI_REG8(0x9f1b), 0x1e },
	{ CCI_REG8(0x9f1d), 0x1e },
	{ CCI_REG8(0x9f1f), 0x1e },
	{ CCI_REG8(0x9f21), 0x1e },
	{ CCI_REG8(0x9f23), 0x1e },
	{ CCI_REG8(0x9f25), 0x6b },
	{ CCI_REG8(0x9f27), 0x7c },
	{ CCI_REG8(0x9f29), 0x81 },
	{ CCI_REG8(0x9f2b), 0x6b },
	{ CCI_REG8(0x9f2d), 0x7c },
	{ CCI_REG8(0x9f2f), 0x81 },
	{ CCI_REG8(0x9f31), 0x00 },
	{ CCI_REG8(0x9f33), 0x00 },
	{ CCI_REG8(0x9f35), 0x00 },
	{ CCI_REG8(0x9f37), 0x00 },
	{ CCI_REG8(0x9f39), 0x00 },
	{ CCI_REG8(0x9f3b), 0x00 },
	{ CCI_REG8(0x9f3c), 0x00 },
	{ CCI_REG8(0x9f3d), 0x00 },
	{ CCI_REG8(0x9f3e), 0x00 },
	{ CCI_REG8(0x9f41), 0x00 },
	{ CCI_REG8(0x9f43), 0x10 },
	{ CCI_REG8(0x9f45), 0x10 },
	{ CCI_REG8(0x9f47), 0xc8 },
	{ CCI_REG8(0x9f49), 0x32 },
	{ CCI_REG8(0x9f4b), 0x04 },
	{ CCI_REG8(0x9f4d), 0x00 },
	{ CCI_REG8(0x9f4f), 0x10 },
	{ CCI_REG8(0x9f51), 0x10 },
	{ CCI_REG8(0x9f53), 0x00 },
	{ CCI_REG8(0x9f55), 0x10 },
	{ CCI_REG8(0x9f57), 0x10 },
	{ CCI_REG8(0x9f59), 0x20 },
	{ CCI_REG8(0x9f5b), 0x04 },
	{ CCI_REG8(0x9f5d), 0x04 },
	{ CCI_REG8(0x9f5f), 0x20 },
	{ CCI_REG8(0x9f61), 0x04 },
	{ CCI_REG8(0x9f63), 0x04 },
	{ CCI_REG8(0x9f77), 0x42 },
	{ CCI_REG8(0x9f79), 0x0f },
	{ CCI_REG8(0x9f7b), 0x0b },
	{ CCI_REG8(0x9f7d), 0x42 },
	{ CCI_REG8(0x9f7f), 0x0f },
	{ CCI_REG8(0x9f81), 0x0b },
	{ CCI_REG8(0x9f83), 0x5a },
	{ CCI_REG8(0x9f85), 0x13 },
	{ CCI_REG8(0x9f87), 0x0c },
	{ CCI_REG8(0x9f89), 0x5a },
	{ CCI_REG8(0x9f8b), 0x13 },
	{ CCI_REG8(0x9f8d), 0x0c },
	{ CCI_REG8(0x9fa6), 0x3f },
	{ CCI_REG8(0x9fa7), 0x3f },
	{ CCI_REG8(0x9fa8), 0x3f },
	{ CCI_REG8(0x9fa9), 0x0a },
	{ CCI_REG8(0x9faa), 0x0a },
	{ CCI_REG8(0x9fab), 0x0a },
	{ CCI_REG8(0x9fac), 0x25 },
	{ CCI_REG8(0x9fad), 0x25 },
	{ CCI_REG8(0x9fae), 0x25 },
	{ CCI_REG8(0x9faf), 0x00 },
	{ CCI_REG8(0x9fb0), 0x00 },
	{ CCI_REG8(0x9fb1), 0x00 },
	{ CCI_REG8(0xa001), 0x14 },
	{ CCI_REG8(0xa003), 0x14 },
	{ CCI_REG8(0xa005), 0x14 },
	{ CCI_REG8(0xa007), 0x14 },
	{ CCI_REG8(0xa009), 0x14 },
	{ CCI_REG8(0xa00b), 0x14 },
	{ CCI_REG8(0xa00d), 0x2f },
	{ CCI_REG8(0xa00f), 0x1a },
	{ CCI_REG8(0xa011), 0x14 },
	{ CCI_REG8(0xa013), 0x2f },
	{ CCI_REG8(0xa015), 0x1a },
	{ CCI_REG8(0xa017), 0x14 },
	{ CCI_REG8(0xa019), 0x1e },
	{ CCI_REG8(0xa01b), 0x1e },
	{ CCI_REG8(0xa01d), 0x1e },
	{ CCI_REG8(0xa01f), 0x1e },
	{ CCI_REG8(0xa021), 0x1e },
	{ CCI_REG8(0xa023), 0x1e },
	{ CCI_REG8(0xa025), 0x6b },
	{ CCI_REG8(0xa027), 0x7c },
	{ CCI_REG8(0xa029), 0x81 },
	{ CCI_REG8(0xa02b), 0x6b },
	{ CCI_REG8(0xa02d), 0x7c },
	{ CCI_REG8(0xa02f), 0x81 },
	{ CCI_REG8(0xa031), 0x00 },
	{ CCI_REG8(0xa033), 0x00 },
	{ CCI_REG8(0xa035), 0x00 },
	{ CCI_REG8(0xa037), 0x00 },
	{ CCI_REG8(0xa039), 0x00 },
	{ CCI_REG8(0xa03b), 0x00 },
	{ CCI_REG8(0xa03c), 0x00 },
	{ CCI_REG8(0xa03d), 0x00 },
	{ CCI_REG8(0xa03e), 0x00 },
	{ CCI_REG8(0xa041), 0x00 },
	{ CCI_REG8(0xa043), 0x10 },
	{ CCI_REG8(0xa045), 0x10 },
	{ CCI_REG8(0xa047), 0xc8 },
	{ CCI_REG8(0xa049), 0x32 },
	{ CCI_REG8(0xa04b), 0x04 },
	{ CCI_REG8(0xa04d), 0x00 },
	{ CCI_REG8(0xa04f), 0x10 },
	{ CCI_REG8(0xa051), 0x10 },
	{ CCI_REG8(0xa053), 0x00 },
	{ CCI_REG8(0xa055), 0x10 },
	{ CCI_REG8(0xa057), 0x10 },
	{ CCI_REG8(0xa059), 0x20 },
	{ CCI_REG8(0xa05b), 0x04 },
	{ CCI_REG8(0xa05d), 0x04 },
	{ CCI_REG8(0xa05f), 0x20 },
	{ CCI_REG8(0xa061), 0x04 },
	{ CCI_REG8(0xa063), 0x04 },
	{ CCI_REG8(0xa077), 0x42 },
	{ CCI_REG8(0xa079), 0x0b },
	{ CCI_REG8(0xa07b), 0x08 },
	{ CCI_REG8(0xa07d), 0x42 },
	{ CCI_REG8(0xa07f), 0x0b },
	{ CCI_REG8(0xa081), 0x08 },
	{ CCI_REG8(0xa083), 0x5a },
	{ CCI_REG8(0xa085), 0x0d },
	{ CCI_REG8(0xa087), 0x08 },
	{ CCI_REG8(0xa089), 0x5a },
	{ CCI_REG8(0xa08b), 0x0d },
	{ CCI_REG8(0xa08d), 0x08 },
	{ CCI_REG8(0xa716), 0x13 },
	{ CCI_REG8(0xa801), 0x08 },
	{ CCI_REG8(0xa803), 0x0c },
	{ CCI_REG8(0xa805), 0x10 },
	{ CCI_REG8(0xa806), 0x00 },
	{ CCI_REG8(0xa807), 0x18 },
	{ CCI_REG8(0xa808), 0x00 },
	{ CCI_REG8(0xa809), 0x20 },
	{ CCI_REG8(0xa80a), 0x00 },
	{ CCI_REG8(0xa80b), 0x30 },
	{ CCI_REG8(0xa80c), 0x00 },
	{ CCI_REG8(0xa80d), 0x40 },
	{ CCI_REG8(0xa80e), 0x00 },
	{ CCI_REG8(0xa80f), 0x60 },
	{ CCI_REG8(0xa810), 0x00 },
	{ CCI_REG8(0xa811), 0x80 },
	{ CCI_REG8(0xa812), 0x00 },
	{ CCI_REG8(0xa813), 0xc0 },
	{ CCI_REG8(0xa814), 0x01 },
	{ CCI_REG8(0xa815), 0x00 },
	{ CCI_REG8(0xa816), 0x01 },
	{ CCI_REG8(0xa817), 0x80 },
	{ CCI_REG8(0xa818), 0x02 },
	{ CCI_REG8(0xa819), 0x00 },
	{ CCI_REG8(0xa81b), 0x00 },
	{ CCI_REG8(0xa81d), 0xac },
	{ CCI_REG8(0xa838), 0x03 },
	{ CCI_REG8(0xa83c), 0x28 },
	{ CCI_REG8(0xa83d), 0x5f },
	{ CCI_REG8(0xa881), 0x08 },
	{ CCI_REG8(0xa883), 0x0c },
	{ CCI_REG8(0xa885), 0x10 },
	{ CCI_REG8(0xa886), 0x00 },
	{ CCI_REG8(0xa887), 0x18 },
	{ CCI_REG8(0xa888), 0x00 },
	{ CCI_REG8(0xa889), 0x20 },
	{ CCI_REG8(0xa88a), 0x00 },
	{ CCI_REG8(0xa88b), 0x30 },
	{ CCI_REG8(0xa88c), 0x00 },
	{ CCI_REG8(0xa88d), 0x40 },
	{ CCI_REG8(0xa88e), 0x00 },
	{ CCI_REG8(0xa88f), 0x60 },
	{ CCI_REG8(0xa890), 0x00 },
	{ CCI_REG8(0xa891), 0x80 },
	{ CCI_REG8(0xa892), 0x00 },
	{ CCI_REG8(0xa893), 0xc0 },
	{ CCI_REG8(0xa894), 0x01 },
	{ CCI_REG8(0xa895), 0x00 },
	{ CCI_REG8(0xa896), 0x01 },
	{ CCI_REG8(0xa897), 0x80 },
	{ CCI_REG8(0xa898), 0x02 },
	{ CCI_REG8(0xa899), 0x00 },
	{ CCI_REG8(0xa89b), 0x00 },
	{ CCI_REG8(0xa89d), 0xac },
	{ CCI_REG8(0xa8b8), 0x03 },
	{ CCI_REG8(0xa8bb), 0x13 },
	{ CCI_REG8(0xa8bc), 0x28 },
	{ CCI_REG8(0xa8bd), 0x25 },
	{ CCI_REG8(0xa8be), 0x1d },
	{ CCI_REG8(0x0100), 0x00 },
};

/* 2304x1728 2x2 binned, 4 lane RAW10 (144 entries) */
static const struct cci_reg_sequence mode_2304x1728_regs[] = {
	{ CCI_REG8(0x0114), 0x03 },
	{ CCI_REG8(0x0220), 0x00 },
	{ CCI_REG8(0x0221), 0x11 },
	{ CCI_REG8(0x0222), 0x10 },
	{ CCI_REG8(0x0340), 0x0d },
	{ CCI_REG8(0x0341), 0xe0 },
	{ CCI_REG8(0x0342), 0x15 },
	{ CCI_REG8(0x0343), 0xa0 },
	{ CCI_REG8(0x0344), 0x00 },
	{ CCI_REG8(0x0345), 0x00 },
	{ CCI_REG8(0x0346), 0x00 },
	{ CCI_REG8(0x0347), 0x00 },
	{ CCI_REG8(0x0348), 0x12 },
	{ CCI_REG8(0x0349), 0x2f },
	{ CCI_REG8(0x034a), 0x0d },
	{ CCI_REG8(0x034b), 0xa7 },
	{ CCI_REG8(0x0381), 0x01 },
	{ CCI_REG8(0x0383), 0x01 },
	{ CCI_REG8(0x0385), 0x01 },
	{ CCI_REG8(0x0387), 0x01 },
	{ CCI_REG8(0x0900), 0x01 },
	{ CCI_REG8(0x0901), 0x22 },
	{ CCI_REG8(0x0902), 0x00 },
	{ CCI_REG8(0x3010), 0x65 },
	{ CCI_REG8(0x3011), 0x01 },
	{ CCI_REG8(0x30c0), 0x11 },
	{ CCI_REG8(0x300d), 0x00 },
	{ CCI_REG8(0x30fd), 0x00 },
	{ CCI_REG8(0x8493), 0x00 },
	{ CCI_REG8(0x8863), 0x00 },
	{ CCI_REG8(0x90d7), 0x19 },
	{ CCI_REG8(0x0112), 0x0a },
	{ CCI_REG8(0x0113), 0x0a },
	{ CCI_REG8(0x034c), 0x09 },
	{ CCI_REG8(0x034d), 0x00 },
	{ CCI_REG8(0x034e), 0x06 },
	{ CCI_REG8(0x034f), 0xc0 },
	{ CCI_REG8(0x0401), 0x00 },
	{ CCI_REG8(0x0404), 0x00 },
	{ CCI_REG8(0x0405), 0x10 },
	{ CCI_REG8(0x0408), 0x00 },
	{ CCI_REG8(0x0409), 0x0c },
	{ CCI_REG8(0x040a), 0x00 },
	{ CCI_REG8(0x040b), 0x0a },
	{ CCI_REG8(0x040c), 0x09 },
	{ CCI_REG8(0x040d), 0x00 },
	{ CCI_REG8(0x040e), 0x06 },
	{ CCI_REG8(0x040f), 0xc0 },
	{ CCI_REG8(0x0301), 0x05 },
	{ CCI_REG8(0x0303), 0x02 },
	{ CCI_REG8(0x0305), 0x04 },
	{ CCI_REG8(0x0306), 0x00 },
	{ CCI_REG8(0x0307), 0xf6 },
	{ CCI_REG8(0x0309), 0x0a },
	{ CCI_REG8(0x030b), 0x01 },
	{ CCI_REG8(0x030d), 0x04 },
	{ CCI_REG8(0x030e), 0x00 },
	{ CCI_REG8(0x030f), 0xde },
	{ CCI_REG8(0x0310), 0x01 },
	{ CCI_REG8(0x0820), 0x14 },
	{ CCI_REG8(0x0821), 0xd0 },
	{ CCI_REG8(0x0822), 0x00 },
	{ CCI_REG8(0x0823), 0x00 },
	{ CCI_REG8(0x0202), 0x0d },
	{ CCI_REG8(0x0203), 0xd6 },
	{ CCI_REG8(0x0224), 0x01 },
	{ CCI_REG8(0x0225), 0xf4 },
	{ CCI_REG8(0x0204), 0x00 },
	{ CCI_REG8(0x0205), 0x00 },
	{ CCI_REG8(0x0216), 0x00 },
	{ CCI_REG8(0x0217), 0x00 },
	{ CCI_REG8(0x020e), 0x01 },
	{ CCI_REG8(0x020f), 0x00 },
	{ CCI_REG8(0x0210), 0x01 },
	{ CCI_REG8(0x0211), 0x00 },
	{ CCI_REG8(0x0212), 0x01 },
	{ CCI_REG8(0x0213), 0x00 },
	{ CCI_REG8(0x0214), 0x01 },
	{ CCI_REG8(0x0215), 0x00 },
	{ CCI_REG8(0x3058), 0x00 },
	{ CCI_REG8(0x3166), 0x01 },
	{ CCI_REG8(0x3167), 0x00 },
	{ CCI_REG8(0x3168), 0x00 },
	{ CCI_REG8(0x3169), 0x00 },
	{ CCI_REG8(0x316a), 0x00 },
	{ CCI_REG8(0x316b), 0x00 },
	{ CCI_REG8(0x316c), 0x00 },
	{ CCI_REG8(0x316d), 0x00 },
	{ CCI_REG8(0x3108), 0x00 },
	{ CCI_REG8(0x3109), 0x2b },
	{ CCI_REG8(0x310a), 0x00 },
	{ CCI_REG8(0x310b), 0x23 },
	{ CCI_REG8(0x310c), 0x01 },
	{ CCI_REG8(0x310d), 0x9f },
	{ CCI_REG8(0x310e), 0x01 },
	{ CCI_REG8(0x310f), 0x9c },
	{ CCI_REG8(0x3110), 0x03 },
	{ CCI_REG8(0x3111), 0x6a },
	{ CCI_REG8(0x3112), 0x02 },
	{ CCI_REG8(0x3113), 0x8a },
	{ CCI_REG8(0x3114), 0x05 },
	{ CCI_REG8(0x3115), 0x95 },
	{ CCI_REG8(0x3116), 0x04 },
	{ CCI_REG8(0x3117), 0x29 },
	{ CCI_REG8(0x3118), 0x00 },
	{ CCI_REG8(0x3119), 0x00 },
	{ CCI_REG8(0x311a), 0x00 },
	{ CCI_REG8(0x311b), 0x00 },
	{ CCI_REG8(0x311c), 0x01 },
	{ CCI_REG8(0x311d), 0x8b },
	{ CCI_REG8(0x311e), 0x01 },
	{ CCI_REG8(0x311f), 0x8b },
	{ CCI_REG8(0x3120), 0x03 },
	{ CCI_REG8(0x3121), 0x6b },
	{ CCI_REG8(0x3122), 0x03 },
	{ CCI_REG8(0x3123), 0x1a },
	{ CCI_REG8(0x3124), 0x04 },
	{ CCI_REG8(0x3125), 0xc4 },
	{ CCI_REG8(0x3126), 0x04 },
	{ CCI_REG8(0x3127), 0x72 },
	{ CCI_REG8(0x3128), 0x04 },
	{ CCI_REG8(0x3129), 0x3a },
	{ CCI_REG8(0x312a), 0x03 },
	{ CCI_REG8(0x312b), 0x1a },
	{ CCI_REG8(0x312c), 0x05 },
	{ CCI_REG8(0x312d), 0x93 },
	{ CCI_REG8(0x312e), 0x04 },
	{ CCI_REG8(0x312f), 0x72 },
	{ CCI_REG8(0x3130), 0x03 },
	{ CCI_REG8(0x3131), 0x6b },
	{ CCI_REG8(0x3132), 0x02 },
	{ CCI_REG8(0x3133), 0x4c },
	{ CCI_REG8(0x3134), 0x05 },
	{ CCI_REG8(0x3135), 0x93 },
	{ CCI_REG8(0x3136), 0x04 },
	{ CCI_REG8(0x3137), 0x72 },
	{ CCI_REG8(0x3138), 0x02 },
	{ CCI_REG8(0x3139), 0xb3 },
	{ CCI_REG8(0x313a), 0x02 },
	{ CCI_REG8(0x313b), 0x06 },
	{ CCI_REG8(0x313c), 0x06 },
	{ CCI_REG8(0x313d), 0x4c },
	{ CCI_REG8(0x313e), 0x04 },
	{ CCI_REG8(0x313f), 0xb9 },
};

/* 4656x3496 full resolution, 4 lane RAW10 (137 entries) */
static const struct cci_reg_sequence mode_4656x3496_regs[] = {
	{ CCI_REG8(0x0114), 0x03 },
	{ CCI_REG8(0x0220), 0x03 },
	{ CCI_REG8(0x0221), 0x11 },
	{ CCI_REG8(0x0222), 0x10 },
	{ CCI_REG8(0x0340), 0x0d },
	{ CCI_REG8(0x0341), 0xd8 },
	{ CCI_REG8(0x0342), 0x15 },
	{ CCI_REG8(0x0343), 0xa0 },
	{ CCI_REG8(0x0344), 0x00 },
	{ CCI_REG8(0x0345), 0x00 },
	{ CCI_REG8(0x0346), 0x00 },
	{ CCI_REG8(0x0347), 0x00 },
	{ CCI_REG8(0x0348), 0x12 },
	{ CCI_REG8(0x0349), 0x2f },
	{ CCI_REG8(0x034a), 0x0d },
	{ CCI_REG8(0x034b), 0xa7 },
	{ CCI_REG8(0x0381), 0x01 },
	{ CCI_REG8(0x0383), 0x01 },
	{ CCI_REG8(0x0385), 0x01 },
	{ CCI_REG8(0x0387), 0x01 },
	{ CCI_REG8(0x0900), 0x00 },
	{ CCI_REG8(0x0901), 0x11 },
	{ CCI_REG8(0x0902), 0x00 },
	{ CCI_REG8(0x3010), 0x65 },
	{ CCI_REG8(0x3011), 0x01 },
	{ CCI_REG8(0x30c0), 0x11 },
	{ CCI_REG8(0x300d), 0x00 },
	{ CCI_REG8(0x30fd), 0x01 },
	{ CCI_REG8(0x8493), 0x02 },
	{ CCI_REG8(0x8863), 0x00 },
	{ CCI_REG8(0x90d7), 0x1e },
	{ CCI_REG8(0x0112), 0x0a },
	{ CCI_REG8(0x0113), 0x0a },
	{ CCI_REG8(0x034c), 0x12 },
	{ CCI_REG8(0x034d), 0x30 },
	{ CCI_REG8(0x034e), 0x0d },
	{ CCI_REG8(0x034f), 0xa8 },
	{ CCI_REG8(0x0401), 0x00 },
	{ CCI_REG8(0x0404), 0x00 },
	{ CCI_REG8(0x0405), 0x10 },
	{ CCI_REG8(0x0408), 0x00 },
	{ CCI_REG8(0x0409), 0x00 },
	{ CCI_REG8(0x040a), 0x00 },
	{ CCI_REG8(0x040b), 0x00 },
	{ CCI_REG8(0x040c), 0x12 },
	{ CCI_REG8(0x040d), 0x30 },
	{ CCI_REG8(0x040e), 0x0d },
	{ CCI_REG8(0x040f), 0xa8 },
	{ CCI_REG8(0x0301), 0x05 },
	{ CCI_REG8(0x0303), 0x02 },
	{ CCI_REG8(0x0305), 0x04 },
	{ CCI_REG8(0x0306), 0x00 },
	{ CCI_REG8(0x0307), 0xc8 },
	{ CCI_REG8(0x0309), 0x0a },
	{ CCI_REG8(0x030b), 0x01 },
	{ CCI_REG8(0x030d), 0x0f },
	{ CCI_REG8(0x030e), 0x03 },
	{ CCI_REG8(0x030f), 0x41 },
	{ CCI_REG8(0x0310), 0x00 },
	{ CCI_REG8(0x0820), 0x12 },
	{ CCI_REG8(0x0821), 0xc0 },
	{ CCI_REG8(0x0822), 0x00 },
	{ CCI_REG8(0x0823), 0x00 },
	{ CCI_REG8(0x0202), 0x0d },
	{ CCI_REG8(0x0203), 0xce },
	{ CCI_REG8(0x0224), 0x00 },
	{ CCI_REG8(0x0225), 0xdc },
	{ CCI_REG8(0x0204), 0x00 },
	{ CCI_REG8(0x0205), 0x00 },
	{ CCI_REG8(0x0216), 0x00 },
	{ CCI_REG8(0x0217), 0x00 },
	{ CCI_REG8(0x020e), 0x01 },
	{ CCI_REG8(0x020f), 0x00 },
	{ CCI_REG8(0x0210), 0x01 },
	{ CCI_REG8(0x0211), 0x00 },
	{ CCI_REG8(0x0212), 0x01 },
	{ CCI_REG8(0x0213), 0x00 },
	{ CCI_REG8(0x0214), 0x01 },
	{ CCI_REG8(0x0215), 0x00 },
	{ CCI_REG8(0x3058), 0x00 },
	{ CCI_REG8(0x3108), 0x00 },
	{ CCI_REG8(0x3109), 0x58 },
	{ CCI_REG8(0x310a), 0x00 },
	{ CCI_REG8(0x310b), 0x48 },
	{ CCI_REG8(0x310c), 0x03 },
	{ CCI_REG8(0x310d), 0x48 },
	{ CCI_REG8(0x310e), 0x03 },
	{ CCI_REG8(0x310f), 0x42 },
	{ CCI_REG8(0x3165), 0x02 },
	{ CCI_REG8(0x3110), 0x06 },
	{ CCI_REG8(0x3111), 0xe8 },
	{ CCI_REG8(0x3112), 0x05 },
	{ CCI_REG8(0x3113), 0x24 },
	{ CCI_REG8(0x3114), 0x0b },
	{ CCI_REG8(0x3115), 0x48 },
	{ CCI_REG8(0x3116), 0x08 },
	{ CCI_REG8(0x3117), 0x6c },
	{ CCI_REG8(0x3118), 0x00 },
	{ CCI_REG8(0x3119), 0x00 },
	{ CCI_REG8(0x311a), 0x00 },
	{ CCI_REG8(0x311b), 0x00 },
	{ CCI_REG8(0x311c), 0x03 },
	{ CCI_REG8(0x311d), 0x20 },
	{ CCI_REG8(0x311e), 0x03 },
	{ CCI_REG8(0x311f), 0x20 },
	{ CCI_REG8(0x3120), 0x06 },
	{ CCI_REG8(0x3121), 0xea },
	{ CCI_REG8(0x3122), 0x06 },
	{ CCI_REG8(0x3123), 0x48 },
	{ CCI_REG8(0x3124), 0x09 },
	{ CCI_REG8(0x3125), 0xa3 },
	{ CCI_REG8(0x3126), 0x09 },
	{ CCI_REG8(0x3127), 0x00 },
	{ CCI_REG8(0x3128), 0x08 },
	{ CCI_REG8(0x3129), 0x8c },
	{ CCI_REG8(0x312a), 0x06 },
	{ CCI_REG8(0x312b), 0x48 },
	{ CCI_REG8(0x312c), 0x0b },
	{ CCI_REG8(0x312d), 0x45 },
	{ CCI_REG8(0x312e), 0x09 },
	{ CCI_REG8(0x312f), 0x00 },
	{ CCI_REG8(0x3130), 0x06 },
	{ CCI_REG8(0x3131), 0xea },
	{ CCI_REG8(0x3132), 0x04 },
	{ CCI_REG8(0x3133), 0xa7 },
	{ CCI_REG8(0x3134), 0x0b },
	{ CCI_REG8(0x3135), 0x45 },
	{ CCI_REG8(0x3136), 0x09 },
	{ CCI_REG8(0x3137), 0x00 },
	{ CCI_REG8(0x3138), 0x05 },
	{ CCI_REG8(0x3139), 0x75 },
	{ CCI_REG8(0x313a), 0x04 },
	{ CCI_REG8(0x313b), 0x19 },
	{ CCI_REG8(0x313c), 0x0c },
	{ CCI_REG8(0x313d), 0xba },
	{ CCI_REG8(0x313e), 0x09 },
	{ CCI_REG8(0x313f), 0x8e },
};



/* Link frequency in Hz (DDR): 1200 Mbps/lane and 1476 Mbps/lane. */
static const s64 link_freq_menu_items[] = {
	600000000,
	738000000,
};

static const struct imx398_mode supported_modes[] = {
	{
		.width = 2304,
		.height = 1728,
		.hts_def = 5536,
		.vts_def = 3552,
		.link_freq_index = 1,
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(mode_2304x1728_regs),
			.regs = mode_2304x1728_regs,
		},
		.crop = { .left = 0, .top = 0, .width = 2304, .height = 1728 },
	},
	{
		.width = 4656,
		.height = 3496,
		.hts_def = 5536,
		.vts_def = 3544,
		.link_freq_index = 0,
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(mode_4656x3496_regs),
			.regs = mode_4656x3496_regs,
		},
		.crop = { .left = 0, .top = 0, .width = 4656, .height = 3496 },
	},
};

static int imx398_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx398 *sensor = to_imx398(sd);
	int ret;

	/* OPPO 17011 fixes these exact voltages: vio 1.8V, vana 3.3V (BOB),
	 * vdig 1.35V (pm660_s5, min == max in the vendor device tree). */
	regulator_set_voltage(sensor->supplies[0].consumer, 1800000, 1800000);
	regulator_set_voltage(sensor->supplies[1].consumer, 3300000, 3300000);
	regulator_set_voltage(sensor->supplies[2].consumer, 1350000, 1350000);

	ret = regulator_bulk_enable(IMX398_NUM_SUPPLIES, sensor->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	/* AVDD/DVDD are fed through load switches enabled by these pins. */
	if (sensor->vana_gpio)
		gpiod_set_value_cansleep(sensor->vana_gpio, 1);
	if (sensor->vdig_gpio)
		gpiod_set_value_cansleep(sensor->vdig_gpio, 1);
	usleep_range(1000, 2000);

	ret = clk_prepare_enable(sensor->clk);
	if (ret) {
		dev_err(dev, "failed to enable clock: %d\n", ret);
		goto err_reg;
	}

	/* Sensor is out of reset when the line is driven high (ACTIVE_LOW). */
	if (sensor->reset_gpio)
		gpiod_set_value_cansleep(sensor->reset_gpio, 1);

	/* XCLR release to first I2C access: >= 1 ms, be generous. */
	usleep_range(7000, 9000);

	return 0;

err_reg:
	if (sensor->vdig_gpio)
		gpiod_set_value_cansleep(sensor->vdig_gpio, 0);
	if (sensor->vana_gpio)
		gpiod_set_value_cansleep(sensor->vana_gpio, 0);
	regulator_bulk_disable(IMX398_NUM_SUPPLIES, sensor->supplies);
	return ret;
}

static int imx398_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx398 *sensor = to_imx398(sd);

	if (sensor->reset_gpio)
		gpiod_set_value_cansleep(sensor->reset_gpio, 0);

	clk_disable_unprepare(sensor->clk);

	if (sensor->vdig_gpio)
		gpiod_set_value_cansleep(sensor->vdig_gpio, 0);
	if (sensor->vana_gpio)
		gpiod_set_value_cansleep(sensor->vana_gpio, 0);

	regulator_bulk_disable(IMX398_NUM_SUPPLIES, sensor->supplies);

	return 0;
}

static int imx398_identify_module(struct imx398 *sensor)
{
	u64 val;
	int ret;

	ret = cci_read(sensor->regmap, IMX398_REG_CHIP_ID, &val, NULL);
	if (ret) {
		dev_err(sensor->sd.dev, "failed to read chip id: %d\n", ret);
		return ret;
	}

	if (val != IMX398_CHIP_ID) {
		dev_err(sensor->sd.dev, "chip id mismatch: 0x%02x != 0x%02x\n",
			IMX398_CHIP_ID, (u8)val);
		return -EIO;
	}

	dev_info(sensor->sd.dev, "IMX398 detected (chip id 0x%02x)\n", (u8)val);
	return 0;
}

/*
 * Measured on this module: the sensor stops ACKing for ~2 ms after every
 * register write (it is busy with an internal update).  A write issued
 * inside that window is NACKed by the CCI controller.  Keep a 2 ms gap
 * after each write; a 1003-entry table then costs ~2.3 s at probe time.
 */
static void imx398_write_gap(void)
{
	usleep_range(2000, 2400);
}

static int imx398_write(struct imx398 *sensor, u32 reg, u64 val)
{
	int ret = cci_write(sensor->regmap, reg, val, NULL);

	if (!ret)
		imx398_write_gap();
	return ret;
}

static int imx398_write_regs(struct imx398 *sensor,
			     const struct cci_reg_sequence *regs, u32 n)
{
	u32 i;
	int ret;

	for (i = 0; i < n; i++) {
		ret = imx398_write(sensor, regs[i].reg, regs[i].val);
		if (ret) {
			dev_err(sensor->sd.dev,
				"write 0x%04x failed after %u regs: %d\n",
				(u32)CCI_REG_ADDR(regs[i].reg), i, ret);
			return ret;
		}
	}

	return 0;
}

static int imx398_configure(struct imx398 *sensor)
{
	int ret;

	/* Power-on reset already ran; still issue a soft reset so that a
	 * module reload (without a power cycle) starts from defaults. */
	ret = imx398_write(sensor, IMX398_REG_MODE_SELECT,
			   IMX398_MODE_STANDBY);
	if (ret)
		return ret;

	ret = imx398_write_regs(sensor, imx398_init_regs,
				ARRAY_SIZE(imx398_init_regs));
	if (ret)
		return ret;

	ret = imx398_write_regs(sensor, sensor->cur_mode->reg_list.regs,
				sensor->cur_mode->reg_list.num_of_regs);
	if (ret)
		return ret;

	return __v4l2_ctrl_handler_setup(&sensor->ctrl_handler);
}

static int imx398_start_streaming(struct imx398 *sensor)
{
	int ret;

	ret = imx398_write_regs(sensor, sensor->cur_mode->reg_list.regs,
				sensor->cur_mode->reg_list.num_of_regs);
	if (ret)
		return ret;

	ret = __v4l2_ctrl_handler_setup(&sensor->ctrl_handler);
	if (ret)
		return ret;

	ret = imx398_write(sensor, IMX398_REG_MODE_SELECT,
			   IMX398_MODE_STREAMING);
	if (ret)
		dev_err(sensor->sd.dev, "stream on failed: %d\n", ret);
	return ret;
}

static int imx398_stop_streaming(struct imx398 *sensor)
{
	return imx398_write(sensor, IMX398_REG_MODE_SELECT,
			    IMX398_MODE_STANDBY);
}

static int imx398_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct imx398 *sensor = to_imx398(sd);
	int ret = 0;

	mutex_lock(&sensor->mutex);
	if (enable)
		ret = imx398_start_streaming(sensor);
	else
		ret = imx398_stop_streaming(sensor);

	mutex_unlock(&sensor->mutex);
	return ret;
}

static int imx398_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx398 *sensor = container_of(ctrl->handler,
					     struct imx398, ctrl_handler);
	struct device *dev = sensor->sd.dev;
	s64 exposure_max;
	int ret = 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		/* VTS = height + vblank */
		ret = imx398_write(sensor, IMX398_REG_VTS,
				   sensor->cur_mode->height + ctrl->val);
		break;
	case V4L2_CID_EXPOSURE:
		ret = imx398_write(sensor, IMX398_REG_EXPOSURE, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = imx398_write(sensor, IMX398_REG_ANALOG_GAIN, ctrl->val);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = imx398_write(sensor, IMX398_REG_DIGITAL_GAIN, ctrl->val);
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
					 IMX398_EXPOSURE_MIN,
					 exposure_max, IMX398_EXPOSURE_STEP,
					 exposure_max);

	return ret;
}

static const struct v4l2_ctrl_ops imx398_ctrl_ops = {
	.s_ctrl = imx398_set_ctrl,
};

static int imx398_init_controls(struct imx398 *sensor)
{
	struct v4l2_ctrl_handler *hdl = &sensor->ctrl_handler;
	const struct imx398_mode *mode = sensor->cur_mode;
	s64 pixel_rate;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 8);
	if (ret)
		return ret;

	sensor->link_freq = v4l2_ctrl_new_int_menu(hdl, &imx398_ctrl_ops,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(link_freq_menu_items) - 1,
						   mode->link_freq_index,
						   link_freq_menu_items);
	if (sensor->link_freq)
		sensor->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	/* 4 lanes, RAW10: pixel rate = bitrate * 4 / 10 */
	pixel_rate = link_freq_menu_items[mode->link_freq_index] * 2 * 4 / 10;
	sensor->pixel_rate = v4l2_ctrl_new_std(hdl, &imx398_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       1, pixel_rate, 1, pixel_rate);
	if (sensor->pixel_rate)
		sensor->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->hblank = v4l2_ctrl_new_std(hdl, &imx398_ctrl_ops,
					   V4L2_CID_HBLANK,
					   mode->hts_def - mode->width,
					   mode->hts_def - mode->width, 1,
					   mode->hts_def - mode->width);
	if (sensor->hblank)
		sensor->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->vblank = v4l2_ctrl_new_std(hdl, &imx398_ctrl_ops,
					   V4L2_CID_VBLANK,
					   0, IMX398_VTS_MAX - mode->height,
					   1, mode->vts_def - mode->height);

	sensor->exposure = v4l2_ctrl_new_std(hdl, &imx398_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     IMX398_EXPOSURE_MIN,
					     mode->vts_def - 4,
					     IMX398_EXPOSURE_STEP,
					     mode->vts_def - 20);

	v4l2_ctrl_new_std(hdl, &imx398_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  IMX398_GAIN_MIN, IMX398_GAIN_MAX, IMX398_GAIN_STEP,
			  IMX398_GAIN_DEFAULT);
	v4l2_ctrl_new_std(hdl, &imx398_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  IMX398_GAIN_MIN, IMX398_GAIN_MAX, IMX398_GAIN_STEP,
			  IMX398_GAIN_DEFAULT);

	if (hdl->error) {
		dev_err(sensor->sd.dev, "control init failed: %d\n", hdl->error);
		v4l2_ctrl_handler_free(hdl);
		return hdl->error;
	}

	sensor->sd.ctrl_handler = hdl;
	return 0;
}

static int imx398_get_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx398 *sensor = to_imx398(sd);

	mutex_lock(&sensor->mutex);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		struct v4l2_mbus_framefmt *tf =
			v4l2_subdev_state_get_format(state, fmt->pad, 0);

		if (tf)
			fmt->format = *tf;
	} else {
		const struct imx398_mode *mode = sensor->cur_mode;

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

static int imx398_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx398 *sensor = to_imx398(sd);
	const struct imx398_mode *mode;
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
					 IMX398_VTS_MAX - mode->height, 1,
					 mode->vts_def - mode->height);
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int imx398_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	return 0;
}

static int imx398_enum_frame_size(struct v4l2_subdev *sd,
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

static int imx398_init_state(struct v4l2_subdev *sd,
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

static const struct v4l2_subdev_internal_ops imx398_internal_ops = {
	.init_state = imx398_init_state,
};

static const struct v4l2_subdev_video_ops imx398_video_ops = {
	.s_stream = imx398_set_stream,
};

static const struct v4l2_subdev_pad_ops imx398_pad_ops = {
	.enum_mbus_code = imx398_enum_mbus_code,
	.get_fmt = imx398_get_pad_format,
	.set_fmt = imx398_set_pad_format,
	.enum_frame_size = imx398_enum_frame_size,
};

static const struct v4l2_subdev_ops imx398_subdev_ops = {
	.video = &imx398_video_ops,
	.pad = &imx398_pad_ops,
};

static int imx398_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct imx398 *sensor;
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

	for (i = 0; i < IMX398_NUM_SUPPLIES; i++)
		sensor->supplies[i].supply = imx398_supply_name[i];

	ret = devm_regulator_bulk_get(dev, IMX398_NUM_SUPPLIES,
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

	v4l2_i2c_subdev_init(&sensor->sd, client, &imx398_subdev_ops);

	ret = imx398_power_on(dev);
	if (ret)
		goto err_free_ep;

	ret = imx398_identify_module(sensor);
	if (ret) {
		ret = dev_err_probe(dev, ret, "sensor not found\n");
		goto err_power_off;
	}

	sensor->cur_mode = &supported_modes[0];

	if (imx398_keep_power) {
		dev_info(dev, "keep_power: staying powered for bench tests\n");
		return 0;
	}

	ret = imx398_init_controls(sensor);
	if (ret)
		goto err_power_off;

	ret = imx398_configure(sensor);
	if (ret) {
		dev_err(dev, "initial configuration failed: %d\n", ret);
		goto err_free_ctrls;
	}

	sensor->sd.internal_ops = &imx398_internal_ops;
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
	dev_info(dev, "IMX398 ready, %u lanes, %ux%u\n", sensor->lane_mode,
		 sensor->cur_mode->width, sensor->cur_mode->height);
	return 0;

err_media_cleanup:
	media_entity_cleanup(&sensor->sd.entity);
err_free_ctrls:
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
	mutex_destroy(&sensor->mutex);
err_power_off:
	imx398_power_off(dev);
err_free_ep:
	v4l2_fwnode_endpoint_free(&ep);
	return ret;
}

static void imx398_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx398 *sensor = to_imx398(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
	mutex_destroy(&sensor->mutex);

	imx398_power_off(&client->dev);
}

static const struct of_device_id imx398_of_match[] = {
	{ .compatible = "sony,imx398" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, imx398_of_match);

static const struct i2c_device_id imx398_id[] = {
	{ "imx398", 0 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, imx398_id);

static struct i2c_driver imx398_i2c_driver = {
	.driver = {
		.name = "imx398",
		.of_match_table = imx398_of_match,
	},
	.probe = imx398_probe,
	.remove = imx398_remove,
	.id_table = imx398_id,
};

module_i2c_driver(imx398_i2c_driver);

MODULE_DESCRIPTION("Sony IMX398 sensor driver");
MODULE_LICENSE("GPL");
