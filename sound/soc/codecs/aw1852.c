// SPDX-License-Identifier: GPL-2.0-only
/* AWINIC PID 0x1852 amplifiers fitted to the EEBBK H130.
 * Register layout and power sequence follow the device's vendor driver.
 * Board-specific protection and EQ settings are supplied by firmware.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define AW1852_ID                0x00
#define AW1852_STATUS            0x01
#define AW1852_IRQ_MASK          0x03
#define AW1852_SYSCTRL           0x04
#define AW1852_SYSCTRL2          0x05
#define AW1852_I2SCTRL           0x06
#define AW1852_VOLUME            0x0c
#define AW1852_VCALB             0x56
#define AW1852_VCALK             0x78
#define AW1852_ICALK             0x7a
#define AW1852_MUTE_HALF_DB      180
#define AW1852_STEP_HALF_DB      12
#define AW1852_CHIP_ID           0x1852
#define AW1852_PWDN              BIT(0)
#define AW1852_AMPPD             BIT(1)
#define AW1852_HMUTE             BIT(4)
#define AW1852_PLL_LOCK          BIT(0)
#define AW1852_CLOCK_OK          BIT(4)
#define AW1852_NO_CLOCK          BIT(5)
#define AW1852_FAULTS            (BIT(14) | BIT(11) | BIT(3) | BIT(1))
#define AW1852_WORD_SIZE         GENMASK(7, 6)
#define AW1852_FRAME_SIZE        GENMASK(5, 4)
#define AW1852_SAMPLE_RATE       GENMASK(3, 0)

struct aw1852 {
    struct regmap *regmap;
    struct gpio_desc *reset;
    struct delayed_work fault_work;
    unsigned int profile_volume;
    unsigned int vcalb;
    bool faulted;
    bool active;
};

/* Attenuation in half dB. The high nibble counts 6 dB, not 8 dB. */
static int aw1852_fade(struct aw1852 *aw, bool in)
{
    int attenuation = in ? AW1852_MUTE_HALF_DB : aw->profile_volume;
    int target = in ? aw->profile_volume : AW1852_MUTE_HALF_DB;
    unsigned int delay_us = in ? 100 : 500;
    unsigned int value;
    int ret;

    for (;;) {
        value = (attenuation / 12) << 4 | (attenuation % 12);
        ret = regmap_update_bits(aw->regmap, AW1852_VOLUME, 0xff00, value << 8);
        if (ret || attenuation == target)
            return ret;
        usleep_range(delay_us, delay_us + 20);
        if (in)
            attenuation = max(target, attenuation - AW1852_STEP_HALF_DB);
        else
            attenuation = min(target, attenuation + AW1852_STEP_HALF_DB);
    }
}

static void aw1852_fault_work(struct work_struct *work)
{
    struct aw1852 *aw = container_of(to_delayed_work(work), struct aw1852,
                                    fault_work);
    unsigned int status = 0;
    int ret = regmap_read(aw->regmap, AW1852_STATUS, &status);

    if (ret || status & AW1852_FAULTS) {
        regmap_update_bits(aw->regmap, AW1852_SYSCTRL2,
                           AW1852_HMUTE, AW1852_HMUTE);
        regmap_update_bits(aw->regmap, AW1852_SYSCTRL,
                           AW1852_AMPPD | AW1852_PWDN, AW1852_AMPPD | AW1852_PWDN);
        WRITE_ONCE(aw->faulted, true);
        dev_err_ratelimited(regmap_get_device(aw->regmap),
                            "playback fault: status=%#x read=%d\n", status, ret);
        return;
    }
    schedule_delayed_work(&aw->fault_work, msecs_to_jiffies(500));
}

static int aw1852_stop(struct aw1852 *aw)
{
    int first = 0, ret;

    cancel_delayed_work_sync(&aw->fault_work);
    if (aw->active && !aw->faulted)
        first = aw1852_fade(aw, false);
    ret = regmap_update_bits(aw->regmap, AW1852_SYSCTRL2,
                             AW1852_HMUTE, AW1852_HMUTE);
    if (!first)
        first = ret;
    ret = regmap_update_bits(aw->regmap, AW1852_SYSCTRL,
                             AW1852_AMPPD, AW1852_AMPPD);
    if (!first)
        first = ret;
    usleep_range(1000, 1500);
    ret = regmap_update_bits(aw->regmap, AW1852_SYSCTRL,
                             AW1852_PWDN, AW1852_PWDN);
    aw->active = false;
    return first ? first : ret;
}

