// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sony IMX179 8MP CMOS Image Sensor driver (Google Pixel / sailfish front)
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#include "imx179_regs.h"

#define IMX179_REG_MODE_SELECT		0x0100
#define IMX179_MODE_STANDBY		0x00
#define IMX179_MODE_STREAMING		0x01

#define IMX179_REG_CHIP_ID		0x0002
#define IMX179_CHIP_ID			0x0179
#define IMX179_CHIP_ID_MASK		0x0fff

#define IMX179_REG_EXPOSURE		0x0202
#define IMX179_REG_ANALOG_GAIN		0x0204
#define IMX179_REG_VTS			0x0340

#define IMX179_EXPOSURE_MIN		4
#define IMX179_EXPOSURE_STEP		1
#define IMX179_EXPOSURE_MARGIN		10

#define IMX179_ANA_GAIN_MIN		0
#define IMX179_ANA_GAIN_MAX		224
#define IMX179_ANA_GAIN_DEFAULT		0

static const char * const imx179_supply_names[] = {
	"vana",
	"vdig",
	"vio",
};

struct imx179_mode {
	u32 width;
	u32 height;
	u32 line_length_pclk;
	u32 frame_length_lines;
	u32 link_freq_idx;
	u64 pixel_rate;
	const struct imx179_reg *regs;
	unsigned int num_regs;
};

static const s64 imx179_link_freqs[] = {
	324000000ULL,
	170000000ULL,
};

static const struct imx179_mode imx179_modes[] = {
	{
		.width = 3280,
		.height = 2464,
		.line_length_pclk = 3440,
		.frame_length_lines = 2512,
		.link_freq_idx = 0,
		.pixel_rate = 259200000ULL,
		.regs = imx179_mode_3280x2464_regs,
		.num_regs = ARRAY_SIZE(imx179_mode_3280x2464_regs),
	},
	{
		.width = 1640,
		.height = 922,
		.line_length_pclk = 3440,
		.frame_length_lines = 1318,
		.link_freq_idx = 1,
		.pixel_rate = 136000000ULL,
		.regs = imx179_mode_1640x922_regs,
		.num_regs = ARRAY_SIZE(imx179_mode_1640x922_regs),
	},
};

struct imx179 {
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;

	struct clk *xclk;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[ARRAY_SIZE(imx179_supply_names)];

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;

	struct mutex mutex;
	const struct imx179_mode *cur_mode;
	bool streaming;
};

static inline struct imx179 *to_imx179(struct v4l2_subdev *sd)
{
	return container_of(sd, struct imx179, sd);
}

static int imx179_read_reg(struct imx179 *imx179, u16 reg, u32 len, u32 *val)
{
	struct i2c_client *client = imx179->client;
	struct i2c_msg msgs[2];
	u8 addr_buf[2];
	u8 data_buf[4] = { 0 };
	int ret;

	if (len > 4)
		return -EINVAL;

	put_unaligned_be16(reg, addr_buf);

	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = sizeof(addr_buf);
	msgs[0].buf = addr_buf;

	msgs[1].addr = client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = &data_buf[4 - len];

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;

	*val = get_unaligned_be32(data_buf);
	return 0;
}

