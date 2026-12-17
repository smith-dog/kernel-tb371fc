// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2019 The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "lenovo_jeita: %s: " fmt, __func__

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_batterydata.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/pmic-voter.h>
#include <linux/backlight.h>
#include "lenovo-jeita.h"
#include "smb5-lib.h"

#define JEITA_VOTER		"LENOVO_JEITA_VOTER"
#define BATT_MAINTAINCE_VOTER		"BATT_MAINTAINCE_VOTER"

#define is_between(left, right, value) \
		(((left) >= (right) && (left) >= (value) \
			&& (value) >= (right)) \
		|| ((left) <= (right) && (left) <= (value) \
			&& (value) <= (right)))

#define JEITA_STEP 8
struct lenovo_jeita_param {
	u32			psy_prop;
	char			*prop_name;
	int			rise_hys;
	int			fall_hys;
};

struct range_data {
	int low_threshold;
	int high_threshold;
	u32 value;
};

struct jeita_fcc_cfg {
	struct lenovo_jeita_param	param;
	struct range_data		fcc_cfg[JEITA_STEP];
};

struct jeita_fv_cfg {
	struct lenovo_jeita_param	param;
	struct range_data		fv_cfg[JEITA_STEP];
};
struct lenovo_jeita_info {
	struct device		*dev;
	ktime_t			jeita_last_update_time;
	bool			config_is_read;
	bool			thermal_cutback;
	bool			sw_jeita_cfg_valid;
	bool			batt_missing;
	bool			taper_fcc;
	int			jeita_fcc_index;
	int			jeita_fv_index;
	int			get_config_retry_count;
	struct jeita_fcc_cfg	*jeita_fcc_config;
	struct jeita_fv_cfg	*jeita_fv_config;
	struct wakeup_source	*lenovo_jeita_ws;

	struct votable		*fcc_votable;
	struct votable		*fv_votable;
	struct votable		*usb_icl_votable;
	struct votable		*dc_suspend_votable;
	struct votable		*chg_disable_votable;
	struct votable		*cp_disable_votable;
	struct power_supply	*batt_psy;
	struct power_supply	*bms_psy;
	struct power_supply	*usb_psy;
	struct power_supply	*dc_psy;
	/* stock SOFT_HOT bookkeeping (struct+0x24/0x28/0x2c/0x30) */
	int			iterm_retry_count;
	int			hot_vbat_flag;
	int			recharge_retry_count;
	bool			usb209_flag;
	struct delayed_work	status_change_work;
	struct delayed_work	get_config_work;
	struct notifier_block	nb;
};

static struct lenovo_jeita_info *the_chip;

#define STEP_CHG_HYSTERISIS_DELAY_US		5000000 /* 5 secs */

#define BATT_HOT_DECIDEGREE_MAX			600
#define GET_CONFIG_DELAY_MS		2000
#define GET_CONFIG_RETRY_COUNT		50
#define WAIT_BATT_ID_READY_MS		200

static bool is_batt_available(struct lenovo_jeita_info *chip)
{
	if (!chip->batt_psy)
		chip->batt_psy = power_supply_get_by_name("battery");

	if (!chip->batt_psy)
		return false;

	return true;
}

static bool is_bms_available(struct lenovo_jeita_info *chip)
{
	if (!chip->bms_psy)
		chip->bms_psy = power_supply_get_by_name("bms");

	if (!chip->bms_psy)
		return false;

	return true;
}

static bool is_input_present(struct lenovo_jeita_info *chip)
{
	int rc = 0, input_present = 0;
	union power_supply_propval pval = {0, };

	if (!chip->usb_psy)
		chip->usb_psy = power_supply_get_by_name("usb");
	if (chip->usb_psy) {
		rc = power_supply_get_property(chip->usb_psy,
				POWER_SUPPLY_PROP_PRESENT, &pval);
		if (rc < 0)
			pr_err("Couldn't read USB Present status, rc=%d", rc);
		else
			input_present |= pval.intval;
	}

	if (!chip->dc_psy)
		chip->dc_psy = power_supply_get_by_name("dc");
	if (chip->dc_psy) {
		rc = power_supply_get_property(chip->dc_psy,
				POWER_SUPPLY_PROP_PRESENT, &pval);
		if (rc < 0)
			pr_err("Couldn't read DC Present status, rc=%d", rc);
		else
			input_present |= pval.intval;
	}

	if (input_present)
		return true;

	return false;
}

