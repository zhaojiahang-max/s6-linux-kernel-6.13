// SPDX-License-Identifier: GPL-2.0
/*
 * Magnachip MXM1120 hall / magnetic sensor driver for the EEBBK S6 (P20H130).
 *
 * Reconstructed from the vendor kernel binary in the factory boot image: the
 * vendor sources are not part of this tree, so the register map, the access
 * protocol and the measurement decoding were recovered by disassembling the
 * factory Image (its kallsyms still carries the symbol names).
 *
 * Recovered symbols
 *   m1120_i2c_drv_probe (x2: up/down), m1120_i2c_set_reg(_up), m1120_measure(_up),
 *   m1120_irq_handler, m1120_set_enable, m1120_set_delay, m1120_set_operation_mode,
 *   m1120_update_interrupt_threshold(_up), m1120_misc_dev_ioctl, m1120_data_show,
 *   m1120_dump_show, m1120_input_dev_init
 *
 * I2C protocol
 *   write: buf[0] = reg, buf[1] = value, one i2c_msg (len 2) via i2c_transfer()
 *   read : i2c_smbus_read_i2c_block_data(client, reg, len, buf)
 *
 * Register map
 *   0x00  command              written 0x40 at probe
 *   0x01  control              written 0x00, then (value & 0x7f)
 *   0x07  control              written 0x01
 *   0x08  operation mode       written 0x40 at probe; bit 0 is START and is set
 *                              with bit 3 to convert, cleared to stop
 *   0x09  chip id              read 1 byte, expected 0x9c
 *   0x10  sample               3 bytes: status (bit 0 = DRDY, required), low
 *                              byte, and the high bits plus sign
 *   0x10  3-byte measurement   buf[0] = status (bit 0 = DRDY), buf[1] = low
 *                              bits, buf[2] = high bits
 *   0x00..0x0a                 dumped by the vendor's debug path
 *
 * Init sequence recovered from m1120_i2c_drv_probe
 *   write 0x07 = 0x01
 *   read  0x09 -> must be 0x9c
 *   write 0x00 = 0x40
 *   write 0x01 = 0x00
 *   write 0x08 = 0x40
 *   write 0x01 = (old & 0x7f)
 *   write 0x08 = (old & 0xfe)
 *
 * Measurement decoding recovered from m1120_measure
 *   10-bit mode (flags & 2 == 0):  v = buf[1] | ((buf[2] >> 6) << 8), sign
 *                                  extended from bit 9
 *    8-bit mode (flags & 2 != 0):  v = buf[1] & 0x7f,  sign extended from bit 7
 *   the result is a signed 16-bit value, which is what the factory's input
 *   device reported on ABS_X (-32768..32767)
 *
 * The sensor is exposed as an input device named "m1120_up" / "m1120_down"
 * (exactly the names the factory kernel created, see /proc/bus/input/devices)
 * plus sysfs attributes for enable/delay/data/vendor.
 *
 */
#include <linux/bbk_hall.h>
#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>
#include <linux/input.h>
#include <linux/workqueue.h>
#include <linux/regulator/consumer.h>

#define M1120_DRV_NAME		"mxm1120"

#define M1120_REG_CMD		0x00
#define M1120_REG_CHIPID	0x09
#define M1120_REG_CTRL1		0x01
#define M1120_REG_CTRL2		0x07
#define M1120_REG_OPMODE	0x08
#define M1120_REG_DATA		0x10

/*
 * [RE] the factory probe reads one byte from register 0x09 and refuses the
 * part unless it is 0x9c; both instances on this board (i2c 0x0c and 0x0f)
 * answer 0x9c, which is what the earlier reconstruction got wrong when it
 * looked at register 0x00 instead.
 */
#define M1120_ID_EXPECT		0x9c
#define M1120_DATA_LEN		3
#define M1120_DUMP_LEN		0x14
#define M1120_OP_MEASUREMENT	0x40
/*
 * [RE] Bit 0 of the operation mode register is START: the factory's
 * m1120_set_operation_mode() writes (mode | 0x09) to begin converting and
 * (mode & ~0x01) to stop.  Bit 3 is set together with it.  Bit 6 is a mode
 * selector that is already set by the probe.
 */