static int imx179_write_reg(struct imx179 *imx179, u16 reg, u32 len, u32 val)
{
	struct i2c_client *client = imx179->client;
	u8 buf[6];
	int ret;

	if (len > 4)
		return -EINVAL;

	put_unaligned_be16(reg, buf);
	put_unaligned_be32(val << (8 * (4 - len)), buf + 2);

	ret = i2c_master_send(client, buf, len + 2);
	if (ret != len + 2)
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int imx179_write_regs(struct imx179 *imx179,
			     const struct imx179_reg *regs, unsigned int len)
{
	unsigned int i;
	int ret;

	for (i = 0; i < len; i++) {
		ret = imx179_write_reg(imx179, regs[i].addr, 1, regs[i].val);
		if (ret) {
			dev_err(&imx179->client->dev,
				"failed to write reg 0x%04x=0x%02x (%d)\n",
				regs[i].addr, regs[i].val, ret);
			return ret;
		}
	}

	return 0;
}

static int imx179_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx179 *imx179 = to_imx179(sd);
	int ret;

	gpiod_set_value_cansleep(imx179->reset_gpio, 1);

	ret = regulator_bulk_enable(ARRAY_SIZE(imx179_supply_names),
				    imx179->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(imx179->xclk);
	if (ret) {
		dev_err(dev, "failed to enable xclk: %d\n", ret);
		regulator_bulk_disable(ARRAY_SIZE(imx179_supply_names),
				       imx179->supplies);
		return ret;
	}

	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(imx179->reset_gpio, 0);
	usleep_range(2000, 3000);

	return 0;
}

static int imx179_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx179 *imx179 = to_imx179(sd);

	gpiod_set_value_cansleep(imx179->reset_gpio, 1);
	clk_disable_unprepare(imx179->xclk);
	regulator_bulk_disable(ARRAY_SIZE(imx179_supply_names),
			       imx179->supplies);

	return 0;
}

static int imx179_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx179 *imx179 =
		container_of(ctrl->handler, struct imx179, ctrl_handler);
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 exp_max = imx179->cur_mode->height + ctrl->val -
			      IMX179_EXPOSURE_MARGIN;
		__v4l2_ctrl_modify_range(imx179->exposure,
					 imx179->exposure->minimum,
					 max_t(s64, exp_max, IMX179_EXPOSURE_MIN),
					 imx179->exposure->step,
					 min_t(s64, imx179->exposure->val, exp_max));
	}

	if (!pm_runtime_get_if_in_use(&imx179->client->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = imx179_write_reg(imx179, IMX179_REG_EXPOSURE, 2, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = imx179_write_reg(imx179, IMX179_REG_ANALOG_GAIN, 1, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = imx179_write_reg(imx179, IMX179_REG_VTS, 2,
				       imx179->cur_mode->height + ctrl->val);
		break;
	default:
		break;
	}

	pm_runtime_put(&imx179->client->dev);
	return ret;
}

static const struct v4l2_ctrl_ops imx179_ctrl_ops = {
	.s_ctrl = imx179_set_ctrl,
};

static int imx179_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	return 0;
}

static int imx179_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(imx179_modes))
		return -EINVAL;
	if (fse->code != MEDIA_BUS_FMT_SRGGB10_1X10)
		return -EINVAL;

	fse->min_width = imx179_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = imx179_modes[fse->index].height;
	fse->max_height = fse->min_height;

	return 0;
}

static void imx179_update_pad_format(const struct imx179_mode *mode,
				     struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int imx179_get_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx179 *imx179 = to_imx179(sd);

	mutex_lock(&imx179->mutex);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		fmt->format = *v4l2_subdev_state_get_format(sd_state, fmt->pad);
	else
		imx179_update_pad_format(imx179->cur_mode, &fmt->format);
	mutex_unlock(&imx179->mutex);

	return 0;
}

static int imx179_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx179 *imx179 = to_imx179(sd);
	const struct imx179_mode *mode;

	mutex_lock(&imx179->mutex);

	mode = v4l2_find_nearest_size(imx179_modes, ARRAY_SIZE(imx179_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);
	imx179_update_pad_format(mode, &fmt->format);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		*v4l2_subdev_state_get_format(sd_state, fmt->pad) = fmt->format;
	} else if (imx179->cur_mode != mode) {
		u32 vblank_def = mode->frame_length_lines - mode->height;
		u32 hblank = mode->line_length_pclk - mode->width;

		imx179->cur_mode = mode;
		__v4l2_ctrl_s_ctrl(imx179->link_freq, mode->link_freq_idx);
		__v4l2_ctrl_s_ctrl_int64(imx179->pixel_rate, mode->pixel_rate);
		__v4l2_ctrl_modify_range(imx179->vblank, vblank_def,
					 0xffff - mode->height, 1, vblank_def);
		__v4l2_ctrl_modify_range(imx179->hblank, hblank, hblank, 1, hblank);
	}

	mutex_unlock(&imx179->mutex);
	return 0;
}

