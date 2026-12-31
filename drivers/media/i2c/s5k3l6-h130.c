// SPDX-License-Identifier: GPL-2.0-only
/* Samsung S5K3L6, H130 rear camera. Two factory RAW10 modes. */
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
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define S6_MODE "h130-s5k3l6-2104x1560.bin"
#define S6_FULL "h130-s5k3l6-4208x3120.bin"
#define S6_RATE 24000000
#define S6_WIDTH 2104
#define S6_HEIGHT 1560
#define S6_FREQUENCY 284000000
#define S6_INIT_END 74
#define S6_MODE_END 131
#define S6_START_END 135
#define S6_STOP_END 136
#define S6_FOCUS_MAX 1000
#define S6_FOCUS_HOME 40

static const s64 link_freq[] = { S6_FREQUENCY, 600000000 };
static const struct {
	const char *name;
	int uv;
	int ua;
} rails[] = {
	{ "dovdd", 1800000, 0 },
	{ "avdd", 2800000, 80000 },
	{ "dvdd", 1100000, 105000 },
};

struct s6_sensor {
	struct device *dev;
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler controls;
	struct v4l2_ctrl *exposure_gain[2];
	struct v4l2_ctrl *pattern;
	struct v4l2_ctrl *link, *rate;
	bool full;
	struct v4l2_ctrl *focus;
	struct i2c_client *vcm, *eeprom;
	struct regulator *vaf;
	int infinity, macro, dac;
	bool vaf_on, focus_ready;
	struct media_pad pad;
	struct regulator *supply[ARRAY_SIZE(rails)];
	struct gpio_desc *reset;
	struct clk *mclk;
	struct regmap *map;
	struct pinctrl *pins;
	struct pinctrl_state *active, *sleep;
	struct mutex lock;
	int enabled;
	bool clocked;
	bool streaming;
	bool failed;
};

static bool arm;
module_param(arm, bool, 0600);
MODULE_PARM_DESC(arm, "Permit one S5K3L6 stream start on H130");

static const char * const s6_patterns[] = { "Disabled", "Color bars" };

/* Qtech and TSP use the same GT24P64B calibration layout. Read just the
 * two big-endian AF endpoints, never identity or manufacturing records.
 */