static int read_range_data_from_node(struct device_node *node,
		const char *prop_str, struct range_data *ranges, u32 max_value)
{
	int rc = 0, i, length, per_tuple_length, tuples;

	if (!node || !prop_str || !ranges) {
		pr_err("Invalid parameters passed");
		return -EINVAL;
	}

	rc = of_property_count_elems_of_size(node, prop_str, sizeof(u32));
	if (rc < 0) {
		pr_err("Count %s failed, rc=%d", prop_str, rc);
		return rc;
	}

	length = rc;
	per_tuple_length = sizeof(struct range_data) / sizeof(u32);
	pr_err("jiang  length=%d", length);
	pr_err("jiang  per_tuple_length=%d", per_tuple_length);

	if (length % per_tuple_length) {
		pr_err("%s length (%d) should be multiple of %d",
				prop_str, length, per_tuple_length);
		return -EINVAL;
	}

	tuples = length / per_tuple_length;
	pr_err("jiang  tuples=%d", tuples);

	if (tuples > JEITA_STEP) {
		pr_err("too many entries(%d), only %d allowed",
				tuples, JEITA_STEP);
		return -EINVAL;
	}

	rc = of_property_read_u32_array(node, prop_str,
			(u32 *)ranges, length);
	if (rc) {
		pr_err("Read %s failed, rc=%d", prop_str, rc);
		return rc;
	}

	for (i = 0; i < tuples; i++) {
		if (ranges[i].low_threshold >
				ranges[i].high_threshold) {
			pr_err("%s thresholds should be in ascendant ranges",
						prop_str);
			rc = -EINVAL;
			goto clean;
		}

		if (i != 0) {
			if (ranges[i - 1].high_threshold >
					ranges[i].low_threshold) {
				pr_err("%s thresholds should be in ascendant ranges",
							prop_str);
				rc = -EINVAL;
				goto clean;
			}
		}

		if (ranges[i].low_threshold > BATT_HOT_DECIDEGREE_MAX)
			ranges[i].low_threshold = BATT_HOT_DECIDEGREE_MAX;
		if (ranges[i].high_threshold > BATT_HOT_DECIDEGREE_MAX)
			ranges[i].high_threshold = BATT_HOT_DECIDEGREE_MAX;
		if (ranges[i].value > max_value)
			ranges[i].value = max_value;
	}

	return rc;
clean:
	memset(ranges, 0, tuples * sizeof(struct range_data));
	return rc;
}

static int get_jeita_setting_from_profile(struct lenovo_jeita_info *chip)
{
	struct device_node *profile_node = chip->dev->of_node;
	u32 max_fv_uv, max_fcc_ma;
	int rc, hysteresis[2] = {0};

	rc = of_property_read_u32(profile_node, "qcom,max-voltage-uv",
					&max_fv_uv);
	if (rc < 0) {
		pr_err("max-voltage_uv reading failed, rc=%d", rc);
		return rc;
	}

	rc = of_property_read_u32(profile_node, "qcom,fastchg-current-ma",
					&max_fcc_ma);
	if (rc < 0) {
		pr_err("max-fastchg-current-ma reading failed, rc=%d", rc);
		return rc;
	}

	pr_err("max-voltage_uv=%d, fastchg-current-ma=%d",
			max_fv_uv, max_fcc_ma);

	chip->taper_fcc = of_property_read_bool(profile_node, "qcom,taper-fcc");

	chip->sw_jeita_cfg_valid = true;
	rc = read_range_data_from_node(profile_node,
			"qcom,jeita-fcc-ranges",
			chip->jeita_fcc_config->fcc_cfg,
			max_fcc_ma * 1000);
	if (rc < 0) {
		pr_err("Read qcom,jeita-fcc-ranges failed from battery profile, rc=%d",
					rc);
		chip->sw_jeita_cfg_valid = false;
	}

	rc = of_property_read_u32_array(profile_node,
			"qcom,step-jeita-hysteresis", hysteresis, 2);
	if (!rc) {
		chip->jeita_fcc_config->param.rise_hys = hysteresis[0];
		chip->jeita_fcc_config->param.fall_hys = hysteresis[1];
		pr_err("jeita-fcc-hys: rise_hys=%u, fall_hys=%u",
			hysteresis[0], hysteresis[1]);
	}

	rc = read_range_data_from_node(profile_node,
			"qcom,jeita-fv-ranges",
			chip->jeita_fv_config->fv_cfg,
			max_fv_uv);
	if (rc < 0) {
		pr_err("Read qcom,jeita-fv-ranges failed from battery profile, rc=%d",
					rc);
		chip->sw_jeita_cfg_valid = false;
	}

	pr_err("sw_jeita_cfg_valid :%d", chip->sw_jeita_cfg_valid);
	return rc;
}

