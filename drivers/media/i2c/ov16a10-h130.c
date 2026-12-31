// SPDX-License-Identifier: GPL-2.0-only
/* EEBBK H130, J25. The HAL arms one stream. Probe never moves the lens. */
#include <linux/bbk_hall.h>
#include <linux/clk.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>

#define FRONT_FULL "h130-ov16a10-4608x3456.bin"
#define FRONT_FW "h130-ov16a10-2304x1728.bin"
#define FRONT_PATH "/soc/cci@ac4a000/i2c-bus@1/camera@36"
#define FRONT_CLK 24000000
#define FRONT_CODE MEDIA_BUS_FMT_SRGGB10_1X10
#define FRONT_W 2304
#define FRONT_H 1728
/* Position 1 faces the user. Full travel (2) points at the desk. */
#define FRONT_POSITION 1

static bool arm;
module_param(arm, bool, 0600);
MODULE_PARM_DESC(arm, "Permit a single OV16A10 camera start");

static const s64 link_freq[] = { 378000000, 786000000 };
static const struct {
	const char *name;
	int uv;
} rails[] = {
	{ "avdd", 2800000 },
	{ "dvdd", 1200000 },
	{ "dovdd", 1800000 },
};

struct front {
	struct device *dev;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl;
	struct v4l2_ctrl *ae[2], *link, *rate;
	bool full;
	struct regulator *rail[ARRAY_SIZE(rails)];
	struct gpio_desc *reset, *standby;
	struct clk *mclk;
	struct regmap *map;
	struct pinctrl *pins;
	struct pinctrl_state *active, *sleep;
	struct mutex lock;
	struct delayed_work park;
	unsigned int enabled;
	bool loaded, clocked, streaming, raised, failed;
};

static int front_expose(struct front *f)
{
	int ret = 0;
	u16 gain = f->ae[1]->val * 8;
	u16 lines = f->ae[0]->val;

	/* Same Q5 units as the rear HAL. OV16A10 analogue gain uses Q8. */
	if (f->streaming)
		cci_write(f->map, CCI_REG8(0x3208), 0, &ret);
	cci_write(f->map, CCI_REG8(0x3500), 0, &ret);
	cci_write(f->map, CCI_REG8(0x3501), lines >> 8, &ret);
	cci_write(f->map, CCI_REG8(0x3502), lines & 0xff, &ret);
	cci_write(f->map, CCI_REG8(0x3508), gain >> 8, &ret);
	cci_write(f->map, CCI_REG8(0x3509), gain & 0xff, &ret);
	if (f->streaming) {
		cci_write(f->map, CCI_REG8(0x3208), 0x10, &ret);
		cci_write(f->map, CCI_REG8(0x3208), 0xa0, &ret);
	}
	return ret;
}

static int front_ctrl(struct v4l2_ctrl *ctrl)
{
	struct front *f = container_of(ctrl->handler, struct front, ctrl);

	if (f->failed)
		return -EIO;
	return f->streaming ? front_expose(f) : 0;
}

static const struct v4l2_ctrl_ops front_ctrl_ops = {
	.s_ctrl = front_ctrl,
};

static int front_power(struct front *f)
{
	int ret;

	ret = pinctrl_select_state(f->pins, f->active);
	if (ret)
		return ret;
	ret = gpiod_direction_output(f->reset, 1);
	if (ret)
		return ret;
	fsleep(2000);
	ret = gpiod_direction_output(f->standby, 1);
	if (ret)
		return ret;
	fsleep(1000);
	ret = regulator_set_load(f->rail[0], 80000);
	if (ret)
		return ret;
	f->loaded = true;
	while (f->enabled < ARRAY_SIZE(rails)) {
		ret = regulator_enable(f->rail[f->enabled]);
		if (ret)
			return ret;
		f->enabled++;
	}
	ret = gpiod_direction_output(f->reset, 0);
	if (ret)
		return ret;
	fsleep(5000);
	ret = gpiod_direction_output(f->standby, 0);
	if (ret)
		return ret;
	fsleep(1000);
	ret = clk_set_rate(f->mclk, FRONT_CLK);
	if (ret || clk_get_rate(f->mclk) != FRONT_CLK)
		return ret ?: -EINVAL;
	ret = clk_prepare_enable(f->mclk);
	if (ret)
		return ret;
	f->clocked = true;
	fsleep(5000);
	return 0;
}

static void front_error(int *ret, int err)
{
	if (err < 0 && !*ret)
		*ret = err;
}