static int imx179_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state)
{
	struct v4l2_mbus_framefmt *fmt =
		v4l2_subdev_state_get_format(sd_state, 0);

	imx179_update_pad_format(&imx179_modes[0], fmt);
	return 0;
}

static int imx179_start_streaming(struct imx179 *imx179)
{
	int ret;

	ret = imx179_write_regs(imx179, imx179->cur_mode->regs,
				imx179->cur_mode->num_regs);
	if (ret)
		return ret;

	ret = __v4l2_ctrl_handler_setup(&imx179->ctrl_handler);
	if (ret)
		return ret;

	return imx179_write_reg(imx179, IMX179_REG_MODE_SELECT, 1,
				IMX179_MODE_STREAMING);
}

static int imx179_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct imx179 *imx179 = to_imx179(sd);
	struct i2c_client *client = imx179->client;
	int ret = 0;

	mutex_lock(&imx179->mutex);
	if (imx179->streaming == !!enable)
		goto unlock;

	if (enable) {
		ret = pm_runtime_resume_and_get(&client->dev);
		if (ret < 0)
			goto unlock;

		ret = imx179_start_streaming(imx179);
		if (ret) {
			pm_runtime_put(&client->dev);
			goto unlock;
		}
	} else {
		imx179_write_reg(imx179, IMX179_REG_MODE_SELECT, 1,
				 IMX179_MODE_STANDBY);
		pm_runtime_put(&client->dev);
	}

	imx179->streaming = !!enable;

unlock:
	mutex_unlock(&imx179->mutex);
	return ret;
}

static const struct v4l2_subdev_video_ops imx179_video_ops = {
	.s_stream = imx179_set_stream,
};

static const struct v4l2_subdev_pad_ops imx179_pad_ops = {
	.enum_mbus_code = imx179_enum_mbus_code,
	.enum_frame_size = imx179_enum_frame_size,
	.get_fmt = imx179_get_pad_format,
	.set_fmt = imx179_set_pad_format,
};

static const struct v4l2_subdev_internal_ops imx179_internal_ops = {
	.init_state = imx179_init_state,
};

static const struct v4l2_subdev_ops imx179_subdev_ops = {
	.video = &imx179_video_ops,
	.pad = &imx179_pad_ops,
};

static int imx179_init_controls(struct imx179 *imx179)
{
	struct v4l2_ctrl_handler *hdl = &imx179->ctrl_handler;
	const struct imx179_mode *mode = imx179->cur_mode;
	u32 vblank_def = mode->frame_length_lines - mode->height;
	u32 hblank = mode->line_length_pclk - mode->width;
	u32 exp_max = mode->frame_length_lines - IMX179_EXPOSURE_MARGIN;
	struct v4l2_fwnode_device_properties props;
	int ret;

	v4l2_ctrl_handler_init(hdl, 8);
	hdl->lock = &imx179->mutex;

	imx179->link_freq = v4l2_ctrl_new_int_menu(hdl, &imx179_ctrl_ops,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(imx179_link_freqs) - 1,
						   0, imx179_link_freqs);
	if (imx179->link_freq)
		imx179->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx179->pixel_rate = v4l2_ctrl_new_std(hdl, &imx179_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       136000000ULL, 259200000ULL, 1,
					       mode->pixel_rate);

	imx179->hblank = v4l2_ctrl_new_std(hdl, &imx179_ctrl_ops,
					   V4L2_CID_HBLANK, hblank, hblank, 1,
					   hblank);
	if (imx179->hblank)
		imx179->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx179->vblank = v4l2_ctrl_new_std(hdl, &imx179_ctrl_ops,
					   V4L2_CID_VBLANK, vblank_def,
					   0xffff - mode->height, 1, vblank_def);

	imx179->exposure = v4l2_ctrl_new_std(hdl, &imx179_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     IMX179_EXPOSURE_MIN, exp_max,
					     IMX179_EXPOSURE_STEP,
					     exp_max / 2);

	imx179->gain = v4l2_ctrl_new_std(hdl, &imx179_ctrl_ops,
					 V4L2_CID_ANALOGUE_GAIN,
					 IMX179_ANA_GAIN_MIN,
					 IMX179_ANA_GAIN_MAX, 1,
					 IMX179_ANA_GAIN_DEFAULT);

	if (hdl->error) {
		ret = hdl->error;
		goto err_free;
	}

	ret = v4l2_fwnode_device_parse(&imx179->client->dev, &props);
	if (!ret)
		v4l2_ctrl_new_fwnode_properties(hdl, &imx179_ctrl_ops, &props);

	imx179->sd.ctrl_handler = hdl;
	return 0;

err_free:
	v4l2_ctrl_handler_free(hdl);
	return ret;
}

