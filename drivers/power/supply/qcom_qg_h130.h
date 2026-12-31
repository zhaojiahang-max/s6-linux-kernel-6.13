/* SPDX-License-Identifier: GPL-2.0-only */
/* Read-only PM6150 QG/SMB5 telemetry for the H130 ATL pack. */

#define H130_QG_LAST_BURST_I	0xc6
#define H130_QG_PON_OCV		0x70
#define H130_QG_SDAM_VALID	0x46
#define H130_QG_SDAM_TIME	0x54
#define H130_RTC_READ		0x6048
#define H130_CHGR_STATE		0x1006
#define H130_CHGR_FAULT		0x1007
#define H130_CHGR_ENABLE	0x100b
#define H130_CHGR_TEMP		0x100d
#define H130_CHGR_FV		0x1070
#define H130_USBIN_RT		0x1310

static int h130_temp(struct qcom_qg_chip *chip, int *temp)
{
	/* 1.875 V, 30k pull-up, ATL 10k NTC, beta 3440 K. 5 C intervals. */
	static const int uv[] = {
		1673700, 1610910, 1536080, 1449650, 1352980, 1248340,
		1138680, 1027320, 917530, 812160, 713450, 622900,
		541270, 468750, 405070, 349650, 301760, 260560, 225240,
		195020, 169190, 147120, 128230, 112070, 98200, 86290,
		76040, 67190, 59530
	};
	int ret, v, i;

	ret = iio_read_channel_processed(chip->batt_therm_chan, &v);
	if (ret < 0)
		return ret;
	if (v > uv[0] || v < uv[ARRAY_SIZE(uv) - 1])
		return -ENODATA;
	for (i = 1; i < ARRAY_SIZE(uv); i++) {
		if (v < uv[i])
			continue;
		*temp = -400 + (i - 1) * 50 +
			DIV_ROUND_CLOSEST((uv[i - 1] - v) * 50, uv[i - 1] - uv[i]);
		return 0;
	}
	return -ENODATA;
}

static int h130_online(struct qcom_qg_chip *chip)
{
	unsigned int reg;
	int ret = regmap_read(chip->regmap, H130_USBIN_RT, &reg);

	return ret ?: !!(reg & BIT(4));
}

static int h130_status(struct qcom_qg_chip *chip)
{
	unsigned int state;
	int ret = h130_online(chip);

	if (ret <= 0)
		return ret ?: POWER_SUPPLY_STATUS_DISCHARGING;
	ret = regmap_read(chip->regmap, H130_CHGR_STATE, &state);
	if (ret)
		return ret;
	switch (state & GENMASK(2, 0)) {
	case 1 ... 4:
		ret = regmap_read(chip->regmap, H130_CHGR_ENABLE, &state);
		if (ret)
			return ret;
		return (state & GENMASK(2, 0)) ? POWER_SUPPLY_STATUS_CHARGING :
						 POWER_SUPPLY_STATUS_NOT_CHARGING;
	case 0:
	case 5:
		return POWER_SUPPLY_STATUS_FULL;
	default:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
}

static int h130_health(struct qcom_qg_chip *chip)
{
	unsigned int val, fv;
	int ret, uv;

	ret = regmap_read(chip->regmap, H130_CHGR_FAULT, &val);
	if (ret)
		return ret;
	/* Match the stock SMB5 check. BAT_OV alone was set on the H130 at
	 * 4.03 V. Compare with the actual programmed float plus 40 mV.
	 * This only reports health; the charger's safety limits stay intact.
	 */
	if (val & BIT(1)) {
		ret = regmap_read(chip->regmap, H130_CHGR_FV, &fv);
		if (ret)
			return ret;
		if (fv > 119)
			return POWER_SUPPLY_HEALTH_UNKNOWN;
		ret = qcom_qg_get_voltage(chip, QG_LAST_ADC_V_DATA0_REG, &uv);
		if (ret)
			return ret;
		if (uv >= min(3600000U + fv * 10000U, 4400000U) + 40000U)
			return POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	}
	ret = regmap_read(chip->regmap, H130_CHGR_TEMP, &val);
	if (ret)
		return ret;
	if (val & BIT(3))
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	if (val & BIT(2))
		return POWER_SUPPLY_HEALTH_COLD;
	if (val & BIT(4))
		return POWER_SUPPLY_HEALTH_COOL;
	if (val & BIT(5))
		return POWER_SUPPLY_HEALTH_WARM;
	return POWER_SUPPLY_HEALTH_GOOD;
}

static int h130_usb_get(struct power_supply *psy, enum power_supply_property prop,
			union power_supply_propval *val)
{
	struct qcom_qg_chip *chip = power_supply_get_drvdata(psy);
	int ret = h130_online(chip);
	unsigned int raw;

	if (ret > 0 && prop == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT) {
		ret = regmap_read(chip->regmap, 0x1108, &raw);
		if (ret)
			return ret;
		val->intval = raw * 50000;
		return 0;
	}
	if (ret > 0 && (prop == POWER_SUPPLY_PROP_VOLTAGE_NOW ||
			prop == POWER_SUPPLY_PROP_CURRENT_NOW)) {
		bool ibus = prop == POWER_SUPPLY_PROP_CURRENT_NOW;
		struct iio_channel *adc = ibus ? chip->usb_ibus : chip->usb_vbus;

		if (!adc)
			return -ENODATA;
		ret = iio_read_channel_processed(adc, &val->intval);
		if (ret < 0)
			return ret;
		if (ibus)
			val->intval *= 5;
		return 0;
	}

	if (ret < 0)
		return ret;
	val->intval = ret;
	return 0;
}

static const enum power_supply_property h130_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
};

