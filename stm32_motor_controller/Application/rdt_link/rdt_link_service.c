/**
 * @file    rdt_link_service.c
 * @brief   STM32 RDT transport and link-supervision implementation.
 * @details Uses a byte-at-a-time UART receive interrupt as the producer for a
 *          bounded ring buffer. The application super loop consumes that
 *          buffer, parses shared RDT frames, and dispatches protocol services.
 */

#include "rdt_link_service.h"
#include "board_peripherals.h"
#include "system_state_service.h"
#include "lighting_service.h"
#include "power_service.h"
#include "motion_service.h"
#include "stm32f4xx_hal_hardware_config.h"
#include <stdbool.h>
#include <stdint.h>

/* ------------------ Static Service Instances ------------------ */

typedef enum {
	LINK_STATE_HANDSHAKING = 0, LINK_STATE_OFFLINE, LINK_STATE_ONLINE
} Link_State_t;

#define LINK_RX_BUFFER_CAPACITY 128U         /**< RX queue capacity; one slot is reserved. */
#define LINK_RX_DRAIN_BUDGET    16U          /**< Maximum bytes consumed per super-loop call. */
#define LINK_TX_CAPACITY        128U         /**< Persistent asynchronous TX buffer size. */

static Link_State_t link_state;              /**< Current transport state. */
static RDT_Parser_t link_parser;             /**< Shared RDT stream parser. */
static RDT_Frame_t link_rx_frame;            /**< Parsed RX frame storage. */
static RDT_Frame_t link_tx_frame;            /**< Pending TX frame storage. */
static uint8_t tx_buffer[LINK_TX_CAPACITY];  /**< Persistent HAL TX storage. */
static volatile bool tx_busy = false;        /**< True while HAL TX is active. */
static volatile bool is_initialized;         /**< True after link init succeeds. */
static uint8_t received_byte;                /**< One-byte HAL RX destination. */
static uint8_t rx_buffer[LINK_RX_BUFFER_CAPACITY]; /**< ISR-to-loop byte queue. */
static volatile uint8_t rx_head;             /**< ISR producer position. */
static volatile uint8_t rx_tail;             /**< Super-loop consumer position. */
static volatile bool rx_overflow;            /**< Queue overflow recovery flag. */
static volatile bool rx_arm_failure;         /**< UART re-arm failure flag. */
static uint32_t last_frame_received;         /**< Last valid control timestamp. */
static uint32_t last_handshake_sent;         /**< Last transmitted STM request. */
static uint32_t handshake_started;           /**< Current handshake start time. */
static uint32_t last_status_sent;            /**< Last transmitted status time. */
static uint8_t battery_percent;              /**< Last valid battery percentage. */
static int32_t rover_speed;                  /**< Last valid measured speed. */
static float rover_current_consumption;      /**< Last valid measured current. */
static uint8_t motor_cmd;                    /**< Last decoded motor command. */
static uint8_t headlight_cmd;                /**< Last decoded headlight command. */
static uint8_t speed_mm_s;                   /**< Last decoded speed setpoint. */

/**
 * @brief Check whether a frame type is supported by this endpoint.
 */
static bool is_valid_type(uint8_t type) {
	switch (type) {
	case RDT_CONTROL_TYPE:
	case RDT_HANDSHAKE_TYPE:
	case RDT_STATUS_TYPE:
		return true;
	default:
		return false;
	}
}

/**
 * @brief Push the HAL receive byte into the ISR-to-super-loop queue.
 * @return true when queued, or false when the queue is full.
 */
static bool Link_RxBufferPush(void) {
	const uint8_t next_head = (uint8_t) ((rx_head + 1U)
			% LINK_RX_BUFFER_CAPACITY);

	if (next_head == rx_tail) {
		rx_overflow = true;
		return false;
	}

	rx_buffer[rx_head] = received_byte;
	rx_head = next_head;

	return true;
}

/**
 * @brief Pop one byte from the ISR-to-super-loop receive queue.
 * @param[out] byte Destination for the next queued byte.
 * @return true when a byte was returned, or false when the queue is empty.
 */