#define M1120_OP_START		0x01
#define M1120_OP_START_SET	0x09

enum m1120_pos {
	M1120_POS_UP = 0,
	M1120_POS_DOWN,
	M1120_POS_MIDDLE,
};

struct m1120_data {
	struct i2c_client	*client;
	struct device		*dev;
	struct input_dev	*input;
	struct mutex		lock;
	bool			suspended;
	struct regulator	*vdd;
	struct regulator	*vddio;
	int			reset_gpio;
	enum m1120_pos		pos;
	u8			device_id;
	bool			enabled;
	bool			ten_bit;
	bool			use_interrupt;
	bool			use_hrtimer;
	unsigned int		init_interval;
	unsigned int		delay_ms;
	char			line[128];
	s16			last;
	/* the BBK hall framework registration */
	struct hall_ops		hall_ops;
	struct hall_dev		hall;
};

static int m1120_i2c_set_reg(struct m1120_data *d, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr	= d->client->addr,
		.flags	= 0,
		.len	= sizeof(buf),
		.buf	= buf,
	};
	int ret;

	/* [RE] the vendor helper issues a single message carrying reg+value */
	ret = i2c_transfer(d->client->adapter, &msg, 1);
	if (ret != 1) {
		if (ret >= 0)
			ret = -EIO;
		dev_err_ratelimited(d->dev, "%s: i2c write 0x%02x=0x%02x failed (%d)\n",
			__func__, reg, val, ret);
		return ret;
	}
	return 0;
}

static int m1120_read_block(struct m1120_data *d, u8 reg, u8 len, u8 *buf)
{
	int ret = i2c_smbus_read_i2c_block_data(d->client, reg, len, buf);

	if (ret != len) {
		if (ret >= 0)
			ret = -EIO;
		dev_err_ratelimited(d->dev, "%s: i2c read 0x%02x failed (%d)\n",
			__func__, reg, ret);
		return ret;
	}
	return 0;
}

static int m1120_get_id(struct m1120_data *d, u8 *id)
{
	return m1120_read_block(d, M1120_REG_CHIPID, 1, id);
}

static int m1120_init_device(struct m1120_data *d)
{
	u8 v = 0;
	int ret;

	/* [RE] the exact sequence the vendor probe used */
	ret = m1120_i2c_set_reg(d, M1120_REG_CTRL2, 0x01);
	if (ret)
		return ret;

	usleep_range(1000, 1600);
	ret = m1120_get_id(d, &d->device_id);
	if (ret)
		return ret;
	if (d->device_id != M1120_ID_EXPECT)
		return -ENODEV;

	ret = m1120_i2c_set_reg(d, M1120_REG_CMD, 0x40);
	if (ret)
		return ret;
	ret = m1120_i2c_set_reg(d, M1120_REG_CTRL1, 0x00);
	if (ret)
		return ret;
	ret = m1120_i2c_set_reg(d, M1120_REG_OPMODE, M1120_OP_MEASUREMENT);
	if (ret)
		return ret;

	/* read-modify-write of 0x01 and 0x08, as in the vendor probe */
	ret = m1120_read_block(d, M1120_REG_CTRL1, 1, &v);
	if (!ret)
		ret = m1120_i2c_set_reg(d, M1120_REG_CTRL1, v & 0x7f);
	if (ret)
		return ret;
	ret = m1120_read_block(d, M1120_REG_OPMODE, 1, &v);
	if (!ret)
		ret = m1120_i2c_set_reg(d, M1120_REG_OPMODE, v & 0xfe);

	dev_info(d->dev, "%s: initializing device was success (id 0x%02x)\n",
		 __func__, d->device_id);
	return ret;
}

static int m1120_set_operation_mode(struct m1120_data *d, bool measure)
{
	u8 v = 0;
	int ret;

	ret = m1120_read_block(d, M1120_REG_OPMODE, 1, &v);
	if (ret)
		return ret;

	v = measure ? (v | M1120_OP_MEASUREMENT | M1120_OP_START_SET)
		    : (v & ~M1120_OP_START);
	ret = m1120_i2c_set_reg(d, M1120_REG_OPMODE, v);
	dev_info(d->dev, "%s: %s, opmode 0x%02x\n", __func__,
		 measure ? "start conversion" : "stop conversion", v);
	return ret;
}