static void get_config_work(struct work_struct *work)
{
	struct lenovo_jeita_info *chip = container_of(work,
			struct lenovo_jeita_info, get_config_work.work);
	int i, rc;

	chip->config_is_read = false;
	rc = get_jeita_setting_from_profile(chip);

	if (rc < 0) {
		if (rc == -ENODEV || rc == -EBUSY) {
			if (chip->get_config_retry_count++
					< GET_CONFIG_RETRY_COUNT) {
				pr_err("bms_psy is not ready, retry: %d",
						chip->get_config_retry_count);
				goto reschedule;
			}
		}
	}

	chip->config_is_read = true;
	for (i = 0; i < JEITA_STEP; i++)
		pr_err("jeita-fcc-cfg: %ddecidegree ~ %ddecidegre, %duA",
			chip->jeita_fcc_config->fcc_cfg[i].low_threshold,
			chip->jeita_fcc_config->fcc_cfg[i].high_threshold,
			chip->jeita_fcc_config->fcc_cfg[i].value);
	for (i = 0; i < JEITA_STEP; i++)
		pr_err("jeita-fv-cfg: %ddecidegree ~ %ddecidegre, %duV",
			chip->jeita_fv_config->fv_cfg[i].low_threshold,
			chip->jeita_fv_config->fv_cfg[i].high_threshold,
			chip->jeita_fv_config->fv_cfg[i].value);

	return;

reschedule:
	queue_delayed_work_on(8, system_wq, &chip->get_config_work, 500);
}

static int get_val(struct range_data *range, int rise_hys, int fall_hys,
		int current_index, int threshold, int *new_index, int *val)
{
	int i;

	*new_index = -EINVAL;

	if (threshold < range[0].low_threshold)
		return -ENODATA;

	for (i = 0; i < JEITA_STEP; i++) {
		if (!range[i].high_threshold && !range[i].low_threshold)
			break;

		if (is_between(range[i].low_threshold,
				range[i].high_threshold, threshold)) {
			*new_index = i;
			*val = range[i].value;
			break;
		}
	}

	if (*new_index == -EINVAL) {
		if (i == 0)
			return -ENODATA;

		*new_index = i - 1;
		*val = range[*new_index].value;
	}

	if (current_index == -EINVAL)
		return 0;

	if (*new_index == current_index + 1) {
		if (threshold <
			(range[*new_index].low_threshold + rise_hys)) {
			*new_index = current_index;
			*val = range[current_index].value;
		}
	} else if (*new_index == current_index - 1) {
		if (threshold >
			range[*new_index].high_threshold - fall_hys) {
			*new_index = current_index;
			*val = range[current_index].value;
		}
	}
	return 0;
}

static void hq_chg_type_config_fcc(struct lenovo_jeita_info *chip,
		int temp, int *fcc_ua)
{
	union power_supply_propval pval = {0, };
	union power_supply_propval type = {0, };
	int rc;

	if (!chip->usb_psy) {
		chip->usb_psy = power_supply_get_by_name("usb");
		if (!chip->usb_psy) {
			pr_err("usb psy not found\n");
			return;
		}
	}

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_PD_ACTIVE, &pval);
	if (rc < 0)
		pr_err("Couldn't read pd status from usb psy rc=%d", rc);

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_REAL_TYPE, &type);
	if (rc < 0)
		pr_err("Couldn't read usb type from usb psy rc=%d", rc);

	if (temp >= 150 && temp <= 449) {
		if (pval.intval == POWER_SUPPLY_PD_PPS_ACTIVE)
			*fcc_ua = 6000000;
		else if (type.intval == POWER_SUPPLY_TYPE_USB_HVDCP_3)
			*fcc_ua = 4500000;
	}
}

