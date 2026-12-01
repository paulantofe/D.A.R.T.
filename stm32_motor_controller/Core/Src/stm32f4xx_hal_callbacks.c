#include "stm32f4xx_hal.h"
#include "lighting_service.h"
#include "motion_service.h"
#include "rdt_link_service.h"

void HAL_TIM_PWM_PulseFinishedCallback(TIM_HandleTypeDef *htim) {
	if (htim->Instance == TIM4) {
		LS_OnDmaComplete();
	}
}

void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim) {
	if (htim->Instance == TIM6) {
		M_RequestMotionProcess();
		M_RequestSampleAdd();
	}
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart) {
	if (huart->Instance == USART1) {
		Link_HandleRxCplt();
	}
}

void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart) {
	if (huart->Instance == USART1) {
		Link_HandleTxCplt();
	}
}
