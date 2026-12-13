// SPDX-License-Identifier: GPL-2.0
/*
 * ON Semiconductor LC898212XD closed-loop Hall VCM lens driver
 * Register init sequence and step-move control for Google Pixel (sailfish).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>

#define LC898212XD_MAX_FOCUS_POS	1023
#define LC898212XD_DEFAULT_POS		512
#define LC898212XD_FOCUS_STEPS		1

#define LC898212XD_REG_STMV_STEP	0x16
#define LC898212XD_REG_SRV_CTRL		0x87
#define LC898212XD_REG_STMVEN		0x8a
#define LC898212XD_REG_TARGET_POS	0xa1

#define LC898212XD_STEP_FWD		0x0090
#define LC898212XD_STEP_REV		0xff70
#define LC898212XD_STMVEN_START		0x0d

struct lc898212xd_reg {
	u8 addr;
	u8 val;
	u8 delay_ms;
};

static const struct lc898212xd_reg lc898212xd_init_seq[] = {
	{ 0x80, 0x34, 0 }, { 0x81, 0x20, 0 }, { 0x84, 0xe0, 0 }, { 0x87, 0x05, 0 },
	{ 0xa4, 0x24, 0 }, { 0x8b, 0x80, 0 }, { 0x3a, 0x00, 0 }, { 0x3b, 0x00, 0 },
	{ 0x04, 0x00, 0 }, { 0x05, 0x00, 0 }, { 0x02, 0x00, 0 }, { 0x03, 0x00, 0 },
	{ 0x18, 0x00, 0 }, { 0x19, 0x00, 0 }, { 0x28, 0x80, 0 }, { 0x29, 0x20, 0 },
	{ 0x83, 0x2c, 0 }, { 0x84, 0xe3, 0 }, { 0x97, 0x00, 0 }, { 0x98, 0x42, 0 },
	{ 0x99, 0x00, 0 }, { 0x9a, 0x00, 0 }, { 0x88, 0x6c, 0 }, { 0x92, 0x00, 0 },
	{ 0x7a, 0x20, 0 }, { 0x7b, 0x00, 0 }, { 0x7e, 0x68, 0 }, { 0x7f, 0x00, 0 },
	{ 0x7c, 0x01, 0 }, { 0x7d, 0x00, 0 }, { 0x93, 0xc0, 0 }, { 0x86, 0x60, 0 },
	{ 0x40, 0x7f, 0 }, { 0x41, 0xf0, 0 }, { 0x42, 0x71, 0 }, { 0x43, 0x10, 0 },
	{ 0x44, 0x8f, 0 }, { 0x45, 0x50, 0 }, { 0x46, 0x61, 0 }, { 0x47, 0xb0, 0 },
	{ 0x48, 0x4c, 0 }, { 0x49, 0xd0, 0 }, { 0x4a, 0x19, 0 }, { 0x4b, 0x90, 0 },
	{ 0x50, 0x02, 0 }, { 0x51, 0x90, 0 }, { 0x52, 0x7a, 0 }, { 0x53, 0xf0, 0 },
	{ 0x54, 0x0e, 0 }, { 0x55, 0x50, 0 }, { 0x56, 0x00, 0 }, { 0x57, 0x00, 0 },
	{ 0x58, 0x7f, 0 }, { 0x59, 0xf0, 0 }, { 0x4c, 0xaf, 0 }, { 0x4d, 0x30, 0 },
	{ 0x4e, 0x7f, 0 }, { 0x4f, 0xf0, 0 }, { 0x6e, 0x00, 0 }, { 0x6f, 0x00, 0 },
	{ 0x72, 0x0c, 0 }, { 0x73, 0x70, 0 }, { 0x74, 0x67, 0 }, { 0x75, 0x30, 0 },
	{ 0xf1, 0x00, 0 }, { 0x5c, 0x72, 0 }, { 0x5d, 0xf0, 0 }, { 0x5e, 0x7f, 0 },
	{ 0x5f, 0x70, 0 }, { 0x60, 0x7e, 0 }, { 0x61, 0xd0, 0 }, { 0x62, 0x7f, 0 },
	{ 0x63, 0xf0, 0 }, { 0x64, 0x00, 0 }, { 0x65, 0x00, 0 }, { 0x66, 0x00, 0 },
	{ 0x67, 0x00, 0 }, { 0xf0, 0x00, 0 }, { 0x68, 0x51, 0 }, { 0x69, 0x30, 0 },
	{ 0x6a, 0x72, 0 }, { 0x6b, 0xf0, 0 }, { 0x70, 0x00, 0 }, { 0x71, 0x00, 0 },
	{ 0x6c, 0x80, 0 }, { 0x6d, 0x10, 0 }, { 0x76, 0x0c, 0 }, { 0x77, 0x50, 0 },
	{ 0x78, 0x20, 0 }, { 0x79, 0x00, 0 }, { 0x30, 0x00, 0 }, { 0x31, 0x00, 0 },
	{ 0x84, 0xe3, 0 }, { 0x97, 0x00, 0 }, { 0x98, 0x42, 0 }, { 0x99, 0x00, 0 },
	{ 0x9a, 0x00, 0 }, { 0x3a, 0x00, 0 }, { 0x3b, 0x00, 0 }, { 0x04, 0x00, 0 },
	{ 0x05, 0x00, 0 }, { 0x02, 0x00, 0 }, { 0x03, 0x00, 0 }, { 0x85, 0xc0, 1 },
	{ 0x87, 0x85, 0 }, { 0x5a, 0x08, 0 }, { 0x5b, 0x00, 0 }, { 0x83, 0xac, 0 },
	{ 0xa0, 0x00, 0 },
};

struct lc898212xd_device {
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_subdev sd;
	struct v4l2_ctrl *focus;
	struct regulator *vdd;
	s16 cur_target;
	bool active;
};

static inline struct lc898212xd_device *to_lc898212xd(struct v4l2_ctrl *ctrl)
{
	return container_of(ctrl->handler, struct lc898212xd_device, ctrls);
}

static inline struct lc898212xd_device *sd_to_lc898212xd(struct v4l2_subdev *sd)
{
	return container_of(sd, struct lc898212xd_device, sd);
}

static int lc898212xd_write_u8(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret = i2c_master_send(client, buf, sizeof(buf));

	return (ret == sizeof(buf)) ? 0 : (ret < 0 ? ret : -EIO);
}

static int lc898212xd_write_u16(struct i2c_client *client, u8 reg, u16 val)
{
	u8 buf[3] = { reg, (u8)(val >> 8), (u8)(val & 0xff) };
	int ret = i2c_master_send(client, buf, sizeof(buf));

	return (ret == sizeof(buf)) ? 0 : (ret < 0 ? ret : -EIO);
}

static s16 lc898212xd_pos_to_target(int pos)
{
	/* Map 0..1023 across signed 12-bit Hall range [-1536..+1533] << 4 */
	int code = (pos - LC898212XD_DEFAULT_POS) * 3;

	if (code < -1536)
		code = -1536;
	if (code > 1536)
		code = 1536;
	return (s16)(code << 4);
}

