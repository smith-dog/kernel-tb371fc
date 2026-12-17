#ifndef __MM8013C16_BATTERY_H__
#define __MM8013C16_BATTERY_H__

int mm8013_temperature(int *val);
int mm8013_current(int *val);
int mm8013_voltage(int *val);
int mm8013_soc(int *val);
int mm8013_cycle(int *val);
int mm8013_set_chg_voltage(int val);
int mm8013_get_chg_voltage(int *val);
int mm8013_full_charge_capacity(int *val);
int mm8013_nominal_capacity(int *val);
int mm8013_design_capacity(int *val);
int mm8013_time_to_empty_avg(int *val);
int mm8013_get_batt_state_of_health(int *val);
int hq_batt_id_get(void);

#endif