static int hq_config_term_current(struct lenovo_jeita_info *chip, int temp)
{
	union power_supply_propval pd = {0, };
	union power_supply_propval type = {0, };
	union power_supply_propval pval = {0, };
	int rc, iterm_delta = 0;

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_PD_ACTIVE, &pd);
	if (rc < 0)
		pr_err("Couldn't read pd status from usb psy rc=%d", rc);

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_REAL_TYPE, &type);
	if (rc < 0)
		pr_err("Couldn't read usb type from usb psy rc=%d", rc);

	if ((pd.intval == POWER_SUPPLY_PD_PPS_ACTIVE ||
	     type.intval == POWER_SUPPLY_TYPE_USB_HVDCP_3) && temp > 149) {
		if (temp >= 150 && temp <= 449)
			iterm_delta = -1600;
		else if (temp >= 450 && temp <= 499)
			iterm_delta = -100;
	} else {
		iterm_delta = -500;
	}

	pval.intval = iterm_delta;
	rc = power_supply_set_property(chip->batt_psy,
			POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT, &pval);
	if (rc < 0)
		pr_err("Couldn't set term current property rc=%d", rc);

	return iterm_delta;
}

static void hq_sw_term_control(struct lenovo_jeita_info *chip,
		int iterm_delta)
{
	union power_supply_propval pval = {0, };
	union power_supply_propval pd = {0, };
	int rc, ibat, vbat, batt_status, online, pd2;
	int fv_result;
	int usb_209 = 0;

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_ONLINE, &pval);
	if (rc < 0) {
		pr_err("Couldn't set term current property rc=%d", rc);
		return;
	}
	online = pval.intval;

	power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_PD_ACTIVE, &pd);
	pd2 = pd.intval;
	if (online == 0 && pd2 == 0)
		return;

	if (!chip->fv_votable) {
		chip->fv_votable = find_votable("FV");
		if (!chip->fv_votable) {
			pr_err("cannt find fv_votable vote\n");
			return;
		}
	}
	fv_result = get_effective_result(chip->fv_votable);

	if (!chip->cp_disable_votable) {
		chip->cp_disable_votable = find_votable("CP_DISABLE");
		if (!chip->cp_disable_votable) {
			pr_err("cannt find cp_disabled_votable vote\n");
			return;
		}
	}
	(void)get_effective_result(chip->cp_disable_votable);

	rc = power_supply_get_property(chip->batt_psy,
			POWER_SUPPLY_PROP_CURRENT_NOW, &pval);
	if (rc < 0) {
		pr_err("Couldn't get ibat\n");
		return;
	}
	ibat = pval.intval;

	rc = power_supply_get_property(chip->batt_psy,
			POWER_SUPPLY_PROP_VOLTAGE_NOW, &pval);
	if (rc < 0) {
		pr_err("Couldn't get vbat\n");
		return;
	}
	vbat = pval.intval;

	rc = power_supply_get_property(chip->batt_psy,
			POWER_SUPPLY_PROP_STATUS, &pval);
	if (rc < 0) {
		pr_err("Couldn't get battery status\n");
		return;
	}
	batt_status = pval.intval;

	power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_ENABLE_SW_TERM, &pval);
	if (pval.intval < 0) {
		pr_err("Couldn't read sw term %d", pval.intval);
		return;
	}
	usb_209 = pval.intval;
	chip->usb209_flag = (usb_209 != 0);

	if (iterm_delta != -1600 || batt_status != 1) {
		if (usb_209)
			return;
		pval.intval = 1;
		rc = power_supply_set_property(chip->usb_psy,
				POWER_SUPPLY_PROP_ENABLE_SW_TERM, &pval);
		if (rc < 0)
			pr_err("Couldn't enable sw term rc=%d", rc);
		else
			pr_err("iterm != 1600mA, enable sw term.");
		return;
	}

	if (ibat > 0x1ab3f0 || vbat <= fv_result - 50000) {
		if (!usb_209)
			return;
		pval.intval = 0;
		rc = power_supply_set_property(chip->usb_psy,
				POWER_SUPPLY_PROP_ENABLE_SW_TERM, &pval);
		if (rc < 0)
			pr_err("Couldn't disable sw term rc=%d", rc);
		else
			pr_err("iterm = 1600mA, vbat = %d, ibat = %d, disable sw term.",
				vbat, ibat);
		return;
	}

	if (!usb_209) {
		pval.intval = 1;
		rc = power_supply_set_property(chip->usb_psy,
				POWER_SUPPLY_PROP_ENABLE_SW_TERM, &pval);
		if (rc < 0)
			pr_err("Couldn't enable sw term rc=%d", rc);
		else
			pr_err("iterm = 1600mA, vbat = %d, ibat = %d, enable sw term.",
				vbat, ibat);
	}
}