static int lc898212xd_move(struct lc898212xd_device *dev, s16 target)
{
	struct i2c_client *client = v4l2_get_subdevdata(&dev->sd);
	u16 step = (target >= dev->cur_target) ? LC898212XD_STEP_FWD : LC898212XD_STEP_REV;
	int ret;

	ret = lc898212xd_write_u16(client, LC898212XD_REG_STMV_STEP, step);
	if (ret)
		return ret;
	ret = lc898212xd_write_u16(client, LC898212XD_REG_TARGET_POS, (u16)target);
	if (ret)
		return ret;
	ret = lc898212xd_write_u8(client, LC898212XD_REG_STMVEN, LC898212XD_STMVEN_START);
	if (ret)
		return ret;

	dev->cur_target = target;
	return 0;
}

static int lc898212xd_hw_init(struct lc898212xd_device *dev)
{
	struct i2c_client *client = v4l2_get_subdevdata(&dev->sd);
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(lc898212xd_init_seq); i++) {
		ret = lc898212xd_write_u8(client, lc898212xd_init_seq[i].addr,
					  lc898212xd_init_seq[i].val);
		if (ret)
			return ret;
		if (lc898212xd_init_seq[i].delay_ms)
			usleep_range(lc898212xd_init_seq[i].delay_ms * 1000,
				     lc898212xd_init_seq[i].delay_ms * 1000 + 500);
	}
	dev->cur_target = 0;
	return 0;
}

static int lc898212xd_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct lc898212xd_device *dev = to_lc898212xd(ctrl);

	if (ctrl->id == V4L2_CID_FOCUS_ABSOLUTE) {
		if (!dev->active)
			return 0;
		return lc898212xd_move(dev, lc898212xd_pos_to_target(ctrl->val));
	}
	return -EINVAL;
}

static const struct v4l2_ctrl_ops lc898212xd_ctrl_ops = {
	.s_ctrl = lc898212xd_set_ctrl,
};

static int lc898212xd_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	return pm_runtime_resume_and_get(sd->dev);
}

static int lc898212xd_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	pm_runtime_put(sd->dev);
	return 0;
}

static const struct v4l2_subdev_internal_ops lc898212xd_int_ops = {
	.open = lc898212xd_open,
	.close = lc898212xd_close,
};

static const struct v4l2_subdev_ops lc898212xd_ops = { };