static int s6_focus_calibrate(struct s6_sensor *s)
{
	u8 offset[] = { 0x0a, 0xea }, buf[4];
	struct i2c_msg msgs[] = {
		{ .addr = s->eeprom->addr, .buf = offset, .len = sizeof(offset) },
		{ .addr = s->eeprom->addr, .flags = I2C_M_RD,
		  .buf = buf, .len = sizeof(buf) },
	};
	int ret, far, near;

	if (s->macro)
		return 0;
	ret = i2c_transfer(s->eeprom->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;
	near = get_unaligned_be16(buf);
	far = get_unaligned_be16(buf + 2);
	/* Reject empty, swapped, or outlying data. No full-scale fallback. */
	if (far < 200 || far > 480 || near > 760 || near - far < 100 ||
	    near - far > 420)
		return -ERANGE;
	s->infinity = far;
	s->macro = near;
	dev_info(s->dev, "FP5510A calibrated DAC %d..%d\n", far, near);
	return 0;
}

static int s6_focus_write(struct s6_sensor *s, u16 word)
{
	__be16 data = cpu_to_be16(word);
	int ret = i2c_master_send(s->vcm, (const char *)&data, sizeof(data));

	return ret == sizeof(data) ? 0 : (ret < 0 ? ret : -EIO);
}

/* Bound the current step even for a request spanning the whole travel.
 * The FP5510A uses D[9:0] in bits 13:4 and a four-bit slope selector.
 */
static int s6_focus_ramp(struct s6_sensor *s, int target)
{
	int next, ret;

	while (s->dac != target) {
		next = s->dac + clamp(target - s->dac, -32, 32);
		ret = s6_focus_write(s, next << 4);
		if (ret)
			return ret;
		s->dac = next;
		fsleep(1000);
	}
	return 0;
}

static int s6_focus_move(struct s6_sensor *s, int pos)
{
	if (!s->focus_ready)
		return -ENODEV;
	if (pos < 0 || pos > S6_FOCUS_MAX)
		return -ERANGE;
	return s6_focus_ramp(s, s->infinity +
			DIV_ROUND_CLOSEST((s->macro - s->infinity) * pos, S6_FOCUS_MAX));
}

static int s6_focus_stop(struct s6_sensor *s)
{
	int ret, err;

	if (!s->vaf_on)
		return 0;
	s->focus_ready = false;
	ret = s6_focus_ramp(s, 0);
	fsleep(2000);
	err = regulator_disable(s->vaf);
	if (err)
		return err;
	s->vaf_on = false;
	s->dac = 0;
	err = regulator_set_load(s->vaf, 0);
	dev_info(s->dev, "FP5510A park=%d VAF released\n", ret);
	return ret ?: err;
}

static int s6_focus_start(struct s6_sensor *s)
{
	static const u16 init[] = { 0xeca3, 0xa105, 0xf208, 0xdc51 };
	unsigned int i;
	int ret;

	ret = s6_focus_calibrate(s);
	if (ret)
		return ret;
	ret = regulator_set_load(s->vaf, 100000);
	if (ret)
		return ret;
	ret = regulator_enable(s->vaf);
	if (ret) {
		regulator_set_load(s->vaf, 0);
		return ret;
	}
	s->vaf_on = true;
	fsleep(5000);
	for (i = 0; i < ARRAY_SIZE(init); ++i) {
		ret = s6_focus_write(s, init[i]);
		if (ret)
			return ret;
	}
	s->focus_ready = true;
	return s6_focus_move(s, s->focus->val);
}

/* Both H130 suppliers specify a grouped shutter and analogue gain update.
 * Leave PLL and frame timing alone.
 */
static int s6_set_exposure(struct s6_sensor *s)
{
	int ret = 0, release;

	cci_write(s->map, CCI_REG8(0x0104), 1, &ret);
	cci_write(s->map, CCI_REG16(0x0202), s->exposure_gain[0]->val, &ret);
	cci_write(s->map, CCI_REG16(0x0204), s->exposure_gain[1]->val, &ret);
	release = cci_write(s->map, CCI_REG8(0x0104), 0, NULL);
	return ret ?: release;
}

/* Read the programmed values while still in standby, before the first
 * frame. No extra CCI traffic in the steady-state streaming path.
 */
static int s6_verify_standby(struct s6_sensor *s)
{
	const u16 regs[] = { 0x0202, 0x0204, 0x0600, 0x034c, 0x034e, 0x0820 };
	const u16 expected[] = { s->exposure_gain[0]->val,
				 s->exposure_gain[1]->val,
				 s->pattern->val ? 2 : 0,
				 s->full ? 4208 : S6_WIDTH,
				 s->full ? 3120 : S6_HEIGHT,
				 s->full ? 1200 : 568 };
	u64 val;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(regs); ++i) {
		ret = cci_read(s->map, CCI_REG16(regs[i]), &val, NULL);
		if (ret == -ETIMEDOUT) {
			fsleep(5000);
			ret = cci_read(s->map, CCI_REG16(regs[i]), &val, NULL);
		}
		if (ret)
			return ret;
		if (val != expected[i])
			return dev_err_probe(s->dev, -EIO,
					     "rear standby reg %04x: %llu != %u\n",
					     regs[i], val, expected[i]);
	}
	dev_info(s->dev, "rear readback: lines=%u gain_q5=%u bars=%u\n",
		 expected[0], expected[1], expected[2]);
	return 0;
}

static int s6_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s6_sensor *s = container_of(ctrl->handler, struct s6_sensor, controls);
	int ret;

	lockdep_assert_held(&s->lock);
	if (!s->streaming)
		return 0;
	if (ctrl->id == V4L2_CID_TEST_PATTERN)
		return -EBUSY;
	if (s->failed)
		return -EIO;
	if (ctrl->id == V4L2_CID_FOCUS_ABSOLUTE)
		return s6_focus_move(s, ctrl->val);
	ret = s6_set_exposure(s);
	if (ret)
		s->failed = true;
	return ret;
}

