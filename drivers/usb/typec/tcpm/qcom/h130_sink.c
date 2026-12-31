// SPDX-License-Identifier: GPL-2.0-only
/* H130 PM6150 SMB5 USB input, only after a fixed explicit contract. */
#include <linux/capability.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/pm_wakeup.h>
#include <linux/err.h>
#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/usb/pd.h>
#include <linux/usb/tcpm.h>
#include <linux/workqueue.h>
#include "qcom_pmic_typec.h"
#include "h130_policy.h"

#define H130_ICL_CMD	0x1342
#define H130_ICL_LOAD	0x1365
#define H130_ICL_MODE	0x1366
#define H130_ICL_SET	0x1370

struct h130_sink {
	struct pmic_typec *tcpm;
	struct regmap *map;
	struct iio_channel *vbus, *ibus, *chg, *conn;
	struct mutex lock;
	struct delayed_work monitor;
	u32 mv, ma, req_mv, req_ma;
	bool stopped, asleep, dirty, blocked;
	int applied, stable, reason, good;
	bool pending, hv_range, want_hv, armed;
	unsigned long expires, deadline, arm_until;
	struct wakeup_source *ws;
	unsigned int orig_cmd, orig_load, orig_mode, orig_set;
};

static int h130_bat(struct power_supply *batt, enum power_supply_property prop, int *v)
{
	union power_supply_propval val;
	int ret = power_supply_get_property(batt, prop, &val);

	if (ret)
		return ret;
	*v = val.intval;
	return 0;
}

static int h130_read(struct h130_sink *s, struct h130_reading *r)
{
	struct power_supply *bat;
	int ret, present, health;

	bat = power_supply_get_by_name("battery");
	if (!bat)
		return -EAGAIN;
	ret = h130_bat(bat, POWER_SUPPLY_PROP_PRESENT, &present) ||
	      h130_bat(bat, POWER_SUPPLY_PROP_HEALTH, &health) ||
	      h130_bat(bat, POWER_SUPPLY_PROP_TEMP, &r->battery) ||
	      h130_bat(bat, POWER_SUPPLY_PROP_VOLTAGE_NOW, &r->pack_uv) ||
	      h130_bat(bat, POWER_SUPPLY_PROP_CURRENT_NOW, &r->pack_ua);
	power_supply_put(bat);
	if (ret || !present || health != POWER_SUPPLY_HEALTH_GOOD)
		return -ENODATA;
	if (iio_read_channel_processed(s->vbus, &r->uv) < 0 ||
	    iio_read_channel_processed(s->ibus, &r->ua) < 0 ||
	    iio_read_channel_processed(s->chg, &r->die) < 0 ||
	    iio_read_channel_processed(s->conn, &r->connector) < 0)
		return -EIO;
	r->ua *= 5;
	if (regmap_read(s->map, 0x1006, &r->mode) || regmap_read(s->map, 0x1007, &r->fault) ||
	    regmap_read(s->map, 0x100b, &r->chg) || regmap_read(s->map, 0x100d, &r->temp_flags) ||
	    regmap_read(s->map, 0x1061, &r->fcc) || regmap_read(s->map, 0x1070, &r->fv) ||
	    regmap_read(s->map, 0x1108, &r->settled) || regmap_read(s->map, 0x110b, &r->path) ||
	    regmap_read(s->map, 0x1310, &r->online) || regmap_read(s->map, 0x1340, &r->suspended) ||
	    regmap_read(s->map, 0x1370, &r->config) || regmap_read(s->map, 0x1380, &r->aicl) ||
	    regmap_read(s->map, 0x1506, &r->snk) || regmap_read(s->map, 0x150b, &r->cc) ||
	    regmap_read(s->map, 0x1606, &r->therm) || regmap_read(s->map, 0x1607, &r->die_status))
		return -EIO;
	return 0;
}

static int h130_set(struct h130_sink *s, unsigned int reg, unsigned int mask, unsigned int value)
{
	unsigned int raw;
	int rc = regmap_update_bits(s->map, reg, mask, value);

	if (rc)
		return rc;
	rc = regmap_read(s->map, reg, &raw);
	if (rc)
		return rc;
	return (raw & mask) == (value & mask) ? 0 : -EIO;
}

/* Restore only the fields this driver owns. The firmware path on this
 * board is 500 mA USB2 mode. Lower HC current before changing modes. */
