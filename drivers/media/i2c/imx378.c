// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sony IMX378 12.3MP CMOS Image Sensor driver (Google Pixel / sailfish rear)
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

#include "imx378_regs.h"

#define IMX378_REG_MODE_SELECT		0x0100
#define IMX378_MODE_STANDBY		0x00
#define IMX378_MODE_STREAMING		0x01

#define IMX378_REG_CHIP_ID		0x0016
#define IMX378_CHIP_ID			0x0378

#define IMX378_REG_EXPOSURE		0x0202
#define IMX378_REG_ANALOG_GAIN		0x0204
#define IMX378_REG_VTS			0x0340

#define IMX378_EXPOSURE_MIN		4
#define IMX378_EXPOSURE_STEP		1
#define IMX378_EXPOSURE_MARGIN		22

#define IMX378_ANA_GAIN_MIN		0
#define IMX378_ANA_GAIN_MAX		978
#define IMX378_ANA_GAIN_DEFAULT		0

#define IMX378_LINK_FREQ_600MHZ		600000000ULL
#define IMX378_PIXEL_RATE		480000000ULL

static const char * const imx378_supply_names[] = {
	"vana",
	"vdig",
	"vio",
};

struct imx378_mode {
	u32 width;
	u32 height;
	u32 line_length_pclk;
	u32 frame_length_lines;
	const struct imx378_reg *regs;
	unsigned int num_regs;
};

static const s64 imx378_link_freqs[] = {
	IMX378_LINK_FREQ_600MHZ,
};

static const struct imx378_mode imx378_modes[] = {
	{
		.width = 4048,
		.height = 3044,
		.line_length_pclk = 9024,
		.frame_length_lines = 3102,
		.regs = imx378_mode_4048x3044_regs,
		.num_regs = ARRAY_SIZE(imx378_mode_4048x3044_regs),
	},
	{
		.width = 2024,
		.height = 1138,
		.line_length_pclk = 4512,
		.frame_length_lines = 3092,
		.regs = imx378_mode_2024x1138_regs,
		.num_regs = ARRAY_SIZE(imx378_mode_2024x1138_regs),
	},
};

struct imx378 {
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;

	struct clk *xclk;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[ARRAY_SIZE(imx378_supply_names)];

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;

	struct mutex mutex;
	const struct imx378_mode *cur_mode;
	bool streaming;
};

static inline struct imx378 *to_imx378(struct v4l2_subdev *sd)
{
	return container_of(sd, struct imx378, sd);
}

static int imx378_read_reg(struct imx378 *imx378, u16 reg, u32 len, u32 *val)
{
	struct i2c_client *client = imx378->client;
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

static int imx378_write_reg(struct imx378 *imx378, u16 reg, u32 len, u32 val)
{
	struct i2c_client *client = imx378->client;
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

static int imx378_write_regs(struct imx378 *imx378,
			     const struct imx378_reg *regs, unsigned int len)
{
	unsigned int i;
	int ret;

	for (i = 0; i < len; i++) {
		ret = imx378_write_reg(imx378, regs[i].addr, 1, regs[i].val);
		if (ret) {
			dev_err(&imx378->client->dev,
				"failed to write reg 0x%04x=0x%02x (%d)\n",
				regs[i].addr, regs[i].val, ret);
			return ret;
		}
	}

	return 0;
}

static int imx378_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx378 *imx378 = to_imx378(sd);
	int ret;

	gpiod_set_value_cansleep(imx378->reset_gpio, 1);

	ret = regulator_bulk_enable(ARRAY_SIZE(imx378_supply_names),
				    imx378->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(imx378->xclk);
	if (ret) {
		dev_err(dev, "failed to enable xclk: %d\n", ret);
		regulator_bulk_disable(ARRAY_SIZE(imx378_supply_names),
				       imx378->supplies);
		return ret;
	}

	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(imx378->reset_gpio, 0);
	usleep_range(2000, 3000);

	return 0;
}

static int imx378_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx378 *imx378 = to_imx378(sd);

	gpiod_set_value_cansleep(imx378->reset_gpio, 1);
	clk_disable_unprepare(imx378->xclk);
	regulator_bulk_disable(ARRAY_SIZE(imx378_supply_names),
			       imx378->supplies);

	return 0;
}

static int imx378_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx378 *imx378 =
		container_of(ctrl->handler, struct imx378, ctrl_handler);
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 exp_max = imx378->cur_mode->height + ctrl->val -
			      IMX378_EXPOSURE_MARGIN;
		__v4l2_ctrl_modify_range(imx378->exposure,
					 imx378->exposure->minimum,
					 max_t(s64, exp_max, IMX378_EXPOSURE_MIN),
					 imx378->exposure->step,
					 min_t(s64, imx378->exposure->val, exp_max));
	}

	if (!pm_runtime_get_if_in_use(&imx378->client->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = imx378_write_reg(imx378, IMX378_REG_EXPOSURE, 2, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = imx378_write_reg(imx378, IMX378_REG_ANALOG_GAIN, 2, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = imx378_write_reg(imx378, IMX378_REG_VTS, 2,
				       imx378->cur_mode->height + ctrl->val);
		break;
	default:
		break;
	}

	pm_runtime_put(&imx378->client->dev);
	return ret;
}

static const struct v4l2_ctrl_ops imx378_ctrl_ops = {
	.s_ctrl = imx378_set_ctrl,
};

static int imx378_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	return 0;
}

static int imx378_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(imx378_modes))
		return -EINVAL;
	if (fse->code != MEDIA_BUS_FMT_SRGGB10_1X10)
		return -EINVAL;

	fse->min_width = imx378_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = imx378_modes[fse->index].height;
	fse->max_height = fse->min_height;

	return 0;
}