static const struct v4l2_ctrl_ops s6_ctrl_ops = {
	.s_ctrl = s6_set_ctrl,
};

static int s6_write_mode(struct s6_sensor *s, const struct firmware *fw,
			 unsigned int start, unsigned int end)
{
	unsigned int i;
	int ret;

	for (i = start; i < end; ++i) {
		const u8 *p = fw->data + 4 + 6 * i;
		u16 addr = get_unaligned_be16(p);
		u16 value = get_unaligned_be16(p + 2);
		u16 delay = get_unaligned_be16(p + 4);
		u32 reg = i < S6_MODE_END ? CCI_REG16(addr) : CCI_REG8(addr);

		ret = cci_write(s->map, reg, value, NULL);
		if (ret)
			return dev_err_probe(s->dev, ret, "mode record %u failed\n", i);
		if (delay)
			fsleep(delay);
	}
	return 0;
}

static int s6_power_up(struct s6_sensor *s)
{
	unsigned int i;
	int ret;

	ret = pinctrl_select_state(s->pins, s->active);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(rails); i++) {
		if (rails[i].ua) {
			ret = regulator_set_load(s->supply[i], rails[i].ua);
			if (ret)
				return ret;
		}
		ret = regulator_enable(s->supply[i]);
		if (ret)
			return ret;
		++s->enabled;
		fsleep(1000);
	}
	fsleep(2000);
	ret = gpiod_direction_output(s->reset, 1);
	if (ret)
		return ret;
	fsleep(10000);
	ret = gpiod_direction_output(s->reset, 0);
	if (ret)
		return ret;
	fsleep(10000);
	ret = clk_set_rate(s->mclk, S6_RATE);
	if (ret || clk_get_rate(s->mclk) != S6_RATE)
		return ret ?: -EINVAL;
	ret = clk_prepare_enable(s->mclk);
	if (ret)
		return ret;
	s->clocked = true;
	fsleep(10000);
	return 0;
}

static int s6_power_down(struct s6_sensor *s)
{
	int ret = 0, err, i;

	ret = s6_focus_stop(s);
	if (s->clocked) {
		clk_disable_unprepare(s->mclk);
		s->clocked = false;
		fsleep(1000);
	}
	err = gpiod_direction_output(s->reset, 1);
	ret = ret ?: err;
	fsleep(11000);
	for (i = ARRAY_SIZE(rails) - 1; i >= 0; --i) {
		if (s->enabled > i) {
			err = regulator_disable(s->supply[i]);
			ret = ret ?: err;
			fsleep(1000);
			if (err)
				continue;
		}
		if (rails[i].ua) {
			err = regulator_set_load(s->supply[i], 0);
			ret = ret ?: err;
		}
	}
	s->enabled = 0;
	err = pinctrl_select_state(s->pins, s->sleep);
	ret = ret ?: err;
	err = pm_runtime_put_sync_suspend(s->dev);
	if (err < 0)
		ret = ret ?: err;
	if (ret) {
		s->failed = true;
		dev_err(s->dev, "rear power cleanup failed: %d\n", ret);
	} else {
		dev_info(s->dev, "rear MCLK stopped, supplies released\n");
	}
	return ret;
}