static int lc898212xd_init_controls(struct lc898212xd_device *dev)
{
	struct v4l2_ctrl_handler *hdl = &dev->ctrls;

	v4l2_ctrl_handler_init(hdl, 1);
	dev->focus = v4l2_ctrl_new_std(hdl, &lc898212xd_ctrl_ops,
				       V4L2_CID_FOCUS_ABSOLUTE,
				       0, LC898212XD_MAX_FOCUS_POS,
				       LC898212XD_FOCUS_STEPS,
				       LC898212XD_DEFAULT_POS);
	if (hdl->error) {
		dev_err(dev->sd.dev, "ctrl init failed: %d\n", hdl->error);
		return hdl->error;
	}
	dev->sd.ctrl_handler = hdl;
	return 0;
}

static int __maybe_unused lc898212xd_runtime_suspend(struct device *d)
{
	struct v4l2_subdev *sd = dev_get_drvdata(d);
	struct lc898212xd_device *dev = sd_to_lc898212xd(sd);
	struct i2c_client *client = v4l2_get_subdevdata(&dev->sd);

	if (dev->active) {
		(void)lc898212xd_move(dev, 0);
		usleep_range(5000, 6000);
		(void)lc898212xd_write_u8(client, LC898212XD_REG_SRV_CTRL, 0x00);
		dev->active = false;
	}
	if (dev->vdd)
		regulator_disable(dev->vdd);
	return 0;
}

static int __maybe_unused lc898212xd_runtime_resume(struct device *d)
{
	struct v4l2_subdev *sd = dev_get_drvdata(d);
	struct lc898212xd_device *dev = sd_to_lc898212xd(sd);
	int ret;

	if (dev->vdd) {
		ret = regulator_enable(dev->vdd);
		if (ret)
			return ret;
		usleep_range(5000, 6000);
	}

	ret = lc898212xd_hw_init(dev);
	if (ret) {
		dev_err(d, "lc898212xd init failed: %d\n", ret);
		if (dev->vdd)
			regulator_disable(dev->vdd);
		return ret;
	}

	dev->active = true;
	(void)lc898212xd_move(dev, lc898212xd_pos_to_target(dev->focus->val));
	return 0;
}

static int lc898212xd_probe(struct i2c_client *client)
{
	struct lc898212xd_device *dev;
	int ret;

	dev = devm_kzalloc(&client->dev, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->vdd = devm_regulator_get_optional(&client->dev, "vdd");
	if (IS_ERR(dev->vdd)) {
		if (PTR_ERR(dev->vdd) == -ENODEV)
			dev->vdd = NULL;
		else
			return dev_err_probe(&client->dev, PTR_ERR(dev->vdd),
					     "Failed to get vdd regulator\n");
	}

	v4l2_i2c_subdev_init(&dev->sd, client, &lc898212xd_ops);
	dev->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	dev->sd.internal_ops = &lc898212xd_int_ops;
	dev->sd.entity.function = MEDIA_ENT_F_LENS;

	ret = lc898212xd_init_controls(dev);
	if (ret)
		goto err_cleanup;

	ret = media_entity_pads_init(&dev->sd.entity, 0, NULL);
	if (ret < 0)
		goto err_cleanup;

	ret = v4l2_async_register_subdev(&dev->sd);
	if (ret < 0)
		goto err_cleanup;

	pm_runtime_set_suspended(&client->dev);
	pm_runtime_enable(&client->dev);

	dev_info(&client->dev, "LC898212XD VCM lens driver registered\n");
	return 0;

err_cleanup:
	v4l2_ctrl_handler_free(&dev->ctrls);
	media_entity_cleanup(&dev->sd.entity);
	return ret;
}

static void lc898212xd_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct lc898212xd_device *dev = sd_to_lc898212xd(sd);

	v4l2_async_unregister_subdev(&dev->sd);
	v4l2_ctrl_handler_free(&dev->ctrls);
	media_entity_cleanup(&dev->sd.entity);
	pm_runtime_disable(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static const struct of_device_id lc898212xd_of_table[] = {
	{ .compatible = "onnn,lc898212xd" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, lc898212xd_of_table);

static const struct dev_pm_ops lc898212xd_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				pm_runtime_force_resume)
	SET_RUNTIME_PM_OPS(lc898212xd_runtime_suspend,
			   lc898212xd_runtime_resume, NULL)
};

static struct i2c_driver lc898212xd_i2c_driver = {
	.driver = {
		.name = "lc898212xd",
		.pm = &lc898212xd_pm_ops,
		.of_match_table = lc898212xd_of_table,
	},
	.probe = lc898212xd_probe,
	.remove = lc898212xd_remove,
};
module_i2c_driver(lc898212xd_i2c_driver);

MODULE_DESCRIPTION("ON Semiconductor LC898212XD VCM lens driver");
MODULE_LICENSE("GPL");