static void aw1852_power_down(void *data)
{
    struct aw1852 *aw = data;

    aw1852_stop(aw);
    gpiod_set_value_cansleep(aw->reset, 1);
}

static bool aw1852_profile_register(unsigned int reg)
{
    switch (reg) {
    case 0x03 ... 0x0f:
    case 0x20:
    case 0x38:
    case 0x50:
    case 0x52 ... 0x56:
    case 0x59 ... 0x5a:
    case 0x60 ... 0x6b:
    case 0x70 ... 0x71:
        return true;
    default:
        return false;
    }
}

static int aw1852_calibrate(struct aw1852 *aw)
{
    unsigned int ical, vcal, verify;
    int ret;

    ret = regmap_read(aw->regmap, AW1852_ICALK, &ical);
    if (ret)
        return ret;
    ret = regmap_read(aw->regmap, AW1852_VCALK, &vcal);
    if (ret)
        return ret;
    if (ical == 0xffff || vcal == 0xffff)
        return -EIO;
    /* Each factory trim is a signed ten-bit delta from 1000. */
    aw->vcalb = 8192 * (1000 + sign_extend32(ical, 9)) /
                       (1000 + sign_extend32(vcal, 9));
    ret = regmap_write(aw->regmap, AW1852_VCALB, aw->vcalb);
    if (ret)
        return ret;
    ret = regmap_read(aw->regmap, AW1852_VCALB, &verify);
    if (ret)
        return ret;
    return verify == aw->vcalb ? 0 : -EIO;
}

static int aw1852_load_profile(struct device *dev, struct aw1852 *aw)
{
    const struct firmware *fw;
    const char *name;
    unsigned int reg, value;
    bool have_volume = false;
    size_t offset;
    int ret;

    ret = device_property_read_string(dev, "firmware-name", &name);
    if (ret)
        return dev_err_probe(dev, ret, "missing board amplifier profile\n");
    ret = request_firmware(&fw, name, dev);
    if (ret)
        return dev_err_probe(dev, ret, "cannot load %s\n", name);

    /* Each entry is a little-endian u16 address followed by a u16 value.
     * Validate the whole profile before changing any hardware state.
     */
    if (!fw->size || fw->size % 4 || fw->size > 1024) {
        ret = -EINVAL;
        goto release;
    }
    for (offset = 0; offset < fw->size; offset += 4) {
        reg = get_unaligned_le16(fw->data + offset);
        if (!aw1852_profile_register(reg)) {
            ret = -EINVAL;
            goto release;
        }
        if (reg == AW1852_VOLUME) {
            value = get_unaligned_le16(fw->data + offset + 2) >> 8;
            aw->profile_volume = (value >> 4) * 12 + (value & 0x0f);
            if (have_volume || (value & 0x0f) >= 12 ||
                aw->profile_volume > AW1852_MUTE_HALF_DB) {
                ret = -EINVAL;
                goto release;
            }
            have_volume = true;
        }
    }
    if (!have_volume) {
        ret = -EINVAL;
        goto release;
    }
    for (offset = 0; offset < fw->size; offset += 4) {
        reg = get_unaligned_le16(fw->data + offset);
        value = get_unaligned_le16(fw->data + offset + 2);
        if (reg == AW1852_SYSCTRL)
            value |= AW1852_PWDN | AW1852_AMPPD;
        else if (reg == AW1852_SYSCTRL2)
            value |= AW1852_HMUTE;
        else if (reg == AW1852_IRQ_MASK)
            value = 0xffff;
        else if (reg == AW1852_VOLUME)
            value = (value & 0x00ff) | 0xf000;
        else if (reg == AW1852_VCALB)
            continue;
        ret = regmap_write(aw->regmap, reg, value);
        if (ret)
            goto release;
    }
    ret = aw1852_calibrate(aw);
release:
    release_firmware(fw);
    return ret;
}

