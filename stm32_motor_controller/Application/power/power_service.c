/**
 * @file    power_service.c
 * @brief   INA219-based power-monitoring service implementation.
 * @details Owns the INA219 instance and translates driver measurements into
 *          application-level power and battery-monitoring APIs.
 */

#include "power_service.h"
#include "stm32f4xx_hal_hardware_config.h"
#include "board_peripherals.h"
#include "ina219_driver.h"
#include "system_state_service.h"
#include <stdbool.h>

/* ------------------ Static Service Instances ------------------ */

#define P_LI_ION_THRESHOLD_V          6.0f       /**< Battery minimum voltage threshold */
#define P_LI_ION_FULL_V               8.4f       /**< Battery voltage when fully charged */
#define P_VOLTAGE_RANGE               (P_LI_ION_FULL_V - P_LI_ION_THRESHOLD_V)
#define P_VOLTAGE_SAMPLE_PERIOD_MS    500U       /**< Period of voltage sampling */
#define P_MAX_TIME_UNDER_THRESHOLD_MS 2000U      /**< Maximum allowed time for voltage to be under threshold */
#define P_VOLTAGE_FILTER_ALPHA        0.20f      /**< EMA alpha for rising voltage */
#define P_VOLTAGE_WINDOW_SIZE         10U

static float window_voltages[P_VOLTAGE_WINDOW_SIZE];
static uint32_t write_index;
static volatile uint32_t sample_count;
static volatile float window_sum;
static volatile uint8_t battery_percent;
static INA_Handle_t hina;                        /**< Internal INA219 driver instance */
static bool is_initialized = false;              /**< True after successful initialization */
static uint32_t last_battery_check = 0U;         /**< Time stamp of last voltage sample*/
static bool filter_active = false;               /**< True after filter is activated */
static float previous_filtered_value = 0.0f;     /**< Last filtered voltage */
static bool under_threshold_active = false;      /**< True when voltage sample is under threshold */
static uint32_t time_under_threshold = 0U;       /**< Time with voltage under threshold */

static void P_FilterRawVoltage(float raw_voltage) {
	float filtered_voltage = 0.0f;

	if (sample_count < P_VOLTAGE_WINDOW_SIZE) {
		window_voltages[sample_count++] = raw_voltage;
		window_sum += raw_voltage;
		filtered_voltage = window_sum / sample_count;
	} else {
		window_sum -= window_voltages[write_index];
		window_voltages[write_index] = raw_voltage;
		window_sum += raw_voltage;
		write_index = (uint8_t) ((write_index + 1U) % P_VOLTAGE_WINDOW_SIZE);
		filtered_voltage = window_sum / P_VOLTAGE_WINDOW_SIZE;
	}

   if (!filter_active) {
	   filter_active = true;
	   previous_filtered_value = filtered_voltage;
   } else {
		previous_filtered_value += P_VOLTAGE_FILTER_ALPHA
				* (filtered_voltage - previous_filtered_value);
		filtered_voltage = previous_filtered_value;
   }

   if (filtered_voltage <= P_LI_ION_THRESHOLD_V) {
	   battery_percent = 0U;
   } else if (filtered_voltage >= P_LI_ION_FULL_V) {
	   battery_percent = 100U;
   } else {
		battery_percent = (uint8_t) (((filtered_voltage - P_LI_ION_THRESHOLD_V)
				/ P_VOLTAGE_RANGE) * 100.0f + 0.5f);
   }
}

static HAL_StatusTypeDef P_CheckBatteryLevel(float raw_voltage) {
	if (raw_voltage > P_LI_ION_THRESHOLD_V) {
		under_threshold_active = false;
		time_under_threshold = 0U;
		return HAL_OK;
	}

	const uint32_t now = HAL_GetTick();

	if (!under_threshold_active) {
		under_threshold_active = true;
		time_under_threshold = now;
		return HAL_OK;
	}

	if (now - time_under_threshold >= P_MAX_TIME_UNDER_THRESHOLD_MS) {
		return SS_RequestState(SS_State_Systemfault);
	}

	return HAL_OK;
}

