/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef H130_SINK_POLICY_H
#define H130_SINK_POLICY_H
/* PM6150 + S6 ATL battery. This code only manages USB input. The battery
 * charge current, float voltage, temperature and charging timers remain
 * owned by the PMIC. Currents in mA, battery voltage in uV, NTC in dC. */
struct h130_reading {
	int uv, ua, battery, pack_uv, pack_ua, die, connector;
	unsigned int fault, temp_flags, fcc, fv, online, suspended, path, aicl;
	unsigned int cc, snk, settled, mode, chg, die_status, therm, config;
};

enum h130_reason {
	H130_OK, H130_LINK, H130_HW, H130_NTC, H130_POWER, H130_INPUT,
	H130_ADAPTER, H130_IO, H130_BATTERY, H130_WRITE, H130_IDLE,
};

static inline bool h130_allow_fixed(unsigned int mv, unsigned int ma)
{
	return (mv == 5000 && ma >= 500) || (mv == 9000 && ma >= 1500);
}

static inline int h130_check(const struct h130_reading *r, int mv, int ma)
{
	/* Attached + debounce complete + VBUS detected + sink. PM6150's
	 * floating-cable moisture test is only valid before debounce. */
	if ((r->cc & 0x69) != 0x29 || (r->online & 0x1f) != 0x10 ||
	    (r->path & 0x51) != 0x11 || (r->suspended & 1) ||
	    (r->snk != 2 && r->snk != 4 && r->snk != 8))
		return H130_LINK;
	/* Reject charger status faults and all JEITA hard and soft limits.
	 * Normal full-on state on this PM6150 has STATUS2 == 0x08. */
	if ((r->fault & ~8U) || (r->temp_flags & 0x3f) ||
	    (r->aicl & 0x84) != 0x84 || (r->die_status & 0x0e) ||
	    (r->therm & 0x58) || r->fcc > 60 || r->fcc == 0 ||
	    r->fv < 50 || r->fv > 80)
		return H130_HW;
	if (r->battery < 120 || r->battery >= 400 || r->connector < 5000 ||
	    r->connector >= 43000 || r->die < 5000 || r->die >= 65000)
		return H130_NTC;
	if (r->pack_uv < 3450000 || r->pack_uv >= 4380000 ||
	    r->pack_ua > 3100000 || r->pack_ua < -5500000)
		return H130_BATTERY;
	if ((r->mode & 7) != 3 && (r->mode & 7) != 4)
		return H130_IDLE;
	if (!(r->chg & 7))
		return H130_IDLE;
	if (mv != 5000 && mv != 9000)
		return H130_POWER;
	if (r->uv < (mv == 5000 ? 4500000 : 8500000) ||
	    r->uv > (mv == 5000 ? 5400000 : 9400000))
		return H130_INPUT;
	if (ma < 500 || ma > 2000 || (mv == 9000 && ma > 1600) ||
	    r->ua < 0 || r->ua > 2100000 || r->ua > (ma + 100) * 1000)
		return H130_ADAPTER;
	return H130_OK;
}

static inline int h130_target(const struct h130_reading *r, int mv, int ma)
{
	int limit = mv == 9000 ? 1600 : 2000;

	if (h130_check(r, mv, ma))
		return 0;
	if (r->battery >= 380 || r->die >= 55000 || r->connector >= 40000)
		limit = 750;
	if ((mv == 5000 && r->uv < 4650000) || (mv == 9000 && r->uv < 8650000))
		limit = 750;
	if (limit > ma)
		limit = ma;
	return limit / 50 * 50;
}

static inline bool h130_hv_safe(const struct h130_reading *r, int mv, int ma)
{
	return h130_check(r, mv, ma) == H130_OK && !(r->cc & 0x10) &&
		r->battery >= 150 && r->battery < 380 && r->die < 55000 &&
		r->connector < 40000 && r->pack_uv >= 3600000 && r->pack_uv < 4270000 &&
		(r->mode & 7) == 3 && r->fcc <= 40 && r->fv == 80 &&
		r->pack_ua <= 2200000;
}

static inline bool h130_can_step_up(const struct h130_reading *r, int mv, int ma)
{
	return mv == 5000 && ma == 2000 && r->snk == 2 && r->settled == 40 &&
		r->config == 40 && r->uv >= 4700000 && r->uv <= 5250000 &&
		r->ua >= 1000000 && r->ua <= 2050000 && h130_hv_safe(r, mv, ma);
}
#endif