static int aw1852_hw_params(struct snd_pcm_substream *substream,
                            struct snd_pcm_hw_params *params,
                            struct snd_soc_dai *dai)
{
    struct aw1852 *aw = snd_soc_component_get_drvdata(dai->component);
    unsigned int width;

    if (params_rate(params) != 48000)
        return -EINVAL;
    switch (params_width(params)) {
    case 16:
        width = 0;
        break;
    case 32:
        width = 3;
        break;
    default:
        return -EINVAL;
    }
    return regmap_update_bits(aw->regmap, AW1852_I2SCTRL,
                              AW1852_SAMPLE_RATE | AW1852_WORD_SIZE |
                              AW1852_FRAME_SIZE,
                              8 | FIELD_PREP(AW1852_WORD_SIZE, width) |
                              FIELD_PREP(AW1852_FRAME_SIZE, width ? 2 : 0));
}

static int aw1852_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
    struct aw1852 *aw = snd_soc_component_get_drvdata(dai->component);

    if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) != SND_SOC_DAIFMT_I2S ||
        (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BC_FC ||
        (fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF)
        return -EINVAL;
    return regmap_update_bits(aw->regmap, AW1852_SYSCTRL,
                              BIT(4) | BIT(5), 0);
}

static int aw1852_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
    struct aw1852 *aw = snd_soc_component_get_drvdata(dai->component);
    unsigned int status = 0;
    int ret;

    if (mute)
        return aw1852_stop(aw);
    if (aw->active)
        return READ_ONCE(aw->faulted) ? -EIO : 0;
    aw->faulted = false;
    ret = regmap_update_bits(aw->regmap, AW1852_VOLUME, 0xff00, 0xf000);
    if (ret)
        goto fail;

    ret = regmap_update_bits(aw->regmap, AW1852_SYSCTRL, AW1852_PWDN, 0);
    if (ret)
        goto fail;
    usleep_range(2000, 2500);
    ret = regmap_update_bits(aw->regmap, AW1852_SYSCTRL, AW1852_AMPPD, 0);
    if (ret)
        goto fail;
    ret = regmap_read_poll_timeout(aw->regmap, AW1852_STATUS, status,
                                   (status & (AW1852_PLL_LOCK | AW1852_CLOCK_OK)) ==
                                   (AW1852_PLL_LOCK | AW1852_CLOCK_OK),
                                   1000, 50000);
    if (ret)
        goto fail;
    if (status & (AW1852_FAULTS | AW1852_NO_CLOCK)) {
        dev_err(dai->dev, "amplifier reports fault: %#x\n", status);
        ret = -EIO;
        goto fail;
    }
    ret = regmap_update_bits(aw->regmap, AW1852_SYSCTRL2, AW1852_HMUTE, 0);
    if (ret)
        goto fail;
    ret = aw1852_fade(aw, true);
    if (ret)
        goto fail;
    ret = regmap_read(aw->regmap, AW1852_STATUS, &status);
    if (ret || status & (AW1852_FAULTS | AW1852_NO_CLOCK)) {
        if (!ret)
            ret = -EIO;
        goto fail;
    }
    aw->active = true;
    schedule_delayed_work(&aw->fault_work, msecs_to_jiffies(500));
    dev_info(dai->dev, "amplifier playback enabled, status=%#x\n", status);
    return 0;
fail:
    dev_err(dai->dev, "amplifier start failed: %d, status=%#x\n", ret, status);
    aw1852_stop(aw);
    return ret;
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
                           char *buf)
{
    static const unsigned int registers[] = {
        0x01, 0x04, 0x05, 0x06, 0x07, 0x0c, 0x12, 0x13, AW1852_VCALB
    };
    struct aw1852 *aw = dev_get_drvdata(dev);
    unsigned int value;
    ssize_t length = 0;
    int i, ret;

    for (i = 0; i < ARRAY_SIZE(registers); i++) {
        ret = regmap_read(aw->regmap, registers[i], &value);
        if (ret)
            return ret;
        length += sysfs_emit_at(buf, length, "%02x: %04x\n", registers[i], value);
    }
    return length;
}
static DEVICE_ATTR_RO(status);
static struct attribute *aw1852_attrs[] = {
    &dev_attr_status.attr,
    NULL,
};
ATTRIBUTE_GROUPS(aw1852);