static void hq_config_term_voltage(struct lenovo_jeita_info *chip,
		int temp, int *fv_uv)
{
	union power_supply_propval pd = {0, };
	union power_supply_propval type = {0, };
	int rc;

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_PD_ACTIVE, &pd);
	if (rc < 0)
		pr_err("Couldn't read pd status from usb psy rc=%d", rc);

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_REAL_TYPE, &type);
	if (rc < 0) {
		pr_err("Couldn't read usb type from usb psy rc=%d", rc);
	} else {
		if (pd.intval != POWER_SUPPLY_PD_PPS_ACTIVE &&
		    type.intval != POWER_SUPPLY_TYPE_USB_HVDCP_3) {
			*fv_uv = 4450000;
		} else if (temp <= 149) {
			*fv_uv = 4450000;
		} else {
			*fv_uv = 4490000;
		}
	}

	if (temp >= 450)
		*fv_uv = 4200000;
}

static void hq_config_auto_recharge_vbat(struct lenovo_jeita_info *chip,
		int fv_uv)
{
	union power_supply_propval pval = {0, };
	int rc;

	pval.intval = (fv_uv / 1000) - 100;
	rc = power_supply_set_property(chip->batt_psy,
			POWER_SUPPLY_PROP_RECHARGE_SOC, &pval);
	if (rc < 0)
		pr_err("Couldn't set term current property rc=%d", rc);
}