static void imx378_update_pad_format(const struct imx378_mode *mode,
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

static int imx378_get_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx378 *imx378 = to_imx378(sd);

	mutex_lock(&imx378->mutex);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		fmt->format = *v4l2_subdev_state_get_format(sd_state, fmt->pad);
	else
		imx378_update_pad_format(imx378->cur_mode, &fmt->format);
	mutex_unlock(&imx378->mutex);

	return 0;
}

static int imx378_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx378 *imx378 = to_imx378(sd);
	const struct imx378_mode *mode;

	mutex_lock(&imx378->mutex);

	mode = v4l2_find_nearest_size(imx378_modes, ARRAY_SIZE(imx378_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);
	imx378_update_pad_format(mode, &fmt->format);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		*v4l2_subdev_state_get_format(sd_state, fmt->pad) = fmt->format;
	} else if (imx378->cur_mode != mode) {
		u32 vblank_def = mode->frame_length_lines - mode->height;
		u32 hblank = mode->line_length_pclk - mode->width;

		imx378->cur_mode = mode;
		__v4l2_ctrl_modify_range(imx378->vblank, vblank_def,
					 0xffff - mode->height, 1, vblank_def);
		__v4l2_ctrl_modify_range(imx378->hblank, hblank, hblank, 1, hblank);
	}

	mutex_unlock(&imx378->mutex);
	return 0;
}

static int imx378_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state)
{
	struct v4l2_mbus_framefmt *fmt =
		v4l2_subdev_state_get_format(sd_state, 0);

	imx378_update_pad_format(&imx378_modes[0], fmt);
	return 0;
}

static int imx378_start_streaming(struct imx378 *imx378)
{
	int ret;

	ret = imx378_write_regs(imx378, imx378_init_regs,
				ARRAY_SIZE(imx378_init_regs));
	if (ret)
		return ret;

	ret = imx378_write_regs(imx378, imx378->cur_mode->regs,
				imx378->cur_mode->num_regs);
	if (ret)
		return ret;

	ret = __v4l2_ctrl_handler_setup(&imx378->ctrl_handler);
	if (ret)
		return ret;

	return imx378_write_reg(imx378, IMX378_REG_MODE_SELECT, 1,
				IMX378_MODE_STREAMING);
}

static int imx378_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct imx378 *imx378 = to_imx378(sd);
	struct i2c_client *client = imx378->client;
	int ret = 0;

	mutex_lock(&imx378->mutex);
	if (imx378->streaming == !!enable)
		goto unlock;

	if (enable) {
		ret = pm_runtime_resume_and_get(&client->dev);
		if (ret < 0)
			goto unlock;

		ret = imx378_start_streaming(imx378);
		if (ret) {
			pm_runtime_put(&client->dev);
			goto unlock;
		}
	} else {
		imx378_write_reg(imx378, IMX378_REG_MODE_SELECT, 1,
				 IMX378_MODE_STANDBY);
		pm_runtime_put(&client->dev);
	}

	imx378->streaming = !!enable;

unlock:
	mutex_unlock(&imx378->mutex);
	return ret;
}

static const struct v4l2_subdev_video_ops imx378_video_ops = {
	.s_stream = imx378_set_stream,
};

static const struct v4l2_subdev_pad_ops imx378_pad_ops = {
	.enum_mbus_code = imx378_enum_mbus_code,
	.enum_frame_size = imx378_enum_frame_size,
	.get_fmt = imx378_get_pad_format,
	.set_fmt = imx378_set_pad_format,
};

static const struct v4l2_subdev_internal_ops imx378_internal_ops = {
	.init_state = imx378_init_state,
};

static const struct v4l2_subdev_ops imx378_subdev_ops = {
	.video = &imx378_video_ops,
	.pad = &imx378_pad_ops,
};

