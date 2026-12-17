// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021 Lenovo Mobile Communication Technology Ltd.
 */

#include <linux/module.h>
#include <linux/param.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/idr.h>
#include <linux/i2c.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <asm/unaligned.h>
#include <linux/pm_runtime.h>
#include "mm8013c06_battery.h"

#define REG_CTRL_0                          0x00
#define REG_TEMPERATURE                     0x06
#define REG_VOLTAGE                         0x08
#define REG_CURRENT                         0x14
#define REG_CYCLECOUNT                      0x2A
#define REG_RSOC                            0x2c
#define REG_CHARGE_COUNTER                  0x2e
#define REG_CHG_VOLTAGE                     0x30
#define REG_CHARGE_FULL_DESIGN              0x3c
#define REG_CHARGE_FULL                     0x12
#define REG_NOMINAL_CAPACITY                0x0c
#define REG_TIME_TO_EMPTY_AVG               0x16

#define MM8013_STOCK_PROP_CHARGE_FULL       10200000

struct mm8013_chip {
	struct i2c_client *client;
	struct power_supply *mm8013_psy;
	struct delayed_work soc_updata_work;
	int soc_updata_last;
	bool suspended;
};

struct mm8013_chip *chip;
int last_temperature;
int last_cycle;
int last_current;
int last_volt;
int last_capacity;
int last_empty_avg;
int last_chg_volt;
static int fake_cycle_count;
static int fake_batt_temp_flag;
static int fake_batt_temp;

int mm8013_read_reg(struct i2c_client *client, u8 reg)
{
	int ret;

	if (chip->suspended) {
		ret = -250;
	} else {
		ret = i2c_smbus_read_word_data(client, reg);
		if (ret < 0)
			dev_err(&client->dev, "%s reg%02x: err %d\n",
				__func__, reg, ret);
	}

	return ret;
}

int mm8013_soc(int *val)
{
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_RSOC);
		if (ret >= 0) {
			last_capacity = ret;
			if (ret > 100)
				last_capacity = 100;
		}
	}

	*val = last_capacity;
	return 0;
}
EXPORT_SYMBOL(mm8013_soc);

int mm8013_voltage(int *val)
{
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_VOLTAGE);
		if (ret >= 0)
			last_volt = ret * 1000;
	}

	*val = last_volt;
	return 0;
}
EXPORT_SYMBOL(mm8013_voltage);

int mm8013_current(int *val)
{
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_CURRENT);
		if (ret >= 0) {
			if (ret > 0x7fff)
				ret -= 0x10000;
			last_current = ret * 1000;
		}
	}

	*val = last_current;
	return 0;
}
EXPORT_SYMBOL(mm8013_current);

int mm8013_full_charge_capacity(int *val)
{
	int v = 10000;
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_CHARGE_FULL);
		if (ret >= 0) {
			v = ret;
			if (ret > 10000)
				v = ret - 10000;
		}
	}

	*val = v;
	return 0;
}
EXPORT_SYMBOL(mm8013_full_charge_capacity);

int mm8013_nominal_capacity(int *val)
{
	int v = 10000;
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_NOMINAL_CAPACITY);
		if (ret >= 0)
			v = ret;
	}

	*val = v;
	return 0;
}
EXPORT_SYMBOL(mm8013_nominal_capacity);

int mm8013_design_capacity(int *val)
{
	int v = 10000;
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_CHARGE_FULL_DESIGN);
		if (ret >= 0)
			v = ret;
	}

	*val = v;
	return 0;
}
EXPORT_SYMBOL(mm8013_design_capacity);

int mm8013_time_to_empty_avg(int *val)
{
	int v = last_empty_avg;
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_TIME_TO_EMPTY_AVG);
		if (ret >= 0)
			v = ret;
	}

	*val = v;
	last_empty_avg = v;
	return 0;
}
EXPORT_SYMBOL(mm8013_time_to_empty_avg);

int mm8013_temperature(int *val)
{
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_TEMPERATURE);
		if (ret >= 0)
			last_temperature = ret - 2731;
	}

	*val = last_temperature;
	return 0;
}
EXPORT_SYMBOL(mm8013_temperature);