static int h130_restore(struct h130_sink *s)
{
	int ret = 0;

	if (!s->dirty)
		return 0;
	ret |= h130_set(s, H130_ICL_SET, 0xff, 2);
	ret |= h130_set(s, H130_ICL_MODE, BIT(0), s->orig_mode);
	ret |= h130_set(s, H130_ICL_CMD, BIT(0), s->orig_cmd);
	ret |= h130_set(s, H130_ICL_LOAD, BIT(4), s->orig_load);
	if (!ret)
		ret = h130_set(s, H130_ICL_SET, 0xff, s->orig_set);
	if (ret) {
		dev_err_ratelimited(s->tcpm->dev, "H130 ICL restore failed %d\n", ret);
		return ret;
	}
	s->dirty = false;
	s->applied = 0;
	return 0;
}

static int h130_apply(struct h130_sink *s, int ma)
{
	int ret;

	if (ma > min_t(unsigned int, s->ma, 2000) || ma < 500 || ma % 50)
		return -EINVAL;
	if (!s->dirty) {
		if (regmap_read(s->map, H130_ICL_MODE, &s->orig_mode) ||
		    regmap_read(s->map, H130_ICL_LOAD, &s->orig_load) ||
		    regmap_read(s->map, H130_ICL_CMD, &s->orig_cmd) ||
		    regmap_read(s->map, H130_ICL_SET, &s->orig_set))
			return -EIO;
		if ((s->orig_mode & 7) != 2 || !(s->orig_cmd & 1) || (s->orig_load & 0x10) ||
		    s->orig_set > 40 || ma != 500)
			return -EINVAL;
		s->dirty = true;
		/* Same order as smblib_icl_override(SW_OVERRIDE_HC_MODE). */
		if (h130_set(s, H130_ICL_SET, 0xff, 10) ||
		    h130_set(s, H130_ICL_MODE, BIT(0), BIT(0)) ||
		    h130_set(s, H130_ICL_CMD, BIT(0), 0) ||
		    h130_set(s, H130_ICL_LOAD, BIT(4), BIT(4)))
			return -EIO;
	}
	ret = h130_set(s, H130_ICL_SET, 0xff, ma / 50);
	if (!ret)
		s->applied = ma;
	return ret;
}

/* The PM6150 input window is not a source-voltage command. Never issue
 * HVDCP pulses. Switch ranges only on TCPM Accept and PS_RDY. */
#define H130_ALLOW 0x1344
#define H130_RANGE_5_TO_9 BIT(3)
#define H130_RANGE_FIXED_9 BIT(1)
#define H130_HV_SECONDS 90

static int h130_standby(struct h130_sink *s)
{
	if (!s->dirty || h130_set(s, H130_ICL_SET, 0xff, 2))
		return -EIO;
	s->applied = 100;
	return 0;
}

static int h130_reset_path(struct h130_sink *s)
{
	int ret = 0;

	if (s->hv_range) {
		ret = h130_standby(s);
		ret |= h130_set(s, H130_ALLOW, 0xff, 0);
		if (!ret)
			s->hv_range = false;
	}
	if (!ret)
		ret = h130_restore(s);
	return ret;
}

static void h130_abort_hv(struct h130_sink *s, int reason)
{
	/* CC open through TCPM error recovery makes a compliant source return
	 * to vSafe5V even when a new contract cannot be established. */
	s->armed = false;
	s->want_hv = false;
	s->blocked = true;
	s->reason = reason;
	s->pending = false;
	if (s->dirty)
		h130_standby(s);
	dev_warn_ratelimited(s->tcpm->dev, "H130 PD dropping contract, guard=%d\n", reason);
	if (!IS_ERR_OR_NULL(s->tcpm->tcpm_port))
		tcpm_port_error_recovery(s->tcpm->tcpm_port);
}

static bool h130_hv_path_ready(struct h130_sink *s)
{
	unsigned int fsw, range, threshold, jeita, timer, options;

	/* Check the actual board settings before requesting 9 V. Stock FSW
	 * code 8 corresponds to 1050 kHz. Do not retune the converter here. */
	return !regmap_read(s->map, 0x1150, &fsw) && fsw == 8 &&
	       !regmap_read(s->map, H130_ALLOW, &range) && !range &&
	       !regmap_read(s->map, 0x1384, &threshold) && !threshold &&
	       !regmap_read(s->map, 0x1090, &jeita) && (jeita & 15) == 15 &&
	       !regmap_read(s->map, 0x10a2, &timer) && timer == 1 &&
	       !regmap_read(s->map, 0x1362, &options) && !(options & 0x64);
}