static const struct power_supply_desc h130_usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = h130_usb_props,
	.num_properties = ARRAY_SIZE(h130_usb_props),
	.get_property = h130_usb_get,
};

/* ATL-8020mAH-100K, 25 C OCV points from the installed S6 board profile. */
static const struct power_supply_battery_ocv_table h130_ocv[] = {
	{4384000, 100}, {4342800, 96}, {4295400, 92}, {4247700, 88},
	{4201000, 84}, {4155500, 80}, {4113900, 76}, {4072500, 72},
	{4026200, 68}, {3992200, 64}, {3959400, 60}, {3915500, 56},
	{3880200, 52}, {3860800, 48}, {3842100, 44}, {3827900, 40},
	{3816900, 36}, {3808000, 32}, {3799900, 28}, {3790100, 24},
	{3769600, 20}, {3744800, 16}, {3715700, 12}, {3707500, 10},
	{3703600, 8}, {3695000, 6}, {3666700, 5}, {3623300, 4},
	{3566800, 3}, {3489600, 2}, {3370200, 1}, {3000000, 0},
};

static int h130_init_gauge(struct qcom_qg_chip *chip)
{
	unsigned int subtype;
	u8 rtc[4], saved[18], full[2];
	int soc, uv, ret, temp;
	u32 age = U32_MAX;
	bool recent = false;

	ret = regmap_read(chip->regmap, chip->base + 5, &subtype);
	if (ret)
		return ret;
	if (subtype != 3 && subtype != 4)
		return -ENODEV;
	chip->ibat_lsb = subtype == 3 ? 152588 : 305176;
	chip->full_uah = 8020000;
	ret = nvmem_device_read(chip->sdam, QG_SDAM_LEARNED_CAPACITY_OFFSET,
				sizeof(full), full);
	if (ret == sizeof(full) && get_unaligned_le16(full) >= 4000 &&
	    get_unaligned_le16(full) <= 9000)
		chip->full_uah = get_unaligned_le16(full) * 1000;

	ret = qcom_qg_get_voltage(chip, H130_QG_PON_OCV, &uv);
	if (ret || uv < 2500000 || uv > 4800000) {
		ret = qcom_qg_get_voltage(chip, QG_LAST_ADC_V_DATA0_REG, &uv);
		if (ret || uv < 2500000 || uv > 4800000)
			return ret ?: -ENODATA;
	}
	soc = power_supply_ocv2cap_simple(h130_ocv, ARRAY_SIZE(h130_ocv), uv);
	ret = nvmem_device_read(chip->sdam, H130_QG_SDAM_VALID, sizeof(saved), saved);
	if (ret == sizeof(saved) && saved[0] == 1 && saved[1] <= 100 &&
	    /* Recovery can refresh a timestamp without updating a stale SOC. */
	    abs(soc - (int)saved[1]) <= 8 &&
	    !regmap_bulk_read(chip->regmap, H130_RTC_READ, rtc, sizeof(rtc))) {
		u32 stamp = get_unaligned_le32(saved + H130_QG_SDAM_TIME - H130_QG_SDAM_VALID);
		u32 now = get_unaligned_le32(rtc);

		if (stamp && now >= stamp)
			age = now - stamp;
		/* Recovery does not refresh its saved SOC every minute. Beyond
		 * the normal six-minute window, only accept a short, warm
		 * restart when both OCV readings and the NTC agree and the
		 * difference from the independent estimate is small.
		 */
		if (age <= 360 || (age <= 1800 && abs(soc - (int)saved[1]) <= 5 &&
				   abs((s64)uv - get_unaligned_le32(saved + 6)) <= 60000 &&
				   !h130_temp(chip, &temp) && temp >= 100 && temp <= 400 &&
				   abs(temp - (s16)get_unaligned_le16(saved + 2)) <= 30)) {
			recent = true;
			soc = saved[1];
		}
	}
	chip->charge_uas = (s64)chip->full_uah * 36 * soc;
	chip->last_sample_ms = ktime_to_ms(ktime_get_boottime());
	mutex_init(&chip->sample_lock);
	dev_info(chip->dev, "H130 QG subtype=%u start=%d%% source=%s full=%duAh ocv=%duV age=%us\n",
		 subtype, soc, recent ? "sdam" : "ocv", chip->full_uah, uv, age);
	return 0;
}