static int imx378_init_controls(struct imx378 *imx378)
{
	struct v4l2_ctrl_handler *hdl = &imx378->ctrl_handler;
	const struct imx378_mode *mode = imx378->cur_mode;
	u32 vblank_def = mode->frame_length_lines - mode->height;
	u32 hblank = mode->line_length_pclk - mode->width;
	u32 exp_max = mode->frame_length_lines - IMX378_EXPOSURE_MARGIN;
	struct v4l2_fwnode_device_properties props;
	int ret;

	v4l2_ctrl_handler_init(hdl, 8);
	hdl->lock = &imx378->mutex;

	imx378->link_freq = v4l2_ctrl_new_int_menu(hdl, &imx378_ctrl_ops,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(imx378_link_freqs) - 1,
						   0, imx378_link_freqs);
	if (imx378->link_freq)
		imx378->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx378->pixel_rate = v4l2_ctrl_new_std(hdl, &imx378_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       IMX378_PIXEL_RATE,
					       IMX378_PIXEL_RATE, 1,
					       IMX378_PIXEL_RATE);

	imx378->hblank = v4l2_ctrl_new_std(hdl, &imx378_ctrl_ops,
					   V4L2_CID_HBLANK, hblank, hblank, 1,
					   hblank);
	if (imx378->hblank)
		imx378->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx378->vblank = v4l2_ctrl_new_std(hdl, &imx378_ctrl_ops,
					   V4L2_CID_VBLANK, vblank_def,
					   0xffff - mode->height, 1, vblank_def);

	imx378->exposure = v4l2_ctrl_new_std(hdl, &imx378_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     IMX378_EXPOSURE_MIN, exp_max,
					     IMX378_EXPOSURE_STEP,
					     exp_max / 2);

	imx378->gain = v4l2_ctrl_new_std(hdl, &imx378_ctrl_ops,
					 V4L2_CID_ANALOGUE_GAIN,
					 IMX378_ANA_GAIN_MIN,
					 IMX378_ANA_GAIN_MAX, 1,
					 IMX378_ANA_GAIN_DEFAULT);

	if (hdl->error) {
		ret = hdl->error;
		goto err_free;
	}

	ret = v4l2_fwnode_device_parse(&imx378->client->dev, &props);
	if (!ret)
		v4l2_ctrl_new_fwnode_properties(hdl, &imx378_ctrl_ops, &props);

	imx378->sd.ctrl_handler = hdl;
	return 0;

err_free:
	v4l2_ctrl_handler_free(hdl);
	return ret;
}

static int imx378_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct imx378 *imx378;
	u32 chip_id = 0;
	unsigned int i;
	int ret;

	imx378 = devm_kzalloc(dev, sizeof(*imx378), GFP_KERNEL);
	if (!imx378)
		return -ENOMEM;

	imx378->client = client;
	imx378->cur_mode = &imx378_modes[0];
	mutex_init(&imx378->mutex);

	v4l2_i2c_subdev_init(&imx378->sd, client, &imx378_subdev_ops);
	imx378->sd.internal_ops = &imx378_internal_ops;

	imx378->xclk = devm_clk_get(dev, "xclk");
	if (IS_ERR(imx378->xclk))
		return dev_err_probe(dev, PTR_ERR(imx378->xclk),
				     "failed to get xclk\n");

	ret = clk_set_rate(imx378->xclk, 24000000);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set xclk rate\n");

	imx378->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(imx378->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(imx378->reset_gpio),
				     "failed to get reset gpio\n");

	for (i = 0; i < ARRAY_SIZE(imx378_supply_names); i++)
		imx378->supplies[i].supply = imx378_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(imx378_supply_names),
				      imx378->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	ret = imx378_power_on(dev);
	if (ret)
		return ret;

	ret = imx378_read_reg(imx378, IMX378_REG_CHIP_ID, 2, &chip_id);
	if (ret || chip_id != IMX378_CHIP_ID) {
		dev_err(dev, "chip id mismatch: got 0x%04x (ret=%d)\n",
			chip_id, ret);
		ret = ret ? ret : -ENODEV;
		goto err_power_off;
	}
	dev_info(dev, "Sony IMX378 sensor detected (id=0x%04x)\n", chip_id);

	ret = imx378_init_controls(imx378);
	if (ret)
		goto err_power_off;

	imx378->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	imx378->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	imx378->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&imx378->sd.entity, 1, &imx378->pad);
	if (ret)
		goto err_ctrls;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = v4l2_async_register_subdev_sensor(&imx378->sd);
	if (ret) {
		dev_err(dev, "failed to register async subdev: %d\n", ret);
		goto err_pm;
	}

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	media_entity_cleanup(&imx378->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&imx378->ctrl_handler);
err_power_off:
	imx378_power_off(dev);
	mutex_destroy(&imx378->mutex);
	return ret;
}

static void imx378_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx378 *imx378 = to_imx378(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&imx378->ctrl_handler);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		imx378_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	mutex_destroy(&imx378->mutex);
}

static const struct dev_pm_ops imx378_pm_ops = {
	SET_RUNTIME_PM_OPS(imx378_power_off, imx378_power_on, NULL)
};

static const struct of_device_id imx378_of_match[] = {
	{ .compatible = "sony,imx378" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, imx378_of_match);

static struct i2c_driver imx378_i2c_driver = {
	.driver = {
		.name = "imx378",
		.pm = &imx378_pm_ops,
		.of_match_table = imx378_of_match,
	},
	.probe = imx378_probe,
	.remove = imx378_remove,
};

module_i2c_driver(imx378_i2c_driver);

MODULE_DESCRIPTION("Sony IMX378 CMOS Image Sensor driver");
MODULE_LICENSE("GPL");