static int front_off(struct front *f)
{
	unsigned int i;
	int ret = 0;

	if (f->clocked) {
		clk_disable_unprepare(f->mclk);
		f->clocked = false;
		fsleep(1000);
	}
	front_error(&ret, gpiod_direction_output(f->standby, 1));
	fsleep(1000);
	front_error(&ret, gpiod_direction_output(f->reset, 1));
	/* The two original module descriptions specify analog first on shutdown. */
	for (i = 0; i < f->enabled; i++)
		front_error(&ret, regulator_disable(f->rail[i]));
	f->enabled = 0;
	if (f->loaded)
		front_error(&ret, regulator_set_load(f->rail[0], 0));
	f->loaded = false;
	front_error(&ret, pinctrl_select_state(f->pins, f->sleep));
	front_error(&ret, pm_runtime_put_sync_suspend(f->dev));
	if (ret)
		f->failed = true;
	dev_info(f->dev, "front power down result=%d\n", ret);
	return ret;
}

/* Only retract a camera raised by this driver. Keep the existing motor's
 * Hall checks and bounded hardware timer. Never override an abort or a move.
 */
static void front_park(struct work_struct *work)
{
	struct front *f = container_of(to_delayed_work(work), struct front, park);
	int ret;

	guard(mutex)(&f->lock);
	if (f->streaming || !f->raised)
		return;
	f->raised = false;
	if (get_camera_state() != FRONT_POSITION || vib_is_move() || vib_is_in_cali())
		return;
	ret = vib_pwm_set_camera(0);
	if (ret)
		dev_err(f->dev, "front retract failed: %d\n", ret);
}

static int front_raise(struct front *f)
{
	unsigned long deadline;
	int ret, state = get_camera_state();

	if (vib_is_in_cali() || vib_is_move())
		return -EBUSY;
	if (state == 2 || state == 1)
		return 0;
	if (state != 0)
		return -EBUSY;
	ret = vib_pwm_set_camera(FRONT_POSITION);
	if (ret)
		return ret;
	f->raised = true;
	deadline = jiffies + msecs_to_jiffies(3200);
	do {
		msleep(20);
		state = get_camera_state();
		if (!vib_is_move() && state == FRONT_POSITION)
			return 0;
		if (state != 4 && state != FRONT_POSITION)
			return -ECANCELED;
	} while (time_before(jiffies, deadline));
	return -ETIMEDOUT;
}

static int front_init_mode(struct front *f, const struct firmware *fw)
{
	unsigned int i;
	u64 id, width, height;
	int ret = 0;

	cci_read(f->map, CCI_REG24(0x300a), &id, &ret);
	if (ret)
		return ret;
	dev_info(f->dev, "front chip ID %06llx\n", id);
	if (id != 0x561641)
		return -ENODEV;
	/* 641 init and 85 mode writes. Start and stop are issued separately. */
	for (i = 0; i < 726; ++i) {
		const u8 *p = fw->data + 4 + i * 3;

		ret = cci_write(f->map, CCI_REG8(get_unaligned_be16(p)), p[2], NULL);
		if (ret)
			return dev_err_probe(f->dev, ret, "front mode write %u\n", i);
		if (!i)
			fsleep(5000);
	}
	cci_read(f->map, CCI_REG16(0x3808), &width, &ret);
	cci_read(f->map, CCI_REG16(0x380a), &height, &ret);
	if (ret || width != (FRONT_W << f->full) || height != (FRONT_H << f->full))
		return ret ?: -EIO;
	return front_expose(f);
}

static int front_start(struct front *f)
{
	const struct firmware *fw;
	u64 mode;
	int ret;

	if (f->failed || !READ_ONCE(arm))
		return -EACCES;
	WRITE_ONCE(arm, false);
	ret = request_firmware_direct(&fw, f->full ? FRONT_FULL : FRONT_FW, f->dev);
	if (ret)
		return ret;
	if (fw->size != 2188 || memcmp(fw->data, "S6F1", 4) ||
	    (crc32_le(~0, fw->data, fw->size) ^ ~0U) != (f->full ? 0xa9a7ebd8 : 0x4b9841c5)) {
		ret = -EBADMSG;
		goto done;
	}
	ret = pm_runtime_resume_and_get(f->dev);
	if (ret < 0)
		goto done;
	ret = front_power(f);
	if (!ret)
		ret = front_init_mode(f, fw);
	if (!ret)
		ret = front_raise(f);
	if (!ret)
		ret = cci_write(f->map, CCI_REG8(0x0100), 1, NULL);
	if (!ret) {
		fsleep(5000);
		ret = cci_read(f->map, CCI_REG8(0x0100), &mode, NULL);
		if (!ret && !(mode & 1))
			ret = -EIO;
	}
	if (ret) {
		front_off(f);
		dev_err(f->dev, "front start failed: %d\n", ret);
	} else {
		f->streaming = true;
		dev_info(f->dev, "front %ux%u RAW10 stream enabled\n",
			 FRONT_W << f->full, FRONT_H << f->full);
	}
done:
	release_firmware(fw);
	return ret;
}

