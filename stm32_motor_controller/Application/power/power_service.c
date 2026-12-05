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
#define P_VOLTAGE_SAMPLE_PERIOD_MS    500U       /**< Period between voltage samples */
#define P_MAX_TIME_UNDER_THRESHOLD_MS 2000U      /**< Required low-voltage duration */
#define P_VOLTAGE_FILTER_ALPHA        0.20f      /**< EMA smoothing coefficient */
#define P_VOLTAGE_WINDOW_SIZE         10U        /**< Moving-average sample count */

/* Filter state and cached output owned exclusively by the power service. */
static float window_voltages[P_VOLTAGE_WINDOW_SIZE]; /**< Sampled raw voltages ring buffer 	*/
static uint32_t write_index;                     /**< Next ring-buffer slot to replace */
static volatile uint32_t sample_count;           /**< Number of valid window samples */
static volatile float window_sum;                /**< Sum of valid window samples */
static volatile uint8_t battery_percent;         /**< Latest cached percentage */
static INA_Handle_t hina;                        /**< Internal INA219 driver instance */
static bool is_initialized = false;              /**< True after successful initialization */
static uint32_t last_battery_check = 0U;         /**< Timestamp of the last sample */
static bool filter_active = false;               /**< True after filter is activated */
static float previous_filtered_value = 0.0f;     /**< Last filtered voltage */
static bool under_threshold_active = false;      /**< True when voltage sample is under threshold */
static uint32_t time_under_threshold = 0U;       /**< Time with voltage under threshold */

/**
 * @brief Add a raw voltage sample to the filters and update the percentage.
 * @param[in] raw_voltage Latest INA219 bus-voltage sample in volts.
 * @details Uses a moving-window average followed by an exponential moving
 *          average. During startup, the average uses only samples collected
 *          so far. The resulting voltage is converted to a bounded percentage.
 * @note    The percentage conversion is a linear approximation between the
 *          configured minimum and full battery voltages.
 */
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

/**
 * @brief Check for a sustained battery voltage below the safety threshold.
 * @param[in] raw_voltage Latest INA219 bus-voltage sample in volts.
 * @retval HAL_OK       Voltage is acceptable or the debounce period continues.
 * @retval HAL_ERROR    The system-fault state request failed.
 * @note    A single low sample starts the debounce timer. A healthy sample
 *          resets it. The raw sample is used intentionally so filtering does
 *          not delay the safety response.
 */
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
	hina.config.max_current_a = 3.2f;
	hina.config.bus_range = INA_BRNG_16V;
	hina.config.pga_gain = INA_PGA_320MV;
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
	last_battery_check = 0U;

	return HAL_OK;
}

HAL_StatusTypeDef P_Process(void) {
	if (!is_initialized) {
		return HAL_ERROR;
	}

	uint32_t now = HAL_GetTick();

	if (now - last_battery_check >= P_VOLTAGE_SAMPLE_PERIOD_MS) {
		HAL_StatusTypeDef status;
		float raw_voltage = 0.0f;

		status = P_ReadBusVoltage_V(&raw_voltage);
		if (status != HAL_OK) {
			return status;
		}

		last_battery_check = now;

		P_FilterRawVoltage(raw_voltage);

		status = P_CheckBatteryLevel(raw_voltage);
		if (status != HAL_OK) {
			return status;
		}
	}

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
	if (!is_initialized || percent == NULL) {
		return HAL_ERROR;
	}

	*percent = battery_percent;

	return HAL_OK;
}

/* ---------------------------------------------------------------- */
