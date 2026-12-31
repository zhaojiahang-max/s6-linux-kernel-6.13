// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S5K3L6 chip identification for the EEBBK H130 rear camera.
 */

#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-cci.h>

#define S5K3L6_I2C_ADDR		0x10
#define S5K3L6_CHIP_ID_REG	CCI_REG16(0x0000)
#define S5K3L6_CHIP_ID		0x30c6
#define S5K3L6_MCLK_RATE	24000000

static bool run_identification;
module_param_named(run, run_identification, bool, 0400);
MODULE_PARM_DESC(run, "Arm the H130 rear camera identification");

static atomic_t attempted = ATOMIC_INIT(0);

static bool s5k3l6_is_h130_rear(struct i2c_client *client)
{
	struct device *adapter = &client->adapter->dev;
	u32 master_index;

	if (!of_machine_is_compatible("eebbk,h130") ||
	    client->addr != S5K3L6_I2C_ADDR || (client->flags & I2C_CLIENT_TEN) ||
	    !adapter->parent)
		return false;

	/* The stored node name is a unit name in the live flattened tree. */
	struct device_node *sensor __free(device_node) =
		of_find_node_by_path("/soc/cci@ac4a000/i2c-bus@0/camera@10");
	if (!sensor || sensor != client->dev.of_node)
		return false;

	struct device_node *master __free(device_node) = of_get_parent(sensor);
	if (!master || master != adapter->of_node ||
	    of_property_read_u32(master, "reg", &master_index) || master_index != 0)
		return false;

	struct device_node *controller __free(device_node) = of_get_parent(master);

	return controller && controller == adapter->parent->of_node &&
		of_device_is_compatible(controller, "qcom,sm7150-cci");
}

static int s5k3l6_identify_probe(struct i2c_client *client)
{
	struct {
		const char *supply;
		const char *property;
		int microvolts;
		int load_uA;
		struct regulator *consumer;
	} supplies[] = {
		{ "dovdd", "dovdd-supply", 1800000, 0 },
		{ "avdd", "avdd-supply", 2800000, 80000 },
		{ "dvdd", "dvdd-supply", 1100000, 105000 },
	};
	struct device *dev = &client->dev;
	struct pinctrl_state *pins_default, *pins_sleep;
	struct pinctrl *pinctrl;
	struct gpio_desc *reset;
	struct regmap *regmap;
	struct clk *mclk;
	unsigned int i, enabled = 0;
	u32 clock_rate;
	u64 chip_id;
	int err, ret;

	if (!s5k3l6_is_h130_rear(client))
		return dev_err_probe(dev, -ENODEV, "expected the H130 rear CCI target\n");

	ret = device_property_read_u32(dev, "clock-frequency", &clock_rate);
	if (ret || clock_rate != S5K3L6_MCLK_RATE)
		return dev_err_probe(dev, -EINVAL, "expected a 24 MHz input clock\n");

	mclk = devm_clk_get(dev, NULL);
	if (IS_ERR(mclk))
		return dev_err_probe(dev, PTR_ERR(mclk), "failed to get MCLK\n");

	/* A missing supply must return an error instead of a dummy regulator. */
	for (i = 0; i < ARRAY_SIZE(supplies); i++) {
		if (!device_property_present(dev, supplies[i].property))
			return dev_err_probe(dev, -EINVAL, "missing %s\n",
					     supplies[i].property);

		supplies[i].consumer = devm_regulator_get_optional(dev, supplies[i].supply);
		if (IS_ERR(supplies[i].consumer))
			return dev_err_probe(dev, PTR_ERR(supplies[i].consumer),
					     "failed to get %s\n", supplies[i].supply);

		ret = regulator_get_voltage(supplies[i].consumer);
		if (ret < 0)
			return dev_err_probe(dev, ret, "failed to get %s voltage\n",
					     supplies[i].supply);
		if (ret != supplies[i].microvolts)
			return dev_err_probe(dev, -EINVAL, "%s has unexpected voltage %d uV\n",
					     supplies[i].supply, ret);
	}

	reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "failed to get reset GPIO\n");

	regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap), "failed to create CCI regmap\n");

	pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(pinctrl))
		return dev_err_probe(dev, PTR_ERR(pinctrl), "failed to get pinctrl\n");

	pins_default = pinctrl_lookup_state(pinctrl, PINCTRL_STATE_DEFAULT);
	if (IS_ERR(pins_default))
		return dev_err_probe(dev, PTR_ERR(pins_default), "missing default pin state\n");

	pins_sleep = pinctrl_lookup_state(pinctrl, PINCTRL_STATE_SLEEP);
	if (IS_ERR(pins_sleep))
		return dev_err_probe(dev, PTR_ERR(pins_sleep), "missing sleep pin state\n");

	/* Permit resource deferral, but never repeat a powered attempt. */
	if (atomic_xchg(&attempted, 1))
		return -EBUSY;

	ret = pm_runtime_set_active(dev);
	if (ret)
		return ret;

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;

	ret = pinctrl_select_state(pinctrl, pins_default);
	if (ret) {
		dev_err(dev, "failed to select default pin state: %d\n", ret);
		goto select_sleep;
	}

	dev_info(dev, "starting one rear camera ID read\n");

	/*
	 * Prepare the factory load votes before the ordered enables. The
	 * regulator core applies each load when its consumer is enabled.
	 */
	for (i = 0; i < ARRAY_SIZE(supplies); i++) {
		if (!supplies[i].load_uA)
			continue;

		ret = regulator_set_load(supplies[i].consumer, supplies[i].load_uA);
		if (ret) {
			dev_err(dev, "failed to set %s load: %d\n", supplies[i].supply, ret);
			goto assert_reset;
		}
	}

	/* The factory module enables I/O, analog, then digital power. */
	for (; enabled < ARRAY_SIZE(supplies); enabled++) {
		ret = regulator_enable(supplies[enabled].consumer);
		if (ret) {
			dev_err(dev, "failed to enable %s: %d\n",
				supplies[enabled].supply, ret);
			goto assert_reset;
		}
		fsleep(1000);
	}
	fsleep(2000);

	ret = gpiod_direction_output(reset, 1);
	if (ret) {
		dev_err(dev, "failed to assert reset: %d\n", ret);
		goto assert_reset;
	}

	fsleep(10000);
	ret = gpiod_direction_output(reset, 0);
	if (ret) {
		dev_err(dev, "failed to release reset: %d\n", ret);
		goto assert_reset;
	}
	fsleep(10000);

	ret = clk_set_rate(mclk, clock_rate);
	if (ret)
		goto assert_reset;
	if (clk_get_rate(mclk) != clock_rate) {
		ret = -EINVAL;
		goto assert_reset;
	}

	ret = clk_prepare_enable(mclk);
	if (ret)
		goto assert_reset;

	fsleep(10000);
	ret = cci_read(regmap, S5K3L6_CHIP_ID_REG, &chip_id, NULL);

	clk_disable_unprepare(mclk);
	fsleep(1000);