static int front_stream(struct v4l2_subdev *sd, int enable)
{
	struct front *f = container_of(sd, struct front, sd);
	int ret;

	guard(mutex)(&f->lock);
	if (f->streaming == !!enable)
		return 0;
	if (enable) {
		ret = front_start(f);
	} else {
		ret = cci_write(f->map, CCI_REG8(0x0100), 0, NULL);
		f->streaming = false;
		fsleep(35000);
		front_error(&ret, front_off(f));
	}
	if (f->raised && !f->streaming)
		mod_delayed_work(system_wq, &f->park, msecs_to_jiffies(750));
	return ret;
}

static void front_fill_format(struct v4l2_mbus_framefmt *fmt, bool full)
{
	*fmt = (struct v4l2_mbus_framefmt) {
		.width = full ? 4608 : FRONT_W,
		.height = full ? 3456 : FRONT_H,
		.code = FRONT_CODE,
		.field = V4L2_FIELD_NONE, .colorspace = V4L2_COLORSPACE_RAW,
	};
}

static int front_get_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		      struct v4l2_subdev_format *fmt)
{
	struct front *f = container_of(sd, struct front, sd);

	if (fmt->pad)
		return -EINVAL;
	guard(mutex)(&f->lock);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		front_fill_format(&fmt->format, v4l2_subdev_state_get_format(state, 0)->width == 4608);
	else
		front_fill_format(&fmt->format, f->full);
	return 0;
}

static int front_set_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		      struct v4l2_subdev_format *fmt)
{
	struct front *f = container_of(sd, struct front, sd);
	bool full = fmt->format.width == 4608 && fmt->format.height == 3456;
	int ret;

	if (fmt->pad)
		return -EINVAL;
	front_fill_format(&fmt->format, full);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		*v4l2_subdev_state_get_format(state, 0) = fmt->format;
		return 0;
	}
	guard(mutex)(&f->lock);
	if (f->streaming)
		return -EBUSY;
	ret = __v4l2_ctrl_s_ctrl(f->link, full);
	if (ret)
		return ret;
	ret = __v4l2_ctrl_s_ctrl_int64(f->rate, full ? 628800000 : 302400000);
	if (ret) {
		__v4l2_ctrl_s_ctrl(f->link, f->full);
		return ret;
	}
	f->full = full;
	return 0;
}

static int front_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		   struct v4l2_subdev_frame_size_enum *size)
{
	if (size->pad || size->index > 1 || size->code != FRONT_CODE)
		return -EINVAL;
	size->min_width = size->max_width = FRONT_W << size->index;
	size->min_height = size->max_height = FRONT_H << size->index;
	return 0;
}

static int front_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		      struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index || code->pad)
		return -EINVAL;
	code->code = FRONT_CODE;
	return 0;
}

static const struct v4l2_subdev_video_ops front_video = { .s_stream = front_stream };
static const struct v4l2_subdev_pad_ops front_pad = {
	.get_fmt = front_get_fmt, .set_fmt = front_set_fmt, .enum_mbus_code = front_code,
	.enum_frame_size = front_size,
};
static const struct v4l2_subdev_ops front_ops = { .video = &front_video, .pad = &front_pad };