static int h130_charge(struct qcom_qg_chip *chip, bool percent)
{
	s64 charge;

	mutex_lock(&chip->sample_lock);
	charge = chip->charge_uas;
	mutex_unlock(&chip->sample_lock);
	if (percent)
		return DIV_ROUND_CLOSEST_ULL(charge, chip->full_uah * 36);
	return div_s64(charge, 3600);
}

static void h130_poll(struct work_struct *work)
{
	struct qcom_qg_chip *chip = container_of(to_delayed_work(work),
						struct qcom_qg_chip, poll);
	int ua, status = h130_status(chip), online = h130_online(chip), soc;
	int health = h130_health(chip);
	u64 now = ktime_to_ms(ktime_get_boottime());
	u64 elapsed = now - chip->last_sample_ms;
	s64 full = (s64)chip->full_uah * 3600;

	/* QG positive current means discharge. Do not extrapolate the first
	 * sample after a long suspend over the entire period asleep.
	 */
	chip->last_sample_ms = now;
	if (elapsed <= 30000 &&
	    !qcom_qg_get_current(chip, H130_QG_LAST_BURST_I, &ua)) {
		mutex_lock(&chip->sample_lock);
		chip->charge_uas = clamp_t(s64, chip->charge_uas -
					   div_s64((s64)ua * (s64)elapsed, 1000), 0, full);
		mutex_unlock(&chip->sample_lock);
	}
	soc = h130_charge(chip, true);
	if (online >= 0 && online != chip->last_online) {
		chip->last_online = online;
		power_supply_changed(chip->usb);
	}
	if (status >= 0 && health >= 0 &&
	    (status != chip->last_status || health != chip->last_health || soc != chip->last_soc)) {
		chip->last_status = status;
		chip->last_health = health;
		chip->last_soc = soc;
		power_supply_changed(chip->batt_psy);
	}
	queue_delayed_work(system_freezable_wq, &chip->poll, 5 * HZ);
}