static bool Link_RxBufferPop(uint8_t *byte) {
	if (rx_tail == rx_head) {
		return false;
	}

	*byte = rx_buffer[rx_tail];
	rx_tail = (uint8_t) ((rx_tail + 1U) % LINK_RX_BUFFER_CAPACITY);

	return true;
}

/**
 * @brief Encode and start one asynchronous RDT frame transmission.
 * @param[in] type RDT frame type.
 * @param[in] data Exact frame payload.
 * @param[in] length Payload length required by the frame type.
 * @retval RDT_RESULT_OK Transmission started.
 * @retval RDT_RESULT_BUSY UART transmission is already active.
 * @retval RDT_RESULT_INVALID_FRAME Arguments or encoding are invalid.
 */
static RDT_Result_t Link_Transmit(uint8_t type, const uint8_t *data,
		uint32_t length) {
	RDT_Result_t result;
	HAL_StatusTypeDef status;
	uint8_t expected_length;
	uint16_t output_length = 0U;

	if (!is_initialized || !is_valid_type(type)) {
		return RDT_RESULT_INVALID_FRAME;
	}

	switch (type) {
	case RDT_CONTROL_TYPE:
		expected_length = RDT_CONTROL_LENGTH;
		break;

	case RDT_HANDSHAKE_TYPE:
		expected_length = RDT_HANDSHAKE_LENGTH;
		break;

	case RDT_STATUS_TYPE:
		expected_length = RDT_STATUS_LENGTH;
		break;

	default:
		return RDT_RESULT_INVALID_FRAME;
	}

	if (length != expected_length || data == NULL) {
		return RDT_RESULT_INVALID_FRAME;
	}

	if (tx_busy) {
		return RDT_RESULT_BUSY;
	}

	link_tx_frame.type = type;
	link_tx_frame.length = (uint8_t) length;
	for (uint32_t i = 0U; i < length; ++i) {
		link_tx_frame.payload[i] = data[i];
	}

	result = RDT_Frame_Encode(&link_tx_frame, tx_buffer,
	LINK_TX_CAPACITY, &output_length);
	if (result != RDT_RESULT_OK) {
		return result;
	}

	tx_busy = true;
	status = HAL_UART_Transmit_IT(&huart1, tx_buffer, output_length);

	if (status == HAL_OK) {
		return RDT_RESULT_OK;
	}

	tx_busy = false;
	if (status == HAL_BUSY) {
		return RDT_RESULT_BUSY;
	}

	return RDT_RESULT_INVALID_FRAME;
}

/**
 * @brief Send the next periodic STM32 handshake request when due.
 */
static RDT_Result_t Link_SendHandshakeRequest(void) {
	const uint32_t now = HAL_GetTick();

	if (now - last_handshake_sent >= RDT_STM_REQUEST_PERIOD_MS) {
		const uint8_t data = RDT_STM_REQ;
		const RDT_Result_t result = Link_Transmit(
		RDT_HANDSHAKE_TYPE, &data,
		RDT_HANDSHAKE_LENGTH);

		if (result == RDT_RESULT_OK) {
			last_handshake_sent = now;
		}

		return result;
	}

	return RDT_RESULT_IN_PROGRESS;
}

/**
 * @brief Build and transmit the latest cached sensor status values.
 * @details Read failures preserve the previous valid values.
 */