static int s6_start(struct s6_sensor *s)
{
	const struct firmware *fw;
	u64 id;
	int ret;

	if (s->failed || !READ_ONCE(arm))
		return -EACCES;
	WRITE_ONCE(arm, false);
	ret = request_firmware_direct(&fw, s->full ? S6_FULL : S6_MODE, s->dev);
	if (ret)
		return ret;
	if (fw->size != 4 + S6_STOP_END * 6 || memcmp(fw->data, "S6R1", 4) ||
	    (crc32_le(~0, fw->data, fw->size) ^ ~0U) !=
	    (s->full ? 0xf84f0880 : 0xc31665c2)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = pm_runtime_resume_and_get(s->dev);
	if (ret < 0)
		goto out;
	ret = s6_power_up(s);
	if (ret)
		goto power_down;
	ret = cci_read(s->map, CCI_REG16(0x0000), &id, NULL);
	/*
	 * The SM7150 CCI driver resets and reinitializes the controller on
	 * queue timeout. Repeat only this side-effect-free identification
	 * read, once, with stable rails and MCLK. Do not replay mode writes
	 * or stream-on commands if their completion is uncertain.
	 */
	if (ret == -ETIMEDOUT) {
		dev_warn(s->dev, "rear ID read timed out, retrying once after CCI reset\n");
		fsleep(5000);
		ret = cci_read(s->map, CCI_REG16(0x0000), &id, NULL);
	}
	if (ret || id != 0x30c6) {
		ret = ret ?: -ENODEV;
		goto power_down;
	}
	dev_info(s->dev, "rear ID 0x30c6 verified, MCLK 24 MHz\n");
	ret = s6_write_mode(s, fw, 0, S6_MODE_END);
	if (ret)
		goto power_down;
	ret = cci_write(s->map, CCI_REG16(0x0600), s->pattern->val ? 2 : 0, NULL);
	if (ret)
		goto power_down;
	ret = s6_set_exposure(s);
	if (ret)
		goto power_down;
	ret = s6_verify_standby(s);
	if (ret)
		goto power_down;
	if (s->focus && !s->pattern->val) {
		ret = s6_focus_start(s);
		if (ret) {
			/* A detached actuator must not take the imager offline. */
			dev_warn(s->dev, "FP5510A unavailable: %d\n", ret);
			ret = s6_focus_stop(s);
			if (ret)
				goto power_down;
		}
	}
	ret = s6_write_mode(s, fw, S6_MODE_END, S6_START_END);
	if (ret) {
		s6_write_mode(s, fw, S6_START_END, S6_STOP_END);
		goto power_down;
	}
	s->streaming = true;
	dev_info(s->dev, "rear %s RAW10 stream enabled\n",
		 s->full ? "4208x3120" : "2104x1560");
	goto out;
power_down:
	s->failed = true;
	s6_power_down(s);
out:
	release_firmware(fw);
	return ret;
}

static int s6_stream(struct v4l2_subdev *sd, int enable)
{
	struct s6_sensor *s = container_of(sd, struct s6_sensor, sd);
	int ret, err;

	guard(mutex)(&s->lock);
	if (s->streaming == !!enable)
		return 0;
	if (enable)
		return s6_start(s);
	ret = cci_write(s->map, CCI_REG8(0x0100), 0, NULL);
	s->streaming = false;
	if (ret)
		s->failed = true;
	fsleep(35000);
	err = s6_power_down(s);
	return ret ?: err;
}

static void s6_fill_format(struct v4l2_mbus_framefmt *fmt, bool full)
{
	*fmt = (struct v4l2_mbus_framefmt) {
		.width = full ? 4208 : S6_WIDTH,
		.height = full ? 3120 : S6_HEIGHT,
		.code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.field = V4L2_FIELD_NONE, .colorspace = V4L2_COLORSPACE_RAW,
	};
}

static int s6_get_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		      struct v4l2_subdev_format *fmt)
{
	struct s6_sensor *s = container_of(sd, struct s6_sensor, sd);

	if (fmt->pad)
		return -EINVAL;
	guard(mutex)(&s->lock);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		s6_fill_format(&fmt->format, v4l2_subdev_state_get_format(state, 0)->width == 4208);
	else
		s6_fill_format(&fmt->format, s->full);
	return 0;
}