static int imx179_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct imx179 *imx179;
	u32 chip_id = 0;
	unsigned int i;
	int ret;

	imx179 = devm_kzalloc(dev, sizeof(*imx179), GFP_KERNEL);
	if (!imx179)
		return -ENOMEM;

	imx179->client = client;
	imx179->cur_mode = &imx179_modes[0];
	mutex_init(&imx179->mutex);

	v4l2_i2c_subdev_init(&imx179->sd, client, &imx179_subdev_ops);
	imx179->sd.internal_ops = &imx179_internal_ops;

	imx179->xclk = devm_clk_get(dev, "xclk");
	if (IS_ERR(imx179->xclk))
		return dev_err_probe(dev, PTR_ERR(imx179->xclk),
				     "failed to get xclk\n");

	ret = clk_set_rate(imx179->xclk, 24000000);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set xclk rate\n");

	imx179->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(imx179->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(imx179->reset_gpio),
				     "failed to get reset gpio\n");

	for (i = 0; i < ARRAY_SIZE(imx179_supply_names); i++)
		imx179->supplies[i].supply = imx179_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(imx179_supply_names),
				      imx179->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	ret = imx179_power_on(dev);
	if (ret)
		return ret;

	ret = imx179_read_reg(imx179, IMX179_REG_CHIP_ID, 2, &chip_id);
	if (ret || (chip_id & IMX179_CHIP_ID_MASK) != IMX179_CHIP_ID) {
		dev_err(dev, "chip id mismatch: got 0x%04x (ret=%d)\n",
			chip_id, ret);
		ret = ret ? ret : -ENODEV;
		goto err_power_off;
	}
	dev_info(dev, "Sony IMX179 sensor detected (id=0x%04x)\n", chip_id);

	ret = imx179_init_controls(imx179);
	if (ret)
		goto err_power_off;

	imx179->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	imx179->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	imx179->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&imx179->sd.entity, 1, &imx179->pad);
	if (ret)
		goto err_ctrls;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = v4l2_async_register_subdev_sensor(&imx179->sd);
	if (ret) {
		dev_err(dev, "failed to register async subdev: %d\n", ret);
		goto err_pm;
	}

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	media_entity_cleanup(&imx179->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&imx179->ctrl_handler);
err_power_off:
	imx179_power_off(dev);
	mutex_destroy(&imx179->mutex);
	return ret;
}

static void imx179_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx179 *imx179 = to_imx179(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&imx179->ctrl_handler);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		imx179_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	mutex_destroy(&imx179->mutex);
}

static const struct dev_pm_ops imx179_pm_ops = {
	SET_RUNTIME_PM_OPS(imx179_power_off, imx179_power_on, NULL)
};

static const struct of_device_id imx179_of_match[] = {
	{ .compatible = "sony,imx179" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, imx179_of_match);

static struct i2c_driver imx179_i2c_driver = {
	.driver = {
		.name = "imx179",
		.pm = &imx179_pm_ops,
		.of_match_table = imx179_of_match,
	},
	.probe = imx179_probe,
	.remove = imx179_remove,
};

module_i2c_driver(imx179_i2c_driver);

MODULE_DESCRIPTION("Sony IMX179 CMOS Image Sensor driver");
MODULE_LICENSE("GPL");