static RDT_Result_t Link_HandleStatus(void) {
	const uint32_t now = HAL_GetTick();
	RDT_Result_t result;

	if (now - last_status_sent < RDT_STM_STATUS_PERIOD_MS) {
		return RDT_RESULT_IN_PROGRESS;
	}

	uint8_t data[RDT_STATUS_LENGTH];
	float battery_percent_reading;

	if (P_ReadBatteryPercent(&battery_percent_reading) == HAL_OK
			&& battery_percent_reading >= 0.0f
			&& battery_percent_reading <= 100.0f) {
		battery_percent = (uint8_t) (battery_percent_reading + 0.5f);
	}

	(void) M_GetSpeed(&rover_speed);
	(void) P_ReadCurrent_A(&rover_current_consumption);

	result = RDT_Status_Encode(battery_percent, rover_current_consumption,
			rover_speed, data,
			RDT_STATUS_LENGTH);
	if (result != RDT_RESULT_OK) {
		return result;
	}

	result = Link_Transmit(RDT_STATUS_TYPE, data, RDT_STATUS_LENGTH);
	if (result == RDT_RESULT_OK) {
		last_status_sent = now;
	}

	return result;
}

/**
 * @brief Apply one decoded control command to the rover services.
 * @details Motor commands update direction and speed, state commands update
 *          the system state, and headlight commands update the WS service.
 *          A failsafe command also restarts the link handshake.
 */
static HAL_StatusTypeDef Link_HandleControl(void) {
	M_Direction_t direction;

	switch (motor_cmd) {
	case RDT_CONTROL_FORWARD:
		direction = M_DIRECTION_FORWARD;
		break;

	case RDT_CONTROL_FORWARD_LEFT:
		direction = M_DIRECTION_FORWARD_LEFT;
		break;

	case RDT_CONTROL_LEFT:
		direction = M_DIRECTION_LEFT;
		break;

	case RDT_CONTROL_BACKWARD_LEFT:
		direction = M_DIRECTION_BACKWARD_LEFT;
		break;

	case RDT_CONTROL_BACKWARD:
		direction = M_DIRECTION_BACKWARD;
		break;

	case RDT_CONTROL_BACKWARD_RIGHT:
		direction = M_DIRECTION_BACKWARD_RIGHT;
		break;

	case RDT_CONTROL_RIGHT:
		direction = M_DIRECTION_RIGHT;
		break;

	case RDT_CONTROL_FORWARD_RIGHT:
		direction = M_DIRECTION_FORWARD_RIGHT;
		break;

	case RDT_CONTROL_STOP:
		direction = M_DIRECTION_STOP;
		break;

	case RDT_CONTROL_SYSTEM_FAULT:
		if (M_SetLinearSpeed(0.0f) != HAL_OK
				|| M_SetDirection(M_DIRECTION_STOP) != HAL_OK) {
			return HAL_ERROR;
		}
		SS_RequestState(SS_State_Systemfault);
		return HAL_OK;

	case RDT_CONTROL_FAILSAFE:
		if (M_SetLinearSpeed(0.0f) != HAL_OK
				|| M_SetDirection(M_DIRECTION_STOP) != HAL_OK) {
			return HAL_ERROR;
		}
		SS_RequestState(SS_State_Failsafe);
		link_state = LINK_STATE_HANDSHAKING;
		handshake_started = HAL_GetTick();
		last_handshake_sent = handshake_started
				- RDT_STM_REQUEST_PERIOD_MS;
		return HAL_OK;

	default:
		return HAL_ERROR;
	}

	const float requested_speed =
			direction == M_DIRECTION_STOP ? 0.0f : (float) speed_mm_s;

	if (M_SetLinearSpeed(requested_speed) != HAL_OK
			|| M_SetDirection(direction) != HAL_OK) {
		return HAL_ERROR;
	}

	if (direction == M_DIRECTION_STOP) {
		SS_RequestState(SS_State_Idle);
	} else {
		SS_RequestState(SS_State_Moving);
	}

	if (headlight_cmd == RDT_CONTROL_HEADLIGHT_ON) {
		return LS_HeadlightControl(LS_HEADLIGHT_ON);
	}

	if (headlight_cmd == RDT_CONTROL_HEADLIGHT_OFF) {
		return LS_HeadlightControl(LS_HEADLIGHT_OFF);
	}

	return HAL_ERROR;
}

/**
 * @brief Reset the parser and receive-frame storage after a stream failure.
 */