static void hq_hot_iterm_and_recharge_func(struct lenovo_jeita_info *chip,
		int temp)
{
	union power_supply_propval pval = {0, };
	union power_supply_propval pd = {0, };
	int rc, ibat, vbat, online, pd2;

	if (!chip->chg_disable_votable) {
		chip->chg_disable_votable = find_votable("CHG_DISABLE");
		if (!chip->chg_disable_votable) {
			pr_err("cannt find chg_disable_votable vote\n");
			return;
		}
	}

	rc = power_supply_get_property(chip->batt_psy,
			POWER_SUPPLY_PROP_CURRENT_NOW, &pval);
	if (rc < 0) {
		pr_err("Couldn't get ibat\n");
		return;
	}
	ibat = pval.intval;

	rc = power_supply_get_property(chip->batt_psy,
			POWER_SUPPLY_PROP_VOLTAGE_NOW, &pval);
	if (rc < 0) {
		pr_err("Couldn't get vbat\n");
		return;
	}
	vbat = pval.intval;

	rc = power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_ONLINE, &pval);
	if (rc < 0) {
		pr_err("Couldn't set term current property rc=%d", rc);
		return;
	}
	online = pval.intval;

	power_supply_get_property(chip->usb_psy,
			POWER_SUPPLY_PROP_PD_ACTIVE, &pd);
	pd2 = pd.intval;
	if (online == 0 && pd2 == 0) {
		chip->iterm_retry_count = 0;
		chip->hot_vbat_flag = 0;
		chip->recharge_retry_count = 0;
		vote(chip->chg_disable_votable, "SOFT_HOT_CHG_VOTER", false, 0);
	}

	pr_err("temp = %d, ibat = %d, vbat = %d, iterm_retry = %d, rechg_retry = %d, hot_chg_done_flag = %d\n",
		temp, ibat, vbat, chip->iterm_retry_count,
		chip->recharge_retry_count, chip->hot_vbat_flag);

	if (temp >= 450 && temp <= 499) {
		if (ibat > 0 && ibat <= 0x8164f && vbat > 0x3fef2f &&
		    chip->hot_vbat_flag == 0) {
			if (chip->iterm_retry_count < 20) {
				chip->iterm_retry_count++;
				pr_err("chip->iterm_retry_count = %d\n",
					chip->iterm_retry_count);
			} else {
				vote(chip->chg_disable_votable,
					"SOFT_HOT_CHG_VOTER", true, 0);
				pval.intval = 1;
				power_supply_set_property(chip->usb_psy,
					POWER_SUPPLY_PROP_FORCE_5V, &pval);
				chip->iterm_retry_count = 0;
				chip->hot_vbat_flag = 1;
				pr_err("hot environment ibat < 500mA, disable chg!");
			}
		}
		if (vbat < 0x4015dd && chip->hot_vbat_flag != 0) {
			if (chip->recharge_retry_count < 10) {
				chip->recharge_retry_count++;
				pr_err("chip->recharge_retry_count = %d\n",
					chip->recharge_retry_count);
			} else {
				vote(chip->chg_disable_votable,
					"SOFT_HOT_CHG_VOTER", false, 0);
				chip->hot_vbat_flag = 0;
				chip->recharge_retry_count = 0;
				pr_err("hot environment vbat < recharge_volt, enable chg!");
			}
		}
	} else if (temp >= 10 && temp <= 449) {
		chip->iterm_retry_count = 0;
		chip->hot_vbat_flag = 0;
		chip->recharge_retry_count = 0;
		vote(chip->chg_disable_votable, "SOFT_HOT_CHG_VOTER", false, 0);
	}
}