int mm8013_cycle(int *val)
{
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_CYCLECOUNT);
		if (ret >= 0) {
			if (ret > 0x7fff) {
				if (ret > 0xffff) {
					last_cycle = ret - 0x10000;
					*val = last_cycle;
					return 0;
				}
			} else {
				last_cycle = ret;
				*val = last_cycle;
				return 0;
			}
		}
	}

	*val = last_cycle;
	return 0;
}
EXPORT_SYMBOL(mm8013_cycle);

int mm8013_set_chg_voltage(int val)
{
	int ret;

	if (!chip->suspended) {
		ret = i2c_smbus_write_word_data(chip->client,
						REG_CHG_VOLTAGE, val / 1000);
		if (ret >= 0) {
			msleep(4);
			return ret;
		}
		dev_err(&chip->client->dev, "%s reg%02x: err %d\n",
			"mm8013_write_reg", REG_CHG_VOLTAGE, ret);
		msleep(4);
	} else {
		ret = -250;
	}

	pr_err("[%s] write %d error!\n", __func__, REG_CHG_VOLTAGE);
	return ret;
}
EXPORT_SYMBOL(mm8013_set_chg_voltage);

int mm8013_get_chg_voltage(int *val)
{
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_CHG_VOLTAGE);
		if (ret >= 0)
			last_chg_volt = ret * 1000;
	}

	*val = last_chg_volt;
	return 0;
}
EXPORT_SYMBOL(mm8013_get_chg_voltage);

int mm8013_get_batt_state_of_health(int *val)
{
	int v = 100;
	int ret;

	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_CHARGE_COUNTER);
		if (ret >= 0)
			v = ret;
	}

	*val = v;
	return 0;
}
EXPORT_SYMBOL(mm8013_get_batt_state_of_health);

int hq_batt_id_get(void)
{
	int ret;

	if (!chip->suspended) {
		ret = i2c_smbus_write_word_data(chip->client, REG_CTRL_0, 0x08);
		if (ret >= 0) {
			msleep(4);
			goto read_id;
		}
		dev_err(&chip->client->dev, "%s reg%02x: err %d\n",
			"mm8013_write_reg", REG_CTRL_0, ret);
		msleep(4);
	}

	pr_err("[%s] write %d error!\n", "mm8013_get_bat_id", REG_CTRL_0);

read_id:
	if (!chip->suspended) {
		ret = mm8013_read_reg(chip->client, REG_CTRL_0);
		if ((unsigned int)(ret - 0x101) < 3)
			return ret - 0x100;
	}

	return 0;
}
EXPORT_SYMBOL(hq_batt_id_get);

static enum power_supply_property mm8013_battery_props[] = {
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_REAL_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_DEBUG_BATTERY,
	POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
};