static const struct snd_soc_dai_ops aw1852_dai_ops = {
    .hw_params = aw1852_hw_params,
    .set_fmt = aw1852_set_fmt,
    .mute_stream = aw1852_mute_stream,
    .no_capture_mute = 1,
};

static struct snd_soc_dai_driver aw1852_dai = {
    .name = "aw1852-aif",
    .playback = {
        .stream_name = "Playback",
        .channels_min = 1,
        .channels_max = 2,
        .rates = SNDRV_PCM_RATE_48000,
        .formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
    },
    .ops = &aw1852_dai_ops,
};

static const struct snd_soc_dapm_widget aw1852_widgets[] = {
    SND_SOC_DAPM_AIF_IN("AIF", "Playback", 0, SND_SOC_NOPM, 0, 0),
    SND_SOC_DAPM_OUTPUT("SPK"),
};

static const struct snd_soc_dapm_route aw1852_routes[] = {
    { "SPK", NULL, "AIF" },
};

static const struct snd_soc_component_driver aw1852_component = {
    .dapm_widgets = aw1852_widgets,
    .num_dapm_widgets = ARRAY_SIZE(aw1852_widgets),
    .dapm_routes = aw1852_routes,
    .num_dapm_routes = ARRAY_SIZE(aw1852_routes),
};

static const struct regmap_config aw1852_regmap = {
    .reg_bits = 8,
    .val_bits = 16,
    .val_format_endian = REGMAP_ENDIAN_BIG,
    .max_register = AW1852_ICALK,
    .cache_type = REGCACHE_NONE,
};

static int aw1852_probe(struct i2c_client *client)
{
    struct device *dev = &client->dev;
    struct aw1852 *aw;
    unsigned int id;
    int ret;

    aw = devm_kzalloc(dev, sizeof(*aw), GFP_KERNEL);
    if (!aw)
        return -ENOMEM;
    INIT_DELAYED_WORK(&aw->fault_work, aw1852_fault_work);
    aw->regmap = devm_regmap_init_i2c(client, &aw1852_regmap);
    if (IS_ERR(aw->regmap))
        return dev_err_probe(dev, PTR_ERR(aw->regmap), "regmap init failed\n");
    aw->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
    if (IS_ERR(aw->reset))
        return dev_err_probe(dev, PTR_ERR(aw->reset), "reset GPIO unavailable\n");
    usleep_range(1000, 1500);
    gpiod_set_value_cansleep(aw->reset, 0);
    usleep_range(2000, 2500);
    ret = regmap_read(aw->regmap, AW1852_ID, &id);
    if (ret)
        return dev_err_probe(dev, ret, "chip ID read failed\n");
    if (id != AW1852_CHIP_ID)
        return dev_err_probe(dev, -ENODEV, "unexpected chip ID %#x\n", id);
    ret = devm_add_action_or_reset(dev, aw1852_power_down, aw);
    if (ret)
        return ret;
    ret = aw1852_stop(aw);
    if (ret)
        return ret;
    ret = aw1852_load_profile(dev, aw);
    if (ret)
        return ret;
    i2c_set_clientdata(client, aw);
    ret = devm_snd_soc_register_component(dev, &aw1852_component, &aw1852_dai, 1);
    if (ret)
        return dev_err_probe(dev, ret, "ASoC registration failed\n");
    dev_info(dev, "AW1852 ready: profile attenuation=%u half-dB vcalb=%#x\n",
             aw->profile_volume, aw->vcalb);
    return 0;
}

static const struct of_device_id aw1852_of_match[] = {
    { .compatible = "awinic,aw1852" },
    { }
};
MODULE_DEVICE_TABLE(of, aw1852_of_match);

static struct i2c_driver aw1852_driver = {
    .driver = {
        .name = "aw1852",
        .of_match_table = aw1852_of_match,
        .dev_groups = aw1852_groups,
    },
    .probe = aw1852_probe,
};
module_i2c_driver(aw1852_driver);

MODULE_DESCRIPTION("AWINIC PID 0x1852 I2S smart amplifier");
MODULE_LICENSE("GPL");