static bool h130_pdo_ok(struct tcpc_dev *dev, u32 pdo)
{
	struct h130_sink *s = tcpc_to_tcpm(dev)->board_sink;
	unsigned int mv = pdo_fixed_voltage(pdo);

	if (pdo_type(pdo) != PDO_TYPE_FIXED || !h130_allow_fixed(mv, pdo_max_current(pdo)))
		return false;
	return mv == 5000 || (mv == 9000 && READ_ONCE(s->want_hv));
}

static int h130_prepare(struct tcpc_dev *dev, u32 ma, u32 mv)
{
	struct h130_sink *s = tcpc_to_tcpm(dev)->board_sink;
	struct h130_reading r = {};
	int ret = -EINVAL;

	mutex_lock(&s->lock);
	if (s->stopped || s->asleep || ma > 2000 || !h130_allow_fixed(mv, ma))
		goto out;
	if (mv == 9000 && (ma > 1600 || !s->want_hv || !s->dirty || s->blocked))
		goto out;
	if (s->mv == 9000 || mv == 9000) {
		if (mv == 9000 && (h130_read(s, &r) ||
		    (s->mv != 9000 && (!h130_can_step_up(&r, s->mv, s->ma) ||
				      !h130_hv_path_ready(s))) ||
		    (s->mv == 9000 && !h130_hv_safe(&r, s->mv, s->ma)))) {
			h130_abort_hv(s, H130_POWER);
			goto out;
		}
		if (h130_standby(s)) {
			h130_abort_hv(s, H130_WRITE);
			goto out;
		}
		/* Remain below pSnkStdby even at the higher voltage. */
		s->pending = true;
		s->deadline = jiffies + msecs_to_jiffies(1450);
		mod_delayed_work(system_wq, &s->monitor, msecs_to_jiffies(250));
	} else {
		ret = h130_reset_path(s);
		if (ret)
			goto out;
		s->mv = s->ma = 0;
		s->pending = false;
	}
	s->stable = 0;
	s->req_mv = mv;
	s->req_ma = ma;
	ret = 0;
out:
	mutex_unlock(&s->lock);
	return ret;
}

static int h130_accepted(struct tcpc_dev *dev, u32 mv)
{
	struct h130_sink *s = tcpc_to_tcpm(dev)->board_sink;
	int ret = 0;

	mutex_lock(&s->lock);
	if (s->stopped || s->asleep || mv != s->req_mv) {
		ret = -EINVAL;
	} else if (mv == 9000 || s->mv == 9000) {
		if (s->applied != 100 || !s->pending || (mv == 9000 && !s->want_hv)) {
			ret = -EPERM;
		} else {
			s->hv_range = true;
			ret = h130_set(s, H130_ALLOW, 0xff, H130_RANGE_5_TO_9);
			if (!ret)
				dev_info(s->tcpm->dev, "H130 PD Accept %u mV at 100 mA standby\n", mv);
		}
	}
	mutex_unlock(&s->lock);
	return ret;
}

static void h130_ready(struct tcpc_dev *dev, u32 ma, u32 mv)
{
	struct h130_sink *s = tcpc_to_tcpm(dev)->board_sink;
	int ret;

	mutex_lock(&s->lock);
	s->stable = 0;
	if (s->stopped || !mv || mv != s->req_mv || ma != s->req_ma) {
		s->mv = s->ma = s->req_mv = s->req_ma = 0;
		s->blocked = false;
		s->reason = 0;
		s->pending = false;
		s->want_hv = false;
		s->good = 0;
		if (h130_reset_path(s) && !s->stopped)
			mod_delayed_work(system_wq, &s->monitor, 0);
		__pm_relax(s->ws);
		goto out;
	}
	if (mv == 9000 && (!s->pending || !s->hv_range || !s->want_hv)) {
		h130_abort_hv(s, H130_POWER);
		goto out;
	}
	if (s->hv_range) {
		ret = h130_set(s, H130_ALLOW, 0xff, mv == 9000 ? H130_RANGE_FIXED_9 : 0);
		if (ret) {
			h130_abort_hv(s, H130_WRITE);
			goto out;
		}
		s->hv_range = mv == 9000;
	}
	if (mv == 9000 && s->mv != 9000)
		s->expires = jiffies + H130_HV_SECONDS * HZ;
	s->mv = mv;
	s->ma = ma;
	s->pending = false;
	s->good = 0;
	if (mv == 5000) {
		s->want_hv = false;
		__pm_relax(s->ws);
	}
	dev_info_ratelimited(s->tcpm->dev, "H130 PD explicit contract %u mV %u mA\n", mv, ma);
	if (!s->asleep)
		mod_delayed_work(system_wq, &s->monitor, msecs_to_jiffies(mv == 9000 ? 180 : 600));
out:
	mutex_unlock(&s->lock);
}