/*
 * One measurement.  [RE] m1120_measure in the factory kernel reads three bytes
 * from register 0x10 and refuses the sample unless bit 0 of the first byte is
 * set; the caller turns that refusal into the value -2000.  The reading is
 * buf[1] plus bit 8 taken from the top bits of buf[2], sign extended from bit 9
 * in the 10 bit mode and a plain signed byte of buf[1] in the 8 bit mode.
 *
 * Reading the high bits from register 0x00 instead - as this driver first did -
 * returns a constant: register 0x00 holds 0x40, so every sample decoded to 256.
 */
static int m1120_measure(struct m1120_data *d, s16 *value)
{
	u8 buf[M1120_DATA_LEN];
	int v;
	int ret = m1120_read_block(d, M1120_REG_DATA, M1120_DATA_LEN, buf);

	if (ret)
		return ret;

	if (!(buf[0] & 0x01))
		return -EAGAIN;

	/* D9..D8 are packed into the top two bits of HSH. Include bit 9
	 * before extending it. The old mask mapped -229 to -741. */
	if (d->ten_bit)
		v = sign_extend32(buf[1] | ((buf[2] >> 6) << 8), 9);
	else
		v = (s8)buf[1];

	*value = (s16)v;
	dev_dbg(d->dev, "%s: raw = %d (st 0x%02x lo 0x%02x hi 0x%02x)\n",
		__func__, *value, buf[0], buf[1], buf[2]);
	return 0;
}

/* A read consumes the DRDY flag. Only the paired reader may do it. */
static int m1120_hall_get_data(void *data, s16 *value)
{
	struct m1120_data *d = data;
	int ret;

	if (!d || !value)
		return -EINVAL;
	mutex_lock(&d->lock);
	ret = d->enabled && !d->suspended ? m1120_measure(d, value) : -ENODATA;
	if (!ret) {
		d->last = *value;
		input_report_abs(d->input, ABS_X, *value);
		input_sync(d->input);
		scnprintf(d->line, sizeof(d->line), "m1120 [%s] raw = %d\n",
			  d->pos == M1120_POS_UP ? "up" :
			  (d->pos == M1120_POS_DOWN ? "down" : "middle"), *value);
	}
	mutex_unlock(&d->lock);
	return ret;
}

static int m1120_hall_set_enable(void *data, int on)
{
	struct m1120_data *d = data;
	int ret;

	if (!d)
		return -EINVAL;
	guard(mutex)(&d->lock);
	if (d->suspended)
		return -EHOSTDOWN;
	ret = m1120_set_operation_mode(d, !!on);
	d->enabled = !ret && !!on;
	return ret;
}

/*
 * Register with the framework.  The factory DT names the two instances
 * "magnachip,mxm1120,up" and "magnachip,mxm1120,down", and the factory driver
 * registered them as the framework's up and down sensors, so the name is taken
 * from the device tree compatible.
 */
static int m1120_hall_register(struct m1120_data *d)
{
	d->hall_ops.get_data = m1120_hall_get_data;
	d->hall_ops.set_enable = m1120_hall_set_enable;
	d->hall.ops = &d->hall_ops;
	d->hall.data = d;

	if (d->pos == M1120_POS_UP)
		strscpy(d->hall.name, "up-mxm1120", sizeof(d->hall.name));
	else if (d->pos == M1120_POS_DOWN)
		strscpy(d->hall.name, "down-mxm1120", sizeof(d->hall.name));
	else
		strscpy(d->hall.name, "mid-mxm1120", sizeof(d->hall.name));

	return bbk_hall_core_register_device(&d->hall);
}

/* ------------------------------------------------------------------ sysfs -- */

static ssize_t data_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m1120_data *d = dev_get_drvdata(dev);

	guard(mutex)(&d->lock);
	return sysfs_emit(buf, "%s", d->line);
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m1120_data *d = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", d->enabled ? 1 : 0);
}

static ssize_t delay_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m1120_data *d = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", d->delay_ms);
}

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "magnachip\n");
}

static DEVICE_ATTR_RO(data);
static DEVICE_ATTR_RO(enable);
static DEVICE_ATTR_RO(delay);
static DEVICE_ATTR_RO(vendor);