assert_reset:
	err = gpiod_direction_output(reset, 1);
	if (err) {
		dev_err(dev, "failed to assert reset during cleanup: %d\n", err);
		if (!ret)
			ret = err;
	}
	fsleep(11000);
	while (enabled) {
		enabled--;
		err = regulator_disable(supplies[enabled].consumer);
		if (err) {
			dev_err(dev, "failed to disable %s: %d\n",
				supplies[enabled].supply, err);
			if (!ret)
				ret = err;
		}
		fsleep(1000);
		if (err || !supplies[enabled].load_uA)
			continue;

		err = regulator_set_load(supplies[enabled].consumer, 0);
		if (err) {
			dev_err(dev, "failed to clear %s load: %d\n",
				supplies[enabled].supply, err);
			if (!ret)
				ret = err;
		}
	}

select_sleep:
	/* Restore the factory-style pin bias after stopping the module. */
	err = pinctrl_select_state(pinctrl, pins_sleep);
	if (err) {
		dev_err(dev, "failed to select sleep pin state during cleanup: %d\n", err);
		if (!ret)
			ret = err;
	}

	err = pm_runtime_put_sync_suspend(dev);
	if (err < 0) {
		dev_err(dev, "failed to suspend power domain: %d\n", err);
		if (!ret)
			ret = err;
	}
	if (ret)
		return dev_err_probe(dev, ret, "chip identification failed\n");

	if (chip_id != S5K3L6_CHIP_ID)
		return dev_err_probe(dev, -ENODEV, "unexpected chip ID 0x%04llx\n", chip_id);

	dev_info(dev, "chip ID 0x%04llx verified; cleanup complete\n", chip_id);

	return 0;
}

static const struct of_device_id s5k3l6_identify_of_match[] = {
	{ .compatible = "samsung,s5k3l6" },
	{ }
};
MODULE_DEVICE_TABLE(of, s5k3l6_identify_of_match);

static struct i2c_driver s5k3l6_identify_driver = {
	.driver = {
		.name = "s5k3l6-identify",
		.of_match_table = s5k3l6_identify_of_match,
	},
	.probe = s5k3l6_identify_probe,
};
static int __init s5k3l6_identify_init(void)
{
	if (!run_identification)
		return 0;

	return i2c_add_driver(&s5k3l6_identify_driver);
}
module_init(s5k3l6_identify_init);

static void __exit s5k3l6_identify_exit(void)
{
	if (run_identification)
		i2c_del_driver(&s5k3l6_identify_driver);
}
module_exit(s5k3l6_identify_exit);

MODULE_DESCRIPTION("Samsung S5K3L6 camera sensor identification");
MODULE_LICENSE("GPL");