static void h130_watch(struct work_struct *work)
{
	struct h130_sink *s = container_of(to_delayed_work(work), struct h130_sink, monitor);
	struct h130_reading r = {};
	int target, reason, next_mv = 0;
	unsigned int wait_ms = 1000;

	mutex_lock(&s->lock);
	if (s->stopped || s->asleep || (!s->mv && !s->dirty))
		goto out;
	if (s->pending) {
		if (time_after_eq(jiffies, s->deadline))
			h130_abort_hv(s, H130_ADAPTER);
		wait_ms = 200;
		goto rearm;
	}
	if (!s->mv || s->blocked) {
		if (!s->hv_range)
			h130_reset_path(s);
		else
			h130_abort_hv(s, H130_POWER);
		goto rearm;
	}
	reason = h130_read(s, &r) ? H130_IO : h130_check(&r, s->mv, s->ma);
	if (!reason && s->dirty && (s->applied != r.config * 50 ||
				    r.settled * 50 > s->applied + 50))
		reason = H130_WRITE;
	if (s->mv == 9000) {
		unsigned int range;

		if (!reason && (regmap_read(s->map, H130_ALLOW, &range) ||
				range != H130_RANGE_FIXED_9))
			reason = H130_WRITE;
		if (reason) {
			h130_abort_hv(s, reason);
			goto rearm;
		}
		if (!h130_hv_safe(&r, s->mv, s->ma) || time_after_eq(jiffies, s->expires)) {
			if (h130_standby(s)) {
				h130_abort_hv(s, H130_WRITE);
				goto rearm;
			}
			next_mv = 5000;
			goto refresh;
		}
	}
	if (reason) {
		s->stable = 0;
		s->good = 0;
		if (h130_reset_path(s))
			reason = H130_WRITE;
		if (reason != s->reason)
			dev_warn_ratelimited(s->tcpm->dev, "H130 PD guard=%d, using firmware limits\n", reason);
		s->reason = reason;
		if (reason == H130_WRITE || reason == H130_ADAPTER || reason == H130_INPUT)
			s->blocked = true;
		goto rearm;
	}
	s->reason = 0;
	if (s->stable < 3) {
		s->stable++;
		if (s->applied == 100)
			wait_ms = 200;
		goto rearm;
	}
	target = h130_target(&r, s->mv, s->ma);
	if (!s->dirty || s->applied == 100)
		target = 500;
	else if (target > s->applied) {
		/* Never chase an input limited by AICL. */
		if (r.settled * 50 + 50 < s->applied)
			goto rearm;
		target = min(target, s->applied + 250);
	}
	if (s->applied != target) {
		s->good = 0;
		if (h130_apply(s, target)) {
			if (s->mv == 9000) {
				h130_abort_hv(s, H130_WRITE);
				goto rearm;
			}
			s->reason = H130_WRITE;
			s->blocked = true;
			h130_reset_path(s);
			dev_warn_ratelimited(s->tcpm->dev, "H130 PD ICL error, guard latched\n");
		} else {
			dev_info_ratelimited(s->tcpm->dev, "H130 PD ICL %d mA, pre-step %d uV %d uA\n",
					     target, r.uv, r.ua);
		}
	} else if (s->armed && time_before(jiffies, s->arm_until) && s->mv == 5000 && !s->blocked &&
		   h130_can_step_up(&r, s->mv, s->ma) && h130_hv_path_ready(s)) {
		if (++s->good >= 6) {
			s->armed = false;
			__pm_stay_awake(s->ws);
			next_mv = 9000;
			goto refresh;
		}
	} else {
		s->good = 0;
	}
rearm:
	if (s->dirty || (s->mv && !s->blocked))
		mod_delayed_work(system_wq, &s->monitor, msecs_to_jiffies(wait_ms));
out:
	mutex_unlock(&s->lock);
	return;
refresh:
	/* No board lock while calling into the TCPM state machine. */
	WRITE_ONCE(s->want_hv, next_mv == 9000);
	s->pending = true;
	s->deadline = jiffies + msecs_to_jiffies(1800);
	mod_delayed_work(system_wq, &s->monitor, msecs_to_jiffies(250));
	mutex_unlock(&s->lock);
	reason = tcpm_sink_refresh_fixed(s->tcpm->tcpm_port, next_mv,
					next_mv == 9000 ? 1500 : 500);
	dev_info(s->tcpm->dev, "H130 PD refresh %d mV result=%d\n", next_mv, reason);
	if (reason) {
		mutex_lock(&s->lock);
		if (s->pending) {
			if (s->mv == 9000 || s->hv_range) {
				h130_abort_hv(s, H130_ADAPTER);
			} else {
				s->want_hv = false;
				s->pending = false;
				__pm_relax(s->ws);
			}
		}
		mutex_unlock(&s->lock);
	}
}