static struct attribute *m1120_attrs[] = {
	&dev_attr_data.attr,
	&dev_attr_enable.attr,
	&dev_attr_delay.attr,
	&dev_attr_vendor.attr,
	NULL,
};
ATTRIBUTE_GROUPS(m1120);

static int m1120_input_init(struct m1120_data *d)
{
	struct input_dev *input;
	const char *name;
	int ret;

	name = (d->pos == M1120_POS_UP) ? "m1120_up" :
	       (d->pos == M1120_POS_DOWN) ? "m1120_down" : "m1120_middle";

	input = devm_input_allocate_device(d->dev);
	if (!input)
		return -ENOMEM;

	input->name = name;
	input->phys = "m1120/input0";
	input->id.bustype = BUS_I2C;
	input->dev.parent = d->dev;

	__set_bit(EV_ABS, input->evbit);
	input_set_abs_params(input, ABS_X, -32768, 32767, 0, 0);

	ret = input_register_device(input);
	if (ret) {
		dev_err(d->dev, "%s: m1120_input_dev_init was failed(%d)\n", __func__, ret);
		return ret;
	}
	d->input = input;

	dev_info(d->dev, "%s: %s was initialized\n", __func__, name);
	return 0;
}

static int m1120_parse_dt(struct m1120_data *d)
{
	struct device_node *np = d->dev->of_node;
	u32 v;

	/*
	 * [RE] the vendor probe parsed exactly these properties:
	 *   magnachip,init-interval   u32  -> data->init_interval (0 becomes 1)
	 *   magnachip,use-interrupt   bool -> data->use_interrupt
	 *   magnachip,gpio-int        gpio -> data->gpio_int
	 *   magnachip,use-hrtimer     bool -> data->use_hrtimer
	 * The factory DT only sets init-interval = <1>, i.e. interrupt and
	 * hrtimer mode are off and the sensor is polled.
	 *
	 * [RE] the vendor queued its work with a delay of 20, so one interval
	 * unit is taken as 20 ms; the factory value of 1 therefore polls at
	 * 20 ms, which is also the vendor's default when the property is
	 * missing (it forces the value to 1).
	 */
	d->init_interval = 1;
	d->delay_ms = 20;
	d->ten_bit = true;

	if (np && !of_property_read_u32(np, "magnachip,init-interval", &v) && v)
		d->init_interval = v;
	d->delay_ms = d->init_interval * 20;

	/* parsed for completeness; interrupt and hrtimer modes are not wired up */
	d->use_interrupt = np && of_property_read_bool(np, "magnachip,use-interrupt");
	d->use_hrtimer = np && of_property_read_bool(np, "magnachip,use-hrtimer");
	if (d->use_interrupt || d->use_hrtimer)
		dev_info(d->dev,
			 "%s: interrupt/hrtimer mode requested (interrupt %d, hrtimer %d), falling back to polling\n",
			 __func__, d->use_interrupt, d->use_hrtimer);

	d->reset_gpio = np ? of_get_named_gpio(np, "magnachip,gpio-int", 0) : -ENOENT;
	if (gpio_is_valid(d->reset_gpio)) {
		/* the vendor used this gpio as its interrupt line */
		dev_info(d->dev, "%s: magnachip,gpio-int = %d (polled, gpio left as is)\n",
			 __func__, d->reset_gpio);
		d->reset_gpio = -ENOENT;
	}
	return 0;
}

static const struct of_device_id m1120_of_match[] = {
	{ .compatible = "magnachip,mxm1120,up",     .data = (void *)M1120_POS_UP },
	{ .compatible = "magnachip,mxm1120,down",   .data = (void *)M1120_POS_DOWN },
	{ .compatible = "magnachip,mxm1120,middle", .data = (void *)M1120_POS_MIDDLE },
	{ }
};
MODULE_DEVICE_TABLE(of, m1120_of_match);

static const struct i2c_device_id m1120_id[] = {
	{ "mxm1120_up", M1120_POS_UP },
	{ "mxm1120_down", M1120_POS_DOWN },
	{ }
};
MODULE_DEVICE_TABLE(i2c, m1120_id);