static int mm8013_get_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		if (fake_cycle_count >= 0) {
			val->intval = fake_cycle_count;
			return 0;
		}
		if (!chip->suspended) {
			ret = mm8013_read_reg(chip->client, REG_CYCLECOUNT);
			if (ret >= 0) {
				if (ret > 0x7fff) {
					if (ret > 0xffff) {
						last_cycle = ret - 0x10000;
						val->intval = last_cycle;
						return 0;
					}
				} else {
					last_cycle = ret;
					val->intval = last_cycle;
					return 0;
				}
			}
		}
		val->intval = last_cycle;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		if (!chip->suspended) {
			ret = mm8013_read_reg(chip->client, REG_CHG_VOLTAGE);
			if (ret >= 0)
				last_chg_volt = ret * 1000;
		}
		val->intval = last_chg_volt;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		if (!chip->suspended) {
			ret = mm8013_read_reg(chip->client, REG_VOLTAGE);
			if (ret >= 0)
				last_volt = ret * 1000;
		}
		val->intval = last_volt;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		if (!chip->suspended) {
			ret = mm8013_read_reg(chip->client, REG_CURRENT);
			if (ret >= 0) {
				if (ret > 0x7fff)
					ret -= 0x10000;
				last_current = ret * 1000;
			}
		}
		val->intval = last_current;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (!chip->suspended)
			mm8013_read_reg(chip->client, REG_CHARGE_FULL_DESIGN);
		val->intval = MM8013_STOCK_PROP_CHARGE_FULL;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		if (!chip->suspended)
			mm8013_read_reg(chip->client, REG_CHARGE_FULL);
		val->intval = MM8013_STOCK_PROP_CHARGE_FULL;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		if (!chip->suspended) {
			ret = mm8013_read_reg(chip->client, REG_CHARGE_COUNTER);
			if (ret < 0)
				ret = 100;
		} else {
			ret = 100;
		}
		val->intval = ret;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
	case POWER_SUPPLY_PROP_REAL_CAPACITY:
		return mm8013_soc(&val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		if (fake_batt_temp_flag == 1) {
			val->intval = fake_batt_temp;
			return 0;
		}
		if (!chip->suspended) {
			ret = mm8013_read_reg(chip->client, REG_TEMPERATURE);
			if (ret >= 0)
				last_temperature = ret - 2731;
		}
		val->intval = last_temperature;
		return 0;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG:
		return mm8013_time_to_empty_avg(&val->intval);
	case POWER_SUPPLY_PROP_DEBUG_BATTERY:
		val->intval = 0;
		return 0;
	default:
		return -EINVAL;
	}
}

static int mm8013_set_property(struct power_supply *psy,
			       enum power_supply_property prop,
			       const union power_supply_propval *val)
{
	int ret;

	if (prop == POWER_SUPPLY_PROP_CYCLE_COUNT) {
		fake_cycle_count = val->intval;
	} else if (prop == POWER_SUPPLY_PROP_TEMP) {
		fake_batt_temp = val->intval;
		fake_batt_temp_flag = 1;
	} else if (prop == POWER_SUPPLY_PROP_VOLTAGE_MAX) {
		if (!chip->suspended) {
			ret = i2c_smbus_write_word_data(chip->client,
							REG_CHG_VOLTAGE,
							val->intval / 1000);
			if (ret >= 0) {
				msleep(4);
				return 0;
			}
			dev_err(&chip->client->dev,
				"%s reg%02x: err %d\n",
				"mm8013_write_reg", REG_CHG_VOLTAGE, ret);
			msleep(4);
		}
		pr_err("[%s] write %d error!\n",
		       "mm8013_set_chg_voltage", REG_CHG_VOLTAGE);
	} else {
		return -EINVAL;
	}

	return 0;
}

static int mm8013_property_is_writeable(struct power_supply *psy,
					enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
	case POWER_SUPPLY_PROP_TEMP:
		return 1;
	default:
		return 0;
	}
}

static const struct power_supply_desc mm8013_psy_desc = {
	.name = "bms",
	.type = POWER_SUPPLY_TYPE_BMS,
	.properties = mm8013_battery_props,
	.num_properties = ARRAY_SIZE(mm8013_battery_props),
	.get_property = mm8013_get_property,
	.set_property = mm8013_set_property,
	.property_is_writeable = mm8013_property_is_writeable,
};

static const struct of_device_id match_table[] = {
	{
		.compatible = "mitsumi,mm8013c06",
	},
	{ },
};

static void mm8013_soc_updata_work(struct work_struct *work)
{
	union power_supply_propval val = { 0 };
	int ret;

	if (!chip->mm8013_psy) {
		pr_err("bms psy is not present\n");
	} else {
		ret = power_supply_get_property(chip->mm8013_psy,
						POWER_SUPPLY_PROP_CAPACITY,
						&val);
		if (ret < 0) {
			pr_err("read battery capacity fail\n");
		} else if (val.intval != chip->soc_updata_last) {
			power_supply_changed(chip->mm8013_psy);
			chip->soc_updata_last = val.intval;
		}
	}

	queue_delayed_work_on(8, system_wq, &chip->soc_updata_work, 2500);
}