static void Link_ResetRxFrame(void) {
	RDT_Parser_Init(&link_parser);
	link_rx_frame.crc = 0U;
	link_rx_frame.length = 0U;
	link_rx_frame.type = RDT_HANDSHAKE_TYPE;
	for (uint32_t i = 0U; i < 255U; ++i) {
		link_rx_frame.payload[i] = 0U;
	}
}

/**
 * @brief Clear transmit-frame storage and reset TX scheduling state.
 */
static void Link_ResetTxFrame(void) {
	link_tx_frame.crc = 0U;
	link_tx_frame.length = 0U;
	link_tx_frame.type = RDT_HANDSHAKE_TYPE;
	for (uint32_t i = 0U; i < 255U; ++i) {
		link_tx_frame.payload[i] = 0U;
	}
	for (uint32_t i = 0U; i < LINK_TX_CAPACITY; ++i) {
		tx_buffer[i] = 0U;
	}
	tx_busy = false;
	last_handshake_sent = 0;
	last_status_sent = 0;
}

/**
 * @brief Refresh the control watchdog after a valid control frame.
 */
static void Link_RecordValidControl(void) {
	last_frame_received = HAL_GetTick();
}

/**
 * @brief Enter failsafe and restart handshake after control timeout.
 */
static void Link_CheckControlTimeout(void) {
	const uint32_t now = HAL_GetTick();

	if (link_state
			== LINK_STATE_ONLINE && now - last_frame_received >= RDT_STM_CONTROL_TIMEOUT_MS) {
		link_state = LINK_STATE_HANDSHAKING;
		handshake_started = now;
		last_handshake_sent = now - RDT_STM_REQUEST_PERIOD_MS;
		SS_RequestState(SS_State_Failsafe);
	}
}

/**
 * @brief Supervise the current handshake attempt and restart it on timeout.
 */
static RDT_Result_t Link_CheckHandshakeTimeout(void) {
	SS_State_t state;
	const uint32_t now = HAL_GetTick();

	if (now - handshake_started < RDT_HANDSHAKE_TIMEOUT_MS) {
		return RDT_RESULT_IN_PROGRESS;
	}

	if (SS_GetState(&state) != HAL_OK) {
		return RDT_RESULT_INVALID_FRAME;
	}

	if (state != SS_State_Boot) {
		SS_RequestState(SS_State_Failsafe);
	}

	link_state = LINK_STATE_OFFLINE;
	handshake_started = now;
	last_handshake_sent = now - RDT_STM_REQUEST_PERIOD_MS;
	return RDT_RESULT_INVALID_FRAME;
}

/**
 * @brief Validate an ESP32 handshake response and enter online state.
 */
static bool Link_HandleHandshakeResponse(void) {
	if (link_rx_frame.length != RDT_HANDSHAKE_LENGTH
			|| link_rx_frame.payload[0] != RDT_ESP_OK) {
		return false;
	}

	link_state = LINK_STATE_ONLINE;
	last_frame_received = HAL_GetTick();
	last_status_sent = last_frame_received;
	SS_RequestState(SS_State_Idle);
	return true;
}

/* -------------------------------------------------------------- */


/* ------------------ Public APIs Implementation ------------------ */

HAL_StatusTypeDef Link_Init(void) {
	HAL_StatusTypeDef status;

	SS_RequestState(SS_State_Boot);

	is_initialized = false;

	status = UART_Config();
	if (status != HAL_OK) {
		SS_RequestState(SS_State_Systemfault);
		return status;
	}

	Link_ResetRxFrame();
	Link_ResetTxFrame();
	received_byte = 0U;
	for (uint32_t i = 0; i < LINK_RX_BUFFER_CAPACITY; ++i) {
		rx_buffer[i] = 0U;
	}
	rx_head = 0U;
	rx_tail = 0U;
	rx_overflow = false;
	link_state = LINK_STATE_HANDSHAKING;
	last_frame_received = HAL_GetTick();
	handshake_started = last_frame_received;
	battery_percent = 0U;
	rover_speed = 0.0f;
	rover_current_consumption = 0.0f;
	motor_cmd = RDT_CONTROL_STOP;
	headlight_cmd = RDT_CONTROL_HEADLIGHT_OFF;
	speed_mm_s = 0;

	status = HAL_UART_Receive_IT(&huart1, &received_byte, 1);
	if (status != HAL_OK) {
		SS_RequestState(SS_State_Failsafe);
		is_initialized = false;
		rx_arm_failure = true;
		return status;
	}

	is_initialized = true;
	rx_arm_failure = false;

	return HAL_OK;
}