static int handle_jeita(struct lenovo_jeita_info *chip)
{
	union power_supply_propval pval = {0, };
	union power_supply_propval stat = {0, };
	int rc, temp, fcc_ua = 0, fv_uv = 0, iterm_delta;
	int fv_result = 0, batt_status = 0;

	rc = power_supply_get_property(chip->batt_psy,
			chip->jeita_fcc_config->param.psy_prop, &pval);
	if (rc < 0) {
		pr_err("Couldn't read %s property rc=%d",
			chip->jeita_fcc_config->param.prop_name, rc);
		return rc;
	}
	temp = pval.intval;

	rc = hq_config_chg_max_fcc(chip->batt_psy, 8000000);
	if (rc < 0)
		pr_err("Couldn't config max fcc rc=%d", rc);

	rc = get_val(chip->jeita_fcc_config->fcc_cfg,
			chip->jeita_fcc_config->param.rise_hys,
			chip->jeita_fcc_config->param.fall_hys,
			chip->jeita_fcc_index, temp,
			&chip->jeita_fcc_index, &fcc_ua);
	if (rc < 0)
		fcc_ua = 0;

	hq_chg_type_config_fcc(chip, temp, &fcc_ua);

	pval.intval = 0;
	if (temp >= 1 && temp <= 499) {
		if (temp >= 10 && temp <= 479 && chip->thermal_cutback) {
			chip->thermal_cutback = false;
			pval.intval = 0;
			power_supply_set_property(chip->batt_psy,
				POWER_SUPPLY_PROP_CHARGE_DISABLE, &pval);
		}
	} else if (!chip->thermal_cutback) {
		chip->thermal_cutback = true;
		fcc_ua = 0;
		pval.intval = 1;
		power_supply_set_property(chip->batt_psy,
			POWER_SUPPLY_PROP_CHARGE_DISABLE, &pval);
	}

	iterm_delta = hq_config_term_current(chip, temp);
	hq_sw_term_control(chip, iterm_delta);

	if (!chip->fcc_votable) {
		chip->fcc_votable = find_votable("FCC");
		if (!chip->fcc_votable)
			return -EINVAL;
	}

	vote(chip->fcc_votable, JEITA_VOTER, fcc_ua != 0, fcc_ua);

	if (is_lcd_on()) {
		rc = power_supply_get_property(chip->batt_psy,
				POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT, &stat);
		if (rc < 0) {
			pr_err("Couldn't get thermal level\n");
		} else {
			rc = power_supply_set_property(chip->batt_psy,
				POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT, &stat);
			if (rc < 0)
				pr_err("Couldn't set thermal level\n");
		}
	} else {
		vote(chip->fcc_votable, "THERMAL_DAEMON_VOTER", false, 0);
	}

	rc = power_supply_get_property(chip->batt_psy,
			POWER_SUPPLY_PROP_STATUS, &stat);
	if (rc < 0)
		pr_err("Couldn't get battery status\n");
	batt_status = stat.intval;
	fv_result = get_effective_result(chip->fcc_votable);
	if (fv_result > 3000000 && batt_status == 1 &&
	    get_client_vote(chip->cp_disable_votable, "ILIM_VOTER") == 1) {
		vote(chip->cp_disable_votable, "ILIM_VOTER", false, 0);
		pr_err("cp is disable,try open cp\n");
	}

	rc = get_val(chip->jeita_fv_config->fv_cfg,
			chip->jeita_fv_config->param.rise_hys,
			chip->jeita_fv_config->param.fall_hys,
			chip->jeita_fv_index, temp,
			&chip->jeita_fv_index, &fv_uv);
	if (rc < 0)
		fv_uv = 0;

	hq_config_term_voltage(chip, temp, &fv_uv);
	hq_config_auto_recharge_vbat(chip, fv_uv);
	hq_hot_iterm_and_recharge_func(chip, temp);

	chip->fv_votable = find_votable("FV");
	if (chip->fv_votable) {
		if (!chip->usb_icl_votable)
			chip->usb_icl_votable = find_votable("USB_ICL");
		if (chip->usb_icl_votable) {
			if (!chip->dc_suspend_votable)
				chip->dc_suspend_votable = find_votable("DC_SUSPEND");
			rc = power_supply_get_property(chip->batt_psy,
					POWER_SUPPLY_PROP_VOLTAGE_MAX, &pval);
			if (rc == 0 && pval.intval != fv_uv) {
				if (fv_uv > 0) {
					rc = power_supply_get_property(chip->batt_psy,
							POWER_SUPPLY_PROP_VOLTAGE_NOW,
							&pval);
					if (rc == 0 && fv_uv < pval.intval) {
						vote(chip->usb_icl_votable,
							JEITA_VOTER, true, 0);
						vote(chip->dc_suspend_votable,
							JEITA_VOTER, true, 1);
						goto sec15_fv_vote;
					}
					if (pval.intval < fv_uv) {
						vote(chip->usb_icl_votable,
							JEITA_VOTER, false, 0);
						vote(chip->dc_suspend_votable,
							JEITA_VOTER, false, 0);
					}
				}
			} else {
				vote(chip->usb_icl_votable, JEITA_VOTER, false, 0);
				vote(chip->dc_suspend_votable, JEITA_VOTER, false, 0);
			}
		}
sec15_fv_vote:
		vote(chip->fv_votable, JEITA_VOTER, fv_uv != 0, fv_uv);
	}
	chip->jeita_last_update_time = ktime_get();

	return 0;
}

static void status_change_work(struct work_struct *work)
{
	struct lenovo_jeita_info *chip = container_of(work,
			struct lenovo_jeita_info, status_change_work.work);
	int rc;

	if (!is_batt_available(chip))
		goto relax_exit;
	if (!is_bms_available(chip))
		goto relax_exit;

	if (!chip->config_is_read) {
		if (chip->fcc_votable)
			vote(chip->fcc_votable, JEITA_VOTER, false, 0);
		if (chip->fv_votable)
			vote(chip->fv_votable, JEITA_VOTER, false, 0);
		if (chip->usb_icl_votable)
			vote(chip->usb_icl_votable, JEITA_VOTER, false, 0);
		if (chip->dc_suspend_votable)
			vote(chip->dc_suspend_votable, JEITA_VOTER, false, 0);
	} else {
		ktime_get();
		rc = handle_jeita(chip);
		if (rc < 0)
			pr_err("Couldn't handle sw jeita rc = %d", rc);
	}

	if (!is_input_present(chip) && chip->usb_icl_votable)
		vote(chip->usb_icl_votable, JEITA_VOTER, false, 0);

relax_exit:
	__pm_relax(chip->lenovo_jeita_ws);
}