/* ---------------------------------------------------------------- */


/* ------------------ Public APIs Implementation ------------------ */

HAL_StatusTypeDef P_Init(void) {
	HAL_StatusTypeDef status;

	is_initialized = false;
	status = I2C_Config();
	if (status != HAL_OK) {
		return status;
	}

	hina.config.hi2c = &hi2c2;
	hina.config.i2c_addr = INA_ADDR_GND_GND;
	hina.config.r_shunt_ohm = 0.1f;
	hina.config.max_current_a = 0.5f;
	hina.config.bus_range = INA_BRNG_16V;
	hina.config.pga_gain = INA_PGA_80MV;
	hina.config.bus_adc = INA_BADC_16S;
	hina.config.shunt_adc = INA_SADC_16S;
	hina.config.mode = INA_MODE_SHUNT_BUS_CONT;

    is_initialized = false;
	last_battery_check = 0U;
	filter_active = false;
	previous_filtered_value = 0.0f;
	time_under_threshold = 0U;
	under_threshold_active = false;
	battery_percent = 0U;
	for (uint8_t i = 0U; i < P_VOLTAGE_WINDOW_SIZE; ++i) {
		window_voltages[i] = 0.0f;
	}
	write_index = 0U;
	sample_count = 0U;
	window_sum = 0.0f;

	status = INA_Init(&hina);
	if (status != HAL_OK) {
		SS_RequestState(SS_State_Systemfault);
		return status;
	}

	is_initialized = true;
	last_battery_check = HAL_GetTick() - P_CHECK_PERIOD_MS;

	return HAL_OK;
}

HAL_StatusTypeDef P_ReadBusVoltage_V(float *voltage) {
	if (!is_initialized || voltage == NULL) {
		return HAL_ERROR;
	}

	return INA_ReadBusVoltage_V(&hina, voltage);
}

HAL_StatusTypeDef P_ReadShuntVoltage_mV(float *shunt_voltage) {
	if (!is_initialized || shunt_voltage == NULL) {
		return HAL_ERROR;
	}

	return INA_ReadShuntVoltage_mV(&hina, shunt_voltage);
}

HAL_StatusTypeDef P_ReadCurrent_A(float *current) {
	if (!is_initialized || current == NULL) {
		return HAL_ERROR;
	}

	return INA_ReadCurrent_A(&hina, current);
}

HAL_StatusTypeDef P_ReadPower_W(float *power) {
	if (!is_initialized || power == NULL) {
		return HAL_ERROR;
	}

	return INA_ReadPower_W(&hina, power);
}


HAL_StatusTypeDef P_ReadBatteryPercent(float *percent) {
	HAL_StatusTypeDef status;
	float voltage_range;
	float new_percent;
	float filter_alpha;

	if (!is_initialized || percent == NULL) {
		return HAL_ERROR;
	}

	float voltage_reading = 0.0f;

	status = INA_ReadBusVoltage_V(&hina, &voltage_reading);
	if (status != HAL_OK) {
		return status;
	}

	voltage_range = P_LI_ION_FULL_V - P_LI_ION_THRESHOLD_V;
	if (voltage_reading <= P_LI_ION_THRESHOLD_V) {
		new_percent = 0.0f;
	} else if (voltage_reading >= P_LI_ION_FULL_V) {
		new_percent = 100.0f;
	} else {
		new_percent = ((voltage_reading - P_LI_ION_THRESHOLD_V)
				/ voltage_range) * 100.0f;
	}

	if (!filter_active) {
		filter_active = true;
		previous_filtered_value = new_percent;
	} else {
		filter_alpha = (new_percent > previous_filtered_value) ?
				P_PERCENT_FILTER_ALPHA_UP :
				P_PERCENT_FILTER_ALPHA_DOWN;
		previous_filtered_value +=
			filter_alpha * (new_percent - previous_filtered_value);
	}

	*percent = previous_filtered_value;

	return HAL_OK;
}

/* ---------------------------------------------------------------- */