static void h130_unregister_ws(void *arg)
{
	wakeup_source_unregister(arg);
}

static ssize_t h130_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pmic_typec *port = dev_get_drvdata(dev);
	struct h130_sink *s;
	int applied, reason, stable, blocked, good, armed, pending;
	int v = -1, i = -1, ch = -1, cn = -1, n, rc, k;
	static const u16 regs[] = { 0x1006, 0x1007, 0x100b, 0x100d, 0x1061, 0x1070, 0x1090, 0x10a2,
		0x1106, 0x1107, 0x1108, 0x110a, 0x110b, 0x1140, 0x1150, 0x1152, 0x1153,
		0x1310, 0x1340, 0x1342, 0x1344, 0x1362, 0x1365, 0x1366, 0x1370, 0x1380,
		0x1381, 0x1384, 0x1506, 0x1508, 0x1509, 0x150a, 0x150b, 0x1544, 0x1552,
		0x1606, 0x1607, 0x1609, 0x1670, 0x1740, 0x1746, 0x174b, 0x174c };
	unsigned int raw;
	u32 mv, ma, req_mv, req_ma;

	if (!port || !port->board_sink)
		return -ENODEV;
	s = port->board_sink;
	mutex_lock(&s->lock);
	armed = s->armed;
	good = s->good;
	pending = s->pending;
	applied = s->applied;
	reason = s->reason;
	stable = s->stable;
	blocked = s->blocked;
	mv = s->mv;
	ma = s->ma;
	req_mv = s->req_mv;
	req_ma = s->req_ma;
	mutex_unlock(&s->lock);
	rc = iio_read_channel_processed(s->vbus, &v);
	if (rc >= 0)
		rc = iio_read_channel_processed(s->ibus, &i);
	if (rc >= 0)
		rc = iio_read_channel_processed(s->chg, &ch);
	if (rc >= 0)
		rc = iio_read_channel_processed(s->conn, &cn);
	n = sysfs_emit(buf, "pd_mv=%u pd_ma=%u req_mv=%u req_ma=%u adc_rc=%d vbus_uv=%d ibus_ua=%d chg_mc=%d conn_mc=%d",
		mv, ma, req_mv, req_ma, min(rc, 0), v, i < 0 ? -1 : i * 5, ch, cn);
	n += sysfs_emit_at(buf, n, " icl_ma=%d guard=%d stable=%d blocked=%d", applied, reason, stable, blocked);
	n += sysfs_emit_at(buf, n, " good=%d armed=%d pending=%d", good, armed, pending);
	for (k = 0; k < ARRAY_SIZE(regs); k++) {
		rc = regmap_read(s->map, regs[k], &raw);
		if (rc)
			n += sysfs_emit_at(buf, n, " r%04x=err", regs[k]);
		else
			n += sysfs_emit_at(buf, n, " r%04x=%02x", regs[k], raw);
	}
	return n + sysfs_emit_at(buf, n, "\n");
}
static DEVICE_ATTR_RO(h130_status);

/* One test per arm, mainline remains 5 V by default. The source must
 * advertise 9 V and the next request must pass all hardware checks. */