static int jeita_notifier_call(struct notifier_block *nb,
		unsigned long ev, void *v)
{
	struct power_supply *psy = v;
	struct lenovo_jeita_info*chip = container_of(nb, struct lenovo_jeita_info, nb);

	if (ev != PSY_EVENT_PROP_CHANGED)
		return NOTIFY_OK;

	if ((strcmp(psy->desc->name, "battery") == 0)
			|| (strcmp(psy->desc->name, "usb") == 0)) {
		__pm_stay_awake(chip->lenovo_jeita_ws);
		queue_delayed_work_on(8, system_wq, &chip->status_change_work, 0);
	}

	return NOTIFY_OK;
}

static int jeita_register_notifier(struct lenovo_jeita_info *chip)
{
	int rc;

	chip->nb.notifier_call = jeita_notifier_call;
	rc = power_supply_reg_notifier(&chip->nb);
	if (rc < 0) {
		pr_err("Couldn't register psy notifier rc = %d", rc);
		return rc;
	}

	return 0;
}

int lenovo_jeita_init(struct device *dev, bool lenovo_jeita_en)
{
	int rc;
	struct lenovo_jeita_info* chip;

	if(!lenovo_jeita_en){
		pr_err("lenovo_jeita_en:%d,return",lenovo_jeita_en);
		return 0;
	}
	if (the_chip) {
		pr_err("Already initialized");
		return -EINVAL;
	}

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->lenovo_jeita_ws = wakeup_source_register(dev, "lenovo_jeita");
	if (!chip->lenovo_jeita_ws)
		return -EINVAL;

	chip->dev = dev;
	chip->jeita_fcc_index = -EINVAL;
	chip->jeita_fv_index = -EINVAL;

	chip->jeita_fcc_config = devm_kzalloc(dev,
			sizeof(struct jeita_fcc_cfg), GFP_KERNEL);
	chip->jeita_fv_config = devm_kzalloc(dev,
			sizeof(struct jeita_fv_cfg), GFP_KERNEL);
	if (!chip->jeita_fcc_config || !chip->jeita_fv_config)
		return -ENOMEM;

	chip->jeita_fcc_config->param.psy_prop = POWER_SUPPLY_PROP_TEMP;
	chip->jeita_fcc_config->param.prop_name = "BATT_TEMP";
	chip->jeita_fcc_config->param.rise_hys = 0;
	chip->jeita_fcc_config->param.fall_hys = 0;
	chip->jeita_fv_config->param.psy_prop = POWER_SUPPLY_PROP_TEMP;
	chip->jeita_fv_config->param.prop_name = "BATT_TEMP";
	chip->jeita_fv_config->param.rise_hys = 0;
	chip->jeita_fv_config->param.fall_hys = 0;

	INIT_DELAYED_WORK(&chip->status_change_work, status_change_work);
	INIT_DELAYED_WORK(&chip->get_config_work, get_config_work);

	rc = jeita_register_notifier(chip);
	if (rc < 0) {
		pr_err("Couldn't register psy notifier rc = %d", rc);
		goto release_wakeup_source;
	}

	queue_delayed_work_on(8, system_wq, &chip->get_config_work, 500);

	the_chip = chip;
	pr_err("lenovo_jeita_init success");
	
	return 0;

release_wakeup_source:
	wakeup_source_unregister(chip->lenovo_jeita_ws);
	return rc;
}

void lenovo_jeita_deinit(void)
{
	struct lenovo_jeita_info *chip = the_chip;

	if (!chip)
		return;

	cancel_delayed_work_sync(&chip->status_change_work);
	cancel_delayed_work_sync(&chip->get_config_work);
	power_supply_unreg_notifier(&chip->nb);
	wakeup_source_unregister(chip->lenovo_jeita_ws);
	the_chip = NULL;
}