static int front_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device_node *node __free(device_node) = of_find_node_by_path(FRONT_PATH);
	struct device_node *master __free(device_node) = of_get_parent(node);
	struct device_node *cci __free(device_node) = of_get_parent(master);
	struct front *f;
	u32 rate;
	int ret, i;

	if (!of_machine_is_compatible("eebbk,h130") || !node || dev->of_node != node ||
	    !master || client->adapter->dev.of_node != master || !cci ||
	    !client->adapter->dev.parent || client->adapter->dev.parent->of_node != cci ||
	    !of_device_is_compatible(cci, "qcom,sm7150-cci") || client->addr != 0x36 ||
	    device_property_read_u32(dev, "clock-frequency", &rate) || rate != FRONT_CLK)
		return -ENODEV;
	f = devm_kzalloc(dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->dev = dev;
	for (i = 0; i < ARRAY_SIZE(rails); ++i) {
		f->rail[i] = devm_regulator_get_optional(dev, rails[i].name);
		if (IS_ERR(f->rail[i]))
			return dev_err_probe(dev, PTR_ERR(f->rail[i]), "missing %s\n", rails[i].name);
		ret = regulator_get_voltage(f->rail[i]);
		if (ret != rails[i].uv)
			return dev_err_probe(dev, ret < 0 ? ret : -EINVAL, "%s voltage %d\n",
					     rails[i].name, ret);
	}
	f->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(f->reset))
		return PTR_ERR(f->reset);
	f->standby = devm_gpiod_get(dev, "standby", GPIOD_ASIS);
	if (IS_ERR(f->standby))
		return PTR_ERR(f->standby);
	if (!gpiod_is_active_low(f->reset) || !gpiod_is_active_low(f->standby))
		return -EINVAL;
	f->mclk = devm_clk_get(dev, NULL);
	if (IS_ERR(f->mclk))
		return PTR_ERR(f->mclk);
	f->map = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(f->map))
		return PTR_ERR(f->map);
	f->pins = devm_pinctrl_get(dev);
	if (IS_ERR(f->pins))
		return PTR_ERR(f->pins);
	f->active = pinctrl_lookup_state(f->pins, PINCTRL_STATE_DEFAULT);
	f->sleep = pinctrl_lookup_state(f->pins, PINCTRL_STATE_SLEEP);
	if (IS_ERR(f->active) || IS_ERR(f->sleep))
		return -EINVAL;
	ret = pinctrl_select_state(f->pins, f->sleep);
	if (ret)
		return ret;
	mutex_init(&f->lock);
	INIT_DELAYED_WORK(&f->park, front_park);
	v4l2_i2c_subdev_init(&f->sd, client, &front_ops);
	f->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	f->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	f->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&f->sd.entity, 1, &f->pad);
	if (ret)
		return ret;
	v4l2_ctrl_handler_init(&f->ctrl, 4);
	f->ctrl.lock = &f->lock;
	f->link = v4l2_ctrl_new_int_menu(&f->ctrl, NULL, V4L2_CID_LINK_FREQ, 1, 0, link_freq);
	if (f->link)
		f->link->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	f->rate = v4l2_ctrl_new_std(&f->ctrl, NULL, V4L2_CID_PIXEL_RATE,
				    302400000, 628800000, 1, 302400000);
	if (f->rate)
		f->rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	f->ae[0] = v4l2_ctrl_new_std(&f->ctrl, &front_ctrl_ops, V4L2_CID_EXPOSURE, 8, 3200, 1, 980);
	f->ae[1] = v4l2_ctrl_new_std(&f->ctrl, &front_ctrl_ops, V4L2_CID_ANALOGUE_GAIN, 32, 256, 1, 32);
	ret = f->ctrl.error;
	if (ret)
		goto cleanup;
	v4l2_ctrl_cluster(ARRAY_SIZE(f->ae), f->ae);
	f->sd.ctrl_handler = &f->ctrl;
	ret = devm_pm_runtime_enable(dev);
	if (!ret)
		ret = v4l2_async_register_subdev_sensor(&f->sd);
	if (!ret) {
		dev_info(dev, "front OV16A10 registered, awaiting explicit arm\n");
		return 0;
	}
cleanup:
	v4l2_ctrl_handler_free(&f->ctrl);
	media_entity_cleanup(&f->sd.entity);
	return ret;
}

static void front_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct front *f = container_of(sd, struct front, sd);

	v4l2_async_unregister_subdev(sd);
	front_stream(sd, 0);
	flush_delayed_work(&f->park);
	v4l2_ctrl_handler_free(&f->ctrl);
	media_entity_cleanup(&sd->entity);
}

static const struct of_device_id front_match[] = {
	{ .compatible = "eebbk,h130-ov16a10" },
	{}
};
MODULE_DEVICE_TABLE(of, front_match);
static struct i2c_driver front_driver = {
	.driver = {
		.name = "ov16a10-h130",
		.of_match_table = front_match,
		.suppress_bind_attrs = true,
	},
	.probe = front_probe,
	.remove = front_remove,
};
module_i2c_driver(front_driver);
MODULE_FIRMWARE(FRONT_FW);
MODULE_FIRMWARE(FRONT_FULL);
MODULE_DESCRIPTION("H130 front OV16A10 sensor");
MODULE_LICENSE("GPL");