static int m1120_i2c_drv_probe(struct i2c_client *client)
{
	struct m1120_data *d;
	const struct of_device_id *match;
	int ret;

	d = devm_kzalloc(&client->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->client = client;
	d->dev = &client->dev;
	mutex_init(&d->lock);
	i2c_set_clientdata(client, d);
	dev_set_drvdata(&client->dev, d);
	strscpy(d->line, "m1120: no data yet\n", sizeof(d->line));

	match = i2c_of_match_device(m1120_of_match, client);
	d->pos = match ? (enum m1120_pos)(uintptr_t)match->data : M1120_POS_UP;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_I2C_BLOCK | I2C_FUNC_I2C)) {
		dev_err(d->dev, "%s: i2c_check_functionality was failed\n", __func__);
		return -EOPNOTSUPP;
	}

	/* optional supplies: the vendor probe requested two regulators */
	d->vdd = devm_regulator_get_optional(d->dev, "vdd");
	if (IS_ERR(d->vdd))
		d->vdd = NULL;
	d->vddio = devm_regulator_get_optional(d->dev, "vddio");
	if (IS_ERR(d->vddio))
		d->vddio = NULL;
	if (d->vdd) {
		ret = regulator_enable(d->vdd);
		if (ret)
			goto err_return;
	}
	if (d->vddio) {
		ret = regulator_enable(d->vddio);
		if (ret)
			goto err_vdd;
	}

	m1120_parse_dt(d);

	ret = m1120_init_device(d);
	if (ret) {
		dev_err(d->dev, "%s: m1120_init_device was failed(%d)\n", __func__, ret);
		goto err_regs;
	}

	ret = m1120_input_init(d);
	if (ret)
		goto err_regs;

	ret = devm_device_add_group(d->dev, m1120_groups[0]);
	if (ret) {
		dev_err(d->dev, "%s: sysfs_create_group was failed(%d)\n", __func__, ret);
		goto err_regs;
	}

	d->enabled = false;
	ret = m1120_hall_register(d);
	if (ret)
		goto err_regs;

	dev_info(d->dev, "%s: %s-%s was found\n", __func__,
		 d->pos == M1120_POS_UP ? "up" : (d->pos == M1120_POS_DOWN ? "down" : "middle"),
		 M1120_DRV_NAME);
	return 0;

err_regs:
	if (d->vddio)
		regulator_disable(d->vddio);
err_vdd:
	if (d->vdd)
		regulator_disable(d->vdd);
err_return:
	return ret;
}

static void m1120_i2c_drv_remove(struct i2c_client *client)
{
	struct m1120_data *d = i2c_get_clientdata(client);

	if (!d)
		return;
	bbk_hall_core_unregister_device(&d->hall);
	m1120_hall_set_enable(d, false);
	if (d->vddio)
		regulator_disable(d->vddio);
	if (d->vdd)
		regulator_disable(d->vdd);
}

static int m1120_suspend(struct device *dev)
{
	struct m1120_data *d = dev_get_drvdata(dev);
	int ret = 0;

	guard(mutex)(&d->lock);
	if (d->enabled)
		ret = m1120_set_operation_mode(d, false);
	d->suspended = !ret;
	return ret;
}

static int m1120_resume(struct device *dev)
{
	struct m1120_data *d = dev_get_drvdata(dev);

	guard(mutex)(&d->lock);
	d->suspended = false;
	return d->enabled ? m1120_set_operation_mode(d, true) : 0;
}

static const struct dev_pm_ops m1120_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(m1120_suspend, m1120_resume)
};

static struct i2c_driver m1120_i2c_driver = {
	.driver = {
		.name		= M1120_DRV_NAME,
		.owner		= THIS_MODULE,
		.pm		= &m1120_pm_ops,
		.of_match_table	= of_match_ptr(m1120_of_match),
	},
	.probe		= m1120_i2c_drv_probe,
	.remove		= m1120_i2c_drv_remove,
	.id_table	= m1120_id,
};
module_i2c_driver(m1120_i2c_driver);

MODULE_AUTHOR("EEBBK S6 kernel reconstruction");
MODULE_DESCRIPTION("Magnachip MXM1120 hall sensor (reconstructed from the factory binary)");
MODULE_LICENSE("GPL v2");