static int mm8013_checkdevice(struct mm8013_chip *chip)
{
	int ret = 0;
	int count = 3;

	while (count--) {
		if (!chip->suspended) {
			ret = i2c_smbus_write_word_data(chip->client,
							REG_CTRL_0, 0x08);
			if (ret < 0) {
				dev_err(&chip->client->dev,
					"%s reg%02x: err %d\n",
					"mm8013_write_reg", REG_CTRL_0, ret);
				msleep(4);
				pr_err("[%s] write %d error!\n",
				       __func__, REG_CTRL_0);
			} else {
				msleep(4);
			}
			ret = mm8013_read_reg(chip->client, REG_CTRL_0);
			if (ret > 0)
				break;
		} else {
			pr_err("[%s] write %d error!\n",
			       __func__, REG_CTRL_0);
			ret = -250;
		}
	}

	pr_err("mm8013_checkdevice, count=%d, ret=0x%02X\n", count, ret);
	return ret;
}

static int mm8013_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct i2c_adapter *adapter = to_i2c_adapter(client->dev.parent);
	struct power_supply_config psy_cfg = {};
	int ret;

	fake_cycle_count = -1;
	pr_err("mm8013_probe start!\n");

	if (!i2c_check_functionality(adapter, I2C_FUNC_SMBUS_WORD_DATA))
		return -EIO;

	chip = kzalloc(sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->client = client;
	i2c_set_clientdata(client, chip);

	chip->mm8013_psy = devm_power_supply_register(&client->dev,
						      &mm8013_psy_desc,
						      &psy_cfg);
	if (IS_ERR(chip->mm8013_psy)) {
		ret = PTR_ERR(chip->mm8013_psy);
		dev_err(&client->dev, "failed:mm8013 power supply register\n");
		i2c_set_clientdata(client, NULL);
		kfree(chip);
		return ret;
	}

	ret = mm8013_checkdevice(chip);
	if (ret < 0) {
		dev_err(&client->dev, "failed to access\n");
		i2c_set_clientdata(client, NULL);
		kfree(chip);
		return ret;
	}

	INIT_DELAYED_WORK(&chip->soc_updata_work, mm8013_soc_updata_work);
	queue_delayed_work_on(8, system_wq, &chip->soc_updata_work, 2500);
	pr_err("mm8013_probe success!\n");

	return 0;
}

static int mm8013_remove(struct i2c_client *client)
{
	chip = i2c_get_clientdata(client);
	power_supply_unregister(chip->mm8013_psy);
	i2c_set_clientdata(client, NULL);
	kfree(chip);

	return 0;
}

static const struct i2c_device_id mm8013_id[] = {
	{ "mm8013", 0 },
	{ },
};
MODULE_DEVICE_TABLE(i2c, mm8013_id);

#ifdef CONFIG_PM_SLEEP
static int mm8013_suspend(struct device *dev)
{
	struct mm8013_chip *chip = dev_get_drvdata(dev);

	chip->suspended = true;
	pr_err("mm8013_suspend!\n");
	return 0;
}

static int mm8013_resume(struct device *dev)
{
	struct mm8013_chip *chip = dev_get_drvdata(dev);

	chip->suspended = false;
	pr_err("mm8013_resume!\n");
	return 0;
}

static const struct dev_pm_ops mm8013_pm_ops = {
	.suspend = mm8013_suspend,
	.resume = mm8013_resume,
};
#endif

static struct i2c_driver mm8013_i2c_driver = {
	.driver = {
		.name = "mm8013",
		.of_match_table = match_table,
#ifdef CONFIG_PM_SLEEP
		.pm = &mm8013_pm_ops,
#endif
	},
	.probe = mm8013_probe,
	.remove = mm8013_remove,
	.id_table = mm8013_id,
};

static int __init mm8013_init(void)
{
	return i2c_add_driver(&mm8013_i2c_driver);
}
module_init(mm8013_init);

static void __exit mm8013_exit(void)
{
	i2c_del_driver(&mm8013_i2c_driver);
}
module_exit(mm8013_exit);

MODULE_DESCRIPTION("MM8013 battery Driver");
MODULE_LICENSE("GPL v2");