static int s6_set_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		      struct v4l2_subdev_format *fmt)
{
	struct s6_sensor *s = container_of(sd, struct s6_sensor, sd);
	bool full = fmt->format.width == 4208 && fmt->format.height == 3120;
	int ret;

	if (fmt->pad)
		return -EINVAL;
	s6_fill_format(&fmt->format, full);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		*v4l2_subdev_state_get_format(state, 0) = fmt->format;
		return 0;
	}
	guard(mutex)(&s->lock);
	if (s->streaming)
		return -EBUSY;
	ret = __v4l2_ctrl_s_ctrl(s->link, full);
	if (ret)
		return ret;
	ret = __v4l2_ctrl_s_ctrl_int64(s->rate, full ? 480000000 : 227200000);
	if (ret) {
		__v4l2_ctrl_s_ctrl(s->link, s->full);
		return ret;
	}
	s->full = full;
	return 0;
}

static int s6_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		   struct v4l2_subdev_frame_size_enum *size)
{
	if (size->pad || size->index > 1 || size->code != MEDIA_BUS_FMT_SGRBG10_1X10)
		return -EINVAL;
	size->min_width = size->max_width = S6_WIDTH << size->index;
	size->min_height = size->max_height = S6_HEIGHT << size->index;
	return 0;
}

static int s6_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		   struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index || code->pad)
		return -EINVAL;
	code->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	return 0;
}

static const struct v4l2_subdev_video_ops s6_video = {
	.s_stream = s6_stream,
};
static const struct v4l2_subdev_pad_ops s6_pad = {
	.get_fmt = s6_get_fmt, .set_fmt = s6_set_fmt, .enum_mbus_code = s6_code,
	.enum_frame_size = s6_size,
};
static const struct v4l2_subdev_ops s6_ops = {
	.video = &s6_video, .pad = &s6_pad,
};