void Link_HandleRxCplt(void) {
	if (!is_initialized) {
		return;
	}

	(void) Link_RxBufferPush();

	if (HAL_UART_Receive_IT(&huart1, &received_byte, 1) != HAL_OK) {
		rx_arm_failure = true;
	} else {
		rx_arm_failure = false;
	}
}

void Link_HandleTxCplt(void) {
	if (!is_initialized) {
		return;
	}

	tx_busy = false;
}

RDT_Result_t Link_RxProcess(void) {
	RDT_Result_t result = RDT_RESULT_IN_PROGRESS;
	uint8_t byte = 0U;
	uint32_t processed = 0U;
	bool overflow_detected = false;

	if (!is_initialized) {
		return RDT_RESULT_INVALID_FRAME;
	}

	if (rx_arm_failure) {
		SS_RequestState(SS_State_Failsafe);
		link_state = LINK_STATE_OFFLINE;

		if (HAL_UART_Receive_IT(&huart1, &received_byte, 1) == HAL_OK) {
			link_state = LINK_STATE_HANDSHAKING;
			rx_arm_failure = false;
		}

		return RDT_RESULT_INVALID_FRAME;
	}

	const uint32_t primask = __get_PRIMASK();
	__disable_irq();

	if (rx_overflow) {
		rx_head = 0U;
		rx_tail = 0U;
		rx_overflow = false;
		overflow_detected = true;
	}

	__set_PRIMASK(primask);

	if (overflow_detected) {
		Link_ResetRxFrame();
		SS_RequestState(SS_State_Failsafe);
		return RDT_RESULT_INVALID_FRAME;
	}

	while (processed < LINK_RX_DRAIN_BUDGET && Link_RxBufferPop(&byte)) {
		result = RDT_Parser_PushByte(&link_parser, byte, &link_rx_frame);
		++processed;

		if (result != RDT_RESULT_FRAME_READY) {
			continue;
		}

		switch (link_rx_frame.type) {
		case RDT_HANDSHAKE_TYPE:
			if (!Link_HandleHandshakeResponse()) {
				return RDT_RESULT_INVALID_FRAME;
			}
			break;

		case RDT_CONTROL_TYPE: {
			if (RDT_Command_Decode(link_rx_frame.payload, link_rx_frame.length,
					&motor_cmd, &headlight_cmd, &speed_mm_s) != RDT_RESULT_OK) {
				return RDT_RESULT_INVALID_FRAME;
			}
		}

			const HAL_StatusTypeDef control_status = Link_HandleControl();

			if (control_status != HAL_OK && control_status != HAL_BUSY) {
				SS_RequestState(SS_State_Systemfault);
				return RDT_RESULT_INVALID_FRAME;
			}
			Link_RecordValidControl();
			break;

		case RDT_STATUS_TYPE:
			// N/A for stm32
			break;

		default:
			return RDT_RESULT_INVALID_FRAME;
		}
	}

	return result;
}

RDT_Result_t Link_TxProcess(void) {
	RDT_Result_t result;

	if (!is_initialized) {
		return RDT_RESULT_INVALID_FRAME;
	}

	Link_CheckControlTimeout();

	if (link_state != LINK_STATE_ONLINE) {
		result = Link_CheckHandshakeTimeout();
		if (result == RDT_RESULT_INVALID_FRAME) {
			return result;
		}

		return Link_SendHandshakeRequest();
	}

	return Link_HandleStatus();
}

/* ---------------------------------------------------------------- */