static ssize_t h130_trial_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct pmic_typec *port = dev_get_drvdata(dev);
	struct h130_sink *s;
	bool arm;

	if (!port || !port->board_sink || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	s = port->board_sink;
	if (kstrtobool(buf, &arm))
		return -EINVAL;
	mutex_lock(&s->lock);
	if (s->stopped || s->asleep || s->pending || s->blocked ||
	    (arm && (s->mv != 5000 || s->applied != 2000 || s->reason))) {
		mutex_unlock(&s->lock);
		return -EBUSY;
	}
	s->armed = arm;
	s->arm_until = jiffies + 300 * HZ;
	s->good = 0;
	if (!arm && s->mv == 9000) {
		s->expires = jiffies;
		mod_delayed_work(system_wq, &s->monitor, 0);
	}
	mutex_unlock(&s->lock);
	return count;
}
static DEVICE_ATTR_WO(h130_trial);

static struct attribute *h130_attrs[] = {
	&dev_attr_h130_status.attr, &dev_attr_h130_trial.attr, NULL,
};
static const struct attribute_group h130_group = { .attrs = h130_attrs };

int h130_sink_init(struct pmic_typec *tcpm, struct regmap *regmap)
{
	struct device *dev = tcpm->dev;
	struct h130_sink *s;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->tcpm = tcpm;
	s->map = regmap;
	s->ws = wakeup_source_register(dev, "h130-pd-transition");
	if (!s->ws)
		return -ENOMEM;
	if (devm_add_action_or_reset(dev, h130_unregister_ws, s->ws))
		return -ENOMEM;
	mutex_init(&s->lock);
	INIT_DELAYED_WORK(&s->monitor, h130_watch);
	s->vbus = devm_iio_channel_get(dev, "vbus");
	if (IS_ERR(s->vbus))
		return dev_err_probe(dev, PTR_ERR(s->vbus), "H130 VBUS ADC\n");
	s->ibus = devm_iio_channel_get(dev, "ibus");
	if (IS_ERR(s->ibus))
		return dev_err_probe(dev, PTR_ERR(s->ibus), "H130 IBUS ADC\n");
	s->chg = devm_iio_channel_get(dev, "chg-temp");
	if (IS_ERR(s->chg))
		return dev_err_probe(dev, PTR_ERR(s->chg), "H130 charger ADC\n");
	s->conn = devm_iio_channel_get(dev, "conn-temp");
	if (IS_ERR(s->conn))
		return dev_err_probe(dev, PTR_ERR(s->conn), "H130 connector ADC\n");
	tcpm->board_sink = s;
	tcpm->tcpc.sink_pdo_ok = h130_pdo_ok;
	tcpm->tcpc.sink_prepare = h130_prepare;
	tcpm->tcpc.sink_accepted = h130_accepted;
	tcpm->tcpc.sink_ready = h130_ready;
	return devm_device_add_group(dev, &h130_group);
}

void h130_sink_stop(struct pmic_typec *tcpm)
{
	struct h130_sink *s = tcpm->board_sink;

	if (!s)
		return;
	mutex_lock(&s->lock);
	s->stopped = true;
	s->armed = false;
	if (s->hv_range || s->mv == 9000 || s->pending) {
		/* Force an electrical detach via the Type-C core, never leave a
		 * negotiated high voltage in place across reboot or unbind. */
		h130_abort_hv(s, H130_IDLE);
		mutex_unlock(&s->lock);
		msleep(180);
		mutex_lock(&s->lock);
	}
	h130_reset_path(s);
	__pm_relax(s->ws);
	mutex_unlock(&s->lock);
	cancel_delayed_work_sync(&s->monitor);
}

int h130_sink_suspend(struct device *dev)
{
	struct pmic_typec *port = dev_get_drvdata(dev);
	struct h130_sink *s = port->board_sink;
	int ret;

	if (!s)
		return 0;
	mutex_lock(&s->lock);
	if (s->pending || s->mv == 9000 || s->hv_range) {
		mutex_unlock(&s->lock);
		return -EBUSY;
	}
	ret = h130_reset_path(s);
	s->asleep = !ret;
	s->stable = 0;
	mutex_unlock(&s->lock);
	if (!ret)
		cancel_delayed_work_sync(&s->monitor);
	return ret;
}

int h130_sink_resume(struct device *dev)
{
	struct pmic_typec *port = dev_get_drvdata(dev);
	struct h130_sink *s = port->board_sink;

	if (!s)
		return 0;
	tcpm_cc_change(port->tcpm_port);
	tcpm_vbus_change(port->tcpm_port);
	mutex_lock(&s->lock);
	s->asleep = false;
	if (!s->stopped && (s->mv || s->dirty))
		mod_delayed_work(system_wq, &s->monitor, msecs_to_jiffies(600));
	mutex_unlock(&s->lock);
	return 0;
}