static int s6_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device_node *sensor __free(device_node) =
		of_find_node_by_path("/soc/cci@ac4a000/i2c-bus@0/camera@10");
	struct device_node *master __free(device_node) = of_get_parent(sensor);
	struct device_node *cci __free(device_node) = of_get_parent(master);
	struct s6_sensor *s;
	u32 clk;
	int ret, i;

	if (!of_machine_is_compatible("eebbk,h130") || !sensor || sensor != dev->of_node ||
	    !master || client->adapter->dev.of_node != master ||
	    !client->adapter->dev.parent || cci != client->adapter->dev.parent->of_node ||
	    !of_device_is_compatible(cci, "qcom,sm7150-cci") ||
	    client->addr != 0x10 || (client->flags & I2C_CLIENT_TEN) ||
	    device_property_read_u32(dev, "clock-frequency", &clk) || clk != S6_RATE)
		return -ENODEV;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	s->mclk = devm_clk_get(dev, NULL);
	if (IS_ERR(s->mclk))
		return dev_err_probe(dev, PTR_ERR(s->mclk), "MCLK\n");
	for (i = 0; i < ARRAY_SIZE(rails); ++i) {
		s->supply[i] = devm_regulator_get_optional(dev, rails[i].name);
		if (IS_ERR(s->supply[i]))
			return dev_err_probe(dev, PTR_ERR(s->supply[i]),
					     "missing %s\n", rails[i].name);
		ret = regulator_get_voltage(s->supply[i]);
		if (ret != rails[i].uv)
			return dev_err_probe(dev, ret < 0 ? ret : -EINVAL,
					     "%s voltage %d\n", rails[i].name, ret);
	}
	if (device_property_present(dev, "vaf-supply")) {
		s->vaf = devm_regulator_get_optional(dev, "vaf");
		if (IS_ERR(s->vaf))
			return dev_err_probe(dev, PTR_ERR(s->vaf), "missing vaf\n");
		if (regulator_get_voltage(s->vaf) != 2800000)
			return dev_err_probe(dev, -EINVAL, "unexpected VAF voltage\n");
		s->vcm = devm_i2c_new_dummy_device(dev, client->adapter, 0x0c);
		if (IS_ERR(s->vcm))
			return dev_err_probe(dev, PTR_ERR(s->vcm), "FP5510A\n");
		s->eeprom = devm_i2c_new_dummy_device(dev, client->adapter, 0x50);
		if (IS_ERR(s->eeprom))
			return dev_err_probe(dev, PTR_ERR(s->eeprom), "GT24P64B\n");
	}
	s->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(s->reset))
		return dev_err_probe(dev, PTR_ERR(s->reset), "reset\n");
	s->map = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(s->map))
		return PTR_ERR(s->map);
	s->pins = devm_pinctrl_get(dev);
	if (IS_ERR(s->pins))
		return PTR_ERR(s->pins);
	s->active = pinctrl_lookup_state(s->pins, PINCTRL_STATE_DEFAULT);
	s->sleep = pinctrl_lookup_state(s->pins, PINCTRL_STATE_SLEEP);
	if (IS_ERR(s->active) || IS_ERR(s->sleep))
		return -EINVAL;
	ret = pinctrl_select_state(s->pins, s->sleep);
	if (ret)
		return ret;

	mutex_init(&s->lock);
	v4l2_i2c_subdev_init(&s->sd, client, &s6_ops);
	s->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&s->sd.entity, 1, &s->pad);
	if (ret)
		return ret;
	v4l2_ctrl_handler_init(&s->controls, 6);
	s->controls.lock = &s->lock;
	s->link = v4l2_ctrl_new_int_menu(&s->controls, NULL, V4L2_CID_LINK_FREQ,
					 1, 0, link_freq);
	if (s->link)
		s->link->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	s->rate = v4l2_ctrl_new_std(&s->controls, NULL, V4L2_CID_PIXEL_RATE,
				    227200000, 480000000, 1, 227200000);
	if (s->rate)
		s->rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	/* Frame length is 3260 lines. Leave generous blanking margin at 30 fps.
	 * Gain is Q5, initially unity; cap at 8x for the H130 bring-up.
	 */
	s->exposure_gain[0] = v4l2_ctrl_new_std(&s->controls, &s6_ctrl_ops,
				V4L2_CID_EXPOSURE, 4, 3200, 1, 980);
	s->exposure_gain[1] = v4l2_ctrl_new_std(&s->controls, &s6_ctrl_ops,
				V4L2_CID_ANALOGUE_GAIN, 32, 256, 1, 32);
	s->pattern = v4l2_ctrl_new_std_menu_items(&s->controls, &s6_ctrl_ops,
				V4L2_CID_TEST_PATTERN, ARRAY_SIZE(s6_patterns) - 1,
				0, 0, s6_patterns);
	if (s->vaf)
		s->focus = v4l2_ctrl_new_std(&s->controls, &s6_ctrl_ops,
				V4L2_CID_FOCUS_ABSOLUTE, 0, S6_FOCUS_MAX, 1, S6_FOCUS_HOME);
	ret = s->controls.error;
	if (ret)
		goto cleanup;
	v4l2_ctrl_cluster(ARRAY_SIZE(s->exposure_gain), s->exposure_gain);
	s->sd.ctrl_handler = &s->controls;
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		goto cleanup;
	ret = v4l2_async_register_subdev_sensor(&s->sd);
	if (!ret) {
		dev_info(dev, "rear S5K3L6 registered, waiting for explicit arm\n");
		return 0;
	}
cleanup:
	v4l2_ctrl_handler_free(&s->controls);
	media_entity_cleanup(&s->sd.entity);
	return ret;
}

static void s6_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);

	v4l2_async_unregister_subdev(sd);
	s6_stream(sd, 0);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
	media_entity_cleanup(&sd->entity);
}

static const struct of_device_id s6_match[] = {
	{ .compatible = "samsung,s5k3l6" },
	{}
};
MODULE_DEVICE_TABLE(of, s6_match);

static struct i2c_driver s6_driver = {
	.driver = {
		.name = "s5k3l6-h130",
		.of_match_table = s6_match,
	},
	.probe = s6_probe,
	.remove = s6_remove,
};
module_i2c_driver(s6_driver);
MODULE_DESCRIPTION("H130 S5K3L6 rear sensor bringup");
MODULE_FIRMWARE(S6_MODE);
MODULE_FIRMWARE(S6_FULL);
MODULE_LICENSE("GPL");
